/****************************************************************************
 * apps/examples/nuvihome/tides.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_TIDES_H
#define __APPS_EXAMPLES_NUVIHOME_TIDES_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

void tides_build(lv_obj_t *scr, lv_obj_t *homebtn, bool imperial_default,
                 int utcoff_min);

#endif /* __APPS_EXAMPLES_NUVIHOME_TIDES_H */
