// SPDX-License-Identifier: GPL-2.0-only
/* page_battery.c - mechrevo-panel: power (battery health modes and power readout) */
#include <stdio.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"

static void on_batt(GtkCheckButton *btn, gpointer data);

GtkWidget *build_battery(void)
{
	GtkWidget *box = page_box();
	GtkWidget *group = NULL;
	GtkWidget *table;
	GtkWidget *row;
	int r;

	gtk_box_append(GTK_BOX(box), heading("电池健康"));
	row = mode_row("长效模式", "适合很长时间使用电池工作的环境", G_CALLBACK(on_batt),
		       (gpointer)"performance", &group);
	ui.batt_buttons[0] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = mode_row("平衡模式", "偶而会携带电脑工作，且不需要多余靠电池供电",
		       G_CALLBACK(on_batt), (gpointer)"balanced", &group);
	ui.batt_buttons[1] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = mode_row("工作站模式",
		       "如果很容易接续适配器工作，无携带电脑外出工作的需求，强烈建议使用此模式，延长电池的寿命",
		       G_CALLBACK(on_batt), (gpointer)"healthy", &group);
	ui.batt_buttons[2] = gtk_widget_get_first_child(row);
	gtk_box_append(GTK_BOX(box), row);

	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	gtk_box_append(GTK_BOX(box), heading("电源状态"));
	table = info_table();
	r = 0;
	ui.batt_ac = info_row(table, r++, "电源接入", "—");
	ui.batt_cap = info_row(table, r++, "现在电量", "—");
	ui.batt_state = info_row(table, r++, "电池状态", "—");
	ui.batt_volt = info_row(table, r++, "电池电压", "—");
	ui.batt_chg_power = info_row(table, r++, "充电功率", "—");
	ui.batt_dis_power = info_row(table, r++, "放电功率", "—");
	ui.batt_left = info_row(table, r++, "剩余时间", "—");
	ui.batt_full = info_row(table, r++, "充满时间", "—");
	table_rule(table, r++);
	ui.batt_capacity = info_row(table, r++, "满充容量", "—");
	ui.batt_design = info_row(table, r++, "设计容量", "—");
	ui.batt_health = info_row(table, r++, "电池健康度", "—");
	gtk_box_append(GTK_BOX(box), table);
	return box;
}

static void on_batt(GtkCheckButton *btn, gpointer data)
{
	const char *mode = (const char *)data;

	if (updating || !gtk_check_button_get_active(btn))
		return;
	set_prop("BatteryMode", g_variant_new_string(mode));
}
