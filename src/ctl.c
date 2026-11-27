// SPDX-License-Identifier: GPL-2.0-only
/* mechrevo-ctl - command line client for mechrevo-ectl */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#define BUS_NAME	"io.github.azurehalcyon.Mechrevo"
#define OBJ_PATH	"/io/github/azurehalcyon/Mechrevo"
#define IFACE		"io.github.azurehalcyon.Mechrevo.Ectl"
#define USEC_PER_SEC	1000000ULL

static const struct prop_info {
	const char *name;
	char type;		/* D-Bus signature character */
	int writable;
} props[] = {
	{ "Mode",			's', 1 },
	{ "TurboBoost",			'b', 1 },
	{ "BatteryMode",		's', 1 },
	{ "TouchpadKey",		'b', 1 },
	{ "FnLock",			'b', 1 },
	{ "UsbCharge",			'b', 1 },
	{ "WinKeyLock",			'b', 1 },
	{ "Wifi",			'b', 1 },
	{ "Bluetooth",			'b', 1 },
	{ "Camera",			'b', 1 },
	{ "Osd",			'b', 1 },
	{ "KeyboardLevel",		'u', 1 },
	{ "KeyboardPower",		'b', 1 },
	{ "KeyboardEffect",		'u', 1 },
	{ "KeyboardColor",		'u', 1 },
	{ "KeyboardRgb",		'R', 1 },
	{ "KeyboardBreathing",		'u', 1 },
	{ "KeyboardManual",		's', 1 },
	{ "IdleTimerMinutes",		'u', 1 },
	{ "IdleSeconds",		'u', 0 },
	{ "Fan1",			'u', 0 },
	{ "Fan2",			'u', 0 },
	{ "Pl1",			'u', 0 },
	{ "Pl2",			'u', 0 },
	{ "Pwm1",			'u', 0 },
	{ "Pwm2",			'u', 0 },
	{ "CpuTemp",			'u', 0 },
	{ "GpuTemp",			'u', 0 },
	{ "BatteryCapacity",		'u', 0 },
	{ "BatteryCycles",		'u', 0 },
	{ "BatteryVoltageUv",		't', 0 },
	{ "BatteryPowerUw",		't', 0 },
	{ "BatteryState",		's', 0 },
	{ "Sampling",			'b', 0 },
	{ "AcpiEvents",			'u', 0 },
	{ "AcpiAvailable",		'b', 0 },
	{ "Stale",			'b', 0 },
	{ "EcErrors",			'u', 0 },
	{ "LastOsd",			'u', 0 },
};

static const struct prop_info *prop_find(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(props) / sizeof(props[0]); i++)
		if (!strcmp(props[i].name, name))
			return &props[i];
	return NULL;
}

static int print_value(sd_bus *bus, const char *name, char type)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	const char *s;
	uint64_t t;
	uint32_t u;
	int b, r;

	r = sd_bus_call_method(bus, BUS_NAME, OBJ_PATH,
			       "org.freedesktop.DBus.Properties", "Get",
			       &error, &m, "ss", IFACE, name);
	if (r < 0) {
		fprintf(stderr, "Get %s: %s\n", name, error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return r;
	}

	r = sd_bus_message_enter_container(m, 'v', NULL);
	if (r < 0)
		goto out;

	switch (type) {
	case 's':
		r = sd_bus_message_read(m, "s", &s);
		if (r >= 0)
			printf("%s", s);
		break;
	case 'b':
		r = sd_bus_message_read(m, "b", &b);
		if (r >= 0)
			printf("%s", b ? "true" : "false");
		break;
	case 'u':
		r = sd_bus_message_read(m, "u", &u);
		if (r >= 0)
			printf("%u", u);
		break;
	case 't':
		r = sd_bus_message_read(m, "t", &t);
		if (r >= 0)
			printf("%llu", (unsigned long long)t);
		break;
	case 'R': {
		uint32_t cr, cg, cb;

		r = sd_bus_message_read(m, "(uuu)", &cr, &cg, &cb);
		if (r >= 0)
			printf("%u,%u,%u", cr, cg, cb);
		break;
	}
	default:
		r = -ENOTSUP;
		break;
	}

	sd_bus_message_exit_container(m);
out:
	if (r < 0)
		fprintf(stderr, "Get %s: %s\n", name, strerror(-r));
	sd_bus_message_unref(m);
	return r;
}

static int cmd_status(sd_bus *bus)
{
	size_t i;
	int failed = 0;

	for (i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		printf("%-18s ", props[i].name);
		if (print_value(bus, props[i].name, props[i].type) < 0) {
			printf("?");
			failed++;
		}
		putchar('\n');
	}
	/* scripts need to tell "service is down" from "all good" */
	return failed == (int)(sizeof(props) / sizeof(props[0])) ? 1 : 0;
}

static int cmd_get(sd_bus *bus, const char *name)
{
	const struct prop_info *p = prop_find(name);

	if (!p) {
		fprintf(stderr, "unknown property: %s\n", name);
		return 1;
	}
	if (print_value(bus, p->name, p->type) < 0)
		return 1;
	putchar('\n');
	return 0;
}

static int cmd_set(sd_bus *bus, const char *name, const char *value)
{
	const struct prop_info *p;
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int r;

	p = prop_find(name);
	if (!p) {
		fprintf(stderr, "unknown property: %s\n", name);
		return 1;
	}
	if (!p->writable) {
		fprintf(stderr, "%s is read-only\n", name);
		return 1;
	}

	switch (p->type) {
	case 's':
		r = sd_bus_set_property(bus, BUS_NAME, OBJ_PATH, IFACE, name,
					&error, "s", value);
		break;
	case 'b': {
		int b = !strcmp(value, "true") || !strcmp(value, "yes") ||
			!strcmp(value, "on") || !strcmp(value, "1");

		if (strcmp(value, "true") && strcmp(value, "false") && strcmp(value, "yes") &&
		    strcmp(value, "no") && strcmp(value, "on") && strcmp(value, "off") &&
		    strcmp(value, "1") && strcmp(value, "0")) {
			fprintf(stderr, "%s expects a boolean\n", name);
			return 1;
		}
		r = sd_bus_set_property(bus, BUS_NAME, OBJ_PATH, IFACE, name,
					&error, "b", b);
		break;
	}
	case 'u': {
		char *end = NULL;
		unsigned long u;

		errno = 0;
		u = strtoul(value, &end, 0);
		if (errno || end == value || *end || u > UINT32_MAX) {
			fprintf(stderr, "%s expects an unsigned integer, got '%s'\n",
				name, value);
			return 1;
		}
		r = sd_bus_set_property(bus, BUS_NAME, OBJ_PATH, IFACE, name,
					&error, "u", (uint32_t)u);
		break;
	}
	case 'R': {
		unsigned int cr, cg, cb;
		char tail = 0;

		if (sscanf(value, "%u,%u,%u%c", &cr, &cg, &cb, &tail) != 3 ||
		    cr > 255 || cg > 255 || cb > 255) {
			fprintf(stderr, "%s expects r,g,b (0..255 each)\n", name);
			return 1;
		}
		r = sd_bus_set_property(bus, BUS_NAME, OBJ_PATH, IFACE, name,
					&error, "(uuu)", cr, cg, cb);
		break;
	}
	default:
		fprintf(stderr, "%s is not settable from here\n", name);
		return 1;
	}

	if (r < 0) {
		fprintf(stderr, "Set %s: %s\n", name, error.message ?: strerror(-r));
		sd_bus_error_free(&error);
		return 1;
	}
	return 0;
}

static int on_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	sd_bus *bus = userdata;
	struct timespec ts;
	struct tm tm;
	char when[16];
	const char *iface;
	uint64_t now = 0;

	(void)ret_error;

	sd_bus_message_read(m, "s", &iface);
	sd_bus_message_enter_container(m, 'a', "{sv}");

	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	snprintf(when, sizeof(when), "%02d:%02d:%02d.%03d",
		 tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(ts.tv_nsec / 1000000));

	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *name;
		const struct prop_info *p;

		sd_bus_message_read(m, "s", &name);
		p = prop_find(name);
		printf("%s  %-18s = ", when, name);
		if (p && print_value(bus, name, p->type) < 0)
			printf("?");
		putchar('\n');
		fflush(stdout);

		if (sd_bus_message_skip(m, "v") < 0)
			break;
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);

	(void)now;
	return 0;
}

static int cmd_watch(sd_bus *bus, sd_event *event)
{
	int r;

	r = sd_bus_add_match(bus, NULL,
			     "type='signal',sender='" BUS_NAME "',"
			     "interface='org.freedesktop.DBus.Properties',"
			     "member='PropertiesChanged'",
			     on_changed, bus);
	if (r < 0) {
		fprintf(stderr, "add_match: %s\n", strerror(-r));
		return 1;
	}

	sd_bus_attach_event(bus, event, SD_EVENT_PRIORITY_NORMAL);
	printf("watching %s\n", IFACE);
	fflush(stdout);
	sd_event_loop(event);
	return 0;
}

int main(int argc, char *argv[])
{
	sd_bus *bus = NULL;
	sd_event *event = NULL;
	int r;

	r = sd_bus_open_system(&bus);
	if (r < 0) {
		fprintf(stderr, "cannot connect to the system bus: %s\n", strerror(-r));
		return 1;
	}
	/* sd-bus defaults to 25 s per call: 32 of them would hang status for
	 * minutes if the service (and the EC) stops answering */
	sd_bus_set_method_call_timeout(bus, 3 * USEC_PER_SEC);

	if (argc < 2) {
		fprintf(stderr,
			"usage: mechrevo-ctl status\n"
			"       mechrevo-ctl get <Property>\n"
			"       mechrevo-ctl set <Property> <Value>\n"
			"       mechrevo-ctl watch\n");
		return 1;
	}

	if (!strcmp(argv[1], "status"))
		r = cmd_status(bus);
	else if (!strcmp(argv[1], "get") && argc == 3)
		r = cmd_get(bus, argv[2]);
	else if (!strcmp(argv[1], "set") && argc == 4)
		r = cmd_set(bus, argv[2], argv[3]);
	else if (!strcmp(argv[1], "watch")) {
		sd_event_default(&event);
		r = cmd_watch(bus, event);
	} else {
		fprintf(stderr, "bad arguments, try: mechrevo-ctl status\n");
		r = 1;
	}

	sd_bus_flush_close_unref(bus);
	return r;
}
