// SPDX-License-Identifier: GPL-2.0-only
/* tphid.h - touchpad "Selective Reporting" switch (see tphid.c) */
#ifndef MECHREVO_TPHID_H
#define MECHREVO_TPHID_H

/* Disable (off != 0) or enable the touchpad in firmware; the pad's LED
 * follows this state.  Returns 0 or a negative errno (-ENODEV when the
 * machine does not expose the report). */
int tphid_set(int off);

/* Read the current firmware state: *off = 1 when the pad is off. */
int tphid_get(int *off);

#endif
