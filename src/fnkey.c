// SPDX-License-Identifier: GPL-2.0-only
/*
 * mechrevo-fnkey - Fn+F5 (touchpad toggle) for the MECHREVO console
 *
 * The firmware turns Fn+F5 into a chord: Super + Ctrl + an extra key.  On this
 * machine that extra key reaches X as an unmapped keycode (202 on kernel 7.0,
 * 93 on 6.8), so nothing else in the session reacts to it.
 *
 * We deliberately do NOT synthesise XF86TouchpadToggle / KEY_TOUCHPAD_TOGGLE
 * like the old uinput helper did: gnome-settings-daemon treats those as a
 * *static* keybinding (org.gnome.settings-daemon.plugins.media-keys
 * touchpad-toggle-static) and answers by toggling the touchpad AND asking
 * gnome-shell to pop an OSD.  That OSD makes the switch feel laggy and cannot
 * be switched off from settings.  Instead this daemon flips
 * org.gnome.desktop.peripherals.touchpad send-events itself - the same code
 * path the panel switch uses - so the touchpad changes state with no OSD.
 *
 * Detection uses XI2 raw events: any X client may watch them, so there is no
 * /dev/input permission, no uinput and no root involved, and raw events are
 * not affected by keyboard grabs.
 */
#include <stdio.h>
#include <time.h>

#include <glib-unix.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>

#include "session.h"

#define BUS_NAME	"io.github.azurehalcyon.Mechrevo"
#define OBJ_PATH	"/io/github/azurehalcyon/Mechrevo"
#define IFACE		"io.github.azurehalcyon.Mechrevo.Ectl"

/* modifier keycodes as X sees them (evdev 125/126 and 29/97, +8) */
#define KC_SUPER_L	133
#define KC_SUPER_R	134
#define KC_CTRL_L	37
#define KC_CTRL_R	105

/* the chord's third key: evdev 194 (kernel 7.0) and 85 (kernel 6.8) */
static const int chord_keycodes[] = { 202, 93 };

#define DEBOUNCE_MS	400
#define RETRY_MS	2000

static Display *dpy;
static sd_bus *bus;
static guint x_fd_source;
static gint64 last_toggle;
static gboolean super_down, ctrl_down, pending;

static gint64 now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (gint64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static gboolean is_chord(int keycode)
{
	for (size_t i = 0; i < G_N_ELEMENTS(chord_keycodes); i++)
		if (keycode == chord_keycodes[i])
			return TRUE;
	return FALSE;
}

/* EC 0x7A6 bit6: 0 = the Fn+F5 function is enabled.  Read over D-Bus so that
 * the console stays the only component touching the EC. */
static gboolean toggle_key_enabled(void)
{
	sd_bus_message *reply = NULL;
	int enabled = 1;

	if (!bus)
		return TRUE;
	if (sd_bus_get_property(bus, BUS_NAME, OBJ_PATH, IFACE, "TouchpadKey",
				NULL, &reply, "b") >= 0 && reply) {
		if (sd_bus_message_read(reply, "b", &enabled) < 0)
			enabled = 1;
		sd_bus_message_unref(reply);
	}
	return enabled != 0;
}

static void toggle_touchpad(void)
{
	bool on = false;

	if (now_ms() - last_toggle < DEBOUNCE_MS)
		return;
	last_toggle = now_ms();

	if (!toggle_key_enabled()) {
		fprintf(stderr, "Fn+F5 ignored: touchpad switch key is off\n");
		return;
	}
	if (session_touchpad_get(&on) < 0) {
		fprintf(stderr, "cannot read touchpad state\n");
		return;
	}
	if (session_touchpad_set(!on) < 0) {
		fprintf(stderr, "cannot set touchpad state\n");
		return;
	}
	fprintf(stderr, "Fn+F5 -> touchpad %s\n", on ? "off" : "on");
}

static void handle_key(int keycode, gboolean press)
{
	if (keycode == KC_SUPER_L || keycode == KC_SUPER_R) {
		if (!press && pending && super_down && ctrl_down) {
			pending = FALSE;
			toggle_touchpad();
		}
		super_down = press;
	} else if (keycode == KC_CTRL_L || keycode == KC_CTRL_R) {
		if (!press && pending && super_down && ctrl_down) {
			pending = FALSE;
			toggle_touchpad();
		}
		ctrl_down = press;
	} else if (is_chord(keycode)) {
		if (press) {
			pending = TRUE;
		} else if (pending) {
			pending = FALSE;
			if (super_down && ctrl_down)
				toggle_touchpad();
		}
	}
}

static void drop_display(void);
static gboolean on_retry(gpointer data);
static guint retry_id;

static void schedule_retry(void)
{
	if (!retry_id)
		retry_id = g_timeout_add(RETRY_MS, on_retry, NULL);
}

static gboolean on_x_readable(int fd, GIOCondition cond, gpointer data)
{
	(void)fd; (void)data;

	/* XPending() never reads the socket, so libX11 does not notice a dead
	 * server by itself; without this the level-triggered source is
	 * dispatched forever and the daemon burns a core instead of exiting. */
	if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
		fprintf(stderr, "X connection lost, waiting for it to come back\n");
		drop_display();
		schedule_retry();
		return G_SOURCE_REMOVE;
	}

	while (dpy && XPending(dpy)) {
		XEvent ev;
		XGenericEventCookie *cookie;

		XNextEvent(dpy, &ev);
		cookie = &ev.xcookie;
		if (cookie->type != GenericEvent || !XGetEventData(dpy, cookie))
			continue;
		if (cookie->evtype == XI_RawKeyPress ||
		    cookie->evtype == XI_RawKeyRelease) {
			XIRawEvent *raw = cookie->data;

			handle_key((int)raw->detail,
				   cookie->evtype == XI_RawKeyPress);
		}
		XFreeEventData(dpy, cookie);
	}
	return G_SOURCE_CONTINUE;
}

static void drop_display(void)
{
	if (x_fd_source) {
		g_source_remove(x_fd_source);
		x_fd_source = 0;
	}
	if (dpy) {
		XCloseDisplay(dpy);
		dpy = NULL;
	}
}

static gboolean connect_display(void)
{
	int opcode = 0, event = 0, error = 0;
	int major = 2, minor = 2;
	unsigned char mask[XIMaskLen(XI_LASTEVENT)] = { 0 };
	XIEventMask em;

	if (dpy)
		return TRUE;
	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return FALSE;
	if (!XQueryExtension(dpy, "XInputExtension", &opcode, &event, &error) ||
	    XIQueryVersion(dpy, &major, &minor) != Success) {
		fprintf(stderr, "XInput2 unavailable\n");
		drop_display();
		return FALSE;
	}

	XISetMask(mask, XI_RawKeyPress);
	XISetMask(mask, XI_RawKeyRelease);
	em.deviceid = XIAllMasterDevices;
	em.mask_len = sizeof(mask);
	em.mask = mask;
	XISelectEvents(dpy, DefaultRootWindow(dpy), &em, 1);
	XFlush(dpy);

	x_fd_source = g_unix_fd_add(ConnectionNumber(dpy), G_IO_IN,
				    (GUnixFDSourceFunc)on_x_readable, NULL);
	fprintf(stderr, "watching %s for the Fn+F5 chord\n", DisplayString(dpy));
	sd_notify(0, "READY=1");
	return TRUE;
}

static gboolean on_retry(gpointer data)
{
	(void)data;
	if (connect_display()) {
		retry_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

int main(void)
{
	GMainLoop *loop;

	setvbuf(stderr, NULL, _IOLBF, 0);
	if (sd_bus_open_system(&bus) < 0) {
		fprintf(stderr, "cannot connect to the system bus\n");
		return 1;
	}

	loop = g_main_loop_new(NULL, FALSE);
	/* X may not be up yet when the user manager starts us */
	if (!connect_display())
		schedule_retry();
	/* mirror the login state onto the touchpad firmware (LED included) */
	session_touchpad_sync();

	g_main_loop_run(loop);
	g_main_loop_unref(loop);
	drop_display();
	sd_bus_unref(bus);
	return 0;
}
