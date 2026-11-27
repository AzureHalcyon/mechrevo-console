// SPDX-License-Identifier: GPL-2.0-only
/* tray.h - StatusNotifierItem tray icon for the MECHREVO panel */
#ifndef MECHREVO_TRAY_H
#define MECHREVO_TRAY_H

#include <gio/gio.h>

struct tray_ops {
	GDBusConnection *bus;		/* session bus */
	void (*show_window)(void *userdata);
	void (*quit)(void *userdata);
	void (*set_mode)(const char *mode, void *userdata);
	void *userdata;
};

gboolean tray_init(const struct tray_ops *ops);
void tray_set_mode(const char *mode);
gboolean tray_ready(void);
void tray_shutdown(void);

#endif
