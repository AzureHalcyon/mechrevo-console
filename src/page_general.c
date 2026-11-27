// SPDX-License-Identifier: GPL-2.0-only
/* page_general.c - mechrevo-panel: general (Win key/OSD/numlock/Fn-lock/touchpad/USB, device switches) */
#include <stdio.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"
#include "session.h"

static void on_osd(GtkSwitch *sw, GParamSpec *pspec, gpointer data);
static void on_touchpad(GtkSwitch *sw, GParamSpec *pspec, gpointer data);
static void on_numlock(GtkSwitch *sw, GParamSpec *pspec, gpointer data);

GtkWidget *build_general(void)
{
	GtkWidget *box = page_box();
	GtkWidget *row;

	gtk_box_append(GTK_BOX(box), heading("快速切换"));
	row = switch_row("Win键锁定", "单击Off启用Win键，单击On禁用Win键",
			 G_CALLBACK(on_switch), (gpointer)"WinKeyLock");
	ui.win_key = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("关闭OSD显示", "关闭功能键的图片提示", G_CALLBACK(on_osd), NULL);
	ui.osd = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("数字键盘锁定", "单击On以锁定数字键盘，单击Off以解锁数字键盘",
			 G_CALLBACK(on_numlock), NULL);
	ui.numlock = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("功能键锁定", "开启主要/辅助功能行分配的切换功能键锁定",
			 G_CALLBACK(on_switch), (gpointer)"FnLock");
	ui.fn_lock = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("触摸板切换键", "开启或关闭触摸板切换键功能",
			 G_CALLBACK(on_switch), (gpointer)"TouchpadKey");
	ui.touchpad_key = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("关机下使用USB给电",
			 "可在关机或休眠状态下支持USB给电 ，但不支持所有手机机型充电",
			 G_CALLBACK(on_switch), (gpointer)"UsbCharge");
	ui.usb_charge = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);

	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	gtk_box_append(GTK_BOX(box), heading("Windows 设备"));
	row = switch_row("WIFI 开关", "选择\"打开\"以启用 WIFI，选择\"关闭\"以禁用 WIFI",
			 G_CALLBACK(on_switch), (gpointer)"Wifi");
	ui.wifi = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("蓝牙开关", "选择\"打开\"以启用蓝牙，选择\"关闭\"禁用蓝牙",
			 G_CALLBACK(on_switch), (gpointer)"Bluetooth");
	ui.bt = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("网络摄像头开关",
			 "选择\"打开\"以启用网络摄像头，选择\"关闭\"禁用网络摄像头",
			 G_CALLBACK(on_switch), (gpointer)"Camera");
	ui.camera = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	row = switch_row("触摸板开关", "选择\"打开\"以启用触摸板，选择\"关闭\"以禁用触摸板",
			 G_CALLBACK(on_touchpad), NULL);
	ui.touchpad = gtk_widget_get_last_child(row);
	gtk_box_append(GTK_BOX(box), row);
	return box;
}

static void on_osd(GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	(void)pspec; (void)data;
	if (updating)
		return;
	/* label says "关闭 OSD 显示": switch on == OSD off */
	set_prop_bool("Osd", !gtk_switch_get_active(sw));
}

static void on_touchpad(GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	if (updating)
		return;
	session_touchpad_set(gtk_switch_get_active(sw));
}

static void on_numlock(GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	bool on;

	if (updating)
		return;
	on = gtk_switch_get_active(sw);
	if (session_numlock_get(&on) == 0 && on == gtk_switch_get_active(sw))
		return;
	session_numlock_set(gtk_switch_get_active(sw));
}
