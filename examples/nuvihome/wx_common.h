/****************************************************************************
 * apps/examples/nuvihome/wx_common.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Weather data (Open-Meteo) and icons, shared by the Weather and Tides apps.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_WX_COMMON_H
#define __APPS_EXAMPLES_NUVIHOME_WX_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <lvgl/lvgl.h>

#define WX_DAYS 7

struct wx_day_s
{
  char date[12];                 /* yyyy-mm-dd at the place */
  char day[4];
  int  wmo;
  int  tmax_c10;                 /* tenths of deg C */
  int  tmin_c10;
  int  pop;                      /* precipitation probability % */
  int  uv_x10;                   /* highest UV index of the day */
};

struct wx_data_s
{
  bool            valid;
  int             loc_idx;
  int             temp_c10;
  int             feels_c10;
  int             humidity;
  int             wmo;
  int             wind_kmh10;
  int             gust_kmh10;
  int             wind_deg;
  int             press_hpa10;
  int             is_day;
  time_t          fetched_mono;
  time_t          fetched_wall;
  struct wx_day_s days[WX_DAYS];
};

/* Current conditions and WX_DAYS days for a place.  Blocks for up to about
 * 12 s: call it from a worker with an 8 KB stack, network already up.
 * Returns 0, or a negative value with a short reason in status.
 */

int wx_fetch(double lat, double lon, struct wx_data_s *d,
             char *status, size_t statussz);

const char *wx_desc(int wmo, bool is_day);
const char *wx_compass(int deg);

/* Icon from LVGL objects: large = 96x92, small = 42x28.  bg_hex = colour
 * behind the box (cuts out the crescent moon).
 */

void wx_draw_icon(lv_obj_t *box, int wmo, bool is_day, bool large,
                  uint32_t bg_hex);

#endif
