/****************************************************************************
 * apps/examples/nuvihome/globe.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_GLOBE_H
#define __APPS_EXAMPLES_NUVIHOME_GLOBE_H

#include <stdint.h>
#include "gps_nav.h"

#define GLOBE_RMAX   120              /* largest Earth radius in pixels */
#define GLOBE_MAXW   480
#define GLOBE_MAXH   272

struct globe_view
{
  int   w, h;                         /* canvas size */
  int   cx, cy, r;                    /* Earth centre and radius (px) */
  float lon0;                         /* longitude facing the viewer, deg */
  float tilt;                         /* latitude facing the viewer, deg */
  uint8_t show_tracked;               /* satellites being tracked */
  uint8_t show_untracked;             /* known orbit (almanac), not tracked */
  uint8_t show_rings;                 /* range rings of the satellites in the fix */
  uint8_t pixmode;                    /* 1 = per-pixel renderer (any radius,
                                       * any tilt per frame; no orbits) */
  uint8_t pulse;                      /* 0..255 phase of the pin's pulse ring */
  uint8_t daynight;                   /* shade the night side */
  float   sun[3];                     /* unit vector to the sun, ECEF */
};

/* Sun direction (ECEF unit vector) for a UTC Unix time */

void globe_sun(double unix_utc, float sun[3]);

struct globe_out
{
  struct
  {
    uint8_t vis;
    int16_t x, y;
  } sat[GNAV_NSAT];
  uint8_t pending;                    /* orbit rings still to be computed */
  uint8_t me_vis;
  int16_t me_x, me_y;
};

void globe_render(uint16_t *fb, const struct globe_view *v,
                  const struct gnav *n, struct globe_out *out);

#endif
