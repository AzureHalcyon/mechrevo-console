// SPDX-License-Identifier: GPL-2.0-only
/* page_light.c - mechrevo-panel: keyboard backlight (effects, 30-colour palette, manual colours, idle timer) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"

static GtkWidget *swatch(const char *hex, GCallback cb, gpointer data);
static GtkWidget *color_button(const GdkRGBA *initial, GCallback cb);
static void on_kbl_level(GtkScale *scale, gpointer data);
static void on_kbl_effect(GtkCheckButton *btn, gpointer data);
static void on_kbl_palette(GtkButton *btn, gpointer data);
static void on_kbl_custom(GObject *obj, GParamSpec *pspec, gpointer data);
static void kbl_send_manual(void);
static void on_kbl_manual_color(GObject *obj, GParamSpec *pspec, gpointer data);
static void on_kbl_manual_interval(GtkRange *r, gpointer data);
static void on_kbl_default(GtkButton *btn, gpointer data);
static void on_idle_minutes(GtkDropDown *dd, GParamSpec *pspec, gpointer data);

static const struct { guint r, g, b; } kbl_palette_rgb[30] = {
	{ 255,   0,   0 }, { 255,  50,   0 }, { 255,  80,   0 }, { 145,  60,   0 },
	{ 255, 102,   0 }, { 255, 128,   0 }, { 255, 180,   0 }, { 150, 128,   2 },
	{ 255, 204,   0 }, { 204, 225,   0 }, { 120, 255,   0 }, {  60, 115,  18 },
	{   0, 255,   0 }, {   0, 255,  80 }, {   0, 255, 180 }, {  60, 125, 135 },
	{   0, 255, 255 }, {   0, 180, 255 }, {   0,  80, 255 }, {   0,  35, 102 },
	{   0,   0, 255 }, {  80,   0, 255 }, { 180,   0, 255 }, { 110,  45, 100 },
	{ 255,   0, 255 }, { 255,   0, 180 }, { 255,   0,  80 }, { 180,   5,   0 },
	{   0,   0,   0 }, { 255, 255, 255 },
};

GtkWidget *build_light(void)
{
	GtkWidget *box = page_box();
	GtkWidget *row, *grid, *lbl, *group = NULL;
	GdkRGBA white = { 1.0, 1.0, 1.0, 1.0 };
	/* the vendor console offers exactly these three effects for this
	 * keyboard (its log only ever sends 1 / 5 / 64) and calls them
	 * 单色 / 霓虹 / 自定义 */
	static const char *effects[3] = { "单色", "霓虹", "自定义" };
	static const int effect_id[3] = { 1, 5, 64 };
	static const char *idle_items[5] = { "不关闭", "10 分钟", "30 分钟",
					     "60 分钟", "120 分钟" };
	int i;

	updating = TRUE;

	gtk_box_append(GTK_BOX(box), heading("键盘背光"));
	row = switch_row("键盘背光", "开启或关闭键盘灯效", G_CALLBACK(on_switch),
			 (gpointer)"KeyboardPower");
	ui.kbl_power = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);

	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
	for (i = 0; i < 3; i++) {
		GtkWidget *b = gtk_check_button_new_with_label(effects[i]);

		if (group)
			gtk_check_button_set_group(GTK_CHECK_BUTTON(b),
						   GTK_CHECK_BUTTON(group));
		else
			group = b;
		g_signal_connect(b, "toggled", G_CALLBACK(on_kbl_effect),
				 GINT_TO_POINTER(effect_id[i]));
		gtk_box_append(GTK_BOX(row), b);
		ui.kbl_effect[i] = b;
	}
	{
		GtkWidget *reset = gtk_button_new_with_label("恢复默认");

		g_signal_connect(reset, "clicked", G_CALLBACK(on_kbl_default), NULL);
		gtk_widget_set_margin_start(reset, 12);
		gtk_box_append(GTK_BOX(row), reset);
	}
	gtk_box_append(GTK_BOX(box), row);

	/* 静态选色: the 30 cells of the vendor palette, laid out as two blocks
	 * of four columns (the vendor leaves a gap between them) */
	ui.kbl_static_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	lbl = gtk_label_new("选色");
	gtk_label_set_xalign(GTK_LABEL(lbl), 0);
	gtk_widget_add_css_class(lbl, "dim-label");
	gtk_box_append(GTK_BOX(ui.kbl_static_box), lbl);
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 2);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 2);
	gtk_widget_set_halign(grid, GTK_ALIGN_START);
	for (i = 0; i < 30; i++) {
		char hex[8];
		GtkWidget *b;
		int col = i % 8;

		g_snprintf(hex, sizeof(hex), "#%02x%02x%02x",
			   kbl_palette_rgb[i].r, kbl_palette_rgb[i].g,
			   kbl_palette_rgb[i].b);
		b = swatch(hex, G_CALLBACK(on_kbl_palette), GINT_TO_POINTER(i + 1));
		if (i == 28)	/* black cell: keep it visible on a dark theme */
			gtk_widget_add_css_class(b, "card");
		gtk_grid_attach(GTK_GRID(grid), b,
				col + (col >= 4 ? 1 : 0), i / 8, 1, 1);
	}
	gtk_box_append(GTK_BOX(ui.kbl_static_box), grid);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	lbl = gtk_label_new("自定义颜色");
	gtk_label_set_xalign(GTK_LABEL(lbl), 0);
	gtk_widget_add_css_class(lbl, "dim-label");
	ui.kbl_custom_btn = color_button(&white, G_CALLBACK(on_kbl_custom));
	gtk_box_append(GTK_BOX(row), lbl);
	gtk_box_append(GTK_BOX(row), ui.kbl_custom_btn);
	gtk_box_append(GTK_BOX(ui.kbl_static_box), row);
	gtk_box_append(GTK_BOX(box), ui.kbl_static_box);

	/* 自定义: six colours and the dwell time of each one */
	ui.kbl_manual_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	for (i = 0; i < 6; i++) {
		ui.kbl_manual_btn[i] = color_button(&white,
						    G_CALLBACK(on_kbl_manual_color));
		gtk_box_append(GTK_BOX(row), ui.kbl_manual_btn[i]);
	}
	lbl = gtk_label_new("每色显示时间");
	gtk_label_set_xalign(GTK_LABEL(lbl), 0);
	gtk_widget_add_css_class(lbl, "dim-label");
	gtk_widget_set_margin_start(lbl, 16);
	gtk_box_append(GTK_BOX(row), lbl);
	ui.kbl_manual_interval = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
							  1, 60, 1);
	gtk_widget_set_size_request(ui.kbl_manual_interval, 220, -1);
	gtk_scale_set_draw_value(GTK_SCALE(ui.kbl_manual_interval), TRUE);
	gtk_scale_set_value_pos(GTK_SCALE(ui.kbl_manual_interval), GTK_POS_RIGHT);
	gtk_scale_set_digits(GTK_SCALE(ui.kbl_manual_interval), 0);
	g_signal_connect(ui.kbl_manual_interval, "value-changed",
			 G_CALLBACK(on_kbl_manual_interval), NULL);
	gtk_box_append(GTK_BOX(row), ui.kbl_manual_interval);
	gtk_box_append(GTK_BOX(ui.kbl_manual_box), row);
	gtk_box_append(GTK_BOX(box), ui.kbl_manual_box);

	row = scale_row("亮度", 0, 4, 1, "档", G_CALLBACK(on_kbl_level), 0,
			&ui.kbl_level);
	gtk_box_append(GTK_BOX(box), row);

	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	gtk_box_append(GTK_BOX(box), heading("闲置计时器"));
	lbl = gtk_label_new("键盘和鼠标不活动一定时间后，将键盘背光和LED灯条置于睡眠状态");
	gtk_label_set_xalign(GTK_LABEL(lbl), 0);
	gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
	gtk_widget_add_css_class(lbl, "dim-label");
	gtk_box_append(GTK_BOX(box), lbl);
	ui.idle_combo = gtk_drop_down_new_from_strings(idle_items);
	gtk_widget_set_halign(ui.idle_combo, GTK_ALIGN_START);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(ui.idle_combo), 2);
	g_signal_connect(ui.idle_combo, "notify::selected",
			 G_CALLBACK(on_idle_minutes), NULL);
	gtk_box_append(GTK_BOX(box), ui.idle_combo);

	updating = FALSE;
	return box;
}

static GtkWidget *swatch(const char *hex, GCallback cb, gpointer data)
{
	GtkWidget *btn = gtk_button_new();
	GtkWidget *lab = gtk_label_new(NULL);
	char *markup = g_strdup_printf(
		"<span foreground=\"%s\" size=\"large\">\u25a0</span>", hex);

	gtk_label_set_markup(GTK_LABEL(lab), markup);
	g_free(markup);
	gtk_widget_add_css_class(btn, "flat");
	gtk_button_set_child(GTK_BUTTON(btn), lab);
	gtk_widget_set_tooltip_text(btn, hex);
	if (cb)
		g_signal_connect(btn, "clicked", cb, data);
	return btn;
}

static GtkWidget *color_button(const GdkRGBA *initial, GCallback cb)
{
	GtkWidget *b = gtk_color_dialog_button_new(gtk_color_dialog_new());
	GdkRGBA c = *initial;

	gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(b), &c);
	g_signal_connect(b, "notify::rgba", cb, NULL);
	return b;
}

static void on_kbl_level(GtkScale *scale, gpointer data)
{
	int level = (int)gtk_range_get_value(GTK_RANGE(scale));

	if (updating)
		return;
	mark_touch(TOUCH_KEYBOARD_LEVEL);
	set_prop("KeyboardLevel", g_variant_new_uint32(level));
}

static void on_kbl_effect(GtkCheckButton *btn, gpointer data)
{
	if (updating || !gtk_check_button_get_active(btn))
		return;
	set_prop("KeyboardEffect",
		 g_variant_new_uint32((guint)GPOINTER_TO_INT(data)));
}

static void on_kbl_palette(GtkButton *btn, gpointer data)
{
	(void)btn;
	if (updating)
		return;
	set_prop("KeyboardColor",
		 g_variant_new_uint32((guint)GPOINTER_TO_INT(data)));
}

static void on_kbl_custom(GObject *obj, GParamSpec *pspec, gpointer data)
{
	const GdkRGBA *c;

	(void)pspec; (void)data;
	if (updating)
		return;
	c = gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(obj));
	set_prop("KeyboardRgb",
		 g_variant_new("(uuu)",
			       (guint)(c->red * 255.0 + 0.5),
			       (guint)(c->green * 255.0 + 0.5),
			       (guint)(c->blue * 255.0 + 0.5)));
}

static void kbl_send_manual(void)
{
	char buf[192];
	size_t off = 0;
	int i;

	if (updating)
		return;
	for (i = 0; i < 6 && off < sizeof(buf); i++) {
		const GdkRGBA *c = gtk_color_dialog_button_get_rgba(
			GTK_COLOR_DIALOG_BUTTON(ui.kbl_manual_btn[i]));

		off += (size_t)g_snprintf(buf + off, sizeof(buf) - off, "%s%u,%u,%u",
					  i ? ";" : "",
					  (guint)(c->red * 255.0 + 0.5),
					  (guint)(c->green * 255.0 + 0.5),
					  (guint)(c->blue * 255.0 + 0.5));
	}
	g_snprintf(buf + off, sizeof(buf) - off, ";%d",
		   (int)gtk_range_get_value(GTK_RANGE(ui.kbl_manual_interval)));
	set_prop("KeyboardManual", g_variant_new_string(buf));
}

static void on_kbl_manual_color(GObject *obj, GParamSpec *pspec, gpointer data)
{
	(void)obj; (void)pspec; (void)data;
	kbl_send_manual();
}

static void on_kbl_manual_interval(GtkRange *r, gpointer data)
{
	(void)r; (void)data;
	kbl_send_manual();
}

static void on_kbl_default(GtkButton *btn, gpointer data)
{
	(void)btn; (void)data;
	if (updating)
		return;
	/* vendor 恢复默认: static colour = the firmware default (cyan), level 4,
	 * manual colours 1/5/9/13/21/25 with a 10 s dwell. The manual property
	 * goes first so the 单色 write below is what selects 单色. */
	set_prop("KeyboardManual", g_variant_new_string(
		"255,0,0;255,102,0;255,204,0;0,255,0;0,0,255;255,0,255;10"));
	set_prop("KeyboardColor", g_variant_new_uint32(17));
	set_prop("KeyboardLevel", g_variant_new_uint32(4));
}

static void on_idle_minutes(GtkDropDown *dd, GParamSpec *pspec, gpointer data)
{
	(void)data;
	if (updating)
		return;
	/* 0 不关闭, then 10/30/60/120 分钟 */
	set_prop("IdleTimerMinutes",
		 g_variant_new_uint32((guint)gtk_drop_down_get_selected(dd)));
}

void update_light_widgets(void)
{
	static const guint effects[3] = { 1, 5, 64 };
	static const guint idle_map[5] = { 0, 10, 30, 60, 120 };
	guint effect = prop_uint("KeyboardEffect");
	guint idle = prop_uint("IdleTimerMinutes");
	guint r = 0, g = 0, b = 0, i, idx = 2;
	char buf[200];
	const char *mstr = prop_str_into("KeyboardManual", buf, sizeof(buf), "");
	const char *p = mstr;

	for (i = 0; i < 3; i++)
		gtk_check_button_set_active(GTK_CHECK_BUTTON(ui.kbl_effect[i]),
					    effects[i] == effect);
	gtk_widget_set_visible(ui.kbl_static_box, effect == 1);
	gtk_widget_set_visible(ui.kbl_manual_box, effect == 64);

	if (prop_rgb("KeyboardRgb", &r, &g, &b)) {
		GdkRGBA c = { r / 255.0, g / 255.0, b / 255.0, 1.0 };

		gtk_color_dialog_button_set_rgba(
			GTK_COLOR_DIALOG_BUTTON(ui.kbl_custom_btn), &c);
	}

	for (i = 0; i < 6 && p; i++) {
		guint cr, cg, cb;

		if (sscanf(p, "%u,%u,%u", &cr, &cg, &cb) == 3) {
			GdkRGBA c = { cr / 255.0, cg / 255.0, cb / 255.0, 1.0 };

			gtk_color_dialog_button_set_rgba(
				GTK_COLOR_DIALOG_BUTTON(ui.kbl_manual_btn[i]), &c);
		}
		p = strchr(p, ';');
		if (p)
			p++;
	}
	if (p) {
		int interval;

		if (sscanf(p, "%d", &interval) == 1 &&
		    interval >= 1 && interval <= 60)
			gtk_range_set_value(GTK_RANGE(ui.kbl_manual_interval),
					    (double)interval);
	}

	for (i = 0; i < 5; i++)
		if (idle_map[i] == idle)
			idx = i;
	gtk_drop_down_set_selected(GTK_DROP_DOWN(ui.idle_combo), idx);
}
