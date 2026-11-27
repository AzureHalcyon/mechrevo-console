// SPDX-License-Identifier: GPL-2.0-only
/* page_perf.c - mechrevo-panel: performance (mode radios, fan boost, power-wall readout) */
#include <stdio.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"
#include "gpu.h"

static void on_mode(GtkCheckButton *btn, gpointer data);
static void on_gpu_boost(GtkSwitch *sw, GParamSpec *pspec, gpointer data);

GtkWidget *build_perf(void)
{
	GtkWidget *box = page_box();
	GtkWidget *group = NULL;
	GtkWidget *row;

	gtk_box_append(GTK_BOX(box), heading("模式选择"));
	row = mode_row("办公模式", "静音控温，续航表现更持久，适合办公使用",
		       G_CALLBACK(on_mode), (gpointer)"office", &group);
	ui.mode_buttons[0] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = mode_row("均衡模式", "性能均衡，可应对大部分游戏和工作使用",
		       G_CALLBACK(on_mode), (gpointer)"balanced", &group);
	ui.mode_buttons[1] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = mode_row("狂暴模式", "性能爆发，极速释放，适合应对高性能需求使用",
		       G_CALLBACK(on_mode), (gpointer)"turbo", &group);
	ui.mode_buttons[2] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);

	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	gtk_box_append(GTK_BOX(box), heading("自定义模式设置"));
	row = switch_row("风扇强冷", "", G_CALLBACK(on_switch), (gpointer)"TurboBoost");
	ui.boost = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("显卡最高性能", "启用时，设定显卡电源管理模式在最大效能",
			 G_CALLBACK(on_gpu_boost), NULL);
	ui.gpu_boost = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);

	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	{
		GtkWidget *table = info_table();
		int r = 0;

		ui.pl = info_row(table, r++, "长时 / 短时功耗墙", "—");
		ui.fan = info_row(table, r++, "风扇转速", "—");
		ui.temp = info_row(table, r++, "温度", "—");
		ui.pwm = info_row(table, r++, "PWM", "—");
		gtk_box_append(GTK_BOX(box), table);
	}
	return box;
}

static void on_mode(GtkCheckButton *btn, gpointer data)
{
	const char *mode = (const char *)data;

	if (updating || !gtk_check_button_get_active(btn))
		return;
	mark_touch(TOUCH_MODE);
	set_prop("Mode", g_variant_new_string(mode));
}

static void on_gpu_boost(GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	(void)pspec; (void)data;
	if (updating)
		return;
	gpu_apply_mode(gtk_switch_get_active(sw));
}
