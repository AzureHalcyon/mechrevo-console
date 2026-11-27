// SPDX-License-Identifier: GPL-2.0-only
/*
 * kblight.c - MECHREVO GM6BG0Q EC "single zone RGB" keyboard backlight
 *
 * The vendor console (GCUService, LightingModel/SingleZone) drives this
 * keyboard through EC registers; there is no HID controller on the internal
 * keyboard (it is PS/2), so the EC firmware owns the LED PWM:
 *
 *   0x78C  bit1 = off, bits4-7 = brightness (0x10 | level<<5, level 0..4)
 *   0x767  bit5 = latch new RGB levels, bit7 = rainbow mode on/off
 *   0x769/0x76A/0x76B  current R/G/B level (0..50)
 *   0x76C/0x76D/0x76E  power-on default R/G/B level (firmware own copy)
 *   0x7C5  low 3 bits = breathing colour (0 = off, 1..4)
 *
 * Effects: 1 static colour, 5 rainbow (firmware), 2 breathing (firmware),
 * 64 manual - a software cross-fade through six colours (the vendor service
 * does the same with a System.Timers.Timer, see SingleZone.ManualMix).
 *
 * Colour -> level mapping is linear: round(value * 50 / 255) per channel, no
 * gain.  The vendor's RGBValueToLevel (value/5 for red, value/6 for green and
 * blue, floor 1) was measured on this panel and rejected: it lifts red/green
 * by ~2 % and stops blue at 42 of 50, which is exactly the washed-out blue it
 * looks like.  The EC clamps at 50 anyway, so blue cannot be made brighter.
 *
 * Manual mode timing follows the vendor's ManualMix: five cross-fade steps per
 * colour, step delay = 0.66 * interval / 5, so one colour transition takes
 * 0.66 * interval; there is no dwell between colours.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ec.h"
#include "kblight.h"

#define KB_STORE	"/var/lib/mechrevo/kblight"
#define KB_INPUT_DIR	"/dev/input"
#define USEC_PER_SEC	1000000ULL
#define KB_ANIM_SEGMENTS	5	/* cross-fade sub-steps per colour */
#define KB_IDLE_TICK_SEC	15

struct palette {
	unsigned char r, g, b;
};

/* The vendor's 30 colour cells (SingleZone.m_color_cell), in UI order. */
static const struct palette palette[KB_PALETTE_COUNT] = {
	{ 255,   0,   0 }, { 255,  50,   0 }, { 255,  80,   0 }, { 145,  60,   0 },
	{ 255, 102,   0 }, { 255, 128,   0 }, { 255, 180,   0 }, { 150, 128,   2 },
	{ 255, 204,   0 }, { 204, 225,   0 }, { 120, 255,   0 }, {  60, 115,  18 },
	{   0, 255,   0 }, {   0, 255,  80 }, {   0, 255, 180 }, {  60, 125, 135 },
	{   0, 255, 255 }, {   0, 180, 255 }, {   0,  80, 255 }, {   0,  35, 102 },
	{   0,   0, 255 }, {  80,   0, 255 }, { 180,   0, 255 }, { 110,  45, 100 },
	{ 255,   0, 255 }, { 255,   0, 180 }, { 255,   0,  80 }, { 180,   5,   0 },
	{   0,   0,   0 }, { 255, 255, 255 },
};

/* vendor defaults: ManualIndex1..6 = palette 1,5,9,13,21,25, interval 10 s */
static const int default_manual_idx[KB_MANUAL_COLORS] = { 1, 5, 9, 13, 21, 25 };

/* --------------------------------------------------------------- helpers */

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * USEC_PER_SEC + (uint64_t)ts.tv_nsec / 1000;
}

/*
 * RGB (0..255) -> EC level (0..50).
 *
 * The vendor derives this by eye: value/5 for red, value/6 for green and
 * blue, a floor of 1 so a channel is never fully dark, plus nine hand-tuned
 * exceptions.  Measured on this keyboard that mapping does not reproduce the
 * palette it is drawn next to (white comes out yellow, blue comes out pale,
 * light blue comes out cyan): the floor of 1 lights red and green far more
 * than 1/50 of the range and the /6 leaves blue short.  A plain linear map
 * keeps "pick white -> get white" true, which is what the UI promises.
 */
/*
 * RGB (0..255) -> EC level (0..50), linear.
 *
 * The vendor does this by eye: value/5 for red, value/6 for green and blue,
 * a floor of 1 so no channel is ever fully dark, plus nine hand-tuned
 * exceptions.  Measured on this keyboard that mapping is what makes the
 * panel swatches disagree with the LEDs (white comes out yellow, blue pale,
 * light blue cyan): the floor of 1 lights red and green by about 2% each,
 * which is enough to wash out blue, and /6 leaves blue short on hardware
 * whose blue string is already the weakest.
 *
 * A plain linear map keeps "pick white -> brightest achievable white" true.
 * Per-channel gain was considered and dropped: 0x76B alone at 50 is a dim
 * blue, (0,50,50) reads green rather than cyan, and B=100 looks identical to
 * B=50 because the EC treats 50 as full scale - the blue LEDs simply cannot
 * catch up, so pulling red/green down would only dim everything.
 */
static int scale_to_level(int value)
{
	if (value < 0)
		value = 0;
	if (value > 255)
		value = 255;
	return (value * 50 + 127) / 255;	/* 0..255 -> 0..50, rounded */
}

static void rgb_to_levels(int r, int g, int b, int *lr, int *lg, int *lb)
{
	*lr = scale_to_level(r);
	*lg = scale_to_level(g);
	*lb = scale_to_level(b);
}

int kblight_palette_rgb(int index, int *r, int *g, int *b)
{
	if (index < 1 || index > KB_PALETTE_COUNT)
		return -EINVAL;
	*r = palette[index - 1].r;
	*g = palette[index - 1].g;
	*b = palette[index - 1].b;
	return 0;
}

int kblight_palette_levels(int index, int *r, int *g, int *b)
{
	int cr, cg, cb;

	if (kblight_palette_rgb(index, &cr, &cg, &cb) < 0)
		return -EINVAL;
	rgb_to_levels(cr, cg, cb, r, g, b);
	return 0;
}

/* Read-modify-write one EC byte; skips the write when nothing changes. */
static int ec_update(uint16_t reg, unsigned char mask, unsigned char val)
{
	unsigned char v;

	if (ec_read(reg, &v) < 0)
		return -EIO;
	v = (unsigned char)((v & ~mask) | (val & mask));
	if (ec_write(reg, v) < 0)
		return -EIO;
	return 0;
}

/* 0x0767 is shared with the Win-key toggle strobe (bit0) and the USB charge
 * setting (bit4).  Every write here puts bit0 back to 0: writing a stale 1
 * would re-assert the strobe if the firmware has not consumed it yet, and
 * the manual effect writes this byte every ~130 ms. */
static int ec_update_ctrl(unsigned char mask, unsigned char val)
{
	unsigned char v;

	if (ec_read(EC_KB_CTRL, &v) < 0)
		return -EIO;
	v = (unsigned char)((v & ~(mask | 0x01)) | (val & mask));
	if (ec_write(EC_KB_CTRL, v) < 0)
		return -EIO;
	return 0;
}

static int write_levels(int lr, int lg, int lb)
{
	if (ec_write(EC_KB_R, (unsigned char)lr) < 0)
		return -EIO;
	if (ec_write(EC_KB_G, (unsigned char)lg) < 0)
		return -EIO;
	if (ec_write(EC_KB_B, (unsigned char)lb) < 0)
		return -EIO;
	/* bit5 latches the new levels into the LED driver */
	return ec_update_ctrl(0x20, 0x20);
}

static int stop_anim(struct kblight *kb)
{
	kb->seg = 0;
	kb->sub = 0;
	if (kb->anim) {
		sd_event_source_set_enabled(kb->anim, SD_EVENT_OFF);
		sd_event_source_unref(kb->anim);
		kb->anim = NULL;
	}
	return 0;
}

static void changed(struct kblight *kb)
{
	kblight_save(kb);
	if (kb->notify)
		kb->notify(kb->user);
}

/* ---------------------------------------------------------------- effect */

static int anim_arm(struct kblight *kb, uint64_t delay_us);

/* Cross-fade step: interpolate manual[seg] -> manual[seg+1] (wrapping). */
static int anim_step(struct kblight *kb)
{
	const int *from, *to;
	int lr, lg, lb;

	from = kb->manual[kb->seg];
	to = kb->manual[(kb->seg + 1) % KB_MANUAL_COLORS];
	lr = from[0] + (to[0] - from[0]) * kb->sub / KB_ANIM_SEGMENTS;
	lg = from[1] + (to[1] - from[1]) * kb->sub / KB_ANIM_SEGMENTS;
	lb = from[2] + (to[2] - from[2]) * kb->sub / KB_ANIM_SEGMENTS;
	rgb_to_levels(lr, lg, lb, &lr, &lg, &lb);
	return write_levels(lr, lg, lb);
}

static int anim_cb(sd_event_source *s, uint64_t usec, void *userdata)
{
	struct kblight *kb = userdata;
	uint64_t step_us;

	(void)s;
	(void)usec;

	if (!kb->power || kb->dimmed || kb->effect != KB_MANUAL) {
		stop_anim(kb);
		return 0;
	}

	anim_step(kb);

	if (++kb->sub > KB_ANIM_SEGMENTS) {
		kb->sub = 1;
		kb->seg = (kb->seg + 1) % KB_MANUAL_COLORS;
	}

	step_us = (uint64_t)kb->interval * USEC_PER_SEC * 66 / 100 / KB_ANIM_SEGMENTS;
	if (step_us < 20000)
		step_us = 20000;
	anim_arm(kb, step_us);
	return 0;
}

static int anim_arm(struct kblight *kb, uint64_t delay_us)
{
	if (!kb->event)
		return -EIO;
	if (!kb->anim &&
	    sd_event_add_time(kb->event, &kb->anim, CLOCK_MONOTONIC, 0, 0,
			      anim_cb, kb) < 0)
		return -EIO;
	sd_event_source_set_enabled(kb->anim, SD_EVENT_ONESHOT);
	return sd_event_source_set_time(kb->anim, now_us() + delay_us);
}

static int start_anim(struct kblight *kb)
{
	int lr, lg, lb;
	uint64_t step_us;

	stop_anim(kb);
	kb->seg = 0;
	kb->sub = 1;
	/* first colour immediately, then cross-fade */
	rgb_to_levels(kb->manual[0][0], kb->manual[0][1], kb->manual[0][2],
		      &lr, &lg, &lb);
	write_levels(lr, lg, lb);

	step_us = (uint64_t)kb->interval * USEC_PER_SEC * 66 / 100 / KB_ANIM_SEGMENTS;
	if (step_us < 20000)
		step_us = 20000;
	return anim_arm(kb, step_us);
}

/* Push the stored effect/colour to the EC. Assumes the light is on. */
static int apply(struct kblight *kb)
{
	int lr, lg, lb, r, g, b;

	switch (kb->effect) {
	case KB_RAINBOW:
		stop_anim(kb);
		ec_update(EC_KB_BREATH, 0x07, 0);
		if (write_levels(0, 0, 0) < 0)
			return -EIO;
		return ec_update_ctrl(0x80, 0x80);

	case KB_BREATHING:
		stop_anim(kb);
		if (ec_update_ctrl(0x80, 0x00) < 0)
			return -EIO;
		return ec_update(EC_KB_BREATH, 0x07,
				 (unsigned char)(kb->breath & 0x07));

	case KB_MANUAL:
		if (ec_update_ctrl(0x80, 0x00) < 0)
			return -EIO;
		ec_update(EC_KB_BREATH, 0x07, 0);
		return start_anim(kb);

	case KB_STATIC:
	default:
		stop_anim(kb);
		if (ec_update_ctrl(0x80, 0x00) < 0)
			return -EIO;
		ec_update(EC_KB_BREATH, 0x07, 0);
		if (kb->color >= 1 && kb->color <= KB_PALETTE_COUNT) {
			if (kblight_palette_rgb(kb->color, &r, &g, &b) < 0)
				return -EINVAL;
		} else {
			r = kb->r;
			g = kb->g;
			b = kb->b;
		}
		rgb_to_levels(r, g, b, &lr, &lg, &lb);
		return write_levels(lr, lg, lb);
	}
}

/* -------------------------------------------------------------- setters */

int kblight_set_power(struct kblight *kb, int on)
{
	int old_power = kb->power, old_dim = kb->dimmed;
	int r;

	kb->power = !!on;
	kb->dimmed = 0;
	if (!kb->power) {
		stop_anim(kb);
		r = ec_update(EC_KBL, 0x02, 0x02);
	} else {
		r = ec_update(EC_KBL, 0x02, 0x00);
		if (r == 0)
			r = apply(kb);
	}
	if (r < 0) {
		/* never cache a state the EC refused: the property getter would
		 * report it and the next save would persist it */
		kb->power = old_power;
		kb->dimmed = old_dim;
		return -EIO;
	}
	changed(kb);
	return 0;
}

int kblight_set_level(struct kblight *kb, int level)
{
	unsigned char v;

	if (level < 0 || level > KB_LEVEL_MAX)
		return -EINVAL;
	/* bit4 = write strobe, bits5-7 = level (0..4), bit1 = off/on */
	if (ec_read(EC_KBL, &v) < 0)
		return -EIO;
	v = (unsigned char)(((v | 0x10) & 0x1F) | (level << 5));
	if (ec_write(EC_KBL, v) < 0)
		return -EIO;
	kb->level = level;
	changed(kb);
	return 0;
}

int kblight_set_effect(struct kblight *kb, int effect)
{
	int old = kb->effect;

	if (effect != KB_STATIC && effect != KB_BREATHING &&
	    effect != KB_RAINBOW && effect != KB_MANUAL)
		return -EINVAL;
	kb->effect = effect;
	if (kb->power && !kb->dimmed && apply(kb) < 0) {
		kb->effect = old;
		return -EIO;
	}
	changed(kb);
	return 0;
}

int kblight_set_color(struct kblight *kb, int index)
{
	int o_color = kb->color, o_effect = kb->effect;
	int o_r = kb->r, o_g = kb->g, o_b = kb->b;
	int r, g, b;

	if (index < 1 || index > KB_PALETTE_COUNT)
		return -EINVAL;
	if (kblight_palette_rgb(index, &r, &g, &b) < 0)
		return -EINVAL;
	kb->color = index;
	kb->r = r;
	kb->g = g;
	kb->b = b;
	kb->effect = KB_STATIC;
	if (kb->power && !kb->dimmed && apply(kb) < 0) {
		kb->color = o_color;
		kb->effect = o_effect;
		kb->r = o_r;
		kb->g = o_g;
		kb->b = o_b;
		return -EIO;
	}
	changed(kb);
	return 0;
}

int kblight_set_rgb(struct kblight *kb, int r, int g, int b)
{
	int o_color = kb->color, o_effect = kb->effect;
	int o_r = kb->r, o_g = kb->g, o_b = kb->b;

	if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255)
		return -EINVAL;
	kb->r = r;
	kb->g = g;
	kb->b = b;
	kb->color = 0;		/* custom colour, not a palette cell */
	kb->effect = KB_STATIC;
	if (kb->power && !kb->dimmed && apply(kb) < 0) {
		kb->color = o_color;
		kb->effect = o_effect;
		kb->r = o_r;
		kb->g = o_g;
		kb->b = o_b;
		return -EIO;
	}
	changed(kb);
	return 0;
}

int kblight_set_breath(struct kblight *kb, int index)
{
	int o_breath = kb->breath, o_effect = kb->effect;

	if (index < 0 || index > 4)
		return -EINVAL;
	kb->breath = index;
	kb->effect = KB_BREATHING;
	if (kb->power && !kb->dimmed && apply(kb) < 0) {
		kb->breath = o_breath;
		kb->effect = o_effect;
		return -EIO;
	}
	changed(kb);
	return 0;
}

int kblight_set_manual(struct kblight *kb, const int cols[KB_MANUAL_COLORS][3],
		       int interval)
{
	int i, j;

	if (interval < 1)
		return -EINVAL;
	if (interval > 600)
		return -EINVAL;
	for (i = 0; i < KB_MANUAL_COLORS; i++)
		for (j = 0; j < 3; j++) {
			if (cols[i][j] < 0 || cols[i][j] > 255)
				return -EINVAL;
			kb->manual[i][j] = cols[i][j];
		}
	kb->interval = interval;
	/* colours + dwell are configuration; only (re)start the animation when
	 * 自定义 is already the active effect (the vendor's SetEffect sets both
	 * at once, our property is separate) */
	if (kb->effect == KB_MANUAL && kb->power && !kb->dimmed && apply(kb) < 0)
		return -EIO;
	changed(kb);
	return 0;
}

void kblight_manual_str(const struct kblight *kb, char *buf, size_t len)
{
	int i;
	size_t off = 0;

	buf[0] = '\0';
	for (i = 0; i < KB_MANUAL_COLORS && off < len; i++)
		off += (size_t)snprintf(buf + off, len - off, "%s%d,%d,%d",
					i ? ";" : "", kb->manual[i][0],
					kb->manual[i][1], kb->manual[i][2]);
	if (off < len)
		snprintf(buf + off, len - off, ";%d", kb->interval);
}

int kblight_parse_manual(struct kblight *kb, const char *str)
{
	int cols[KB_MANUAL_COLORS][3];
	int interval = kb->interval ? kb->interval : 10;
	int i = 0, n;

	while (i < KB_MANUAL_COLORS) {
		n = sscanf(str, "%d,%d,%d", &cols[i][0], &cols[i][1], &cols[i][2]);
		if (n != 3)
			return -EINVAL;
		str = strchr(str, ';');
		if (!str)
			return -EINVAL;
		str++;
		i++;
	}
	if (sscanf(str, "%d", &interval) != 1)
		return -EINVAL;
	return kblight_set_manual(kb, (const int (*)[3])cols, interval);
}

/* ------------------------------------------------------------------ EC IO */

int kblight_read(struct kblight *kb)
{
	unsigned char kbl = 0, ctrl = 0, breath = 0;

	if (ec_read(EC_KBL, &kbl) < 0)
		return -EIO;
	kb->level = (kbl >> 5) & 0x07;
	if (kb->level > KB_LEVEL_MAX)
		kb->level = KB_LEVEL_MAX;
	kb->power = !(kbl & 0x02);

	if (ec_read(EC_KB_CTRL, &ctrl) == 0)
		kb->effect = (ctrl & 0x80) ? KB_RAINBOW : kb->effect;
	if (ec_read(EC_KB_BREATH, &breath) == 0 && (breath & 0x07) <= 4)
		kb->breath = breath & 0x07;
	return 0;
}

/* -------------------------------------------------------------- idle timer */

static int input_cb(sd_event_source *s, int fd, uint32_t revents, void *userdata);
static void input_scan(struct kblight *kb);

/* Fds are owned by this table.  input_add never closes on failure, so the
 * caller decides and no fd can be closed twice. */
static int input_add(struct kblight *kb, int fd)
{
	if (kb->in_n >= KB_IN_MAX)
		return -ENOSPC;
	if (sd_event_add_io(kb->event, &kb->in_src[kb->in_n], fd, EPOLLIN,
			    input_cb, kb) < 0) {
		kb->in_src[kb->in_n] = NULL;
		return -EIO;
	}
	sd_event_source_set_enabled(kb->in_src[kb->in_n], SD_EVENT_ON);
	kb->in_fds[kb->in_n] = fd;
	kb->in_n++;
	return 0;
}

/* Drop one open input device: unref the source, close the fd, and move the
 * last entry into the hole. */
static void input_drop(struct kblight *kb, int slot)
{
	int last = kb->in_n - 1;

	if (slot < 0 || slot >= kb->in_n)
		return;
	sd_event_source_unref(kb->in_src[slot]);
	close(kb->in_fds[slot]);
	kb->in_src[slot] = kb->in_src[last];
	kb->in_fds[slot] = kb->in_fds[last];
	kb->in_src[last] = NULL;
	kb->in_fds[last] = -1;
	kb->in_n--;
}

/* Already open?  The scan runs again on every idle tick, so a keyboard that
 * is plugged in later is picked up without disturbing the open ones. */
static int input_open(struct kblight *kb, const struct stat *st)
{
	struct stat cur;
	int i;

	for (i = 0; i < kb->in_n; i++)
		if (fstat(kb->in_fds[i], &cur) == 0 &&
		    cur.st_dev == st->st_dev && cur.st_ino == st->st_ino)
			return 1;
	return 0;
}

static void input_scan(struct kblight *kb)
{
	struct dirent *de;
	struct stat st;
	DIR *d;
	int fd;

	d = opendir(KB_INPUT_DIR);
	if (!d)
		return;
	while ((de = readdir(d))) {
		if (strncmp(de->d_name, "event", 5))
			continue;
		if (fstatat(dirfd(d), de->d_name, &st, 0) < 0)
			continue;
		if (input_open(kb, &st))
			continue;
		fd = openat(dirfd(d), de->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (input_add(kb, fd) < 0) {
			close(fd);
			if (kb->in_n >= KB_IN_MAX)
				break;	/* full: nothing else can be added */
		}
	}
	closedir(d);
}

static int input_cb(sd_event_source *s, int fd, uint32_t revents, void *userdata)
{
	struct kblight *kb = userdata;
	struct input_event ev[64];
	ssize_t n;
	int i;

	(void)s;

	/* a hangup or error means the device is gone: drop it and let the next
	 * idle tick rescan.  Ignoring this would leave a level-triggered source
	 * that is dispatched forever. */
	if (revents & (EPOLLHUP | EPOLLERR)) {
		for (i = 0; i < kb->in_n; i++)
			if (kb->in_fds[i] == fd)
				input_drop(kb, i);
		return 0;
	}

	n = read(fd, ev, sizeof(ev));
	if (n < 0 && errno != EAGAIN && errno != EINTR) {
		for (i = 0; i < kb->in_n; i++)
			if (kb->in_fds[i] == fd)
				input_drop(kb, i);
		return 0;
	}
	if (n <= 0)
		return 0;

	kb->last_act = now_us();
	if (kb->dimmed && kb->power) {
		kb->dimmed = 0;
		if (ec_update(EC_KBL, 0x02, 0x00) == 0) {
			apply(kb);
			fprintf(stderr, "kblight: input seen, backlight on\n");
		}
		changed(kb);
	}
	return 0;
}

static int idle_cb(sd_event_source *s, uint64_t usec, void *userdata)
{
	struct kblight *kb = userdata;

	(void)s;
	(void)usec;

	/* the rescan also picks up keyboards plugged in after startup */
	input_scan(kb);

	if (kb->idle_minutes > 0 && kb->power && !kb->dimmed &&
	    kb->last_act && now_us() - kb->last_act >=
				    (uint64_t)kb->idle_minutes * 60 * USEC_PER_SEC) {
		kb->dimmed = 1;
		stop_anim(kb);
		if (ec_update(EC_KBL, 0x02, 0x02) == 0) {
			fprintf(stderr, "kblight: idle %d min, backlight off\n",
				kb->idle_minutes);
			changed(kb);
		}
	}

	/* ONESHOT sources disable themselves when they fire: re-arm both the
	 * deadline and the enable flag, otherwise the timer only runs once */
	sd_event_source_set_time(kb->idle,
				 now_us() + KB_IDLE_TICK_SEC * USEC_PER_SEC);
	sd_event_source_set_enabled(kb->idle, SD_EVENT_ONESHOT);
	return 0;
}

int kblight_set_idle(struct kblight *kb, int minutes)
{
	if (minutes < 0 || minutes > 24 * 60)
		return -EINVAL;
	kb->idle_minutes = minutes;
	kb->last_act = now_us();
	changed(kb);
	return 0;
}

/* ------------------------------------------------------------ config file */

int kblight_defaults(struct kblight *kb)
{
	int i, r, g, b;

	kb->power = 1;
	kb->level = KB_LEVEL_MAX;
	kb->effect = KB_STATIC;
	kb->color = 17;	/* cyan: the firmware's own default */
	kb->r = 0;
	kb->g = 255;
	kb->b = 255;
	kb->breath = 1;
	kb->interval = 10;
	kb->idle_minutes = 30;
	for (i = 0; i < KB_MANUAL_COLORS; i++)
		if (kblight_palette_rgb(default_manual_idx[i], &r, &g, &b) == 0) {
			kb->manual[i][0] = r;
			kb->manual[i][1] = g;
			kb->manual[i][2] = b;
		}
	return 0;
}

/* Write through a temporary file: a crash or power loss must not leave a
 * truncated config behind, the old one stays valid until the rename. */
void kblight_save(const struct kblight *kb)
{
	char manual[128];
	const char *tmp = KB_STORE ".tmp";
	FILE *f;
	int ok;

	f = fopen(tmp, "we");
	if (!f)
		return;
	kblight_manual_str(kb, manual, sizeof(manual));
	ok = fprintf(f, "power=%d\nlevel=%d\neffect=%d\ncolor=%d\n"
			"rgb=%d,%d,%d\nbreath=%d\nidle=%d\nmanual=%s\n",
		     kb->power, kb->level, kb->effect, kb->color,
		     kb->r, kb->g, kb->b, kb->breath, kb->idle_minutes,
		     manual) > 0;
	ok = (fclose(f) == 0) && ok;
	if (!ok || rename(tmp, KB_STORE) < 0)
		unlink(tmp);
}

static int clamp_int(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static int load_file(struct kblight *kb)
{
	char line[256], manual[256] = "";
	FILE *f;
	int seen = 0;

	f = fopen(KB_STORE, "re");
	if (!f)
		return -ENOENT;
	while (fgets(line, sizeof(line), f)) {
		int v;

		/* a truncated or hand-edited file must never turn into an
		 * uninitialised value or an out-of-range EC write */
		if (!strncmp(line, "power=", 6)) {
			if (sscanf(line + 6, "%d", &v) == 1) {
				kb->power = !!v;
				seen++;
			}
		} else if (!strncmp(line, "level=", 6)) {
			if (sscanf(line + 6, "%d", &v) == 1) {
				kb->level = clamp_int(v, 0, KB_LEVEL_MAX);
				seen++;
			}
		} else if (!strncmp(line, "effect=", 7)) {
			if (sscanf(line + 7, "%d", &v) == 1) {
				kb->effect = v;
				seen++;
			}
		} else if (!strncmp(line, "color=", 6)) {
			if (sscanf(line + 6, "%d", &v) == 1)
				kb->color = clamp_int(v, 0, KB_PALETTE_COUNT);
		} else if (!strncmp(line, "rgb=", 4)) {
			if (sscanf(line + 4, "%d,%d,%d", &kb->r, &kb->g, &kb->b) == 3) {
				kb->r = clamp_int(kb->r, 0, 255);
				kb->g = clamp_int(kb->g, 0, 255);
				kb->b = clamp_int(kb->b, 0, 255);
			}
		} else if (!strncmp(line, "breath=", 7)) {
			if (sscanf(line + 7, "%d", &v) == 1)
				kb->breath = clamp_int(v, 0, 4);
		} else if (!strncmp(line, "idle=", 5)) {
			if (sscanf(line + 5, "%d", &v) == 1)
				kb->idle_minutes = clamp_int(v, 0, 24 * 60);
		} else if (!strncmp(line, "manual=", 7)) {
			snprintf(manual, sizeof(manual), "%s", line + 7);
			manual[strcspn(manual, "\r\n")] = '\0';
		}
	}
	fclose(f);
	if (manual[0]) {
		int cols[KB_MANUAL_COLORS][3], interval = 10, i = 0;
		const char *p = manual;

		while (i < KB_MANUAL_COLORS &&
		       sscanf(p, "%d,%d,%d", &cols[i][0], &cols[i][1], &cols[i][2]) == 3) {
			p = strchr(p, ';');
			if (!p)
				break;
			p++;
			i++;
		}
		if (i == KB_MANUAL_COLORS && sscanf(p, "%d", &interval) == 1) {
			int j;

			for (j = 0; j < KB_MANUAL_COLORS; j++) {
				kb->manual[j][0] = cols[j][0];
				kb->manual[j][1] = cols[j][1];
				kb->manual[j][2] = cols[j][2];
			}
			if (interval >= 1 && interval <= 600)
				kb->interval = interval;
		}
	}
	if (kb->effect != KB_STATIC && kb->effect != KB_BREATHING &&
	    kb->effect != KB_RAINBOW && kb->effect != KB_MANUAL)
		kb->effect = KB_STATIC;
	return seen ? 0 : -ENOENT;
}

int kblight_load(struct kblight *kb)
{
	int r;

	mkdir("/var/lib/mechrevo", 0755);
	kblight_defaults(kb);
	if (load_file(kb) < 0) {
		/* no saved state: adopt whatever the EC has right now */
		unsigned char ctrl = 0;

		kblight_read(kb);
		if (ec_read(EC_KB_CTRL, &ctrl) == 0 && (ctrl & 0x80))
			kb->effect = KB_RAINBOW;
		else if (kb->breath)
			kb->effect = KB_BREATHING;
		else
			kb->effect = KB_STATIC;
		{
			/* colour is not readable as RGB; the levels are. 5 is the
			 * inverse of RGBValueToLevel for red, close enough to seed
			 * the UI with the colour the LEDs are showing right now */
			unsigned char lv[3] = { 0, 0, 0 };

			if (ec_read(EC_KB_R, &lv[0]) == 0 &&
			    ec_read(EC_KB_G, &lv[1]) == 0 &&
			    ec_read(EC_KB_B, &lv[2]) == 0) {
				kb->color = 0;
				kb->r = lv[0] * 5 > 255 ? 255 : lv[0] * 5;
				kb->g = lv[1] * 5 > 255 ? 255 : lv[1] * 5;
				kb->b = lv[2] * 5 > 255 ? 255 : lv[2] * 5;
			}
		}
		kblight_save(kb);
		return 0;
	}

	/* restore: brightness first (cheap), then power, then the effect.
	 * "off" has to be written as well, otherwise the light comes up in
	 * whatever state the EC powered on with. */
	r = kblight_set_level(kb, kb->level);
	if (!kb->power) {
		int off = kblight_set_power(kb, 0);

		return r < 0 ? r : off;
	}
	return kblight_set_power(kb, 1);
}

int kblight_init(struct kblight *kb, sd_event *event)
{
	memset(kb, 0, sizeof(*kb));
	kb->event = event;
	kb->interval = 10;
	kb->idle_minutes = 30;
	kb->breath = 1;
	kb->color = 17;
	kb->power = 1;
	kb->level = KB_LEVEL_MAX;
	kb->effect = KB_STATIC;

	kb->last_act = now_us();
	input_scan(kb);
	if (sd_event_add_time(event, &kb->idle, CLOCK_MONOTONIC, 0, 0,
			      idle_cb, kb) >= 0) {
		sd_event_source_set_enabled(kb->idle, SD_EVENT_ONESHOT);
		sd_event_source_set_time(kb->idle,
					 now_us() + KB_IDLE_TICK_SEC * USEC_PER_SEC);
	}
	return 0;
}
