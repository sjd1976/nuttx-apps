/****************************************************************************
 * apps/examples/nuvigps/nuvigps.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS service API (gps_proto.c).  Flat build: the launcher calls these
 * directly.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIGPS_NUVIGPS_H
#define __APPS_EXAMPLES_NUVIGPS_NUVIGPS_H

#include "gps_nav.h"

enum gps_phase
{
  GPS_PHASE_OFF = 0,
  GPS_PHASE_BOOT,               /* power, TCXO, baud */
  GPS_PHASE_DSP,                /* DSP firmware download */
  GPS_PHASE_SETUP,              /* RF/clock setup + handshake */
  GPS_PHASE_RUN,                /* epochs flowing */
  GPS_PHASE_ERROR
};

int  gps_start(const char *rawlog);   /* rawlog: file for the raw RX stream or NULL */
int  gps_replay(const char *path, int speed);  /* raw log -> decoder, no hardware */
int  gps_sim(double lat, double lon, double alt);   /* simulated receiver */
int  gps_simulating(void);
int  gps_stopped(void);               /* task gone: a new start will work */
void gps_stop(void);

/* nuvi 200: only the receiver can measure the battery.  gps_measure() runs
 * it just until there is a reading in /dev/power, without a position.
 */

int  gps_measure(void);
int  gps_measuring(void);
int  gps_phase(void);
void gps_snapshot(struct gnav *out);  /* copy of the state (no framer buffers) */

#endif
