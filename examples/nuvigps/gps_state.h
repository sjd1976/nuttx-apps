/****************************************************************************
 * apps/examples/nuvigps/gps_state.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi 1390: GPS warm-start state kept across power-off on the GARMIN drive
 * (/mnt/garmin/.gps_state.bin; the unit has no RTC backup, so the time is
 * NOT known at start).  Portable (no OS calls): the same file builds on the
 * host (tools/nuvi1390/gpssim) for replay tests.
 *
 *   - ephemerides + almanac: preloaded, so a fix needs only one live
 *     subframe (time) instead of subframes 1-3 of every satellite; stale
 *     ones (> GST_EPH_MAX_AGE from toe) are dropped once the time is known
 *   - receiver frequency offset (TCXO, tracker NCO units): narrows the
 *     tracker's frequency search (RPC 0x11 nco_set_value + 0x12 range)
 *   - last position + GPS time of the save: sky-search order (RPC 0x15),
 *     satellites that were up first
 *
 * The file holds the last position: it is private and never logged.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIGPS_GPS_STATE_H
#define __APPS_EXAMPLES_NUVIGPS_GPS_STATE_H

#include <stdint.h>

#include "gps_nav.h"

#define GST_PATH          "/mnt/garmin/.gps_state.bin"
#define GST_EPH_MAX_AGE   (4 * 3600.0)   /* |t - toe| that is still used, s */
#define GST_NCO_RANGE     20000          /* warm search: nco +- this (NCO units) */
#define GST_FILE_MAX      16384          /* 2 x 33 x 184 B orbits + header */

struct gst
{
  int      valid;
  int      week;                   /* GPS week at the save, -1 unknown */
  double   tow;                    /* GPS time of week at the save, s */
  int      pos_valid;
  double   ecef[3];                /* last good fix (private) */
  int      nco_valid;
  double   nco;                    /* receiver frequency offset, NCO units */
  int      nco_n;                  /* estimates folded in */
  uint32_t eph_mask, alm_mask;     /* bit p = PRN p */
  struct gnav_eph eph[GNAV_NSAT];
  struct gnav_eph alm[GNAV_NSAT];
};

/* File image <-> struct (magic, version, size, CRC-32) */

int  gst_serialize(const struct gst *s, uint8_t *buf, int max);
int  gst_parse(struct gst *s, const uint8_t *buf, int len);

/* Take ephemerides/almanac/last fix/time from the running navigation (time
 * must be live: call only after a subframe of this session).  Keeps nco.
 */

void gst_capture(struct gst *s, const struct gnav *n);

/* Preload ephemerides + almanac into a fresh gnav.  Returns the number of
 * ephemerides loaded.
 */

int  gst_apply(const struct gst *s, struct gnav *n);

/* After a live subframe set n->tow (and maybe n->week): drop ephemerides
 * whose toe is more than GST_EPH_MAX_AGE away.  Returns the number dropped.
 */

int  gst_age_check(struct gnav *n);

/* Fold the current tracked channels' carrier frequencies into the receiver
 * offset estimate (with a fix: minus each satellite's predicted Doppler).
 * Returns 1 if an estimate was taken.
 */

int  gst_nco_update(struct gst *s, const struct gnav *n);

/* Sky-search order from the saved position at the saved time: satellites
 * above the horizon first (highest first).  Returns how many were ranked
 * (0 = no position / orbits); order[] holds up to 32 PRNs, 0-terminated.
 */

int  gst_order(const struct gst *s, uint8_t order[33]);

/* Sign of the Doppler term in the channel frequency (gps_state.c) */

extern int gst_dop_sign;

#endif
