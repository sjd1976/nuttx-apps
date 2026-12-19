/****************************************************************************
 * apps/examples/nuvigps/gps_nav.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Portable GPS navigation code for the nuvi 52's on-chip GPS core: packet
 * framing, descrambling, navigation subframes (parity), broadcast ephemeris,
 * satellite positions and a least-squares position fix.  No OS calls - the
 * same file builds on the host (tools/gpsnav_host) for tests against
 * captured logs.  Protocol notes: docs/nuvi52_gps.md.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIGPS_GPS_NAV_H
#define __APPS_EXAMPLES_NUVIGPS_GPS_NAV_H

#include <stdint.h>

#ifndef FAR
#  define FAR
#endif

#define GNAV_NSAT   33                    /* index = PRN 1..32 */
#define GNAV_NCH    16

struct gnav_eph
{
  int valid, week, health, iode;
  double toc, toe, af0, af1, af2, tgd;
  double crs, dn, m0, cuc, e, cus, sqrta, cic, omega0, cis, i0, crc, w;
  double omegadot, idot;
};

struct gnav_sat
{
  uint8_t  cn0;                  /* dB-Hz, last record */
  uint8_t  ch;                   /* channel + 1, 0 = not on a channel */
  uint8_t  tracked;              /* signal and time known this epoch */
  uint8_t  used;                 /* in the last fix */
  uint32_t seen_epoch;           /* epoch of the last 0x29 record */
  uint32_t subframes;            /* parity-good subframes received */
  double   doppler;              /* Hz */
  double   pos[3];               /* ECEF m at the last fix/epoch (if eph) */
  float    az, el;               /* degrees, valid when el_valid */
  uint8_t  el_valid;
  float    resid;                /* m, last fix */
  struct gnav_eph eph;
  struct gnav_eph alm;           /* almanac (coarse orbit, any satellite) */
  uint32_t sf[4][10];            /* subframes 1-3, 24 data bits per word */
  uint8_t  sfhave;               /* bit n = subframe n present */
};

struct gnav_fix
{
  int      valid;                /* 1 = 3D fix this epoch */
  int      nsv;
  double   ecef[3];
  double   lat, lon, alt;        /* degrees, m (WGS-84 ellipsoid) */
  double   tow;                  /* GPS time of week of the fix, s */
  int      week;
  double   clk_m;                /* receiver clock bias (m) after the solve */
  float    rms;                  /* residual rms, m */
  float    pdop, hdop, vdop;
  double   speed, heading;       /* m/s, degrees (from successive fixes) */
};

struct gnav
{
  uint32_t epochs;               /* 0x2c count */
  uint32_t packets, badck;
  uint32_t fixes;
  uint32_t first_fix_epoch;      /* 0 = no fix yet */
  int      week;                 /* from any subframe 1, -1 unknown */
  int      nalm;                 /* satellites with an almanac */
  double   tow;                  /* last known time of week (s) */
  struct gnav_sat sat[GNAV_NSAT];
  struct gnav_fix fix;           /* last attempt (valid flag) */
  struct gnav_fix last_good;     /* last valid fix */

  /* current epoch's measurements */

  int      nmeas;
  uint8_t  mprn[GNAV_NCH];
  double   mtx[GNAV_NCH];

  char     info[120];            /* backend status line for the UI ("" = none) */

  /* packet framer */

  uint32_t epoch_tick;           /* T of the last 0x2c (for the NEXT answer) */
  uint8_t  buf[2100];
  uint8_t  pl[2100];             /* descrambled payload */
  int      blen;
};

void gnav_init(FAR struct gnav *n);

/* Feed raw UART bytes (after the boot handshake, payloads scrambled).
 * Calls on_packet(msg, plain payload, len) for every good packet (may be
 * NULL), and runs the epoch / fix logic.  Returns the number of 0x2c epoch
 * packets seen in these bytes (each must be answered, gps_proto.c).
 */

typedef void (*gnav_pkt_cb)(void *arg, uint8_t msg, const uint8_t *pl,
                            int len);
int gnav_feed(FAR struct gnav *n, FAR const uint8_t *p, int len,
              gnav_pkt_cb cb, void *arg);

/* One parity-checked navigation subframe (24 data bits per word) */

int gnav_subframe(FAR struct gnav *n, int prn, const uint32_t w[10]);

/* Solve one epoch from n->nmeas / mprn / mtx (transmit times, GPS s) */

void gnav_solve(FAR struct gnav *n);

/* Last 0x2c tick (for the NEXT packet) */

uint32_t gnav_epoch_tick(FAR const struct gnav *n);

/* Helpers exported for tests / UI */

void gnav_sv_pos(FAR const struct gnav_eph *e, double t, double xyz[3]);
void gnav_ecef2lla(const double x[3], double *lat, double *lon, double *h);
void gnav_lla2ecef(double lat, double lon, double h, double x[3]);

/* Simulator: one epoch of a synthetic constellation seen from lat/lon/alt at
 * GPS week/tow (see gps_nav.c).
 */

void gnav_sim(FAR struct gnav *n, double lat, double lon, double alt,
              int week, double tow);

#endif
