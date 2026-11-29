// SPDX-License-Identifier: GPL-2.0-only
/*
 * mechrevo-panel - MECHREVO control console (GTK4, C)
 *
 * Fast, small, event driven:
 *   - every control is a D-Bus property of mechrevo-ectl;
 *   - incoming PropertiesChanged updates the widgets, so pressing a hardware
 *     key (mode switch, backlight, ...) is reflected immediately;
 *   - the window never polls: fan/temperature sampling is switched on only
 *     while the performance page is visible.
 *
 * User-session controls (touchpad, NumLock, brightness, colour temperature)
 * go through session.c, exactly like the mechrevo-session CLI.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <gtk/gtk.h>

#include "gpu.h"
#include "sysmon.h"
#include "session.h"
#include "tray.h"
#include "ui.h"


static GDBusConnection *bus;
static GDBusConnection *session_bus;
guint brightness_commit_id;
static GtkWidget *stack;
static GtkWidget *main_window;
static GtkApplication *app_ref;
gboolean updating;		/* set while widgets are updated from D-Bus */
static gint64 last_touch[16];		/* per-control user interaction time */
static guint mon_timer;
static gboolean sampling_on;
static gboolean tray_started;
static gboolean start_hidden;		/* --hidden: log in with only the tray icon */
static char cur_mode[16];		/* last mode seen, for the GPU auto-follow */


/* ------------------------------------------------------------------ helpers */




/* One GetAll() per refresh instead of ~23 separate Get() round trips: with a
 * wedged service the window waits for one timeout instead of one per
 * property.  Callers outside a refresh fall back to a single Get. */
static GVariant *snapshot;






/* the caller supplies the buffer: two concurrent calls must not alias */



/* Per-property "we just wrote this" stamps: a refresh that started before the
 * write landed must not pull the switch back to the old value. */
static struct {
	const char *name;
	gint64 ts;
} prop_touch[16];







/* the service counts subscriptions; only send actual transitions */

/* Sampling is wanted only while the window is mapped on a page that shows EC
 * values: a hidden tray window must not keep the service polling. */
static gboolean win_mapped;



/* ------------------------------------------------------------------- widgets */





/* compact two-column table: label left, value right, both sized to their
 * widest cell so the block never stretches across a wide window */



/* short rule that separates the device groups inside 系统监控 */


/* ------------------------------------------------------------------ actions */






/* 键盘背光: the four effects of the EC "single zone RGB" solution */



/* the six colours and the dwell time of 自定义 mode are one property */










/* ------------------------------------------------------------------- monitor */

/* "47 分" / "1 小时 4 分" */

/* the average still wobbles by a minute or two; only move the shown value when
 * it really changed so the countdown does not flicker */
static int shown_remain_min = -1;


/* local sysfs/NVML reads, no D-Bus and no subprocess: only runs while the
 * device page is visible */




/* ------------------------------------------------------------------- update */


/* mirror the keyboard-light properties into the 灯光 widgets */







/* -------------------------------------------------------------------- pages */



/* the vendor's 30 colour cells (SingleZone.m_color_cell), UI order */









/* ---------------------------------------------------------------- sampling */


/* re-sync the polling with the page that is on screen (used when the window
 * comes back from the tray) */

/* --------------------------------------------------------------------- app */




static void tray_show_window(void *userdata);
static void tray_quit(void *userdata);
static void tray_set_mode_prop(const char *mode, void *userdata);

/* must stay alive: tray.c keeps the pointer */
static struct tray_ops tray_callbacks = {
	NULL,			/* bus, filled in on first activate */
	tray_show_window,
	tray_quit,
	tray_set_mode_prop,
	NULL,
};

struct ui_widgets ui;

static gint64 now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (gint64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

gboolean touched(int which, gint64 window_ms)
{
	return now_ms() - last_touch[which] < window_ms;
}

void mark_touch(int which)
{
	last_touch[which] = now_ms();
}

static void props_snapshot_load(void)
{
	GError *error = NULL;

	snapshot = g_dbus_connection_call_sync(bus, BUS_NAME, OBJ_PATH, PROP_IFACE,
					       "GetAll", g_variant_new("(s)", IFACE),
					       G_VARIANT_TYPE("(a{sv})"),
					       G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
					       &error);
	if (!snapshot)
		g_clear_error(&error);
}

static void props_snapshot_drop(void)
{
	g_clear_pointer(&snapshot, g_variant_unref);
}

static GVariant *snapshot_get(const char *name)
{
	GVariant *dict, *value;

	dict = g_variant_get_child_value(snapshot, 0);
	value = g_variant_lookup_value(dict, name, NULL);
	g_variant_unref(dict);
	return value;
}

static GVariant *get_prop_or_null(const char *name)
{
	GError *error = NULL;
	GVariant *reply, *value;

	if (snapshot)
		return snapshot_get(name);

	reply = g_dbus_connection_call_sync(bus, BUS_NAME, OBJ_PATH, PROP_IFACE,
					    "Get", g_variant_new("(ss)", IFACE, name),
					    G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE,
					    3000, NULL, &error);
	if (!reply) {
		g_clear_error(&error);
		return NULL;
	}

	g_variant_get(reply, "(v)", &value);
	g_variant_unref(reply);
	return value;
}

gboolean prop_bool(const char *name, gboolean fallback)
{
	GVariant *v = get_prop_or_null(name);
	gboolean out = fallback;

	if (!v)
		return fallback;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
		out = g_variant_get_boolean(v);
	g_variant_unref(v);
	return out;
}

const char *prop_str_into(const char *name, char *buf, size_t len,
				 const char *fallback)
{
	GVariant *v = get_prop_or_null(name);

	snprintf(buf, len, "%s", fallback);
	if (!v)
		return buf;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
		snprintf(buf, len, "%s", g_variant_get_string(v, NULL));
	g_variant_unref(v);
	return buf;
}

guint prop_uint(const char *name)
{
	GVariant *v = get_prop_or_null(name);
	guint out = 0;

	if (!v)
		return 0;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
		out = g_variant_get_uint32(v);
	g_variant_unref(v);
	return out;
}

gboolean prop_rgb(const char *name, guint *r, guint *g, guint *b)
{
	GVariant *v = get_prop_or_null(name);

	if (!v)
		return FALSE;
	if (!g_variant_is_of_type(v, G_VARIANT_TYPE("(uuu)"))) {
		g_variant_unref(v);
		return FALSE;
	}
	g_variant_get(v, "(uuu)", r, g, b);
	g_variant_unref(v);
	return TRUE;
}

static void touch_prop(const char *name)
{
	gint64 now = now_ms();
	int i, free_slot = -1;

	for (i = 0; i < 16; i++) {
		if (prop_touch[i].name && !strcmp(prop_touch[i].name, name)) {
			prop_touch[i].ts = now;
			return;
		}
		if (!prop_touch[i].name && free_slot < 0)
			free_slot = i;
	}
	if (free_slot >= 0) {
		prop_touch[free_slot].name = name;
		prop_touch[free_slot].ts = now;
	}
}

static gboolean prop_touched(const char *name, gint64 window_ms)
{
	int i;

	for (i = 0; i < 16; i++)
		if (prop_touch[i].name && !strcmp(prop_touch[i].name, name))
			return now_ms() - prop_touch[i].ts < window_ms;
	return FALSE;
}

static void sync_switch(GtkWidget *w, const char *name, gboolean fallback,
			gboolean invert)
{
	gboolean v;

	if (prop_touched(name, 800))
		return;
	v = prop_bool(name, fallback);
	gtk_switch_set_active(GTK_SWITCH(w), invert ? !v : v);
}

void set_prop(const char *name, GVariant *value)
{
	g_dbus_connection_call(bus, BUS_NAME, OBJ_PATH, PROP_IFACE, "Set",
			       g_variant_new("(ssv)", IFACE, name, value),
			       NULL, G_DBUS_CALL_FLAGS_NONE, 4000, NULL, NULL, NULL);
}

void set_prop_bool(const char *name, gboolean v)
{
	touch_prop(name);
	set_prop(name, g_variant_new_boolean(v));
}

static void set_sampling(gboolean on)
{
	g_dbus_connection_call(bus, BUS_NAME, OBJ_PATH, IFACE, "SetSampling",
			       g_variant_new("(b)", on), NULL,
			       G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL, NULL);
}

static void sampling_sync(gboolean want)
{
	if (want == sampling_on)
		return;
	sampling_on = want;
	set_sampling(want);
}

static void sampling_update(void)
{
	const char *name = stack ? gtk_stack_get_visible_child_name(GTK_STACK(stack)) : NULL;

	sampling_sync(win_mapped && name &&
		      (!strcmp(name, "perf") || !strcmp(name, "battery")));
}

static void on_window_map(GtkWidget *w, gpointer data)
{
	(void)w; (void)data;
	win_mapped = TRUE;
	sampling_update();
}

static void on_window_unmap(GtkWidget *w, gpointer data)
{
	(void)w; (void)data;
	win_mapped = FALSE;
	sampling_update();
}

GtkWidget *page_box(void)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_margin_top(box, 20);
	gtk_widget_set_margin_bottom(box, 20);
	gtk_widget_set_margin_start(box, 22);
	gtk_widget_set_margin_end(box, 22);
	return box;
}

GtkWidget *heading(const char *text)
{
	GtkWidget *lab = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(lab), 0);
	gtk_widget_add_css_class(lab, "heading");
	return lab;
}

GtkWidget *switch_row(const char *title, const char *desc, GCallback cb,
			     gpointer data)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *name = gtk_label_new(title);
	GtkWidget *sub = gtk_label_new(desc);
	GtkWidget *sw = gtk_switch_new();

	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_label_set_xalign(GTK_LABEL(sub), 0);
	gtk_label_set_wrap(GTK_LABEL(sub), TRUE);
	gtk_widget_add_css_class(sub, "dim-label");
	gtk_widget_add_css_class(sub, "caption");
	gtk_widget_set_hexpand(text, TRUE);
	gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
	if (cb)
		g_signal_connect(sw, "notify::active", cb, data);

	gtk_box_append(GTK_BOX(text), name);
	if (desc && *desc)
		gtk_box_append(GTK_BOX(text), sub);
	gtk_box_append(GTK_BOX(row), text);
	gtk_box_append(GTK_BOX(row), sw);
	return row;
}

GtkWidget *mode_row(const char *title, const char *desc, GCallback cb,
			   gpointer data, GtkWidget **first)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *mark = gtk_check_button_new();
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *name = gtk_label_new(title);
	GtkWidget *sub = gtk_label_new(desc);

	if (*first)
		gtk_check_button_set_group(GTK_CHECK_BUTTON(mark), GTK_CHECK_BUTTON(*first));
	else
		*first = mark;
	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_label_set_xalign(GTK_LABEL(sub), 0);
	gtk_label_set_wrap(GTK_LABEL(sub), TRUE);
	gtk_widget_add_css_class(sub, "dim-label");
	gtk_widget_add_css_class(sub, "caption");
	gtk_widget_set_hexpand(text, TRUE);
	if (cb)
		g_signal_connect(mark, "toggled", cb, data);

	gtk_box_append(GTK_BOX(text), name);
	gtk_box_append(GTK_BOX(text), sub);
	gtk_box_append(GTK_BOX(row), mark);
	gtk_box_append(GTK_BOX(row), text);
	return row;
}

GtkWidget *info_table(void)
{
	GtkWidget *grid = gtk_grid_new();

	gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 20);
	gtk_widget_set_halign(grid, GTK_ALIGN_START);
	return grid;
}

GtkWidget *info_row(GtkWidget *grid, int row, const char *label, const char *text)
{
	GtkWidget *name = gtk_label_new(label);
	GtkWidget *value = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_widget_add_css_class(name, "dim-label");
	gtk_widget_set_size_request(name, 150, -1);
	gtk_label_set_xalign(GTK_LABEL(value), 0);
	gtk_grid_attach(GTK_GRID(grid), name, 0, row, 1, 1);
	gtk_grid_attach(GTK_GRID(grid), value, 1, row, 1, 1);
	return value;
}

void table_heading(GtkWidget *grid, int row, const char *text)
{
	GtkWidget *lab = heading(text);

	gtk_widget_set_margin_top(lab, 6);
	gtk_widget_set_margin_bottom(lab, 2);
	gtk_grid_attach(GTK_GRID(grid), lab, 0, row, 2, 1);
}

void table_rule(GtkWidget *grid, int row)
{
	GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);

	gtk_widget_set_halign(sep, GTK_ALIGN_START);
	gtk_widget_set_size_request(sep, 240, -1);
	gtk_widget_set_margin_top(sep, 2);
	gtk_widget_set_margin_bottom(sep, 2);
	gtk_grid_attach(GTK_GRID(grid), sep, 0, row, 2, 1);
}

GtkWidget *scale_row(const char *title, double lo, double hi, double step,
			    const char *unit, GCallback cb, int which,
			    GtkWidget **scale_out)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *name = gtk_label_new(title);
	GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, lo, hi, step);

	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_widget_set_size_request(name, 90, -1);
	gtk_widget_set_hexpand(scale, TRUE);
	gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
	gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_RIGHT);
	gtk_scale_set_digits(GTK_SCALE(scale), 0);
	(void)unit;
	g_signal_connect(scale, "value-changed", cb, GINT_TO_POINTER(which));
	gtk_box_append(GTK_BOX(row), name);
	gtk_box_append(GTK_BOX(row), scale);
	*scale_out = scale;
	return row;
}

void on_switch(GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	const char *prop = (const char *)data;

	if (updating)
		return;
	touch_prop(prop);
	set_prop_bool(prop, gtk_switch_get_active(sw));
}

static void fmt_minutes(char *buf, size_t len, int minutes)
{
	if (minutes < 0)
		snprintf(buf, len, "—");
	else if (minutes < 60)
		snprintf(buf, len, "%d 分", minutes);
	else
		snprintf(buf, len, "%d 小时 %d 分", minutes / 60, minutes % 60);
}

static void mon_update(void)
{
	struct gpu_sample g;
	struct sysmon m;
	char buf[128];

	sysmon_sample(&m);
	if (m.cpu_temp >= 0)
		snprintf(buf, sizeof(buf), "%d ℃", m.cpu_temp);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.mon_cpu_temp), buf);
	snprintf(buf, sizeof(buf), "%u MHz", m.cpu_mhz);
	gtk_label_set_text(GTK_LABEL(ui.mon_cpu_clock), buf);
	snprintf(buf, sizeof(buf), "%u%%", m.cpu_util);
	gtk_label_set_text(GTK_LABEL(ui.mon_cpu_util), buf);
	snprintf(buf, sizeof(buf), "%.1f / %.1f GiB",
		 m.mem_used_mb / 1024.0, m.mem_total_mb / 1024.0);
	gtk_label_set_text(GTK_LABEL(ui.mon_mem), buf);

	if (m.ram_temp[0] >= 0 && m.ram_temp[1] >= 0)
		snprintf(buf, sizeof(buf), "%d / %d ℃", m.ram_temp[0], m.ram_temp[1]);
	else if (m.ram_temp[0] >= 0)
		snprintf(buf, sizeof(buf), "%d ℃", m.ram_temp[0]);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.mon_ram_temp), buf);

	if (m.disk_temp[0] >= 0 && m.disk_temp[1] >= 0)
		snprintf(buf, sizeof(buf), "%d / %d ℃", m.disk_temp[0], m.disk_temp[1]);
	else if (m.disk_temp[0] >= 0)
		snprintf(buf, sizeof(buf), "%d ℃", m.disk_temp[0]);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.mon_disk_temp), buf);

	if (m.fan1 >= 0 && m.fan2 >= 0)
		snprintf(buf, sizeof(buf), "%d / %d RPM", m.fan1, m.fan2);
	else if (m.fan1 >= 0)
		snprintf(buf, sizeof(buf), "%d RPM", m.fan1);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.mon_fan), buf);

	/* 电源 page: AC / remaining time / health / cycles come straight from
	 * sysfs so they stay live even without the EC sampling */
	gtk_label_set_text(GTK_LABEL(ui.batt_ac), m.ac_online ? "已接通电源" : "电池供电");
	if (m.bat_remain_min < 0) {
		shown_remain_min = -1;
	} else if (shown_remain_min < 0 ||
		   abs(m.bat_remain_min - shown_remain_min) > 15 ||
		   m.bat_remain_min <= 2) {
		shown_remain_min = m.bat_remain_min;	/* big change: snap */
	} else if (m.bat_remain_min > shown_remain_min + 1) {
		shown_remain_min++;			/* slew by 1 min/s */
	} else if (m.bat_remain_min < shown_remain_min - 1) {
		shown_remain_min--;
	}
	fmt_minutes(buf, sizeof(buf), shown_remain_min);
	gtk_label_set_text(GTK_LABEL(ui.batt_left), buf);
	if (m.bat_charge_w > 0.05)
		snprintf(buf, sizeof(buf), "%.1f W", m.bat_charge_w);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.batt_chg_power), buf);
	if (m.bat_discharge_w > 0.05)
		snprintf(buf, sizeof(buf), "%.1f W", m.bat_discharge_w);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.batt_dis_power), buf);
	fmt_minutes(buf, sizeof(buf), m.bat_full_min);
	gtk_label_set_text(GTK_LABEL(ui.batt_full), buf);
	if (m.bat_charge_design_mah > 0 && m.bat_charge_full_mah > 0) {
		snprintf(buf, sizeof(buf), "%d%%",
			 m.bat_charge_full_mah * 100 / m.bat_charge_design_mah);
		gtk_label_set_text(GTK_LABEL(ui.batt_health), buf);
	} else {
		gtk_label_set_text(GTK_LABEL(ui.batt_health), "—");
	}
	if (m.bat_charge_full_mah > 0)
		snprintf(buf, sizeof(buf), "%d mAh", m.bat_charge_full_mah);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.batt_capacity), buf);
	if (m.bat_charge_design_mah > 0)
		snprintf(buf, sizeof(buf), "%d mAh", m.bat_charge_design_mah);
	else
		snprintf(buf, sizeof(buf), "—");
	gtk_label_set_text(GTK_LABEL(ui.batt_design), buf);

	if (!gpu_sample(&g)) {
		gtk_label_set_text(GTK_LABEL(ui.gpu_temp), "—");
		gtk_label_set_text(GTK_LABEL(ui.gpu_clock), "—");
		gtk_label_set_text(GTK_LABEL(ui.gpu_power), "—");
		gtk_label_set_text(GTK_LABEL(ui.gpu_mem), "—");
		gtk_label_set_text(GTK_LABEL(ui.gpu_util), "—");
		return;
	}
	snprintf(buf, sizeof(buf), "%d ℃", g.temp_c);
	gtk_label_set_text(GTK_LABEL(ui.gpu_temp), buf);
	snprintf(buf, sizeof(buf), "%u / %u MHz", g.core_mhz, g.mem_mhz);
	gtk_label_set_text(GTK_LABEL(ui.gpu_clock), buf);
	snprintf(buf, sizeof(buf), "%.1f W / %.0f W", g.power_w, g.limit_w);
	gtk_label_set_text(GTK_LABEL(ui.gpu_power), buf);
	snprintf(buf, sizeof(buf), "%llu / %llu MiB", g.mem_used_mb, g.mem_total_mb);
	gtk_label_set_text(GTK_LABEL(ui.gpu_mem), buf);
	snprintf(buf, sizeof(buf), "%u%% / %u%%", g.util_gpu, g.util_mem);
	gtk_label_set_text(GTK_LABEL(ui.gpu_util), buf);
}

static gboolean mon_tick(gpointer data)
{
	(void)data;
	mon_update();
	return G_SOURCE_CONTINUE;
}

static void mon_timer_sync(const char *page)
{
	gboolean want = page && (!strcmp(page, "info") || !strcmp(page, "battery"));

	if (want && !mon_timer) {
		mon_update();		/* first CPU utilisation sample is 0 */
		mon_timer = g_timeout_add(1000, mon_tick, NULL);
	} else if (!want && mon_timer) {
		g_source_remove(mon_timer);
		mon_timer = 0;
	}
}

void gpu_apply_mode(gboolean max_perf)
{
	if (!gpu_power_mode_available())
		return;
	gpu_power_mode_set(max_perf);
}

static const char *batt_state_zh(const char *state)
{
	static char buf[32];

	if (!strcmp(state, "Charging")) return "充电中";
	if (!strcmp(state, "Discharging")) return "放电中";
	if (!strcmp(state, "Not charging")) return "未充电";
	if (!strcmp(state, "Full")) return "已充满";
	snprintf(buf, sizeof(buf), "%s", state);
	return buf;
}

static void update_ui(void)
{
	char mode_buf[32], batt_buf[32], state_buf[32];

	props_snapshot_load();
	const char *mode = prop_str_into("Mode", mode_buf, sizeof(mode_buf), "balanced");
	const char *batt = prop_str_into("BatteryMode", batt_buf, sizeof(batt_buf), "performance");
	guint level = prop_uint("KeyboardLevel");
	char buf[96];

	updating = TRUE;

	tray_set_mode(mode);

	/* mode -> graphics power management (the vendor keeps this in the custom
	 * mode section; turbo means "prefer maximum performance") */
	if (strcmp(mode, cur_mode)) {
		snprintf(cur_mode, sizeof(cur_mode), "%s", mode);
		gpu_apply_mode(!strcmp(mode, "turbo"));
	}

	if (!touched(TOUCH_MODE, 1200)) {
		gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.mode_buttons[0]),
					    !strcmp(mode, "office"));
		gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.mode_buttons[1]),
					    !strcmp(mode, "balanced"));
		gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.mode_buttons[2]),
					    !strcmp(mode, "turbo"));
	}

	sync_switch(ui.boost, "TurboBoost", FALSE, FALSE);
	sync_switch(ui.win_key, "WinKeyLock", FALSE, FALSE);
	sync_switch(ui.fn_lock, "FnLock", FALSE, FALSE);
	sync_switch(ui.usb_charge, "UsbCharge", FALSE, FALSE);
	sync_switch(ui.touchpad_key, "TouchpadKey", TRUE, FALSE);
	sync_switch(ui.wifi, "Wifi", TRUE, FALSE);
	sync_switch(ui.bt, "Bluetooth", TRUE, FALSE);
	sync_switch(ui.camera, "Camera", TRUE, FALSE);
	sync_switch(ui.osd, "Osd", TRUE, TRUE);

	{
		bool en = false;

		if (session_touchpad_get(&en) == 0)
			gtk_switch_set_active(GTK_SWITCH(ui.touchpad), en);
	}
	{
		bool on = false;

		if (session_numlock_get(&on) == 0)
			gtk_switch_set_active(GTK_SWITCH(ui.numlock), on);
	}

	if (!touched(TOUCH_KEYBOARD_LEVEL, 800))
		gtk_range_set_value(GTK_RANGE(ui.kbl_level), (double)level);

	gtk_switch_set_active(GTK_SWITCH(ui.kbl_power), prop_bool("KeyboardPower", TRUE));
	update_light_widgets();

	{
		int mode_gpu = gpu_power_mode_get();

		if (mode_gpu >= 0 && ui.gpu_boost)
			gtk_switch_set_active(GTK_SWITCH(ui.gpu_boost), mode_gpu == 1);
	}

	gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.batt_buttons[0]),
				    !strcmp(batt, "performance"));
	gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.batt_buttons[1]),
				    !strcmp(batt, "balanced"));
	gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.batt_buttons[2]),
				    !strcmp(batt, "healthy"));

	snprintf(buf, sizeof(buf), "%u / %u W", prop_uint("Pl1"), prop_uint("Pl2"));
	gtk_label_set_text(GTK_LABEL(ui.pl), buf);
	snprintf(buf, sizeof(buf), "%u / %u RPM", prop_uint("Fan1"), prop_uint("Fan2"));
	gtk_label_set_text(GTK_LABEL(ui.fan), buf);
	snprintf(buf, sizeof(buf), "%u / %u ℃", prop_uint("CpuTemp"), prop_uint("GpuTemp"));
	gtk_label_set_text(GTK_LABEL(ui.temp), buf);
	snprintf(buf, sizeof(buf), "%u%% / %u%%", prop_uint("Pwm1") * 100 / 200,
		 prop_uint("Pwm2") * 100 / 200);
	gtk_label_set_text(GTK_LABEL(ui.pwm), buf);

	{
		GVariant *cap = get_prop_or_null("BatteryCapacity");
		const char *st = prop_str_into("BatteryState", state_buf,
					       sizeof(state_buf), "—");
		GVariant *volt = get_prop_or_null("BatteryVoltageUv");
		GVariant *power = get_prop_or_null("BatteryPowerUw");

		if (cap) {
			snprintf(buf, sizeof(buf), "%u %%", g_variant_get_uint32(cap));
			gtk_label_set_text(GTK_LABEL(ui.batt_cap), buf);
			g_variant_unref(cap);
		}
		gtk_label_set_text(GTK_LABEL(ui.batt_state), batt_state_zh(st));
		if (volt) {
			snprintf(buf, sizeof(buf), "%.2f V",
				 g_variant_get_uint64(volt) / 1e6);
			gtk_label_set_text(GTK_LABEL(ui.batt_volt), buf);
			g_variant_unref(volt);
		}
		if (power)
			g_variant_unref(power);
	}

	{
		int pct = 0;

		if (session_brightness_get(&pct) == 0 && !touched(TOUCH_BRIGHTNESS, 1500))
			gtk_range_set_value(GTK_RANGE(ui.brightness), (double)pct);
	}

	updating = FALSE;
	props_snapshot_drop();
}

static void on_session_change(const char *what, const char *value, void *userdata)
{
	gboolean on;

	(void)userdata;
	if (!ui.touchpad || !ui.numlock)
		return;

	on = value && (!strcmp(value, "on") || !strcmp(value, "true"));

	updating = TRUE;
	if (!strcmp(what, "touchpad"))
		gtk_switch_set_active(GTK_SWITCH(ui.touchpad), on);
	else if (!strcmp(what, "numlock"))
		gtk_switch_set_active(GTK_SWITCH(ui.numlock), on);
	updating = FALSE;
}

static void on_gsd_changed(GDBusConnection *conn, const char *sender,
			   const char *path, const char *iface, const char *member,
			   GVariant *params, gpointer userdata)
{
	GVariantIter *iter = NULL;
	const char *prop_iface = NULL;
	GVariant *changed = NULL;
	const char *key;

	(void)conn; (void)sender; (void)path; (void)iface; (void)member; (void)userdata;

	if (!params)
		return;
	g_variant_get(params, "(&sa{sv}as)", &prop_iface, &iter, NULL);
	while (g_variant_iter_next(iter, "{&sv}", &key, &changed)) {
		if (!strcmp(key, "Brightness") &&
		    g_variant_is_of_type(changed, G_VARIANT_TYPE_INT32) &&
		    !touched(TOUCH_BRIGHTNESS, 600)) {
			updating = TRUE;
			gtk_range_set_value(GTK_RANGE(ui.brightness),
					    (double)g_variant_get_int32(changed));
			updating = FALSE;
		}
		g_variant_unref(changed);
	}
	g_variant_iter_free(iter);
}

static void on_props_changed(GDBusConnection *conn, const char *sender,
			     const char *path, const char *iface, const char *member,
			     GVariant *params, gpointer userdata)
{
	(void)conn; (void)sender; (void)path; (void)iface; (void)member; (void)userdata;

	update_ui();
}

static void on_row_selected(GtkListBox *lb, GtkListBoxRow *row, gpointer data)
{
	const char *key = row ? g_object_get_data(G_OBJECT(row), "key") : NULL;

	(void)lb; (void)data;
	if (key)
		gtk_stack_set_visible_child_name(GTK_STACK(stack), key);
}

static gboolean on_close(GtkWindow *win, gpointer data)
{
	(void)data;
	sampling_sync(FALSE);
	mon_timer_sync(NULL);
	if (tray_ready()) {
		/* keep running in the tray, exactly like the Windows console */
		gtk_widget_set_visible(GTK_WIDGET(win), FALSE);
		return TRUE;
	}
	return FALSE;
}

static void on_page_changed(GtkStack *s, GParamSpec *pspec, gpointer data)
{
	const char *name = gtk_stack_get_visible_child_name(s);

	sampling_update();
	mon_timer_sync(win_mapped ? name : NULL);
}

static void page_sync(void)
{
	const char *name = stack ? gtk_stack_get_visible_child_name(GTK_STACK(stack)) : NULL;

	sampling_update();
	mon_timer_sync(name);
}

static void tray_show_window(void *userdata)
{
	(void)userdata;
	if (!main_window)
		return;
	gtk_window_present(GTK_WINDOW(main_window));
	page_sync();
}

static void tray_quit(void *userdata)
{
	(void)userdata;
	if (app_ref)
		g_application_quit(G_APPLICATION(app_ref));
}

static void tray_set_mode_prop(const char *mode, void *userdata)
{
	(void)userdata;
	set_prop("Mode", g_variant_new_string(mode));
}

static void on_activate(GtkApplication *app, gpointer data)
{
	GtkWidget *win;
	GtkWidget *outer;
	GtkWidget *side;
	GtkWidget *nav;
	const char *pages[] = { "性能", "常规", "灯光", "电源", "显示", "设备" };
	const char *keys[] = { "perf", "general", "light", "battery", "display", "info" };
	GtkWidget *scroller;

	(void)data;
	if (main_window) {
		/* already built: second launch (desktop entry, tray) just raises it */
		gtk_window_present(GTK_WINDOW(main_window));
		return;
	}

	win = gtk_application_window_new(app);
	outer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	nav = gtk_list_box_new();
	main_window = win;

	gtk_window_set_title(GTK_WINDOW(win), "机械革命控制台");
	gtk_window_set_default_size(GTK_WINDOW(win), 900, 620);
	gtk_widget_set_size_request(side, 160, -1);
	gtk_widget_set_margin_top(side, 14);
	gtk_widget_set_margin_bottom(side, 14);
	gtk_widget_set_margin_start(side, 10);
	gtk_widget_set_margin_end(side, 10);

	gtk_list_box_set_selection_mode(GTK_LIST_BOX(nav), GTK_SELECTION_SINGLE);
	stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
	/* each page keeps its own minimum size: without this the stack reports the
	 * tallest page's height for all of them, so every page becomes scrollable */
	gtk_stack_set_vhomogeneous(GTK_STACK(stack), FALSE);

	gtk_stack_add_named(GTK_STACK(stack), build_perf(), "perf");
	gtk_stack_add_named(GTK_STACK(stack), build_general(), "general");
	gtk_stack_add_named(GTK_STACK(stack), build_light(), "light");
	gtk_stack_add_named(GTK_STACK(stack), build_battery(), "battery");
	gtk_stack_add_named(GTK_STACK(stack), build_display(), "display");
	gtk_stack_add_named(GTK_STACK(stack), build_info(), "info");

	for (int i = 0; i < 6; i++) {
		GtkWidget *row = gtk_list_box_row_new();
		GtkWidget *lab = gtk_label_new(pages[i]);

		gtk_label_set_xalign(GTK_LABEL(lab), 0);
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), lab);
		gtk_widget_set_margin_top(lab, 6);
		gtk_widget_set_margin_bottom(lab, 6);
		gtk_widget_set_margin_start(lab, 8);
		g_object_set_data(G_OBJECT(row), "key", (gpointer)keys[i]);
		gtk_list_box_append(GTK_LIST_BOX(nav), row);
	}

	g_signal_connect(nav, "row-selected", G_CALLBACK(on_row_selected), NULL);

	gtk_box_append(GTK_BOX(side), nav);
	gtk_box_append(GTK_BOX(outer), side);
	scroller = gtk_scrolled_window_new();
	gtk_widget_set_hexpand(scroller, TRUE);
	/* vertical bar only when the page really is taller than the window */
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), stack);
	gtk_box_append(GTK_BOX(outer), scroller);
	gtk_window_set_child(GTK_WINDOW(win), outer);

	gtk_list_box_select_row(GTK_LIST_BOX(nav), gtk_list_box_get_row_at_index(GTK_LIST_BOX(nav), 0));
	g_signal_connect(stack, "notify::visible-child-name", G_CALLBACK(on_page_changed), NULL);
	g_signal_connect(win, "close-request", G_CALLBACK(on_close), NULL);
	g_signal_connect(win, "map", G_CALLBACK(on_window_map), NULL);
	g_signal_connect(win, "unmap", G_CALLBACK(on_window_unmap), NULL);

	update_ui();
	/* the firmware switch may be out of step with GSettings after a reboot */
	session_touchpad_sync();
	if (start_hidden) {
		mon_timer_sync(NULL);
	} else {
		gtk_window_present(GTK_WINDOW(win));
	}

	if (!tray_started) {
		tray_callbacks.bus = session_bus;
		if (session_bus && tray_init(&tray_callbacks)) {
			tray_started = TRUE;
			/* keep the process alive with no window: it lives in the tray */
			g_application_hold(G_APPLICATION(app));
		}
	}
	if (tray_started)
		tray_set_mode(cur_mode);
}

int main(int argc, char **argv)
{
	GtkApplication *app;
	int status;

	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (!bus) {
		fprintf(stderr, "cannot connect to the system bus\n");
		return 1;
	}

	g_dbus_connection_signal_subscribe(bus, NULL, PROP_IFACE, "PropertiesChanged",
					   OBJ_PATH, IFACE, G_DBUS_SIGNAL_FLAGS_NONE,
					   on_props_changed, NULL, NULL);

	session_subscribe(on_session_change, NULL);

	session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (session_bus)
		g_dbus_connection_signal_subscribe(session_bus,
						   "org.gnome.SettingsDaemon.Power",
						   PROP_IFACE, "PropertiesChanged",
						   "/org/gnome/SettingsDaemon/Power",
						   "org.gnome.SettingsDaemon.Power.Screen",
						   G_DBUS_SIGNAL_FLAGS_NONE,
						   on_gsd_changed, NULL, NULL);

	/* GApplication parses the command line itself, so pull our flag out
	 * before handing argv over (unknown options abort the run) */
	{
		int keep = 1;

		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--hidden"))
				start_hidden = TRUE;
			else
				argv[keep++] = argv[i];
		}
		argv[keep] = NULL;
		argc = keep;
	}

	gpu_init();
	sysmon_init();

	app = gtk_application_new("io.github.azurehalcyon.mechrevo",
				  G_APPLICATION_DEFAULT_FLAGS);
	app_ref = app;
	g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
	status = g_application_run(G_APPLICATION(app), argc, argv);
	g_object_unref(app);
	return status;
}
