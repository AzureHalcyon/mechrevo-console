// SPDX-License-Identifier: GPL-2.0-only
/* tphid.c - touchpad "Selective Reporting" switch (HID feature report)
 *
 * The touchpad's own LED follows one HID feature report, the Digitizer
 * Surface/Button Switch pair of the Windows precision-touchpad spec.  Bit 0
 * of that report disables the pad in firmware and lights the LED; setting it
 * back enables the pad and clears the LED.  GNOME's send-events only stops
 * delivering events in libinput, so the firmware has to be told separately.
 *
 * The report is located by walking the HID report descriptor from sysfs:
 * report ids are firmware specific, so only the usages (page 0x0D, Surface
 * Switch 0x57 / Button Switch 0x58) are assumed.  Machines without the pair
 * return -ENODEV and keep the GNOME-only behaviour.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/hidraw.h>

#include "tphid.h"

#define DIGITIZER_PAGE		0x0D
#define USAGE_SURFACE_SWITCH	0x57
#define USAGE_BUTTON_SWITCH	0x58
#define MAX_REPORTS		16

struct report {
	unsigned id;
	unsigned bits;
	bool switch_pair;
};

static struct report reports[MAX_REPORTS];
static int nreports;

static struct report *report_for(unsigned id)
{
	for (int i = 0; i < nreports; i++)
		if (reports[i].id == id)
			return &reports[i];
	if (nreports == MAX_REPORTS)
		return NULL;
	reports[nreports] = (struct report){ .id = id };
	return &reports[nreports++];
}

static void parse_descriptor(const unsigned char *d, size_t n)
{
	unsigned page = 0, rsize = 0, rcount = 0, id = 0;
	struct { unsigned page, usage; } locals[16];
	int nlocals = 0;
	size_t i = 0;

	nreports = 0;
	while (i < n) {
		unsigned char b = d[i++], size, tag;
		unsigned value = 0;

		if (b == 0xFE) {	/* long item: skip */
			if (i + 1 >= n)
				break;
			size = d[i];
			i += 2 + size;
			continue;
		}
		size = b & 0x03;
		if (size == 3)
			size = 4;
		tag = (b >> 4) & 0x0F;
		if (i + size > n)
			break;
		for (unsigned k = 0; k < size; k++)
			value |= (unsigned)d[i + k] << (8 * k);
		i += size;

		switch ((b >> 2) & 0x03) {
		case 1:		/* global */
			switch (tag) {
			case 0x0: page = value; break;
			case 0x7: rsize = value; break;
			case 0x8: id = value; break;
			case 0x9: rcount = value; break;
			}
			break;
		case 2:		/* local */
			if (tag == 0x0 && nlocals < 16) {
				locals[nlocals].page = size == 4 ? (value >> 16) : page;
				locals[nlocals].usage = value & (size == 4 ? 0xFFFF : 0xFFFFFFFF);
				nlocals++;
			}
			break;
		default:	/* main */
			if (tag == 0x0B) {	/* Feature */
				struct report *r = report_for(id);

				if (r) {
					r->bits += rsize * rcount;
					for (int k = 0; k < nlocals; k++)
						if (locals[k].page == DIGITIZER_PAGE &&
						    (locals[k].usage == USAGE_SURFACE_SWITCH ||
						     locals[k].usage == USAGE_BUTTON_SWITCH))
							r->switch_pair = true;
				}
			}
			nlocals = 0;
			rcount = 0;
			break;
		}
	}
}

static int find_node(char *path, size_t len)
{
	DIR *dir;
	struct dirent *de;

	dir = opendir("/sys/class/hidraw");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		char uevent[PATH_MAX], line[256];
		FILE *f;
		int match = 0;

		if (strncmp(de->d_name, "hidraw", 6))
			continue;
		snprintf(uevent, sizeof(uevent),
			 "/sys/class/hidraw/%s/device/uevent", de->d_name);
		f = fopen(uevent, "re");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			if (!strncmp(line, "HID_NAME=", 9) &&
			    strstr(line + 9, "UNIW0001")) {
				match = 1;
				break;
			}
		}
		fclose(f);
		if (!match)
			continue;
		snprintf(path, len, "/dev/%s", de->d_name);
		closedir(dir);
		return 0;
	}
	closedir(dir);
	return -1;
}

static int switch_report(int *rid, int *nbytes)
{
	char node[PATH_MAX], sys[PATH_MAX];
	const char *base;
	unsigned char desc[4096];
	int fd;
	ssize_t n;

	if (find_node(node, sizeof(node)) < 0)
		return -ENODEV;
	base = strrchr(node, '/');
	if (!base)
		return -ENODEV;
	snprintf(sys, sizeof(sys),
		 "/sys/class/hidraw/%s/device/report_descriptor", base + 1);
	fd = open(sys, O_RDONLY);
	if (fd < 0)
		return -ENODEV;
	n = read(fd, desc, sizeof(desc));
	close(fd);
	if (n <= 0)
		return -EIO;

	parse_descriptor(desc, (size_t)n);
	for (int i = 0; i < nreports; i++) {
		if (!reports[i].switch_pair || !reports[i].bits)
			continue;
		*rid = (int)reports[i].id;
		*nbytes = (int)((reports[i].bits + 7) / 8 + 1);
		return 0;
	}
	return -ENODEV;
}

static int open_node(void)
{
	char path[PATH_MAX];
	int fd;

	if (find_node(path, sizeof(path)) < 0)
		return -ENODEV;
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -errno;
	return fd;
}

int tphid_set(int off)
{
	unsigned char buf[8] = {0};
	int fd, rid, nbytes, r;

	r = switch_report(&rid, &nbytes);
	if (r < 0)
		return r;
	buf[0] = (unsigned char)rid;
	buf[1] = off ? 0x00 : 0x03;	/* both switches: pad off / pad on */
	fd = open_node();
	if (fd < 0)
		return fd;
	r = ioctl(fd, HIDIOCSFEATURE(nbytes), buf);
	if (r < 0)
		r = -errno;
	close(fd);
	return r < 0 ? r : 0;
}

int tphid_get(int *off)
{
	unsigned char buf[8] = {0};
	int fd, rid, nbytes, r;

	r = switch_report(&rid, &nbytes);
	if (r < 0)
		return r;
	buf[0] = (unsigned char)rid;
	fd = open_node();
	if (fd < 0)
		return fd;
	r = ioctl(fd, HIDIOCGFEATURE(nbytes), buf);
	if (r < 0)
		r = -errno;
	close(fd);
	if (r < 0)
		return r;
	/* bit0: 0 = pad off (LED on), 1 = pad on (LED off) */
	*off = !(buf[1] & 0x01);
	return 0;
}
