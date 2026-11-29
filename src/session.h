// SPDX-License-Identifier: GPL-2.0-only
/* session.h - user-session side controls (GSettings, gsd-power, X11 gamma) */
#ifndef MECHREVO_SESSION_H
#define MECHREVO_SESSION_H

#include <stdbool.h>

int session_touchpad_get(bool *enabled);
int session_touchpad_set(bool enabled);
int session_touchpad_sync(void);

int session_numlock_get(bool *on);
int session_numlock_set(bool on);

/* gsd-power owns the backlight; its Screen.Brightness is the same value the
 * brightness keys change, and it emits BrightnessChanged when it moves. */
int session_brightness_get(int *pct);
int session_brightness_set(int pct);

/* X11 gamma ramp of every enabled CRTC. 1.0/1.0/1.0 is neutral. */
int session_gamma_set(double r, double g, double b);
int session_color_temp_set(unsigned kelvin);

#endif

/* Change notifications from the session side: GSettings (touchpad, NumLock),
 * gnome-settings-daemon's brightness property and XKB indicator events.
 * The callback runs on the GLib main loop; never poll. */
typedef void (*session_watch_cb)(const char *what, const char *value, void *userdata);

/* Subscribe without owning the main loop (for GTK apps that already have one). */
int session_subscribe(session_watch_cb cb, void *userdata);
int session_watch_start(session_watch_cb cb, void *userdata);
