/****************************************************************************
 * apps/examples/nuvihome/powertest.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unattended battery power measurement (see powertest.c).
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_POWERTEST_H
#define __APPS_EXAMPLES_NUVIHOME_POWERTEST_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

struct powertest_ops_s
{
  void (*gps_on)(void);          /* start the receiver (ignore Indoor) */
  void (*gps_off)(void);
  void (*gps_restore)(void);     /* back to what the settings want */
};

/* Fill an app screen: explanation + Start.  autostart_min > 0 starts at
 * once with that many minutes per phase ("home powertest:N").
 */

void powertest_build(lv_obj_t *scr, const struct powertest_ops_s *ops,
                     int autostart_min);
bool powertest_active(void);     /* launcher: no screen-off / GPS idle-off */
void powertest_key(void);        /* power key while active: stop */

#endif
