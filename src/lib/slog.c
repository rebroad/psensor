/*
 * Copyright (C) 2010-2014 jeanfi@gmail.com
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 */
#define _LARGEFILE_SOURCE 1
#include "config.h"

#include <locale.h>
#include <libintl.h>
#define _(str) gettext(str)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "bool.h"
#include "config.h"
#include <plog.h>
#include <pmutex.h>
#include "ptime.h"
#include "slog.h"

static FILE *file;
static double *last_values;
static int period;
static struct psensor **sensors;
static pthread_mutex_t *sensors_mutex;
static pthread_t thread;
static time_t st;
static char *log_path;
static int rotation_samples;
static int retain_files;
static int samples_written;
static bool thread_started;

static const char *DEFAULT_FILENAME = "sensors.log";

static char *time_to_str(time_t *t)
{
	struct tm lt;
	char *str;

	if (!localtime_r(t, &lt))
		return NULL;

	str = malloc(64);

	if (strftime(str, 64, "%s", &lt))
		return str;

	free(str);
	return NULL;
}

static char *get_default_path(void)
{
	char *home, *path, *dir;

	home = getenv("HOME");

	if (home) {
		dir = malloc(strlen(home)+1+strlen(".psensor")+1);
		sprintf(dir, "%s/%s", home, ".psensor");
		mkdir(dir, 0777);

		path = malloc(strlen(dir)+1+strlen(DEFAULT_FILENAME)+1);
		sprintf(path, "%s/%s", dir, DEFAULT_FILENAME);

		free(dir);

		return path;
	}

	log_warn(_("HOME variable not set."));
	return strdup(DEFAULT_FILENAME);
}

static void slog_write_header(struct psensor **ss)
{
	char *t;

	st = time(NULL);
	t = time_to_str(&st);
	fprintf(file, "I,%s,%s\n", t ? t : "", VERSION);
	free(t);
	while (*ss) {
		fprintf(file, "S,%s,%x\n", (*ss)->id, (*ss)->type);
		ss++;
	}
	fflush(file);
}

static int count_samples(const char *path)
{
	FILE *f = fopen(path, "r");
	char *line = NULL;
	size_t cap = 0;
	int count = 0;
	if (!f)
		return 0;
	while (getline(&line, &cap, f) != -1)
		if (line[0] == '-' || (line[0] >= '0' && line[0] <= '9'))
			count++;
	free(line);
	fclose(f);
	return count;
}

static bool slog_open(const char *path, struct psensor **ss)
{
	char *lpath;

	if (file) {
		log_err(_("Sensor log file already open."));
		return 0;
	}

	lpath = path ? strdup(path) : get_default_path();

	file = fopen(lpath, "a+");

	if (!file)
		log_err(_("Cannot open sensor log file: %s."), lpath);

	if (!file) {
		free(lpath);
		return 0;
	}
	log_path = lpath;
	samples_written = count_samples(lpath);
	{
		int i;
		char *archive = malloc(strlen(log_path) + 32);
		for (i = retain_files; i <= 1000; i++) {
			sprintf(archive, "%s.%d", log_path, i);
			unlink(archive);
		}
		free(archive);
	}
	slog_write_header(ss);

	return 1;
}

static bool slog_rotate(void)
{
	char *from, *to;
	int i;
	FILE *next;

	if (fflush(file)) {
		log_err(_("Cannot close sensor log before rotation."));
		return 0;
	}
	if (fclose(file)) {
		file = NULL;
		log_err(_("Cannot close sensor log before rotation."));
		return 0;
	}
	file = NULL;
	from = malloc(strlen(log_path) + 32);
	to = malloc(strlen(log_path) + 32);
	for (i = retain_files - 2; i >= 1; i--) {
		sprintf(from, "%s.%d", log_path, i);
		sprintf(to, "%s.%d", log_path, i + 1);
		rename(from, to);
	}
	if (retain_files > 1) {
		sprintf(to, "%s.1", log_path);
		unlink(to);
		rename(log_path, to);
	} else {
		unlink(log_path);
	}
	next = fopen(log_path, "w");
	if (!next) {
		log_err(_("Cannot create sensor log after rotation: %s."), log_path);
		free(from);
		free(to);
		return 0;
	}
	file = next;
	samples_written = 0;
	free(last_values);
	last_values = NULL;
	slog_write_header(sensors);
	free(from);
	free(to);
	return 1;
}

static void slog_write_sensors(struct psensor **sensors)
{
	int count, i;
	double v;
	struct timeval tv;
	bool first_call;

	if (!file) {
		log_debug(_("Sensor log file not open."));
		return;
	}
	if (samples_written >= rotation_samples && !slog_rotate())
		return;

	gettimeofday(&tv, NULL);

	count = psensor_list_size(sensors);

	if (last_values) {
		first_call = 0;
	} else {
		first_call = 1;
		last_values = malloc(count * sizeof(double));
	}

	fprintf(file, "%ld", (long int)(tv.tv_sec - st));
	for (i = 0; i < count; i++) {
		v = psensor_get_current_value(sensors[i]);

		if (!first_call && last_values[i] == v)
			fputc(',', file);
		else
			fprintf(file, ",%.1f", v);

		last_values[i] = v;
	}

	fputc('\n', file);

	fflush(file);
	samples_written++;
	if (samples_written >= rotation_samples)
		slog_rotate();
}

static void *slog_routine(void *data)
{
	while (1) {
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
		pmutex_lock(sensors_mutex);
		slog_write_sensors(sensors);
		pmutex_unlock(sensors_mutex);
		pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
		sleep(period);
	}

	pthread_exit(NULL);
}

void slog_close(void)
{
	if (file) {
		if (thread_started) {
			pthread_cancel(thread);
			pthread_join(thread, NULL);
			thread_started = 0;
		}

		fflush(file);
		fclose(file);
		file = NULL;
		free(log_path);
		log_path = NULL;
		free(last_values);
		last_values = NULL;
	} else {
		log_debug(_("Sensor log not open, cannot close."));
	}
}

bool slog_activate(const char *path,
		   struct psensor **ss,
		   pthread_mutex_t *mutex,
		   int p,
		   int rotate_after,
		   int retain)
{
	bool ret;

	sensors = ss;
	sensors_mutex = mutex;
	period = p;
	rotation_samples = rotate_after > 0 && rotate_after <= 1000000 ?
		rotate_after : 900;
	retain_files = retain > 0 && retain <= 100 ? retain : 2;

	pthread_mutex_lock(mutex);
	ret = slog_open(path, sensors);
	pthread_mutex_unlock(mutex);

	if (ret) {
		thread_started = pthread_create(&thread, NULL, slog_routine, NULL) == 0;
		if (!thread_started) {
			slog_close();
			return 0;
		}
	}

	return ret;
}
