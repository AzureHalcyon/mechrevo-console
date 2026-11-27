// SPDX-License-Identifier: GPL-2.0-only
/*
 * sysmon.c - CPU / memory / disk / fan readout for the panel's 系统监控 block
 *
 * Everything comes from sysfs or /proc: no subprocess, no daemon, no D-Bus.
 * The hwmon nodes are resolved once at startup (hwmonN numbers move between
 * boots), and NVMe nodes are matched through their device link so that
 * "硬盘 1" is nvme0 regardless of enumeration order.
 */
#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include "sysmon.h"

static char cpu_temp_path[256];			/* k10temp */
static char fan1_path[256], fan2_path[256];	/* uniwill_ec */
static char ram_path[2][256];			/* spd5118 x2 */
static char disk_path[2][256];			/* nvme0 / nvme1 */
static struct {
	unsigned long long total, idle;
	gboolean valid;
} last_cpu;

/* The instantaneous draw of a laptop bounces between ~2.5 A and ~4 A, so a
 * remaining time computed from a single sample jumps around by tens of
 * minutes.  Keep a time-weighted average with a 30 s time constant (the panel
 * also slews the displayed minutes, see mon_update()). */
#define AVG_TAU_SEC 30.0
static double avg_current_ma;
static gint64 avg_ts_ms;

static gint64 mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (gint64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int read_int(const char *path)
{
	FILE *f = fopen(path, "r");
	int v = -1;

	if (!f)
		return -1;
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static void read_str(const char *path, char *out, size_t len)
{
	FILE *f = fopen(path, "r");

	out[0] = 0;
	if (!f)
		return;
	if (fgets(out, len, f))
		out[strcspn(out, "\n")] = 0;
	fclose(f);
	/* trim the padding the NVMe class adds */
	for (int i = (int)strlen(out) - 1; i >= 0 && out[i] == ' '; i--)
		out[i] = 0;
}

/* find the hwmon directory of a chip by its "name" attribute */
static gboolean find_hwmon(const char *name, unsigned skip, char *out, size_t len,
			   const char *file)
{
	glob_t g;
	char pattern[] = "/sys/class/hwmon/hwmon*";
	gboolean found = FALSE;

	out[0] = 0;
	if (glob(pattern, 0, NULL, &g) != 0)
		return FALSE;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char chip[64] = { 0 };
		char path[320];

		snprintf(path, sizeof(path), "%s/name", g.gl_pathv[i]);
		read_str(path, chip, sizeof(chip));
		if (strcmp(chip, name))
			continue;
		if (skip) {
			skip--;
			continue;
		}
		snprintf(out, len, "%s/%s", g.gl_pathv[i], file);
		found = TRUE;
		break;
	}
	globfree(&g);
	return found;
}

/* nvme0 / nvme1: match the hwmon whose device link ends in that name */
static gboolean find_nvme(const char *dev, char *out, size_t len)
{
	glob_t g;
	char pattern[] = "/sys/class/hwmon/hwmon*";
	gboolean found = FALSE;

	out[0] = 0;
	if (glob(pattern, 0, NULL, &g) != 0)
		return FALSE;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char chip[64] = { 0 };
		char link[512], resolved[PATH_MAX];
		char path[320];
		const char *base;

		snprintf(path, sizeof(path), "%s/name", g.gl_pathv[i]);
		read_str(path, chip, sizeof(chip));
		if (strcmp(chip, "nvme"))
			continue;
		snprintf(link, sizeof(link), "%s/device", g.gl_pathv[i]);
		if (!realpath(link, resolved))
			continue;
		base = strrchr(resolved, '/');
		if (!base || strcmp(base + 1, dev))
			continue;
		snprintf(out, len, "%s/temp1_input", g.gl_pathv[i]);
		found = TRUE;
		break;
	}
	globfree(&g);
	return found;
}

void sysmon_init(void)
{
	find_hwmon("k10temp", 0, cpu_temp_path, sizeof(cpu_temp_path), "temp1_input");
	find_hwmon("uniwill_ec", 0, fan1_path, sizeof(fan1_path), "fan1_input");
	find_hwmon("uniwill_ec", 0, fan2_path, sizeof(fan2_path), "fan2_input");
	find_hwmon("spd5118", 0, ram_path[0], sizeof(ram_path[0]), "temp1_input");
	find_hwmon("spd5118", 1, ram_path[1], sizeof(ram_path[1]), "temp1_input");
	find_nvme("nvme0", disk_path[0], sizeof(disk_path[0]));
	find_nvme("nvme1", disk_path[1], sizeof(disk_path[1]));
}

static unsigned cpu_util_pct(void)
{
	FILE *f = fopen("/proc/stat", "r");
	unsigned long long v[7];
	unsigned pct = 0;

	if (!f)
		return 0;
	if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu",
		   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7) {
		fclose(f);
		return 0;
	}
	fclose(f);

	unsigned long long total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6];
	unsigned long long idle = v[3] + v[4];

	if (last_cpu.valid && total > last_cpu.total) {
		unsigned long long dt = total - last_cpu.total;
		unsigned long long di = idle - last_cpu.idle;

		pct = (unsigned)(100.0 * (double)(dt - di) / (double)dt);
	}
	last_cpu.total = total;
	last_cpu.idle = idle;
	last_cpu.valid = TRUE;
	return pct;
}

static unsigned cpu_mhz(void)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	char line[256];
	double sum = 0;
	int n = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		double mhz;

		if (strncmp(line, "cpu MHz", 7))
			continue;
		if (sscanf(strchr(line, ':') + 1, "%lf", &mhz) == 1) {
			sum += mhz;
			n++;
		}
	}
	fclose(f);
	return n ? (unsigned)(sum / n + 0.5) : 0;
}

static void mem_usage(unsigned long long *used_mb, unsigned long long *total_mb)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char key[64];
	unsigned long long value, total = 0, avail = 0;

	*used_mb = *total_mb = 0;
	if (!f)
		return;
	while (fscanf(f, "%63s %llu %*s", key, &value) == 2) {
		if (!strcmp(key, "MemTotal:"))
			total = value;
		else if (!strcmp(key, "MemAvailable:"))
			avail = value;
	}
	fclose(f);
	*total_mb = total / 1024;
	*used_mb = total > avail ? (total - avail) / 1024 : 0;
}

#define BAT_PATH "/sys/class/power_supply/BAT0/"
#define AC_PATH "/sys/class/power_supply/AC0/online"

static void power_sample(struct sysmon *out)
{
	char path[128];
	int now, full, design, cur, status_known = 0;

	out->ac_online = read_int(AC_PATH) == 1;
	out->bat_capacity = read_int(BAT_PATH "capacity");
	out->bat_volt_mv = read_int(BAT_PATH "voltage_now") / 1000;
	out->bat_cycles = read_int(BAT_PATH "cycle_count");

	snprintf(path, sizeof(path), BAT_PATH "status");
	{
		FILE *f = fopen(path, "r");

		out->bat_status[0] = 0;
		if (f) {
			if (fgets(out->bat_status, sizeof(out->bat_status), f)) {
				out->bat_status[strcspn(out->bat_status, "\n")] = 0;
				status_known = 1;
			}
			fclose(f);
		}
	}
	(void)status_known;

	now = read_int(BAT_PATH "charge_now");
	full = read_int(BAT_PATH "charge_full");
	design = read_int(BAT_PATH "charge_full_design");
	cur = read_int(BAT_PATH "current_now");
	out->bat_charge_now_mah = now > 0 ? now / 1000 : 0;
	out->bat_charge_full_mah = full > 0 ? full / 1000 : 0;
	out->bat_charge_design_mah = design > 0 ? design / 1000 : 0;
	out->bat_current_ma = cur > 0 ? cur / 1000 : 0;
	out->bat_power_w = out->bat_volt_mv > 0 && cur > 0
		? (double)out->bat_volt_mv / 1000.0 * (double)cur / 1000000.0
		: 0.0;
	/* ACPI reports current_now unsigned, so the direction comes from status */
	out->bat_charge_w = 0.0;
	out->bat_discharge_w = 0.0;
	if (!strcmp(out->bat_status, "Charging"))
		out->bat_charge_w = out->bat_power_w;
	else if (!strcmp(out->bat_status, "Discharging"))
		out->bat_discharge_w = out->bat_power_w;

	if (cur > 0) {
		gint64 t = mono_ms();
		double sample = cur / 1000.0;	/* mA */

		if (avg_current_ma <= 0 || t - avg_ts_ms > 90000) {
			avg_current_ma = sample;	/* (re)seed */
		} else {
			double dt = (double)(t - avg_ts_ms) / 1000.0;
			double alpha = 1.0 - exp(-dt / AVG_TAU_SEC);

			if (alpha > 1.0)
				alpha = 1.0;
			avg_current_ma += (sample - avg_current_ma) * alpha;
		}
		avg_ts_ms = t;
	}

	out->bat_avg_current_ma = avg_current_ma > 0 ? avg_current_ma : 0.0;
	out->bat_remain_min = -1;
	out->bat_full_min = -1;
	/* charge_now is in uAh, avg_current_ma in mA -> convert the charge to mAh */
	if (!strcmp(out->bat_status, "Discharging") && avg_current_ma > 0 && now > 0)
		out->bat_remain_min = (int)((double)now / 1000.0 / avg_current_ma * 60.0);
	else if (!strcmp(out->bat_status, "Charging") && avg_current_ma > 0 && full > now)
		out->bat_full_min = (int)((double)(full - now) / 1000.0 / avg_current_ma * 60.0);
}

/* hwmonN numbers move when a driver is reloaded and NVMe devices can be
 * re-enumerated, so a cached path going stale is expected: re-resolve, but at
 * most every 10 s (a glob over /sys/class/hwmon is not free). */
static void reinit_throttled(void)
{
	static gint64 last;

	gint64 now = g_get_monotonic_time();

	if (now - last < 10 * G_TIME_SPAN_SECOND)
		return;
	last = now;
	sysmon_init();
}

/* millidegrees -> degrees, keeping -1 as "unknown" instead of showing 0 ℃ */
static int milli_to_c(const char *path)
{
	int v;

	if (!path || !path[0])
		return -1;
	v = read_int(path);
	return v < 0 ? -1 : v / 1000;
}

static int fan_rpm(const char *path)
{
	if (!path || !path[0])
		return -1;
	return read_int(path);
}

void sysmon_sample(struct sysmon *out)
{
	unsigned long long used, total;
	gboolean stale = FALSE;

	memset(out, 0, sizeof(*out));
	out->cpu_temp = milli_to_c(cpu_temp_path);
	out->cpu_mhz = cpu_mhz();
	out->cpu_util = cpu_util_pct();
	mem_usage(&used, &total);
	out->mem_used_mb = used;
	out->mem_total_mb = total;
	out->ram_temp[0] = milli_to_c(ram_path[0]);
	out->ram_temp[1] = milli_to_c(ram_path[1]);
	out->disk_temp[0] = milli_to_c(disk_path[0]);
	out->disk_temp[1] = milli_to_c(disk_path[1]);
	out->fan1 = fan_rpm(fan1_path);
	out->fan2 = fan_rpm(fan2_path);
	power_sample(out);

	/* any sensor that used to work and now fails: look the paths up again */
	if ((cpu_temp_path[0] && out->cpu_temp < 0) ||
	    (ram_path[0][0] && out->ram_temp[0] < 0) ||
	    (ram_path[1][0] && out->ram_temp[1] < 0) ||
	    (disk_path[0][0] && out->disk_temp[0] < 0) ||
	    (disk_path[1][0] && out->disk_temp[1] < 0) ||
	    (fan1_path[0] && out->fan1 < 0) ||
	    (fan2_path[0] && out->fan2 < 0))
		stale = TRUE;
	if (stale)
		reinit_throttled();
}
