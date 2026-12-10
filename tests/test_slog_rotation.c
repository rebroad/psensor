/*
 * Copyright (C) 2026
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <slog.h>

static int sample_count(const char *path)
{
	FILE *f = fopen(path, "r");
	char *line = NULL;
	size_t cap = 0;
	int count = 0;

	if (!f)
		return -1;
	while (getline(&line, &cap, f) != -1)
		if (isdigit((unsigned char)line[0]) || line[0] == '-')
			count++;
	free(line);
	fclose(f);
	return count;
}

static int fail(const char *message, const char *path)
{
	fprintf(stderr, "test_slog_rotation: %s: %s\n", message, path);
	return EXIT_FAILURE;
}

static int wait_for_file(const char *path)
{
	struct timespec delay = { 0, 10000000 };
	int i;

	for (i = 0; i < 500; i++) {
		if (access(path, F_OK) == 0)
			return 0;
		nanosleep(&delay, NULL);
	}
	return -1;
}

int main(void)
{
	char dir[] = "/var/tmp/psensor-slog-XXXXXX";
	char path[256], archive[260], stale_archive[260];
	struct psensor *sensor, *sensors[2];
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	FILE *f;

	if (!mkdtemp(dir))
		return fail("cannot create temporary directory", dir);
	snprintf(path, sizeof(path), "%s/sensors.log", dir);
	snprintf(archive, sizeof(archive), "%s.1", path);
	snprintf(stale_archive, sizeof(stale_archive), "%s.2", path);
	f = fopen(stale_archive, "w");
	if (!f)
		return fail("cannot seed stale archive", stale_archive);
	fclose(f);

	sensor = psensor_create(strdup("test"), strdup("test"),
				strdup("test"), SENSOR_TYPE_TEMP, 1);
	if (!sensor)
		return fail("cannot create test sensor", "test");
	psensor_set_current_value(sensor, 42.0);
	sensors[0] = sensor;
	sensors[1] = NULL;

	if (!slog_activate(path, sensors, &mutex, 2, 2, 2))
		return fail("cannot activate sensor logger", path);
	if (access(stale_archive, F_OK) == 0) {
		slog_close();
		return fail("stale archive was not pruned", stale_archive);
	}

	if (wait_for_file(archive)) {
		slog_close();
		return fail("log did not rotate", archive);
	}
	slog_close();

	if (access(archive, F_OK) != 0)
		return fail("log did not rotate", archive);
	if (sample_count(archive) != 2)
		return fail("archive does not contain two samples", archive);
	if (sample_count(path) != 0)
		return fail("new active log should have no samples yet", path);
	if (access(stale_archive, F_OK) == 0)
		return fail("retention exceeded two total files", stale_archive);

	unlink(path);
	unlink(archive);
	rmdir(dir);

	strcpy(dir, "/var/tmp/psensor-slog-XXXXXX");
	if (!mkdtemp(dir))
		return fail("cannot create second temporary directory", dir);
	snprintf(path, sizeof(path), "%s/sensors.log", dir);
	snprintf(archive, sizeof(archive), "%s.1", path);
	snprintf(stale_archive, sizeof(stale_archive), "%s.2", path);
	{
		char oldest_archive[264];
		snprintf(oldest_archive, sizeof(oldest_archive), "%s.3", path);
		f = fopen(oldest_archive, "w");
		if (!f)
			return fail("cannot seed oldest archive", oldest_archive);
		fclose(f);
		if (!slog_activate(path, sensors, &mutex, 2, 1, 3))
			return fail("cannot activate three-file logger", path);
		if (access(oldest_archive, F_OK) == 0) {
			slog_close();
			return fail("oldest archive was not pruned", oldest_archive);
		}
		if (wait_for_file(stale_archive)) {
			slog_close();
			return fail("three-file rotation did not advance", stale_archive);
		}
		slog_close();
		if (sample_count(archive) != 1 || sample_count(stale_archive) != 1 ||
		    sample_count(path) != 0)
			return fail("three-file retention is incorrect", path);
		if (access(oldest_archive, F_OK) == 0)
			return fail("retention exceeded three total files", oldest_archive);
		unlink(oldest_archive);
	}
	unlink(path);
	unlink(archive);
	unlink(stale_archive);
	rmdir(dir);
	psensor_free(sensor);
	pthread_mutex_destroy(&mutex);
	return EXIT_SUCCESS;
}
