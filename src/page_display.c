// SPDX-License-Identifier: GPL-2.0-only
/* page_display.c - mechrevo-panel: display (screen brightness and colour temperature) */
#include <stdio.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"
#include "session.h"

static gboolean commit_brightness(gpointer data);
static void on_brightness(GtkScale *scale, gpointer data);
static void on_temp(GtkScale *scale, gpointer data);

GtkWidget *build_display(void)
{
	GtkWidget *box = page_box();
	GtkWidget *row;

	gtk_box_append(GTK_BOX(box), heading("显示功能"));
	row = scale_row("屏幕亮度", 5, 100, 1, "%", G_CALLBACK(on_brightness), 0,
			&ui.brightness);
	gtk_box_append(GTK_BOX(box), row);
	row = scale_row("色温", 3000, 6500, 100, "K", G_CALLBACK(on_temp), 0,
			&ui.colour_temp);
	gtk_range_set_value(GTK_RANGE(ui.colour_temp), 6500);
	gtk_box_append(GTK_BOX(box), row);
	return box;
}

static gboolean commit_brightness(gpointer data)
{
	(void)data;
	brightness_commit_id = 0;
	session_brightness_set((int)gtk_range_get_value(GTK_RANGE(ui.brightness)));
	return G_SOURCE_REMOVE;
}

static void on_brightness(GtkScale *scale, gpointer data)
{
	int v = (int)gtk_range_get_value(GTK_RANGE(scale));

	(void)data;
	if (updating)
		return;
	mark_touch(TOUCH_BRIGHTNESS);

	/* follow the pointer as fast as the events arrive (the system slider
	 * does the same); the debounce below only guarantees the final value */
	session_brightness_set(v);

	if (brightness_commit_id)
		g_source_remove(brightness_commit_id);
	brightness_commit_id = g_timeout_add(80, commit_brightness, NULL);
}

static void on_temp(GtkScale *scale, gpointer data)
{
	if (updating || touched(TOUCH_TEMP, 200))
		return;
	mark_touch(TOUCH_TEMP);
	session_color_temp_set((unsigned)gtk_range_get_value(GTK_RANGE(scale)));
}
