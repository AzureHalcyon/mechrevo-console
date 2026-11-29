// SPDX-License-Identifier: GPL-2.0-only
/*
 * mechrevo-ectl - MECHREVO GM6BG0Q EC control service
 *
 * Event driven, no polling of the EC. State changes come from
 *   - our own writes (property setters),
 *   - ACPI netlink events (the firmware's mode key, Fn keys, battery),
 *   - UPower / NetworkManager / BlueZ properties,
 *   - udev (camera bind/unbind),
 *   - logind resume,
 *   - a 2 s sampling timer that only runs while a client asked for it
 *     (the Windows service does the same: it starts its timers when a
 *     client subscribes and stops them when the client goes away).
 *
 * Hardware access goes through /dev/uniwill-ec: the kernel module issues the
 * firmware's own ECRR/ECRW methods with the AML mutex held, so a full state
 * snapshot is ~1.5 ms instead of 16 /proc/acpi/call round trips.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <libudev.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <systemd/sd-event.h>

#include "ec.h"
#include "kblight.h"

#define BUS_NAME	"io.github.azurehalcyon.Mechrevo"
#define OBJ_PATH	"/io/github/azurehalcyon/Mechrevo"
#define IFACE		"io.github.azurehalcyon.Mechrevo.Ectl"

#define OSD_FILE	"/etc/mechrevo/osd"
#define POLKIT_ACTION	"io.github.azurehalcyon.mechrevo.control"
#define USEC_PER_SEC	1000000ULL

enum mode {
	MODE_UNKNOWN = 0,
	MODE_OFFICE,
	MODE_BALANCED,
	MODE_TURBO,
};

enum bmode {
	BMODE_UNKNOWN = 0,
	BMODE_PERFORMANCE,
	BMODE_BALANCED,
	BMODE_HEALTHY,
};

struct state {
	int mode;		/* enum mode */
	int turbo;
	int bmode;		/* enum bmode */
	int touchpad_key;
	int fn_lock;
	int usb_charge;
	int win_key_lock;
	int wifi;
	int bluetooth;
	int camera;
	int osd;
	int kbl_level;
	int kbl_power;
	uint32_t fan1;
	uint32_t fan2;
	uint32_t pl1;
	uint32_t pl2;
	uint32_t pwm1;
	uint32_t pwm2;
	uint32_t cpu_temp;
	uint32_t gpu_temp;
	uint32_t batt_cap;
	uint32_t batt_cycles;
	uint64_t batt_uv;
	uint64_t batt_uw;
	char batt_state[24];
	int stale;		/* last refresh had EC read errors */
	uint32_t ec_errors;	/* accumulated failed EC reads */
	uint32_t last_osd;	/* EC 0x07C: last firmware OSD request code */
	uint32_t osd_seq;	/* kernel-side sequence of the last handled request */
};

struct ctx {
	sd_bus *bus;
	sd_event *event;
	struct state st;
	int ec_ready;
	int sampling;
	sd_event_source *refresh_src;
	sd_event_source *sample_src;
	sd_event_source *watchdog_src;
	sd_event_source *acpi_src;
	sd_event_source *udev_src;
	struct udev_monitor *udev_mon;
	struct udev *udev;
	int acpi_fd;
	uint64_t refresh_at;
	char bluez_adapter[64];
	uint32_t acpi_events;	/* diagnostic: ACPI netlink events received */
	int acpi_ok;		/* netlink event channel is up */
	int wifi_pending;
	int bt_pending;
	uint32_t last_osd;	/* EC 0x07C: last firmware OSD request code */
	uint32_t osd_seq;	/* kernel-side sequence of the last handled request */
	uint64_t last_ec_log;
	uint64_t win_key_pending;	/* strobe sent, EC has not applied it yet */
	sd_event_source *pl_settle_src;	/* fast PL read-back after a mode change */
	int pl_settle_ticks;
	struct kblight kb;	/* keyboard backlight engine (kblight.c) */
	/* learned effective PL per mode and power source, so a later switch to
	 * the same mode can be shown immediately (the EC needs ~1 s) */
	struct {
		uint32_t pl1, pl2;
		int valid;
	} pl_cache[4][2];
	struct sampler {
		char name[64];
		int count;
	} samplers[8];
};

/* ------------------------------------------------------------------ util */

static uint64_t mono_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * USEC_PER_SEC + ts.tv_nsec / 1000;
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';

	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';

	return 0;
}

static int read_u64(const char *path, uint64_t *out)
{
	char buf[32];
	char *end;
	unsigned long long v;

	if (read_file(path, buf, sizeof(buf)) < 0)
		return -EIO;

	errno = 0;
	v = strtoull(buf, &end, 10);
	if (errno || end == buf)
		return -EIO;

	*out = v;
	return 0;
}

static const char *mode_to_str(int mode)
{
	switch (mode) {
	case MODE_OFFICE:	return "office";
	case MODE_BALANCED:	return "balanced";
	case MODE_TURBO:	return "turbo";
	default:		return "unknown";
	}
}

static int mode_from_str(const char *s)
{
	if (!strcmp(s, "office"))
		return MODE_OFFICE;
	if (!strcmp(s, "balanced"))
		return MODE_BALANCED;
	if (!strcmp(s, "turbo"))
		return MODE_TURBO;
	return MODE_UNKNOWN;
}

static const char *bmode_to_str(int m)
{
	switch (m) {
	case BMODE_PERFORMANCE:	return "performance";
	case BMODE_BALANCED:	return "balanced";
	case BMODE_HEALTHY:	return "healthy";
	default:		return "unknown";
	}
}

static int bmode_from_str(const char *s)
{
	if (!strcmp(s, "performance"))
		return BMODE_PERFORMANCE;
	if (!strcmp(s, "balanced"))
		return BMODE_BALANCED;
	if (!strcmp(s, "healthy"))
		return BMODE_HEALTHY;
	return BMODE_UNKNOWN;
}

#define BAT_STORE "/var/lib/mechrevo/battery"

/* The EC keeps the battery-health tier in RAM only: on every power-on the
 * firmware restores the BIOS NVRAM value, so a tier chosen here would be
 * gone after a reboot.  Keep our own copy and replay it at startup; the
 * vendor NVRAM variable is left alone (its layout is undocumented). */
static void bmode_save(int m)
{
	char tmp[] = BAT_STORE ".tmp";
	FILE *f;
	int ok;

	f = fopen(tmp, "we");
	if (!f)
		return;
	ok = fprintf(f, "mode=%s\n", bmode_to_str(m)) > 0;
	ok = (fclose(f) == 0) && ok;
	if (!ok || rename(tmp, BAT_STORE) < 0)
		unlink(tmp);
}

static int bmode_load(void)
{
	char line[32];
	FILE *f;
	int m = -1;

	f = fopen(BAT_STORE, "re");
	if (!f)
		return -1;
	if (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');

		if (nl)
			*nl = '\0';
		if (!strncmp(line, "mode=", 5)) {
			m = bmode_from_str(line + 5);
			if (m == BMODE_UNKNOWN)
				m = -1;
		}
	}
	fclose(f);
	return m;
}

#define MODE_STORE "/var/lib/mechrevo/mode"
#define TPAD_STORE "/var/lib/mechrevo/touchpad"

/* Same idea for the settings that the firmware drops on power-on: the
 * performance tier comes back as the BIOS "normal" byte and the touchpad
 * toggle returns to enabled, so replay the user's choice as well. */
static void store_str(const char *path, const char *val)
{
	char tmp[PATH_MAX];
	FILE *f;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return;
	f = fopen(tmp, "we");
	if (!f)
		return;
	if (fprintf(f, "%s\n", val) <= 0 || fclose(f) != 0) {
		unlink(tmp);
		return;
	}
	if (rename(tmp, path) < 0)
		unlink(tmp);
}

static int store_read(const char *path, char *buf, size_t len)
{
	FILE *f;
	char *nl;

	f = fopen(path, "re");
	if (!f)
		return -1;
	if (!fgets(buf, len, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	nl = strchr(buf, '\n');
	if (nl)
		*nl = '\0';
	return 0;
}

static void mode_save(int mode)
{
	store_str(MODE_STORE, mode_to_str(mode));
}

static int mode_load(void)
{
	char buf[16];
	int m;

	if (store_read(MODE_STORE, buf, sizeof(buf)) < 0)
		return -1;
	m = mode_from_str(buf);
	if (m != MODE_OFFICE && m != MODE_BALANCED && m != MODE_TURBO)
		return -1;
	return m;
}

static void touchpad_save(int on)
{
	store_str(TPAD_STORE, on ? "1" : "0");
}

static int touchpad_load(void)
{
	char buf[8];

	if (store_read(TPAD_STORE, buf, sizeof(buf)) < 0)
		return -1;
	if (!strcmp(buf, "1"))
		return 1;
	if (!strcmp(buf, "0"))
		return 0;
	return -1;
}

/* --------------------------------------------------------- EC / hardware */

/* The AP-exist gate: while the vendor service runs it keeps 0x0741 bit0 set,
 * otherwise the EC discards configuration writes (PL override, battery mode). */
static int ap_ensure(void)
{
	uint8_t v;

	if (ec_read(EC_AP_PRESENT, &v) < 0)
		return -EIO;
	if (!(v & 1))
		return ec_write(EC_AP_PRESENT, v | 1) < 0 ? -EIO : 0;
	return 0;
}

/* Enumerate USB video interfaces; "bound" means uvcvideo is attached. */
struct iface_bind {
	char name[NAME_MAX + 1];
	int bound;
};

static int camera_ifaces(struct iface_bind *out, size_t max)
{
	DIR *bus;
	struct dirent *de;
	size_t n = 0;

	bus = opendir("/sys/bus/usb/devices");
	if (!bus)
		return 0;

	while ((de = readdir(bus)) && n < max) {
		DIR *dev;
		char path[PATH_MAX];
		struct dirent *iface;

		if (de->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/bus/usb/devices/%.200s", de->d_name);
		dev = opendir(path);
		if (!dev)
			continue;
		while ((iface = readdir(dev)) && n < max) {
			char p2[PATH_MAX + 64], cls[8];

			if (iface->d_name[0] == '.' || !strchr(iface->d_name, ':'))
				continue;
			snprintf(p2, sizeof(p2), "%.300s/%.60s/bInterfaceClass",
				 path, iface->d_name);
			if (read_file(p2, cls, sizeof(cls)) < 0)
				continue;
			if (strcasecmp(cls, "0e"))
				continue;
			snprintf(out[n].name, sizeof(out[n].name), "%s", iface->d_name);
			snprintf(p2, sizeof(p2), "%.300s/%.60s/driver",
				 path, iface->d_name);
			out[n].bound = access(p2, F_OK) == 0;
			n++;
		}
		closedir(dev);
	}
	closedir(bus);
	return (int)n;
}

static int camera_present(void)
{
	struct iface_bind list[16];
	int n, i;

	n = camera_ifaces(list, 16);
	for (i = 0; i < n; i++)
		if (list[i].bound)
			return 1;
	return 0;
}

static void battery_refresh(struct state *s)
{
	char buf[32];
	uint64_t v;

	if (read_u64("/sys/class/power_supply/BAT0/capacity", &v) == 0)
		s->batt_cap = v;
	if (read_u64("/sys/class/power_supply/BAT0/voltage_now", &v) == 0)
		s->batt_uv = v;
	if (read_u64("/sys/class/power_supply/BAT0/power_now", &v) == 0)
		s->batt_uw = v;
	if (read_u64("/sys/class/power_supply/BAT0/cycle_count", &v) == 0)
		s->batt_cycles = v;
	if (read_file("/sys/class/power_supply/BAT0/status", buf, sizeof(buf)) == 0)
		snprintf(s->batt_state, sizeof(s->batt_state), "%.23s", buf);
}

static int osd_read(void)
{
	char buf[8];

	if (read_file(OSD_FILE, buf, sizeof(buf)) < 0)
		return 1;
	return strcmp(buf, "off") != 0;
}

/* Read the whole EC-backed state: 16 EC reads, ~1.5 ms. */
static int state_read(struct ctx *c, struct state *s)
{
	uint8_t fan_mode = 0, bat = 0, fn = 0, board = 0, kbl = 0, winkey = 0, v;
	int fails = 0;

	if (!c->ec_ready) {
		s->stale = 1;
		return -ENODEV;
	}

	/* A single failed read keeps the previous value rather than aborting,
	 * but it is counted and surfaces as Stale. */
	if (ec_read(EC_FAN_MODE, &fan_mode) < 0) fails++;
	if (ec_read(EC_BAT_CFG, &bat) < 0) fails++;
	if (ec_read(EC_FN_LOCK, &fn) < 0) fails++;
	if (ec_read(EC_BOARD_CFG, &board) < 0) fails++;
	if (ec_read(EC_KBL, &kbl) < 0) fails++;
	if (ec_read(EC_WIN_KEY_STATE, &winkey) < 0) fails++;

	switch (fan_mode & ~0x40) {
	case 0xA0: s->mode = MODE_OFFICE; break;
	case 0x20: s->mode = MODE_BALANCED; break;
	case 0x30: s->mode = MODE_TURBO; break;
	default:   s->mode = MODE_UNKNOWN; break;
	}
	s->turbo = !!(fan_mode & 0x40);

	switch (bat & 0x30) {
	case 0x00: s->bmode = BMODE_PERFORMANCE; break;
	case 0x10: s->bmode = BMODE_BALANCED; break;
	case 0x20: s->bmode = BMODE_HEALTHY; break;
	default:   s->bmode = BMODE_UNKNOWN; break;
	}

	s->touchpad_key = !(bat & 0x40);
	s->fn_lock = !!(fn & 0x10);
	s->usb_charge = !!(board & 0x10);
	s->win_key_lock = !!(winkey & 0x01);
	s->kbl_level = (kbl >> 5) & 0x07;
	if (s->kbl_level > KB_LEVEL_MAX)	/* EC side of the range is 0..7 */
		s->kbl_level = KB_LEVEL_MAX;
	s->kbl_power = !(kbl & 0x02);
	/* the Fn keys and the firmware's own idle logic change 0x78C behind
	 * our back, so keep the light engine's intent in sync with it */
	c->kb.level = s->kbl_level;
	if (s->kbl_power) {
		c->kb.power = 1;
		c->kb.dimmed = 0;
	}

	if (ec_read(EC_PL1, &v) == 0)
		s->pl1 = v;
	else
		fails++;
	if (ec_read(EC_PL2, &v) == 0)
		s->pl2 = v;
	else
		fails++;
	if (ec_read(EC_PWM1, &v) == 0)
		s->pwm1 = v;
	else
		fails++;
	if (ec_read(EC_PWM2, &v) == 0)
		s->pwm2 = v;
	else
		fails++;
	if (ec_read(EC_CPU_TEMP, &v) == 0)
		s->cpu_temp = v;
	else
		fails++;
	if (ec_read(EC_GPU_TEMP, &v) == 0)
		s->gpu_temp = v;
	else
		fails++;

	if (ec_read(EC_FAN1_H, &v) == 0) {
		uint8_t lo;

		if (ec_read(EC_FAN1_H + 1, &lo) == 0)
			s->fan1 = ((uint32_t)v << 8) | lo;
		else
			fails++;
	} else {
		fails++;
	}
	if (ec_read(EC_FAN2_H, &v) == 0) {
		uint8_t lo;

		if (ec_read(EC_FAN2_H + 1, &lo) == 0)
			s->fan2 = ((uint32_t)v << 8) | lo;
		else
			fails++;
	} else {
		fails++;
	}

	s->stale = fails > 0;
	if (fails) {
		s->ec_errors += (uint32_t)fails;
		if (mono_now() - c->last_ec_log > 60 * USEC_PER_SEC) {
			c->last_ec_log = mono_now();
			fprintf(stderr, "EC read errors: %d in this refresh (%u total)\n",
				fails, s->ec_errors);
		}
	}

	battery_refresh(s);
	s->camera = camera_present();
	s->osd = osd_read();
	return 0;
}

/* ------------------------------------------------------------ change emit */

struct prop_field {
	const char *name;
	size_t offset;
	size_t size;
};

#define FIELD(n, f) { .name = n, .offset = offsetof(struct state, f), \
		      .size = sizeof(((struct state *)0)->f) }

static const struct prop_field fields[] = {
	FIELD("Mode", mode),
	FIELD("TurboBoost", turbo),
	FIELD("BatteryMode", bmode),
	FIELD("TouchpadKey", touchpad_key),
	FIELD("FnLock", fn_lock),
	FIELD("UsbCharge", usb_charge),
	FIELD("WinKeyLock", win_key_lock),
	FIELD("Wifi", wifi),
	FIELD("Bluetooth", bluetooth),
	FIELD("Camera", camera),
	FIELD("Osd", osd),
	FIELD("KeyboardLevel", kbl_level),
	FIELD("KeyboardPower", kbl_power),
	FIELD("Fan1", fan1),
	FIELD("Fan2", fan2),
	FIELD("Pl1", pl1),
	FIELD("Pl2", pl2),
	FIELD("Pwm1", pwm1),
	FIELD("Pwm2", pwm2),
	FIELD("CpuTemp", cpu_temp),
	FIELD("GpuTemp", gpu_temp),
	FIELD("BatteryCapacity", batt_cap),
	FIELD("BatteryCycles", batt_cycles),
	FIELD("BatteryVoltageUv", batt_uv),
	FIELD("BatteryPowerUw", batt_uw),
	FIELD("BatteryState", batt_state),
	FIELD("Stale", stale),
	FIELD("EcErrors", ec_errors),
	FIELD("LastOsd", last_osd),
};

static void state_emit_diff(struct ctx *c, const struct state *old)
{
	char *names[sizeof(fields) / sizeof(fields[0]) + 1];
	size_t i, n = 0;

	for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		const struct prop_field *f = &fields[i];

		if (memcmp((const char *)old + f->offset,
			   (const char *)&c->st + f->offset, f->size) != 0)
			names[n++] = (char *)f->name;
	}
	if (!n)
		return;

	names[n] = NULL;
	sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);
}

static void arm_refresh(struct ctx *c, uint64_t usec);
static void arm_pl_settle(struct ctx *c);
static int ac_online(void);
static int state_refresh(struct ctx *c);
static int set_mode(struct ctx *c, int mode);

/* OSD request codes from the vendor service (WMIEC.cs constants). */
#define OSD_FAN_MODE_SWITCH	176	/* OSD_FanModeSwitch */
#define OSD_KB_LED_LEVEL0	59	/* .. 63 = level 0..4 */

/* The firmware no longer cycles 0x0751 itself once the AP-exist gate is set
 * (verified: three mode-key presses produced three ACPI events but 0x0751
 * stayed at 0x20).  The vendor AP switches the mode itself when it sees OSD
 * code 176, in the order index 1 -> 2 -> 3 -> 1 (Office -> Balanced -> Turbo),
 * so do the same. */
static void handle_osd_code(struct ctx *c, uint32_t osd)
{
	uint8_t raw;
	int next = MODE_UNKNOWN;

	if (osd != OSD_FAN_MODE_SWITCH)
		return;

	if (ec_read(EC_FAN_MODE, &raw) == 0) {
		switch (raw & ~0x40) {
		case 0xA0: next = MODE_BALANCED; break;
		case 0x20: next = MODE_TURBO; break;
		case 0x30: next = MODE_OFFICE; break;
		default:    next = MODE_BALANCED; break;
		}
	}
	if (next == MODE_UNKNOWN)
		return;

	/* set_mode() emits Mode (and the learned PL) itself; an extra refresh
	 * here would immediately overwrite it with the not-yet-applied value */
	set_mode(c, next);
}
static int on_wifi_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	int b = 0;

	c->wifi_pending = 0;
	if (!m) {
		fprintf(stderr, "wifi probe: %s\n",
			ret_error && ret_error->message ? ret_error->message : "no reply");
		return 0;
	}
	if (sd_bus_message_enter_container(m, 'v', "b") < 0)
		return 0;
	if (sd_bus_message_read(m, "b", &b) < 0) {
		sd_bus_message_exit_container(m);
		return 0;
	}
	sd_bus_message_exit_container(m);

	if (c->st.wifi != !!b) {
		char *names[] = { (char *)"Wifi", NULL };

		c->st.wifi = !!b;
		sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);
	}
	return 0;
}

static int on_bt_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	int b = 0;

	c->bt_pending = 0;
	if (!m) {
		fprintf(stderr, "bluetooth probe: %s\n",
			ret_error && ret_error->message ? ret_error->message : "no reply");
		return 0;
	}
	if (sd_bus_message_enter_container(m, 'v', "b") < 0)
		return 0;
	if (sd_bus_message_read(m, "b", &b) < 0) {
		sd_bus_message_exit_container(m);
		return 0;
	}
	sd_bus_message_exit_container(m);

	if (c->st.bluetooth != !!b) {
		char *names[] = { (char *)"Bluetooth", NULL };

		c->st.bluetooth = !!b;
		sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);
	}
	return 0;
}

static void probe_external(struct ctx *c)
{
	int r;

	if (!c->wifi_pending) {
		r = sd_bus_call_method_async(c->bus, NULL,
					     "org.freedesktop.NetworkManager",
					     "/org/freedesktop/NetworkManager",
					     "org.freedesktop.DBus.Properties", "Get",
					     on_wifi_reply, c,
					     "ss", "org.freedesktop.NetworkManager",
					     "WirelessEnabled");
		if (r >= 0)
			c->wifi_pending = 1;
		else
			fprintf(stderr, "wifi probe failed: %s\n", strerror(-r));
	}

	if (!c->bt_pending && c->bluez_adapter[0]) {
		r = sd_bus_call_method_async(c->bus, NULL, "org.bluez",
					     c->bluez_adapter,
					     "org.freedesktop.DBus.Properties", "Get",
					     on_bt_reply, c,
					     "ss", "org.bluez.Adapter1", "Powered");
		if (r >= 0)
			c->bt_pending = 1;
		else
			fprintf(stderr, "bluetooth probe failed: %s\n", strerror(-r));
	}
}

/* One synchronous probe at startup, bounded by the bus method timeout. */
static void external_state_sync(struct ctx *c)
{
	int b = 0;

	if (sd_bus_get_property_trivial(c->bus, "org.freedesktop.NetworkManager",
					"/org/freedesktop/NetworkManager",
					"org.freedesktop.NetworkManager",
					"WirelessEnabled", NULL, 'b', &b) >= 0)
		c->st.wifi = b;

	if (c->bluez_adapter[0] &&
	    sd_bus_get_property_trivial(c->bus, "org.bluez", c->bluez_adapter,
					"org.bluez.Adapter1", "Powered",
					NULL, 'b', &b) >= 0)
		c->st.bluetooth = b;
}

/* Re-read everything and emit only what actually changed. */
static int state_refresh(struct ctx *c)
{
	struct state old = c->st;
	uint64_t t0 = mono_now(), dt;
	int r;

	/* The watchdog is a timer in this same loop, so a refresh that blocks in
	 * the kernel would also delay the ping.  Ping right before touching the
	 * EC: the full WatchdogSec budget then starts at the stall, instead of
	 * possibly having been used up while waiting for this callback. */
	sd_notify(0, "WATCHDOG=1");

	r = state_read(c, &c->st);
	dt = mono_now() - t0;
	if (dt > 200 * 1000)
		fprintf(stderr, "EC refresh took %llu ms\n",
			(unsigned long long)(dt / 1000));
	if (r < 0)
		return -EIO;

	state_emit_diff(c, &old);
	probe_external(c);
	return 0;
}

/* ----------------------------------------------------------- D-Bus props */

static int prop_get(sd_bus *bus, const char *path, const char *iface,
		    const char *prop, sd_bus_message *reply, void *userdata,
		    sd_bus_error *error)
{
	struct ctx *c = userdata;
	const struct state *s = &c->st;

	(void)bus; (void)path; (void)iface; (void)error;

	if (!strcmp(prop, "Mode"))
		return sd_bus_message_append(reply, "s", mode_to_str(s->mode));
	if (!strcmp(prop, "TurboBoost"))
		return sd_bus_message_append(reply, "b", s->turbo);
	if (!strcmp(prop, "BatteryMode"))
		return sd_bus_message_append(reply, "s", bmode_to_str(s->bmode));
	if (!strcmp(prop, "TouchpadKey"))
		return sd_bus_message_append(reply, "b", s->touchpad_key);
	if (!strcmp(prop, "FnLock"))
		return sd_bus_message_append(reply, "b", s->fn_lock);
	if (!strcmp(prop, "UsbCharge"))
		return sd_bus_message_append(reply, "b", s->usb_charge);
	if (!strcmp(prop, "WinKeyLock"))
		return sd_bus_message_append(reply, "b", s->win_key_lock);
	if (!strcmp(prop, "Wifi"))
		return sd_bus_message_append(reply, "b", s->wifi);
	if (!strcmp(prop, "Bluetooth"))
		return sd_bus_message_append(reply, "b", s->bluetooth);
	if (!strcmp(prop, "Camera"))
		return sd_bus_message_append(reply, "b", s->camera);
	if (!strcmp(prop, "Osd"))
		return sd_bus_message_append(reply, "b", s->osd);
	if (!strcmp(prop, "KeyboardLevel"))
		return sd_bus_message_append(reply, "u", (uint32_t)s->kbl_level);
	if (!strcmp(prop, "KeyboardPower"))
		return sd_bus_message_append(reply, "b", s->kbl_power);
	if (!strcmp(prop, "KeyboardEffect"))
		return sd_bus_message_append(reply, "u", (uint32_t)c->kb.effect);
	if (!strcmp(prop, "KeyboardColor"))
		return sd_bus_message_append(reply, "u", (uint32_t)c->kb.color);
	if (!strcmp(prop, "KeyboardRgb"))
		return sd_bus_message_append(reply, "(uuu)", (uint32_t)c->kb.r,
					    (uint32_t)c->kb.g, (uint32_t)c->kb.b);
	if (!strcmp(prop, "KeyboardBreathing"))
		return sd_bus_message_append(reply, "u", (uint32_t)c->kb.breath);
	if (!strcmp(prop, "KeyboardManual")) {
		char buf[160];

		kblight_manual_str(&c->kb, buf, sizeof(buf));
		return sd_bus_message_append(reply, "s", buf);
	}
	if (!strcmp(prop, "IdleTimerMinutes"))
		return sd_bus_message_append(reply, "u", (uint32_t)c->kb.idle_minutes);
	if (!strcmp(prop, "IdleSeconds")) {
		uint64_t la = c->kb.last_act;
		uint64_t delta = la && mono_now() > la ?
				 (mono_now() - la) / USEC_PER_SEC : 0;

		return sd_bus_message_append(reply, "u", (uint32_t)delta);
	}
	if (!strcmp(prop, "Fan1"))
		return sd_bus_message_append(reply, "u", s->fan1);
	if (!strcmp(prop, "Fan2"))
		return sd_bus_message_append(reply, "u", s->fan2);
	if (!strcmp(prop, "Pl1"))
		return sd_bus_message_append(reply, "u", s->pl1);
	if (!strcmp(prop, "Pl2"))
		return sd_bus_message_append(reply, "u", s->pl2);
	if (!strcmp(prop, "Pwm1"))
		return sd_bus_message_append(reply, "u", s->pwm1);
	if (!strcmp(prop, "Pwm2"))
		return sd_bus_message_append(reply, "u", s->pwm2);
	if (!strcmp(prop, "CpuTemp"))
		return sd_bus_message_append(reply, "u", s->cpu_temp);
	if (!strcmp(prop, "GpuTemp"))
		return sd_bus_message_append(reply, "u", s->gpu_temp);
	if (!strcmp(prop, "BatteryCapacity"))
		return sd_bus_message_append(reply, "u", s->batt_cap);
	if (!strcmp(prop, "BatteryCycles"))
		return sd_bus_message_append(reply, "u", s->batt_cycles);
	if (!strcmp(prop, "BatteryVoltageUv"))
		return sd_bus_message_append(reply, "t", s->batt_uv);
	if (!strcmp(prop, "BatteryPowerUw"))
		return sd_bus_message_append(reply, "t", s->batt_uw);
	if (!strcmp(prop, "BatteryState"))
		return sd_bus_message_append(reply, "s", s->batt_state);
	if (!strcmp(prop, "Sampling"))
		return sd_bus_message_append(reply, "b", c->sampling > 0);
	if (!strcmp(prop, "AcpiEvents"))
		return sd_bus_message_append(reply, "u", c->acpi_events);
	if (!strcmp(prop, "AcpiAvailable"))
		return sd_bus_message_append(reply, "b", c->acpi_ok);
	if (!strcmp(prop, "Stale"))
		return sd_bus_message_append(reply, "b", s->stale);
	if (!strcmp(prop, "EcErrors"))
		return sd_bus_message_append(reply, "u", s->ec_errors);
	if (!strcmp(prop, "LastOsd"))
		return sd_bus_message_append(reply, "u", s->last_osd);

	return -ENOENT;
}

/* ----------------------------------------------------------- EC writers */

/* Read-modify-write of a bit field; the kernel verifies the readback. */
static int ec_update_bits(uint16_t reg, uint8_t mask, uint8_t bits)
{
	uint8_t v;

	if (ec_read(reg, &v) < 0)
		return -EIO;

	v = (v & ~mask) | (bits & mask);
	return ec_write(reg, v) < 0 ? -EIO : 0;
}

static int set_mode(struct ctx *c, int mode)
{
	uint8_t want;

	switch (mode) {
	case MODE_OFFICE:	want = 0xA0; break;
	case MODE_BALANCED:	want = 0x20; break;
	case MODE_TURBO:	want = 0x30; break;
	default:
		return -EINVAL;
	}

	if (ap_ensure() < 0)
		return -EIO;
	if (ec_write(EC_FAN_MODE, want) < 0)
		return -EIO;
	mode_save(mode);

	/* report the switch ourselves: 0x0751 changes immediately, the power
	 * table only ~1 s later.  If this mode's effective PL is already known
	 * for the current power source, show it right away; the settle poll
	 * below corrects it with what the EC actually applied. */
	{
		struct state old = c->st;
		int ac = ac_online();

		c->st.mode = mode;
		c->st.turbo = 0;
		if (c->pl_cache[mode][ac].valid) {
			c->st.pl1 = c->pl_cache[mode][ac].pl1;
			c->st.pl2 = c->pl_cache[mode][ac].pl2;
		}
		state_emit_diff(c, &old);
	}

	arm_pl_settle(c);
	arm_refresh(c, 1300000);
	return 0;
}

static int set_turbo(struct ctx *c, int on)
{
	if (ec_update_bits(EC_FAN_MODE, 0x40, on ? 0x40 : 0) < 0)
		return -EIO;
	arm_refresh(c, 600000);
	return 0;
}

static int set_bmode(struct ctx *c, int m)
{
	uint8_t bits;

	switch (m) {
	case BMODE_PERFORMANCE:	bits = 0x00; break;
	case BMODE_BALANCED:	bits = 0x10; break;
	case BMODE_HEALTHY:	bits = 0x20; break;
	default:
		return -EINVAL;
	}

	if (ap_ensure() < 0)
		return -EIO;
	if (ec_update_bits(EC_BAT_CFG, 0x30, bits) < 0)
		return -EIO;
	bmode_save(m);
	arm_refresh(c, 300000);
	return 0;
}

static int set_touchpad_key(struct ctx *c, int on)
{
	if (ap_ensure() < 0)
		return -EIO;
	if (ec_update_bits(EC_BAT_CFG, 0x40, on ? 0 : 0x40) < 0)
		return -EIO;
	touchpad_save(on);
	arm_refresh(c, 200000);
	return 0;
}

static int set_fn_lock(struct ctx *c, int on)
{
	if (ap_ensure() < 0)
		return -EIO;
	if (ec_update_bits(EC_FN_LOCK, 0x10, on ? 0x10 : 0) < 0)
		return -EIO;
	arm_refresh(c, 200000);
	return 0;
}

static int set_usb_charge(struct ctx *c, int on)
{
	if (ap_ensure() < 0)
		return -EIO;
	if (ec_update_bits(EC_BOARD_CFG, 0x10, on ? 0x10 : 0) < 0)
		return -EIO;
	arm_refresh(c, 200000);
	return 0;
}

/* The vendor's SetWinKey(): 0x0768.0 is the state, 0x0767.0 is a strobe
 * that makes the EC toggle it. Writing the state directly does nothing.
 * The EC applies the toggle only after ~0.5-0.75 s, so a second request
 * inside that window would toggle it back: reject it instead. */
static int set_win_key_lock(struct ctx *c, int on)
{
	uint8_t state, v;
	char *names[] = { (char *)"WinKeyLock", NULL };

	if (c->win_key_pending && mono_now() - c->win_key_pending < 1500000)
		return -EBUSY;

	if (ap_ensure() < 0)
		return -EIO;
	if (ec_read(EC_WIN_KEY_STATE, &state) < 0)
		return -EIO;
	if (!!(state & 0x01) == !!on)
		return 0;

	if (ec_read(EC_BOARD_CFG, &v) < 0)
		return -EIO;
	if (ec_write(EC_BOARD_CFG, (v & 0xFE) | 0x01) < 0)
		return -EIO;

	c->win_key_pending = mono_now();
	/* report the intended state now; the deferred read-back below corrects
	 * it if the EC disagreed */
	c->st.win_key_lock = !!on;
	sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);

	arm_refresh(c, 1200000);
	return 0;
}

static int set_kbl_level(struct ctx *c, unsigned level)
{
	int r;

	/* The firmware cycles 0..4 (see ScanCode_Hnadler in the vendor service:
	 * "if (num2 + 1 > 4) num2 = 4"). 0 is off, 4 is the brightest. The
	 * encoding (bit4 strobe, bits5-7 level) is in kblight.c. */
	r = kblight_set_level(&c->kb, (int)level);
	arm_refresh(c, 200000);
	return r;
}

static int set_kbl_power(struct ctx *c, int on)
{
	if (ap_ensure() < 0)
		return -EIO;
	if (kblight_set_power(&c->kb, on) < 0)
		return -EIO;
	arm_refresh(c, 200000);
	return 0;
}

static int set_osd(int on)
{
	int fd, r;

	if (mkdir("/etc/mechrevo", 0755) < 0 && errno != EEXIST)
		return -EIO;

	fd = open(OSD_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0)
		return -EIO;
	r = write(fd, on ? "on\n" : "off\n", on ? 3 : 4);
	close(fd);

	return r < 0 ? -EIO : 0;
}

static int set_wifi(struct ctx *c, int on)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int r;

	r = sd_bus_set_property(c->bus, "org.freedesktop.NetworkManager",
				"/org/freedesktop/NetworkManager",
				"org.freedesktop.NetworkManager", "WirelessEnabled",
				&error, "b", on);
	if (r < 0) {
		fprintf(stderr, "Set WirelessEnabled: %s\n",
			error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return r;
	}
	return 0;
}

static int bluez_adapter_find(struct ctx *c)
{
	DIR *d;
	struct dirent *de;

	if (c->bluez_adapter[0])
		return 0;

	d = opendir("/sys/class/bluetooth");
	if (!d)
		return -ENODEV;

	while ((de = readdir(d))) {
		const char *n = de->d_name;
		size_t i = 3;

		/* /sys/class/bluetooth also holds per-connection entries such as
		 * "hci0:51"; those are not adapters and their names are not valid
		 * D-Bus object path elements, so only accept hci<digits>. */
		if (strncmp(n, "hci", 3))
			continue;
		while (n[i] >= '0' && n[i] <= '9')
			i++;
		if (i == 3 || n[i] != '\0')
			continue;
		snprintf(c->bluez_adapter, sizeof(c->bluez_adapter),
			 "/org/bluez/%.48s", n);
		break;
	}
	closedir(d);

	return c->bluez_adapter[0] ? 0 : -ENODEV;
}

static int set_bluetooth(struct ctx *c, int on)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int r;

	if (bluez_adapter_find(c) < 0)
		return -ENODEV;

	r = sd_bus_set_property(c->bus, "org.bluez", c->bluez_adapter,
				"org.bluez.Adapter1", "Powered", &error, "b", on);
	if (r < 0) {
		fprintf(stderr, "Set Powered: %s\n", error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return r;
	}
	return 0;
}

static int set_camera(int on)
{
	struct iface_bind list[16];
	int n, i, changed = 0;

	n = camera_ifaces(list, 16);
	if (n <= 0)
		return -ENODEV;

	for (i = 0; i < n; i++) {
		char path[64];
		int fd;

		if (list[i].bound == (on != 0))
			continue;

		snprintf(path, sizeof(path), "/sys/bus/usb/drivers/uvcvideo/%s",
			 on ? "bind" : "unbind");
		fd = open(path, O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (write(fd, list[i].name, strlen(list[i].name)) < 0 &&
		    errno != ENODEV && errno != EINVAL) {
			close(fd);
			continue;
		}
		close(fd);
		changed++;
	}

	/* if the interfaces were already in the requested state this is a
	 * no-op, otherwise a failure to change anything is an error */
	for (i = 0; i < n; i++)
		if (list[i].bound != (on != 0))
			break;

	if (i == n)
		return 0;			/* nothing to do */
	return changed ? 0 : -EIO;
}

/* ------------------------------------------------------- authorization */

#define AUTH_CACHE_SLOTS 16
#define AUTH_TTL_USEC (60 * USEC_PER_SEC)
#define AUTH_DENY_TTL_USEC (5 * USEC_PER_SEC)
#define POLKIT_DEST "org.freedesktop.PolicyKit1"
#define POLKIT_PATH "/org/freedesktop/PolicyKit1/Authority"
#define POLKIT_IFACE "org.freedesktop.PolicyKit1.Authority"

struct auth_entry {
	char sender[64];
	uid_t euid;
	uint64_t until;
	int allowed;
};

static struct auth_entry auth_cache[AUTH_CACHE_SLOTS];

/* Ask polkitd over the same sd-bus connection the service already owns, so the
 * 2 s method-call timeout applies (libpolkit goes through GDBus, whose default
 * is 25 s and would stall the single-threaded event loop). */
static int polkit_check(sd_bus *bus, const char *sender, uint32_t *allowed)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r, is_auth = 0, is_challenge = 0;

	/* CheckAuthorization((sa{sv}) s a{ss} u s) -> (b b a{ss})
	 *
	 * One round trip per client per AUTH_TTL_USEC, and it blocks this loop.
	 * Bound it to 1 s: a slow or restarting polkitd costs one second, not
	 * the 2 s default, and the caller gets a clear error. */
	{
		uint64_t old_timeout = 0;

		sd_bus_get_method_call_timeout(bus, &old_timeout);
		sd_bus_set_method_call_timeout(bus, 1 * USEC_PER_SEC);
		r = sd_bus_call_method(bus, POLKIT_DEST, POLKIT_PATH, POLKIT_IFACE,
				       "CheckAuthorization", &error, &reply,
				       "(sa{sv})sa{ss}us",
				       "system-bus-name", 1, "name", "s", sender,
				       POLKIT_ACTION,
				       0,
				       0u,
				       "");
		sd_bus_set_method_call_timeout(bus, old_timeout);
	}
	if (r < 0) {
		if (r == -ETIMEDOUT)
			fprintf(stderr, "polkit timed out for %s\n", sender);
		else
			fprintf(stderr, "polkit check failed: %s\n",
				error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return -EACCES;
	}

	r = sd_bus_message_enter_container(reply, 'r', "bba{ss}");
	if (r < 0) {
		sd_bus_message_unref(reply);
		return -EACCES;
	}
	r = sd_bus_message_read(reply, "bb", &is_auth, &is_challenge);
	if (r >= 0)
		r = sd_bus_message_skip(reply, "a{ss}");
	sd_bus_message_exit_container(reply);
	sd_bus_message_unref(reply);
	if (r < 0)
		return -EACCES;

	*allowed = is_auth && !is_challenge;
	return 0;
}

/* Writes are gated by polkit: only the active local session may change hardware
 * settings.  Results are cached briefly so a slider drag does not talk to
 * polkitd sixty times per second.  Fails closed. */
static int authorize(struct ctx *c, sd_bus_message *m)
{
	const char *sender;
	struct auth_entry *slot = NULL, *oldest = &auth_cache[0];
	uint64_t now = mono_now();
	uid_t euid = (uid_t)-1;
	uint32_t allowed = 0;
	size_t i;
	sd_bus_creds *creds = NULL;

	sender = sd_bus_message_get_sender(m);
	if (!sender)
		return -EACCES;

	if (sd_bus_query_sender_creds(m, SD_BUS_CREDS_EUID, &creds) >= 0) {
		sd_bus_creds_get_euid(creds, &euid);
		sd_bus_creds_unref(creds);
	}
	if (euid == 0)		/* root never needs polkitd */
		return 0;

	for (i = 0; i < AUTH_CACHE_SLOTS; i++) {
		if (auth_cache[i].sender[0] && !strcmp(auth_cache[i].sender, sender)) {
			slot = &auth_cache[i];
			break;
		}
		if (!auth_cache[i].sender[0] && !slot)
			slot = &auth_cache[i];
		if (!oldest->sender[0] || auth_cache[i].until < oldest->until)
			oldest = &auth_cache[i];
	}

	if (slot && slot->sender[0] && slot->euid == euid && now < slot->until)
		return slot->allowed ? 0 : -EACCES;

	if (polkit_check(c->bus, sender, &allowed) < 0) {
		fprintf(stderr, "write denied for %s (polkit unavailable)\n", sender);
		if (!slot)
			slot = oldest;
		snprintf(slot->sender, sizeof(slot->sender), "%s", sender);
		slot->euid = euid;
		slot->allowed = 0;
		slot->until = now + AUTH_DENY_TTL_USEC;
		return -EACCES;
	}

	if (!allowed)
		fprintf(stderr, "write denied for %s\n", sender);

	if (!slot)
		slot = oldest;
	snprintf(slot->sender, sizeof(slot->sender), "%s", sender);
	slot->euid = euid;
	slot->allowed = allowed;
	slot->until = now + (allowed ? AUTH_TTL_USEC : AUTH_DENY_TTL_USEC);

	return allowed ? 0 : -EACCES;
}

/* Cache entries are keyed by unique name, which the bus reuses after a
 * restart; drop them when a client goes away. */
static void auth_forget(const char *name)
{
	size_t i;

	for (i = 0; i < AUTH_CACHE_SLOTS; i++)
		if (auth_cache[i].sender[0] && !strcmp(auth_cache[i].sender, name))
			auth_cache[i].sender[0] = 0;
}

/* ---------------------------------------------------------- D-Bus setters */

static int prop_set(sd_bus *bus, const char *path, const char *iface,
		    const char *prop, sd_bus_message *value, void *userdata,
		    sd_bus_error *error)
{
	struct ctx *c = userdata;
	int b = 0, r;
	uint32_t u = 0;

	(void)bus; (void)path; (void)iface;

	/* Authorise before touching hardware: an unauthorised caller must not
	 * even reach the EC. */
	r = authorize(c, value);
	if (r < 0)
		return sd_bus_error_setf(error, SD_BUS_ERROR_ACCESS_DENIED,
					 "not authorized to change %s", prop);

	if (!strcmp(prop, "Mode") || !strcmp(prop, "BatteryMode")) {
		const char *s;

		r = sd_bus_message_read(value, "s", &s);
		if (r < 0)
			return r;

		r = !strcmp(prop, "Mode") ? set_mode(c, mode_from_str(s))
					  : set_bmode(c, bmode_from_str(s));
	} else if (!strcmp(prop, "KeyboardLevel")) {
		r = sd_bus_message_read(value, "u", &u);
		if (r < 0)
			return r;
		r = set_kbl_level(c, u);
	} else if (!strcmp(prop, "KeyboardEffect") ||
		   !strcmp(prop, "KeyboardColor") ||
		   !strcmp(prop, "KeyboardBreathing") ||
		   !strcmp(prop, "IdleTimerMinutes")) {
		r = sd_bus_message_read(value, "u", &u);
		if (r < 0)
			return r;
		if (!strcmp(prop, "KeyboardEffect"))
			r = kblight_set_effect(&c->kb, (int)u);
		else if (!strcmp(prop, "KeyboardColor"))
			r = kblight_set_color(&c->kb, (int)u);
		else if (!strcmp(prop, "KeyboardBreathing"))
			r = kblight_set_breath(&c->kb, (int)u);
		else
			r = kblight_set_idle(&c->kb, (int)u);
	} else if (!strcmp(prop, "KeyboardRgb")) {
		uint32_t r8, g8, b8;

		r = sd_bus_message_read(value, "(uuu)", &r8, &g8, &b8);
		if (r < 0)
			return r;
		r = kblight_set_rgb(&c->kb, (int)r8, (int)g8, (int)b8);
	} else if (!strcmp(prop, "KeyboardManual")) {
		const char *str;

		r = sd_bus_message_read(value, "s", &str);
		if (r < 0)
			return r;
		r = kblight_parse_manual(&c->kb, str);
	} else {
		r = sd_bus_message_read(value, "b", &b);
		if (r < 0)
			return r;

		if (!strcmp(prop, "TurboBoost"))
			r = set_turbo(c, b);
		else if (!strcmp(prop, "TouchpadKey"))
			r = set_touchpad_key(c, b);
		else if (!strcmp(prop, "FnLock"))
			r = set_fn_lock(c, b);
		else if (!strcmp(prop, "UsbCharge"))
			r = set_usb_charge(c, b);
		else if (!strcmp(prop, "WinKeyLock"))
			r = set_win_key_lock(c, b);
		else if (!strcmp(prop, "KeyboardPower"))
			r = set_kbl_power(c, b);
		else if (!strcmp(prop, "Wifi"))
			r = set_wifi(c, b);
		else if (!strcmp(prop, "Bluetooth"))
			r = set_bluetooth(c, b);
		else if (!strcmp(prop, "Camera"))
			r = set_camera(b);
		else if (!strcmp(prop, "Osd"))
			r = set_osd(b);
		else
			return -ENOENT;
	}

	if (r < 0) {
		fprintf(stderr, "set %s failed: %s\n", prop, strerror(-r));
		return sd_bus_error_setf(error, SD_BUS_ERROR_FAILED,
					 "%s: %s", prop, strerror(-r));
	}

	/* Reflect the new value right away; the deferred read-back follows.
	 * WinKeyLock is excluded: the EC applies it asynchronously and the
	 * optimistic state was already emitted by the setter. */
	if (strcmp(prop, "WinKeyLock") && strcmp(prop, "Mode"))
		state_refresh(c);
	return 0;
}

/* ------------------------------------------------------------- methods */

static int method_refresh(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	state_refresh(userdata);
	return sd_bus_reply_method_return(m, NULL);
}

static void sampling_recount(struct ctx *c)
{
	int total = 0, i;

	for (i = 0; i < 8; i++)
		total += c->samplers[i].count;

	if (total != c->sampling) {
		c->sampling = total;
		sd_bus_emit_properties_changed(c->bus, OBJ_PATH, IFACE, "Sampling", NULL);
	}

	if (c->sample_src)
		sd_event_source_set_enabled(c->sample_src,
					    total > 0 ? SD_EVENT_ON : SD_EVENT_OFF);
}

/* Sampling subscribers are tracked per client name so a client that dies
 * without calling SetSampling(false) cannot leave the 2 s timer running. */
static int method_set_sampling(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	const char *sender;
	int on, r, i, free_slot = -1;

	(void)ret_error;
	r = sd_bus_message_read(m, "b", &on);
	if (r < 0)
		return r;

	sender = sd_bus_message_get_sender(m);
	if (!sender)
		return -EACCES;

	for (i = 0; i < 8; i++) {
		if (c->samplers[i].name[0] && !strcmp(c->samplers[i].name, sender))
			break;
		if (!c->samplers[i].name[0] && free_slot < 0)
			free_slot = i;
	}

	if (on) {
		if (i == 8) {			/* new subscriber */
			if (free_slot < 0)
				return sd_bus_error_setf(NULL, SD_BUS_ERROR_LIMITS_EXCEEDED,
							 "too many sampling subscribers");
			snprintf(c->samplers[free_slot].name,
				 sizeof(c->samplers[free_slot].name), "%s", sender);
			c->samplers[free_slot].count = 1;
		} else {
			/* idempotent per client: a panel that re-enters a sampling
			 * page must not inflate the count, otherwise its single
			 * "off" can never stop the timer */
			c->samplers[i].count = 1;
		}
	} else if (i < 8 && c->samplers[i].name[0]) {
		if (--c->samplers[i].count <= 0)
			c->samplers[i].name[0] = 0;
	}

	sampling_recount(c);
	return sd_bus_reply_method_return(m, NULL);
}

static const sd_bus_vtable ectl_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_WRITABLE_PROPERTY("Mode", "s", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("TurboBoost", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("BatteryMode", "s", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("TouchpadKey", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("FnLock", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("UsbCharge", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("WinKeyLock", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("Wifi", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("Bluetooth", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("Camera", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("Osd", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardLevel", "u", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardPower", "b", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardEffect", "u", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardColor", "u", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardRgb", "(uuu)", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardBreathing", "u", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("KeyboardManual", "s", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_WRITABLE_PROPERTY("IdleTimerMinutes", "u", prop_get, prop_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("Fan1", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Fan2", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Pl1", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Pl2", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Pwm1", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Pwm2", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("CpuTemp", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("GpuTemp", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("BatteryCapacity", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("BatteryCycles", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("BatteryVoltageUv", "t", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("BatteryPowerUw", "t", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("BatteryState", "s", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Sampling", "b", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("AcpiEvents", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("AcpiAvailable", "b", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Stale", "b", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("EcErrors", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("LastOsd", "u", prop_get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("IdleSeconds", "u", prop_get, 0, 0),
	SD_BUS_METHOD("Refresh", "", NULL, method_refresh, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("SetSampling", "b", NULL, method_set_sampling, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END
};

/* --------------------------------------------------------------- timers */

static int on_refresh_timer(sd_event_source *s, uint64_t usec, void *userdata)
{
	struct ctx *c = userdata;

	(void)s; (void)usec;
	c->refresh_at = 0;
	state_refresh(c);
	return 0;
}

static void arm_refresh(struct ctx *c, uint64_t usec)
{
	uint64_t at;

	if (!c->refresh_src)
		return;

	at = mono_now() + usec;

	/* Keep the later deadline if one is already pending, so a 1.3 s
	 * post-mode-switch read-back is not swallowed by a 100 ms event. */
	if (c->refresh_at && c->refresh_at > at)
		return;

	c->refresh_at = at;
	sd_event_source_set_time(c->refresh_src, at);
	sd_event_source_set_enabled(c->refresh_src, SD_EVENT_ONESHOT);
}

/* kblight.c changed hardware state (idle dim, animation, restore): tell
 * clients and schedule the usual read-back. */
static void kb_notify(void *user)
{
	static const char *names[] = {
		"KeyboardLevel", "KeyboardPower", "KeyboardEffect",
		"KeyboardColor", "KeyboardRgb", "KeyboardBreathing",
		"KeyboardManual", "IdleTimerMinutes",
		NULL,	/* sd_bus_emit_properties_changed_strv() needs a terminator */
	};
	struct ctx *c = user;

	sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE,
					    (char **)names);
	arm_refresh(c, 200000);
}

/* The EC applies the mode's power table 1-2 s after 0x0751 is written.  Poll
 * just the two effective-PL bytes every 100 ms so the readout follows the EC
 * instead of waiting for one late refresh; no guessing of profile values. */
/* AC adapter state: the EC uses different profile tables on AC and battery */
static int ac_online(void)
{
	const char *paths[] = { "/sys/class/power_supply/AC0/online",
				"/sys/class/power_supply/AC/online" };
	char buf[8];

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		FILE *f = fopen(paths[i], "r");

		if (!f)
			continue;
		if (fgets(buf, sizeof(buf), f)) {
			fclose(f);
			return buf[0] == '1';
		}
		fclose(f);
	}
	return 1;
}

static int on_pl_settle(sd_event_source *s, uint64_t usec, void *userdata)
{
	struct ctx *c = userdata;
	uint8_t pl1 = 0, pl2 = 0;

	if (ec_read(EC_PL1, &pl1) == 0 && ec_read(EC_PL2, &pl2) == 0) {
		if (pl1 != c->st.pl1 || pl2 != c->st.pl2) {
			struct state old = c->st;

			c->st.pl1 = pl1;
			c->st.pl2 = pl2;
			if (c->st.mode >= MODE_OFFICE && c->st.mode <= MODE_TURBO) {
				c->pl_cache[c->st.mode][ac_online()] = (typeof(c->pl_cache[0][0])){
					.pl1 = pl1, .pl2 = pl2, .valid = 1,
				};
			}
			state_emit_diff(c, &old);
			c->pl_settle_ticks = 0;
			sd_event_source_set_enabled(s, SD_EVENT_OFF);
			return 0;
		}
	}

	if (++c->pl_settle_ticks >= 25) {	/* 2.5 s, give up */
		c->pl_settle_ticks = 0;
		sd_event_source_set_enabled(s, SD_EVENT_OFF);
		return 0;
	}

	sd_event_source_set_time(s, usec + 100000);
	sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
	return 0;
}

static void arm_pl_settle(struct ctx *c)
{
	if (!c->pl_settle_src)
		return;
	c->pl_settle_ticks = 0;
	sd_event_source_set_time(c->pl_settle_src, mono_now() + 100000);
	sd_event_source_set_enabled(c->pl_settle_src, SD_EVENT_ONESHOT);
}

static int on_sample_timer(sd_event_source *s, uint64_t usec, void *userdata)
{
	state_refresh(userdata);
	sd_event_source_set_time(s, usec + 2 * USEC_PER_SEC);
	sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
	return 0;
}

static int on_watchdog(sd_event_source *s, uint64_t usec, void *userdata)
{
	(void)userdata;
	sd_notify(0, "WATCHDOG=1");
	sd_event_source_set_time(s, usec + 10 * USEC_PER_SEC);
	sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
	return 0;
}

/* ------------------------------------------------------- ACPI netlink */

static size_t nla_put(void *buf, size_t off, uint16_t type, const void *data, size_t len)
{
	struct nlattr *a = (struct nlattr *)((char *)buf + off);
	size_t total = NLA_ALIGN(sizeof(*a) + len);

	a->nla_type = type;
	a->nla_len = sizeof(*a) + len;
	if (len)
		memcpy((char *)a + sizeof(*a), data, len);
	memset((char *)a + sizeof(*a) + len, 0, total - sizeof(*a) - len);

	return off + total;
}

/* Parse the CTRL_CMD_GETFAMILY reply for the family id and the multicast
 * group id.  The kernel names the ACPI group "acpi_mc_group" (verified by
 * hexdumping the CTRL_CMD_GETFAMILY reply on this machine). */
static int genl_parse_family(struct nlmsghdr *nlh, int *family_id, int *group_id)
{
	struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
	struct nlattr *a = (struct nlattr *)((char *)gh + GENL_HDRLEN);
	int rem = nlh->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;

	while (rem >= (int)sizeof(*a) && a->nla_len >= sizeof(*a) && a->nla_len <= rem) {
		int type = a->nla_type & NLA_TYPE_MASK;

		if (type == CTRL_ATTR_FAMILY_ID) {
			*family_id = *(uint16_t *)((char *)a + sizeof(*a));
		} else if (type == CTRL_ATTR_MCAST_GROUPS) {
			char *p = (char *)a + sizeof(*a);
			int grem = a->nla_len - sizeof(*a);

			while (grem >= (int)sizeof(*a)) {
				struct nlattr *g = (struct nlattr *)p;
				const char *gname = NULL;
				int rem2, gid = -1;
				char *gp;

				if (g->nla_len < sizeof(*g) || g->nla_len > grem)
					break;
				gp = (char *)g + sizeof(*g);
				rem2 = g->nla_len - sizeof(*g);

				/* the kernel lists GRP_ID before GRP_NAME */
				while (rem2 >= (int)sizeof(*a)) {
					struct nlattr *ga = (struct nlattr *)gp;
					int gt = ga->nla_type & NLA_TYPE_MASK;

					if (ga->nla_len < sizeof(*ga) || ga->nla_len > rem2)
						break;
					if (gt == CTRL_ATTR_MCAST_GRP_NAME)
						gname = (char *)ga + sizeof(*ga);
					else if (gt == CTRL_ATTR_MCAST_GRP_ID)
						gid = *(uint32_t *)((char *)ga + sizeof(*ga));
					{
						size_t step = NLA_ALIGN(ga->nla_len);

						gp += step;
						rem2 -= step;
					}
				}
				if (gname && gid >= 0 && !strcmp(gname, "acpi_mc_group"))
					*group_id = gid;
				{
					size_t step = NLA_ALIGN(g->nla_len);

					p += step;
					grem -= step;
				}
			}
		}
		{
			size_t step = NLA_ALIGN(a->nla_len);

			a = (struct nlattr *)((char *)a + step);
			rem -= step;
		}
	}

	return 0;
}

static int acpi_genl_open(void)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	uint8_t req[256] = {}, resp[4096];
	struct nlmsghdr *nlh = (struct nlmsghdr *)req;
	struct genlmsghdr *gh = (struct genlmsghdr *)(nlh + 1);
	const char family[] = "acpi_event";
	size_t off = sizeof(*nlh) + GENL_HDRLEN;
	struct iovec iov;
	struct msghdr msg = { .msg_name = &sa, .msg_namelen = sizeof(sa),
			      .msg_iov = &iov, .msg_iovlen = 1 };
	int fd, n, family_id = -1, group_id = -1;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0)
		return -errno;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -errno;
	}

	nlh->nlmsg_len = off + NLA_ALIGN(sizeof(struct nlattr) + sizeof(family));
	nlh->nlmsg_type = GENL_ID_CTRL;
	nlh->nlmsg_flags = NLM_F_REQUEST;
	nlh->nlmsg_seq = 1;
	gh->cmd = CTRL_CMD_GETFAMILY;
	gh->version = 1;

	off = nla_put(req, off, CTRL_ATTR_FAMILY_NAME, family, sizeof(family));
	nlh->nlmsg_len = off;

	iov.iov_base = req;
	iov.iov_len = off;
	if (sendmsg(fd, &msg, 0) < 0) {
		close(fd);
		return -errno;
	}

	iov.iov_base = resp;
	iov.iov_len = sizeof(resp);
	n = recvmsg(fd, &msg, 0);
	if (n < 0) {
		close(fd);
		return -errno;
	}

	for (nlh = (struct nlmsghdr *)resp; NLMSG_OK(nlh, (unsigned)n); nlh = NLMSG_NEXT(nlh, n)) {
		if (nlh->nlmsg_type == NLMSG_ERROR) {
			close(fd);
			return -ENOENT;
		}
		genl_parse_family(nlh, &family_id, &group_id);
	}

	if (family_id < 0 || group_id < 0) {
		close(fd);
		return -ENOENT;
	}

	if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &group_id, sizeof(group_id)) < 0) {
		close(fd);
		return -errno;
	}

	return fd;
}

static int on_acpi_fd(sd_event_source *s, int fd, uint32_t revents, void *userdata)
{
	struct ctx *c = userdata;
	uint8_t buf[4096];

	(void)s; (void)revents;

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
		struct nlmsghdr *nlh;
		int rem;

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			return 0;
		}
		if (n == 0)
			break;

		rem = (int)n;
		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, (unsigned)rem); nlh = NLMSG_NEXT(nlh, rem)) {
			struct genlmsghdr *gh;

			if (nlh->nlmsg_type == NLMSG_ERROR)
				continue;
			gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
			if (gh->cmd != 1)	/* ACPI_GENL_CMD_EVENT */
				continue;
			/* The EC copy of the code (0x07C) is cleared ~20 ms after
			 * the request; the ACPI variable _WED(0xD2) keeps it, and it
			 * is exactly what the Windows provider reads. */
			{
				uint32_t osd = 0, seq = 0;
				int fresh = 0;

				/* The kernel captured 0x07C at notify time; its sequence
				 * number tells a new press from a stale value, even when
				 * the same key is pressed twice in a row. */
				if (ec_osd(&seq, &osd) == 0 && seq != c->osd_seq && osd) {
					c->osd_seq = seq;
					fresh = 1;
				}

				if (fresh) {
					c->last_osd = osd;
					c->st.last_osd = osd;
					handle_osd_code(c, osd);

					/* Keyboard-backlight keys only touch 0x78C.  Reading
					 * the whole state (16 EC accesses) for each of them
					 * costs more EC time than the key itself and may make
					 * the EC drop rapid repeats, so just read that byte. */
					if (osd >= OSD_KB_LED_LEVEL0 && osd <= OSD_KB_LED_LEVEL0 + 4) {
						uint8_t kbl = 0;

						if (ec_read(EC_KBL, &kbl) == 0) {
							struct state old = c->st;

							c->st.kbl_level = (kbl >> 5) & 0x07;
							if (c->st.kbl_level > KB_LEVEL_MAX)
								c->st.kbl_level = KB_LEVEL_MAX;
							c->st.kbl_power = !(kbl & 0x02);
							state_emit_diff(c, &old);
						}
						c->acpi_events++;
						continue;
					}
				}
			}
			/* The EC fires two or three events per key press; a short
			 * window coalesces them without hurting responsiveness. */
			c->acpi_events++;
			arm_refresh(c, 5000);
		}
	}

	return 0;
}

static int on_udev_fd(sd_event_source *s, int fd, uint32_t revents, void *userdata)
{
	struct ctx *c = userdata;
	struct udev_device *dev;

	(void)s; (void)fd; (void)revents;

	while ((dev = udev_monitor_receive_device(c->udev_mon))) {
		udev_device_unref(dev);
		arm_refresh(c, 200000);
	}

	return 0;
}

/* ------------------------------------------------------ bus subscriptions */

/* PropertiesChanged already carries the new value: use it instead of asking
 * the peer again (saves a round trip and removes a stale-value window). */
static int props_changed_bool(sd_bus_message *m, const char *key, int *out)
{
	const char *iface;
	int r, found = 0;

	r = sd_bus_message_read(m, "s", &iface);
	if (r < 0)
		return -1;

	r = sd_bus_message_enter_container(m, 'a', "{sv}");
	if (r < 0)
		return -1;

	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *k;
		int b;

		if (sd_bus_message_read(m, "s", &k) < 0)
			break;

		if (strcmp(k, key)) {
			if (sd_bus_message_skip(m, "v") < 0)
				break;
		} else if (sd_bus_message_enter_container(m, 'v', "b") > 0) {
			if (sd_bus_message_read(m, "b", &b) >= 0) {
				*out = b;
				found = 1;
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);

	return found ? 0 : -ENOENT;
}

/* A single PropertiesChanged match for the whole system bus; dispatch by the
 * content of the signal (its interface name and object path), because the
 * sender field is a unique name and per-rule handlers are not reliable. */
static int on_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	struct state old = c->st;
	const char *iface = "";
	const char *path = sd_bus_message_get_path(m);
	int value;

	(void)ret_error;

	if (!path)
		return 0;

	if (sd_bus_message_read(m, "s", &iface) < 0)
		return 0;

	if (!strcmp(iface, "org.bluez.Adapter1")) {
		if (!c->bluez_adapter[0])
			bluez_adapter_find(c);
		if (props_changed_bool(m, "Powered", &value) < 0) {
			probe_external(c);
			return 0;
		}
		if (c->st.bluetooth != !!value) {
			char *names[] = { (char *)"Bluetooth", NULL };

			c->st.bluetooth = !!value;
			sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);
		}
		return 0;
	}

	if (!strncmp(path, "/org/freedesktop/NetworkManager", 31)) {
		if (props_changed_bool(m, "WirelessEnabled", &value) < 0)
			return 0;	/* another NM property, not ours */
		if (c->st.wifi != !!value) {
			char *names[] = { (char *)"Wifi", NULL };

			c->st.wifi = !!value;
			sd_bus_emit_properties_changed_strv(c->bus, OBJ_PATH, IFACE, names);
		}
		return 0;
	}

	if (!strncmp(path, "/org/freedesktop/UPower/devices", 31)) {
		/* battery/AC notifications ~1/s: only the sysfs readouts move,
		 * so do not touch the EC for them */
		battery_refresh(&c->st);
		state_emit_diff(c, &old);
		return 0;
	}

	return 0;
}

/* A client that disconnects without SetSampling(false) must not keep the
 * sampling timer alive forever. */
static int on_name_owner(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	const char *name, *old_owner, *new_owner;
	int i;

	(void)ret_error;
	if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
		return 0;

	if (!new_owner[0])
		auth_forget(name);

	if (!new_owner[0]) {
		for (i = 0; i < 8; i++) {
			if (c->samplers[i].name[0] && !strcmp(c->samplers[i].name, name)) {
				c->samplers[i].name[0] = 0;
				c->samplers[i].count = 0;
			}
		}
		sampling_recount(c);
	}
	return 0;
}

static int on_sleep(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct ctx *c = userdata;
	int asleep = 0;

	(void)ret_error;
	if (sd_bus_message_read(m, "b", &asleep) < 0)
		return 0;

	if (!asleep) {
		ap_ensure();		/* the EC drops the AP gate on resume */
		arm_refresh(c, 1000000);
	}
	return 0;
}

static void add_matches(struct ctx *c)
{
	int r;

	r = sd_bus_add_match(c->bus, NULL,
			     "type='signal',interface='org.freedesktop.DBus.Properties',"
			     "member='PropertiesChanged'",
			     on_props_changed, c);
	if (r < 0)
		fprintf(stderr, "add_match properties: %s\n", strerror(-r));

	r = sd_bus_add_match(c->bus, NULL,
			     "type='signal',sender='org.freedesktop.login1',member='PrepareForSleep'",
			     on_sleep, c);
	if (r < 0)
		fprintf(stderr, "add_match sleep: %s\n", strerror(-r));

	r = sd_bus_add_match(c->bus, NULL,
			     "type='signal',sender='org.freedesktop.DBus',"
			     "interface='org.freedesktop.DBus',member='NameOwnerChanged'",
			     on_name_owner, c);
	if (r < 0)
		fprintf(stderr, "add_match name owner: %s\n", strerror(-r));
}

/* ------------------------------------------------------------------ main */

static int on_signal(sd_event_source *s, const struct signalfd_siginfo *si, void *userdata)
{
	struct ctx *c = userdata;
	uint8_t v;

	(void)s; (void)si;

	/* Leave the EC the way the vendor service does. */
	if (c->ec_ready && ec_read(EC_AP_PRESENT, &v) == 0) {
		int r = ec_write(EC_AP_PRESENT, v & 0xFE);

		fprintf(stderr, "shutdown: AP gate 0x%02X -> 0x%02X (%s)\n",
			v, v & 0xFE, r < 0 ? strerror(-r) : "ok");
	}

	sd_notify(0, "STOPPING=1");
	sd_event_exit(c->event, 0);
	return 0;
}

int main(void)
{
	struct ctx c = {};
	sd_event_source *sigterm = NULL, *sigint = NULL;
	int r;

	if (geteuid() != 0) {
		fprintf(stderr, "mechrevo-ectl must run as root\n");
		return 1;
	}

	/* Block the termination signals before anything else creates a thread
	 * (polkit/GDBus and sd-bus do): sd_event_add_signal() requires them to
	 * be blocked, and every thread must inherit that mask, otherwise the
	 * kernel may deliver SIGTERM to a thread without our signalfd and the
	 * orderly shutdown (which releases the EC AP gate) would never run. */
	{
		sigset_t mask;

		sigemptyset(&mask);
		sigaddset(&mask, SIGTERM);
		sigaddset(&mask, SIGINT);
		if (pthread_sigmask(SIG_BLOCK, &mask, NULL) != 0) {
			fprintf(stderr, "cannot block signals\n");
			return 1;
		}
	}

	if (ec_open() < 0) {
		fprintf(stderr, "cannot open /dev/uniwill-ec: %s\n", strerror(errno));
		return 1;
	}
	c.ec_ready = 1;
	ap_ensure();
	bluez_adapter_find(&c);

	sd_event_default(&c.event);
	sd_bus_default_system(&c.bus);
	/* A stuck NetworkManager or bluetoothd must not freeze the service:
	 * all synchronous calls inherit this timeout. */
	sd_bus_set_method_call_timeout(c.bus, 2 * USEC_PER_SEC);
	sd_bus_attach_event(c.bus, c.event, SD_EVENT_PRIORITY_NORMAL);

	r = sd_bus_add_object_vtable(c.bus, NULL, OBJ_PATH, IFACE, ectl_vtable, &c);
	if (r < 0) {
		fprintf(stderr, "add_object_vtable: %s\n", strerror(-r));
		return 1;
	}

	external_state_sync(&c);
	if (state_read(&c, &c.st) < 0) {
		fprintf(stderr, "initial EC read failed\n");
		return 1;
	}
	/* Firmware resets these on power-on (the battery tier and the touchpad
	 * toggle go back to their defaults, the performance tier to the BIOS
	 * "normal" byte), so replay the user's choice once the EC gate is up;
	 * write only when the EC value actually differs. */
	{
		int saved = mode_load();

		if (saved >= 0 && saved != c.st.mode &&
		    set_mode(&c, saved) == 0)
			c.st.mode = saved;
		saved = touchpad_load();
		if (saved >= 0 && !!saved != c.st.touchpad_key &&
		    set_touchpad_key(&c, saved) == 0)
			c.st.touchpad_key = saved;
		saved = bmode_load();
		if (saved >= 0 && saved != c.st.bmode &&
		    set_bmode(&c, saved) == 0)
			c.st.bmode = saved;
	}

	kblight_init(&c.kb, c.event);
	/* after init: it memsets the struct, so the callback has to be set last */
	c.kb.notify = kb_notify;
	c.kb.user = &c;
	kblight_load(&c.kb);

	r = sd_bus_request_name(c.bus, BUS_NAME, 0);
	if (r < 0) {
		fprintf(stderr, "request_name: %s\n", strerror(-r));
		return 1;
	}

	add_matches(&c);

	c.acpi_fd = acpi_genl_open();
	if (c.acpi_fd >= 0) {
		c.acpi_ok = 1;
		sd_event_add_io(c.event, &c.acpi_src, c.acpi_fd, EPOLLIN, on_acpi_fd, &c);
	}
	else
		fprintf(stderr, "ACPI netlink unavailable (%s); the hardware mode key "
			"will not be noticed until the next refresh\n", strerror(-c.acpi_fd));

	c.udev = udev_new();
	if (c.udev) {
		c.udev_mon = udev_monitor_new_from_netlink(c.udev, "udev");
		if (c.udev_mon) {
			udev_monitor_filter_add_match_subsystem_devtype(c.udev_mon, "usb", NULL);
			udev_monitor_filter_add_match_subsystem_devtype(c.udev_mon, "video4linux", NULL);
			udev_monitor_enable_receiving(c.udev_mon);
			sd_event_add_io(c.event, &c.udev_src,
					udev_monitor_get_fd(c.udev_mon), EPOLLIN, on_udev_fd, &c);
		}
	}

	sd_event_add_time(c.event, &c.refresh_src, CLOCK_MONOTONIC, 0, 0, on_refresh_timer, &c);
	sd_event_source_set_enabled(c.refresh_src, SD_EVENT_OFF);
	/* the light engine applied its saved state during kblight_load(), which
	 * runs after the initial state_read(): read the EC once more so the
	 * properties match what is actually on the keyboard */
	arm_refresh(&c, 500000);

	sd_event_add_time(c.event, &c.sample_src, CLOCK_MONOTONIC,
			  mono_now() + 2 * USEC_PER_SEC, 2 * USEC_PER_SEC,
			  on_sample_timer, &c);
	sd_event_source_set_enabled(c.sample_src, SD_EVENT_OFF);

	sd_event_add_time(c.event, &c.pl_settle_src, CLOCK_MONOTONIC, 0, 0,
			  on_pl_settle, &c);
	sd_event_source_set_enabled(c.pl_settle_src, SD_EVENT_OFF);

	sd_event_add_time(c.event, &c.watchdog_src, CLOCK_MONOTONIC,
			  mono_now() + 10 * USEC_PER_SEC, 10 * USEC_PER_SEC,
			  on_watchdog, &c);
	sd_event_source_set_enabled(c.watchdog_src, SD_EVENT_ONESHOT);

	r = sd_event_add_signal(c.event, &sigterm, SIGTERM, on_signal, &c);
	if (r < 0)
		fprintf(stderr, "SIGTERM source: %s\n", strerror(-r));
	r = sd_event_add_signal(c.event, &sigint, SIGINT, on_signal, &c);
	if (r < 0)
		fprintf(stderr, "SIGINT source: %s\n", strerror(-r));

	fprintf(stderr, "mechrevo-ectl: %s, battery %s, %u/%u W, %u/%u RPM, %u/%u C\n",
		mode_to_str(c.st.mode), bmode_to_str(c.st.bmode), c.st.pl1, c.st.pl2,
		c.st.fan1, c.st.fan2, c.st.cpu_temp, c.st.gpu_temp);
	sd_notify(0, "READY=1");

	/* returns only on error: a signal path calls sd_event_exit() and returns
	 * 0 from the loop, so anything negative here means the bus or an event
	 * source died and systemd has to restart us */
	r = sd_event_loop(c.event);
	if (r < 0) {
		fprintf(stderr, "mechrevo-ectl: event loop failed: %s\n", strerror(-r));
		sd_notify(0, "STOPPING=1");
		ec_close();
		return 1;
	}

	ec_close();
	return 0;
}
