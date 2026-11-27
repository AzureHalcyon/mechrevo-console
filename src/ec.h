// SPDX-License-Identifier: GPL-2.0-only
/* ec.h - EC access through /dev/uniwill-ec (see kernel/uniwill_ec.c) */
#ifndef MECHREVO_EC_H
#define MECHREVO_EC_H

#include <stdint.h>

int ec_open(void);
void ec_close(void);
int ec_read(uint16_t reg, uint8_t *val);
int ec_write(uint16_t reg, uint8_t val);

/* The firmware's OSD request code of the last hotkey, read through the ACPI
 * variable the vendor driver also uses (_WED(0xD2) -> SAC1). */
int ec_wed(uint32_t event, uint32_t *value);

/* OSD request code captured by the kernel at notify time (seq changes on
 * every request, so repeated presses are distinguishable). */
int ec_osd(uint32_t *seq, uint32_t *code);

/* register map, from the Windows control center (handoff doc 09/10) */
#define EC_AP_PRESENT	0x0741	/* bit0: AP-exist gate for config writes */
#define EC_FAN_MODE	0x0751	/* bits0-3 mode, bit6 fan boost */
#define EC_BAT_CFG	0x07A6	/* bit4/5 battery mode, bit6 touchpad-key off */
#define EC_FN_LOCK	0x074E	/* bit4 */
#define EC_BOARD_CFG	0x0767	/* bit4 usb charge, bit0 win key lock strobe */
#define EC_WIN_KEY_STATE 0x0768	/* bit0: win key lock state (toggled by 0x0767.0) */
#define EC_OSD_CODE	0x007C	/* OSDF: OSD request code of the last hotkey */
#define EC_KBL		0x078C	/* bit4 strobe, bits5-7 level, bit1 off */
#define EC_KB_CTRL	0x0767	/* bit5 latch RGB levels, bit7 rainbow mode */
#define EC_KB_R		0x0769	/* current R/G/B level, 0..50 */
#define EC_KB_G		0x076A
#define EC_KB_B		0x076B
#define EC_KB_BREATH	0x07C5	/* low 3 bits: breathing colour 0..4 */
#define EC_PL1		0x046A	/* effective PL1, W */
#define EC_PL2		0x046B	/* effective PL2, W */
#define EC_PWM1		0x075B
#define EC_PWM2		0x075C
#define EC_CPU_TEMP	0x043E
#define EC_GPU_TEMP	0x044F
#define EC_FAN1_H	0x0464
#define EC_FAN2_H	0x046C

#endif
