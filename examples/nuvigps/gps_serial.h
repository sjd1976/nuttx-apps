/****************************************************************************
 * apps/examples/nuvigps/gps_serial.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Receivers behind /dev/gps0 that compute the position themselves: shared by
 * the service (gps_serial.c) and the protocols (gps_sirf.c, gps_garmin.c).
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIGPS_GPS_SERIAL_H
#define __APPS_EXAMPLES_NUVIGPS_GPS_SERIAL_H

#include <nuttx/config.h>
#include <stdint.h>
#include <nuttx/fs/ioctl.h>

#include "nuvigps.h"

#define GPSIOC_BAUD    _SIOC(0x70)
#define WEEK_MIN       2300                      /* 2024: undo week rollovers */

extern volatile int g_gps_run;                   /* 0 = stop */
extern volatile int g_gps_phase;
extern volatile int g_gps_measure;               /* battery reading only */
extern struct gnav g_gps_work;                   /* the protocol's own copy */

void gps_publish(void);
uint32_t gps_ms(void);

/* The protocol: runs until g_gps_run is 0, returns the final phase */

int gps_receiver(void);

#endif
