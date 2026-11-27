// SPDX-License-Identifier: GPL-2.0-only
/* kblight.h - EC single-zone RGB keyboard backlight (see kblight.c) */
#ifndef MECHREVO_KBLIGHT_H
#define MECHREVO_KBLIGHT_H

#include <stddef.h>
#include <systemd/sd-event.h>

/* The firmware's effect ids, as used by the vendor console (SingleZone). */
enum kb_effect {
	KB_STATIC	= 1,
	KB_BREATHING	= 2,
	KB_RAINBOW	= 5,
	KB_MANUAL	= 64,
};

#define KB_PALETTE_COUNT	30
#define KB_MANUAL_COLORS	6
#define KB_LEVEL_MAX		4
#define KB_IN_MAX		32	/* /dev/input/event* opened at once */

struct kblight {
	sd_event *event;

	/* user intent, persisted in KB_STORE */
	int power;		/* 0/1 */
	int level;		/* 0..4 */
	int effect;		/* enum kb_effect */
	int color;		/* palette index 1..30, 0 = custom rgb */
	int r, g, b;		/* custom colour 0..255 */
	int breath;		/* breathing colour 0..4 */
	int manual[KB_MANUAL_COLORS][3];
	int interval;		/* manual slider: each colour fades for 0.66 x this */
	int idle_minutes;	/* 0 = never dim */

	/* runtime */
	int dimmed;		/* idle timer turned the light off */
	int seg, sub;		/* manual-mode animation cursor */
	sd_event_source *anim;
	sd_event_source *idle;
	uint64_t last_act;

	int in_fds[KB_IN_MAX];
	sd_event_source *in_src[KB_IN_MAX];
	int in_n;

	void (*notify)(void *user);	/* EC state changed behind our back */
	void *user;
};

int kblight_init(struct kblight *kb, sd_event *event);
int kblight_defaults(struct kblight *kb);
int kblight_load(struct kblight *kb);	/* config file, then apply to EC */
void kblight_save(const struct kblight *kb);
int kblight_read(struct kblight *kb);	/* power/level/rainbow/breath <- EC */

int kblight_set_power(struct kblight *kb, int on);
int kblight_set_level(struct kblight *kb, int level);
int kblight_set_effect(struct kblight *kb, int effect);
int kblight_set_color(struct kblight *kb, int index);
int kblight_set_rgb(struct kblight *kb, int r, int g, int b);
int kblight_set_breath(struct kblight *kb, int index);
int kblight_set_manual(struct kblight *kb, const int cols[KB_MANUAL_COLORS][3],
		       int interval);
int kblight_set_idle(struct kblight *kb, int minutes);

void kblight_manual_str(const struct kblight *kb, char *buf, size_t len);
int kblight_parse_manual(struct kblight *kb, const char *str);
int kblight_palette_rgb(int index, int *r, int *g, int *b);
int kblight_palette_levels(int index, int *r, int *g, int *b);

#endif
