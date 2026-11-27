// SPDX-License-Identifier: GPL-2.0-only
/* sysmon.h - CPU / memory / disk / fan readout (see sysmon.c) */
#ifndef MECHREVO_SYSMON_H
#define MECHREVO_SYSMON_H

#include <glib.h>

struct sysmon {
	int cpu_temp;				/* -1 when the sensor is missing */
	unsigned cpu_mhz;
	unsigned cpu_util;			/* %, measured over the last interval */
	unsigned long long mem_used_mb, mem_total_mb;
	int ram_temp[2];
	int disk_temp[2];
	int fan1, fan2;			/* -1 when the EC/hwmon is unavailable */

	/* power supply (read here so the 电源 page works without the service's
	 * EC sampling being switched on) */
	gboolean ac_online;
	int bat_capacity;		/* % */
	char bat_status[24];
	int bat_volt_mv;
	int bat_current_ma;		/* negative while discharging */
	double bat_power_w;		/* |voltage_now * current_now| */
	double bat_charge_w;		/* only while charging */
	double bat_discharge_w;		/* only while discharging */
	double bat_avg_current_ma;	/* smoothed, used for the time estimates */
	int bat_charge_now_mah, bat_charge_full_mah, bat_charge_design_mah;
	int bat_cycles;
	int bat_remain_min;		/* -1 unknown */
	int bat_full_min;		/* -1 unknown */
};

void sysmon_init(void);
void sysmon_sample(struct sysmon *out);

#endif
