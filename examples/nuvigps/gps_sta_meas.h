/****************************************************************************
 * apps/examples/nuvigps/gps_sta_meas.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi 1390: RPC 0x1b measurement blocks -> transmit times -> gps_nav.c's
 * least-squares fix.  Portable (no OS calls): the same file builds on the
 * host (tools/nuvi1390/gpssim) for tests with synthetic blocks.
 *
 * Hooks in gps_sta.c (the receiver task):
 *   gsm_reset()                          when the coprocessor (re)starts
 *   gsm_subframe(prn, w, tick)           after gnav_subframe() took a
 *                                        subframe; tick = RPC 0x24 read
 *                                        right after the 0x16 drain
 *   gsm_block(nav, blk, &st)             on every RPC 0x1b block (0x190 B)
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIGPS_GPS_STA_MEAS_H
#define __APPS_EXAMPLES_NUVIGPS_GPS_STA_MEAS_H

#include <stdint.h>

#include "gps_nav.h"

#define GSM_TICKS_S   1019577.3465539265   /* coprocessor ticks per s [V] */
#define GSM_CODE_UNIT 1614809592.0         /* code phase units per ms [V] */
#define GSM_BLKSIZE   0x190

struct gsm_stats
{
  int nrec;          /* records in the block (valid mask) */
  int nword;         /* word-synchronised records */
  int by_anchor;     /* transmit time from this PRN's subframe anchor */
  int by_ref;        /* ... from the other satellites (600 ms resolved) */
  int by_fix;        /* ... predicted from the last fix (20/600 ms) */
  int unresolved;    /* no transmit time yet */
  int nmeas;         /* handed to the solver (C/N0 >= minimum) */
  int fix;           /* 1 = the solver produced a valid fix */
};

void gsm_reset(void);

/* A parity-good subframe of prn (24-bit data words, as for gnav_subframe)
 * whose 0x16 record carries the receive tick tag_tick (+0x2c).  Its end
 * (= HOW TOW) is tied to the 600-ms word boundary of prn nearest to it.
 */

void gsm_subframe(int prn, const uint32_t w[10], uint32_t tag_tick);

/* One RPC 0x1b block: fills nav->nmeas / mprn / mtx, per-satellite C/N0,
 * Doppler and tracked flags, then runs gnav_solve().  Returns nmeas.
 */

int gsm_block(FAR struct gnav *nav, const uint8_t *blk,
              FAR struct gsm_stats *st);

#endif
