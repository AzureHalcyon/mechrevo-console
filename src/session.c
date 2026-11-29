// SPDX-License-Identifier: GPL-2.0-only
/* session.c - user-session side controls
 *
 * Everything here runs in the user's session (panel / CLI), never in the root
 * service: touchpad and NumLock live in GSettings, brightness is owned by
 * gnome-settings-daemon's power plugin, and the colour temperature is an X11
 * gamma ramp. No subprocesses are spawned.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <systemd/sd-bus.h>
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xrandr.h>

#include "session.h"
#include "tphid.h"

#define TOUCHPAD_SCHEMA "org.gnome.desktop.peripherals.touchpad"
#define KEYBOARD_SCHEMA "org.gnome.desktop.peripherals.keyboard"

/* ------------------------------------------------------------- GSettings */

static int gsettings_set_bool(const char *schema, const char *key, bool value)
{
	GSettingsSchemaSource *src;
	GSettingsSchema *sch;
	GSettings *settings;
	int ret = -1;

	src = g_settings_schema_source_get_default();
	sch = src ? g_settings_schema_source_lookup(src, schema, TRUE) : NULL;
	if (!sch)
		return -1;

	settings = g_settings_new_full(sch, NULL, NULL);
	if (settings) {
		if (g_settings_set_boolean(settings, key, value ? TRUE : FALSE))
			ret = 0;
		g_settings_sync();
		g_object_unref(settings);
	}
	g_settings_schema_unref(sch);
	return ret;
}

static int gsettings_get_string(const char *schema, const char *key, char *buf, size_t len)
{
	GSettingsSchemaSource *src;
	GSettingsSchema *sch;
	GSettings *settings;
	char *v;
	int ret = -1;

	src = g_settings_schema_source_get_default();
	sch = src ? g_settings_schema_source_lookup(src, schema, TRUE) : NULL;
	if (!sch)
		return -1;

	settings = g_settings_new_full(sch, NULL, NULL);
	if (settings) {
		v = g_settings_get_string(settings, key);
		if (v) {
			snprintf(buf, len, "%s", v);
			g_free(v);
			ret = 0;
		}
		g_object_unref(settings);
	}
	g_settings_schema_unref(sch);
	return ret;
}

static int gsettings_set_string(const char *schema, const char *key, const char *value)
{
	GSettingsSchemaSource *src;
	GSettingsSchema *sch;
	GSettings *settings;
	int ret = -1;

	src = g_settings_schema_source_get_default();
	sch = src ? g_settings_schema_source_lookup(src, schema, TRUE) : NULL;
	if (!sch)
		return -1;

	settings = g_settings_new_full(sch, NULL, NULL);
	if (settings) {
		if (g_settings_set_string(settings, key, value))
			ret = 0;
		g_settings_sync();
		g_object_unref(settings);
	}
	g_settings_schema_unref(sch);
	return ret;
}

/* -------------------------------------------------------------- touchpad */

int session_touchpad_get(bool *enabled)
{
	char v[32];

	if (gsettings_get_string(TOUCHPAD_SCHEMA, "send-events", v, sizeof(v)) < 0)
		return -1;
	*enabled = strcmp(v, "disabled") != 0;
	return 0;
}

int session_touchpad_set(bool enabled)
{
	int r;

	r = gsettings_set_string(TOUCHPAD_SCHEMA, "send-events",
				 enabled ? "enabled" : "disabled");
	/* GSettings only filters events in libinput; the touchpad firmware (and
	 * its disable LED) follows the HID switch report.  Best effort: a
	 * machine without the report keeps the GNOME-only behaviour. */
	tphid_set(!enabled);
	return r;
}

/* Align the firmware switch with the GSettings state after login: another
 * process (or the firmware itself) may have changed it while we were away. */
int session_touchpad_sync(void)
{
	bool enabled;

	if (session_touchpad_get(&enabled) < 0)
		return -1;
	return tphid_set(!enabled) < 0 ? -1 : 0;
}

/* --------------------------------------------------------------- numlock */

/* The LED is the only ground truth: gsettings "numlock-state" is just the
 * remembered state for the next login, changing it does not move the LED. */
static int xkb_numlock(Display *dpy, bool *on)
{
	unsigned int state = 0;

	if (XkbGetIndicatorState(dpy, XkbUseCoreKbd, &state) != Success)
		return -1;
	/* XKB indicator bits: 1 = Caps Lock, 2 = Num Lock, 4 = Scroll Lock */
	*on = (state & 0x02) != 0;
	return 0;
}

int session_numlock_get(bool *on)
{
	Display *dpy;
	int r;

	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return -1;
	r = xkb_numlock(dpy, on);
	XCloseDisplay(dpy);
	return r;
}

int session_numlock_set(bool on)
{
	Display *dpy;
	bool cur;
	KeyCode kc;

	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return -1;

	if (xkb_numlock(dpy, &cur) < 0) {
		XCloseDisplay(dpy);
		return -1;
	}

	if (cur != on) {
		kc = XKeysymToKeycode(dpy, XK_Num_Lock);
		if (kc) {
			XTestFakeKeyEvent(dpy, kc, True, CurrentTime);
			XTestFakeKeyEvent(dpy, kc, False, CurrentTime);
			XSync(dpy, False);
		}
	}

	if (xkb_numlock(dpy, &cur) < 0) {
		XCloseDisplay(dpy);
		return -1;
	}
	XCloseDisplay(dpy);

	/* remember the new state so the next login starts the same way */
	gsettings_set_bool(KEYBOARD_SCHEMA, "numlock-state", cur);

	return cur == on ? 0 : -1;
}

/* ------------------------------------------------------------ brightness */

/* gsd-power is asked once per refresh and once per slider tick; a fresh
 * connection per call meant connect/handshake/close storms while dragging.
 * One cached connection is enough, re-opened when it fails (gsd restart). */
static sd_bus *gsd_bus;

static sd_bus *gsd_connection(void)
{
	if (gsd_bus && sd_bus_is_open(gsd_bus))
		return gsd_bus;
	if (gsd_bus) {
		sd_bus_flush_close_unref(gsd_bus);
		gsd_bus = NULL;
	}
	if (sd_bus_open_user(&gsd_bus) < 0) {
		gsd_bus = NULL;
		return NULL;
	}
	return gsd_bus;
}

static int gsd_brightness(const char *prop, sd_bus_message **reply)
{
	sd_bus *bus = gsd_connection();
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int r;

	if (!bus)
		return -1;

	r = sd_bus_get_property(bus, "org.gnome.SettingsDaemon.Power",
				"/org/gnome/SettingsDaemon/Power",
				"org.gnome.SettingsDaemon.Power.Screen", prop,
				&error, reply,
				"i");
	if (r < 0) {
		fprintf(stderr, "gsd-power %s: %s\n", prop,
			error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return r;
	}

	return 0;
}

int session_brightness_get(int *pct)
{
	sd_bus_message *m = NULL;
	int32_t v = 0;
	int r;

	r = gsd_brightness("Brightness", &m);
	if (r < 0)
		return -1;

	r = sd_bus_message_read(m, "i", &v);
	sd_bus_message_unref(m);
	if (r < 0)
		return -1;

	*pct = v;
	return 0;
}

int session_brightness_set(int pct)
{
	sd_bus *bus = gsd_connection();
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int r;

	if (pct < 1)
		pct = 1;
	if (pct > 100)
		pct = 100;

	if (!bus)
		return -1;

	r = sd_bus_set_property(bus, "org.gnome.SettingsDaemon.Power",
				"/org/gnome/SettingsDaemon/Power",
				"org.gnome.SettingsDaemon.Power.Screen", "Brightness",
				&error, "i", (int32_t)pct);
	if (r < 0) {
		fprintf(stderr, "gsd-power set brightness: %s\n",
			error.message ?: strerror(-r));
		sd_bus_error_free(&error);
	}
	return r < 0 ? -1 : 0;
}

/* ----------------------------------------------------------- X11 gamma */

static double clamp01(double v)
{
	return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
}

int session_gamma_set(double r, double g, double b)
{
	Display *dpy;
	Window root;
	XRRScreenResources *res;
	int i, applied = 0;

	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return -1;

	root = DefaultRootWindow(dpy);
	res = XRRGetScreenResourcesCurrent(dpy, root);
	if (!res) {
		XCloseDisplay(dpy);
		return -1;
	}

	for (i = 0; i < res->ncrtc; i++) {
		XRRCrtcGamma *out;
		int size, j;

		size = XRRGetCrtcGammaSize(dpy, res->crtcs[i]);
		if (size <= 0)
			continue;

		out = XRRAllocGamma(size);
		if (!out)
			continue;

		for (j = 0; j < size; j++) {
			double lin = size > 1 ? (double)j / (double)(size - 1) : 0.0;

			out->red[j] = (unsigned short)(clamp01(lin * r) * 65535.0 + 0.5);
			out->green[j] = (unsigned short)(clamp01(lin * g) * 65535.0 + 0.5);
			out->blue[j] = (unsigned short)(clamp01(lin * b) * 65535.0 + 0.5);
		}

		XRRSetCrtcGamma(dpy, res->crtcs[i], out);
		applied++;
		XRRFreeGamma(out);
	}

	XRRFreeScreenResources(res);
	XFlush(dpy);
	XCloseDisplay(dpy);

	return applied ? 0 : -1;
}

/* Simplified Planckian-locus approximation, 6500 K == neutral. */
static void kelvin_gains(unsigned kelvin, double *r, double *g, double *b)
{
	double t = (double)kelvin / 100.0;
	double rr, gg, bb;

	if (t <= 66.0) {
		rr = 255.0;
		gg = 99.4708025861 * log(t) - 161.1195681661;
	} else {
		rr = 329.698727446 * pow(t - 60.0, -0.1332047592);
		gg = 288.1221695283 * pow(t - 60.0, -0.0755148492);
	}

	if (t >= 66.0)
		bb = 255.0;
	else if (t <= 19.0)
		bb = 0.0;
	else
		bb = 138.5177312231 * log(t - 10.0) - 305.0447927307;

	/* normalise against 6500 K so that 6500 K is exactly neutral */
	{
		const double tr = 65.0;
		double nr = 255.0;
		double ng = 99.4708025861 * log(tr) - 161.1195681661;
		double nb = 255.0;

		*r = clamp01((rr / 255.0) / (nr / 255.0));
		*g = clamp01((gg / 255.0) / (ng / 255.0));
		*b = clamp01((bb / 255.0) / (nb / 255.0));
	}
}

int session_color_temp_set(unsigned kelvin)
{
	double r, g, b;

	if (kelvin < 1000)
		kelvin = 1000;
	if (kelvin > 6500)
		kelvin = 6500;

	/* Night Light drives the same gamma ramp; a custom temperature would be
	 * overwritten by it (or fight with it), so switch it off first. */
	gsettings_set_bool("org.gnome.settings-daemon.plugins.color",
			   "night-light-enabled", false);

	kelvin_gains(kelvin, &r, &g, &b);
	return session_gamma_set(r, g, b);
}

/* ------------------------------------------------------- change watching */

static session_watch_cb watch_cb;
static void *watch_ud;
static int xkb_event_base;

static char last_what[32], last_value[32];

static void watch_emit(const char *what, const char *value)
{
	/* Num Lock changes arrive from both GSettings and XKB; only report
	 * actual transitions. */
	if (!strcmp(what, last_what) && !strcmp(value, last_value))
		return;
	snprintf(last_what, sizeof(last_what), "%s", what);
	snprintf(last_value, sizeof(last_value), "%s", value);

	if (watch_cb)
		watch_cb(what, value, watch_ud);
}

static void on_touchpad_changed(GSettings *settings, const char *key, gpointer data)
{
	char *v;
	(void)data;

	if (strcmp(key, "send-events"))
		return;
	v = g_settings_get_string(settings, key);
	watch_emit("touchpad", v && strcmp(v, "disabled") ? "on" : "off");
	g_free(v);
}

static void on_numlock_changed(GSettings *settings, const char *key, gpointer data)
{
	bool on = false;
	(void)data;

	if (strcmp(key, "numlock-state"))
		return;
	/* gsettings only remembers the state; the LED is the truth */
	if (session_numlock_get(&on) == 0)
		watch_emit("numlock", on ? "on" : "off");
}

/* gnome-settings-daemon owns the backlight; its property carries the value. */
static void on_gsd_signal(GDBusConnection *conn, const char *sender,
			  const char *path, const char *iface, const char *member,
			  GVariant *params, gpointer userdata)
{
	GVariant *changed = NULL;
	const char *prop_iface = NULL;
	GVariantIter *iter;
	const char *key;

	(void)conn; (void)sender; (void)path; (void)iface; (void)member;
	(void)userdata;

	if (!params)
		return;
	g_variant_get(params, "(&sa{sv}as)", &prop_iface, &iter, NULL);
	while (g_variant_iter_next(iter, "{&sv}", &key, &changed)) {
		if (!strcmp(key, "Brightness") && g_variant_is_of_type(changed, G_VARIANT_TYPE_INT32)) {
			char buf[16];

			snprintf(buf, sizeof(buf), "%d", g_variant_get_int32(changed));
			watch_emit("brightness", buf);
		}
		g_variant_unref(changed);
	}
	g_variant_iter_free(iter);
}

/* XKB indicator notifications: Num Lock changes made by the key itself (or by
 * anything else) arrive here, no polling. */
static gboolean on_x_event(gint fd, GIOCondition cond, gpointer data)
{
	Display *dpy = data;

	(void)fd;

	/* dead X connection: drop the watch instead of spinning on a
	 * level-triggered source that will never become readable again */
	if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
		fprintf(stderr, "numlock watch: X connection lost\n");
		XCloseDisplay(dpy);
		return G_SOURCE_REMOVE;
	}

	while (XPending(dpy)) {
		XEvent ev;
		XkbEvent *xev;

		XNextEvent(dpy, &ev);
		if (ev.type != xkb_event_base)
			continue;
		xev = (XkbEvent *)&ev;
		if (xev->any.xkb_type != XkbIndicatorStateNotify)
			continue;
		{
			bool on = false;

			if (xkb_numlock(dpy, &on) == 0)
				watch_emit("numlock", on ? "on" : "off");
		}
	}
	return G_SOURCE_CONTINUE;
}

int session_subscribe(session_watch_cb cb, void *userdata)
{
	GDBusConnection *bus;
	GSettings *tp, *kb;
	Display *dpy;
	int opcode = 0, base = 0, err = 0, major = 1, minor = 0;

	watch_cb = cb;
	watch_ud = userdata;
	last_what[0] = last_value[0] = 0;

	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (!bus)
		return -1;

	g_dbus_connection_signal_subscribe(bus, "org.gnome.SettingsDaemon.Power",
					   "org.freedesktop.DBus.Properties",
					   "PropertiesChanged",
					   "/org/gnome/SettingsDaemon/Power",
					   "org.gnome.SettingsDaemon.Power.Screen",
					   G_DBUS_SIGNAL_FLAGS_NONE,
					   on_gsd_signal, NULL, NULL);

	tp = g_settings_new(TOUCHPAD_SCHEMA);
	kb = g_settings_new(KEYBOARD_SCHEMA);
	g_signal_connect(tp, "changed::send-events", G_CALLBACK(on_touchpad_changed), NULL);
	g_signal_connect(kb, "changed::numlock-state", G_CALLBACK(on_numlock_changed), NULL);

	dpy = XOpenDisplay(NULL);
	if (dpy && XkbQueryExtension(dpy, &opcode, &base, &err, &major, &minor)) {
		XkbSelectEvents(dpy, XkbUseCoreKbd, XkbIndicatorStateNotifyMask,
				XkbIndicatorStateNotifyMask);
		XFlush(dpy);
		xkb_event_base = base;
		g_unix_fd_add(ConnectionNumber(dpy), G_IO_IN, on_x_event, dpy);
	}

	return 0;
}

int session_watch_start(session_watch_cb cb, void *userdata)
{
	GMainLoop *loop;

	if (session_subscribe(cb, userdata) < 0)
		return -1;

	loop = g_main_loop_new(NULL, FALSE);
	watch_emit("ready", "");
	g_main_loop_run(loop);
	return 0;
}
