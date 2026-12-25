/****************************************************************************
 * apps/examples/nuvihome/weather.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_WEATHER_H
#define __APPS_EXAMPLES_NUVIHOME_WEATHER_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

void weather_build(lv_obj_t *scr, bool imperial_default, int utcoff_min);

#endif
