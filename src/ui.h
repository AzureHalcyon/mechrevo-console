// SPDX-License-Identifier: GPL-2.0-only
/* ui.h - mechrevo-panel: shared widget state + helpers (see panel.c) */
#ifndef MECHREVO_UI_H
#define MECHREVO_UI_H

#include <gtk/gtk.h>

#define BUS_NAME	"io.github.azurehalcyon.Mechrevo"
#define OBJ_PATH	"/io/github/azurehalcyon/Mechrevo"
#define IFACE		"io.github.azurehalcyon.Mechrevo.Ectl"
#define PROP_IFACE	"org.freedesktop.DBus.Properties"

/* per-control user interaction timestamps (touched()/mark_touch()) */
enum {
	TOUCH_MODE = 0,
	TOUCH_KEYBOARD_LEVEL,
	TOUCH_BRIGHTNESS,
	TOUCH_TEMP,
};

/* every widget the refresh path writes to; the pages fill it in */
struct ui_widgets {
	GtkWidget *mode_buttons[3];
	GtkWidget *boost;
	GtkWidget *pl, *fan, *temp, *pwm;

	GtkWidget *win_key, *fn_lock, *usb_charge, *touchpad_key;
	GtkWidget *touchpad, *numlock, *wifi, *bt, *camera, *osd;

	GtkWidget *kbl_level, *kbl_power;
	GtkWidget *kbl_effect[3];		/* 静态选色 七彩跑马 自定义 */
	GtkWidget *kbl_palette;			/* grid of 30 colour cells */
	GtkWidget *kbl_static_box, *kbl_manual_box;
	GtkWidget *kbl_manual_btn[6];
	GtkWidget *kbl_manual_interval;
	GtkWidget *kbl_custom_btn;
	GtkWidget *idle_combo;

	GtkWidget *gpu_boost;
	GtkWidget *mon_cpu_temp, *mon_cpu_clock, *mon_cpu_util;
	GtkWidget *mon_mem, *mon_ram_temp, *mon_disk_temp, *mon_fan;
	GtkWidget *gpu_temp, *gpu_clock, *gpu_power, *gpu_mem, *gpu_util;

	GtkWidget *batt_buttons[3];
	GtkWidget *batt_cap, *batt_state, *batt_volt;
	GtkWidget *batt_chg_power, *batt_dis_power;
	GtkWidget *batt_ac, *batt_left, *batt_full, *batt_health, *batt_cycles;
	GtkWidget *batt_capacity, *batt_design;

	GtkWidget *brightness, *colour_temp;
};

extern struct ui_widgets ui;
extern gboolean updating;		/* set while widgets are updated from D-Bus */
extern guint brightness_commit_id;

/* helpers shared by the pages (defined in panel.c) */
gboolean touched(int which, gint64 window_ms);
void mark_touch(int which);
gboolean prop_bool(const char *name, gboolean fallback);
const char *prop_str_into(const char *name, char *buf, size_t len, const char *fallback);
guint prop_uint(const char *name);
gboolean prop_rgb(const char *name, guint *r, guint *g, guint *b);
void set_prop(const char *name, GVariant *value);
void set_prop_bool(const char *name, gboolean v);

GtkWidget *page_box(void);
GtkWidget *heading(const char *text);
GtkWidget *switch_row(const char *title, const char *desc, GCallback cb, gpointer data);
GtkWidget *mode_row(const char *title, const char *desc, GCallback cb, gpointer data,
		   GtkWidget **first);
GtkWidget *info_table(void);
GtkWidget *info_row(GtkWidget *grid, int row, const char *label, const char *text);
void table_heading(GtkWidget *grid, int row, const char *text);
void table_rule(GtkWidget *grid, int row);
GtkWidget *scale_row(const char *title, double lo, double hi, double step,
		    const char *unit, GCallback cb, int which, GtkWidget **scale_out);
void gpu_apply_mode(gboolean max_perf);
void update_light_widgets(void);
void on_switch(GtkSwitch *sw, GParamSpec *pspec, gpointer data);

/* the six pages */
GtkWidget *build_perf(void);
GtkWidget *build_general(void);
GtkWidget *build_light(void);
GtkWidget *build_battery(void);
GtkWidget *build_display(void);
GtkWidget *build_info(void);

#endif
