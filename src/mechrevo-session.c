// SPDX-License-Identifier: GPL-2.0-only
/* mechrevo-session - user-session side controls, for verification and scripting
 *
 * These four controls live in the user session, not in the root service:
 * touchpad (GSettings), NumLock (GSettings), brightness (gsd-power) and colour
 * temperature (X11 gamma ramp).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "session.h"

static void on_change(const char *what, const char *value, void *userdata)
{
	struct timespec ts;
	struct tm tm;

	(void)userdata;
	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	printf("%02d:%02d:%02d.%03ld  %-10s = %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec,
	       ts.tv_nsec / 1000000, what, value);
	fflush(stdout);
}

static int parse_bool(const char *s)
{
	return !strcmp(s, "on") || !strcmp(s, "true") || !strcmp(s, "1") ||
	       !strcmp(s, "yes");
}

int main(int argc, char *argv[])
{
	if (argc < 2) {
		fprintf(stderr,
			"usage: mechrevo-session touchpad [on|off]\n"
			"       mechrevo-session numlock [on|off]\n"
			"       mechrevo-session brightness [1-100]\n"
			"       mechrevo-session temp [1000-6500]\n"
			"       mechrevo-session gamma [R G B]\n"
			"       mechrevo-session reset-color\n");
		return 1;
	}

	if (!strcmp(argv[1], "touchpad")) {
		bool en;

		if (argc == 2) {
			if (session_touchpad_get(&en) < 0) {
				fprintf(stderr, "touchpad: cannot read GSettings\n");
				return 1;
			}
			printf("%s\n", en ? "on" : "off");
			return 0;
		}
		if (session_touchpad_set(parse_bool(argv[2])) < 0) {
			fprintf(stderr, "touchpad: cannot write GSettings\n");
			return 1;
		}
		return 0;
	}

	if (!strcmp(argv[1], "numlock")) {
		bool on;

		if (argc == 2) {
			if (session_numlock_get(&on) < 0) {
				fprintf(stderr, "numlock: cannot read GSettings\n");
				return 1;
			}
			printf("%s\n", on ? "on" : "off");
			return 0;
		}
		if (session_numlock_set(parse_bool(argv[2])) < 0) {
			fprintf(stderr, "numlock: cannot write GSettings\n");
			return 1;
		}
		return 0;
	}

	if (!strcmp(argv[1], "brightness")) {
		int pct;

		if (argc == 2) {
			if (session_brightness_get(&pct) < 0) {
				fprintf(stderr, "brightness: gsd-power not reachable\n");
				return 1;
			}
			printf("%d\n", pct);
			return 0;
		}
		if (session_brightness_set(atoi(argv[2])) < 0) {
			fprintf(stderr, "brightness: set failed\n");
			return 1;
		}
		return 0;
	}

	if (!strcmp(argv[1], "temp")) {
		if (argc != 3) {
			fprintf(stderr, "temp needs a value in K\n");
			return 1;
		}
		if (session_color_temp_set((unsigned)atoi(argv[2])) < 0) {
			fprintf(stderr, "temp: cannot talk to the X server\n");
			return 1;
		}
		return 0;
	}

	if (!strcmp(argv[1], "gamma")) {
		if (argc != 5) {
			fprintf(stderr, "gamma needs R G B\n");
			return 1;
		}
		if (session_gamma_set(atof(argv[2]), atof(argv[3]), atof(argv[4])) < 0) {
			fprintf(stderr, "gamma: cannot talk to the X server\n");
			return 1;
		}
		return 0;
	}

	if (!strcmp(argv[1], "watch")) {
		return session_watch_start(on_change, NULL) < 0 ? 1 : 0;
	}

	if (!strcmp(argv[1], "reset-color")) {
		if (session_gamma_set(1.0, 1.0, 1.0) < 0) {
			fprintf(stderr, "reset-color: cannot talk to the X server\n");
			return 1;
		}
		return 0;
	}

	fprintf(stderr, "unknown command: %s\n", argv[1]);
	return 1;
}
