/****************************************************************************
 * apps/examples/nuvihome/tides.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "Tides" app (100% offline, optional live sensor overlay):
 *   - 4-screen Apple-inspired marine & sky instrument on a Bayer-dithered
 *     RGB565 canvas (smooth gradients, zero 5-6-5 banding):
 *       0. Tides Wave   : true harmonic tide curve, H/L pins, live orb
 *       1. Sun & Sky    : time-of-day sky, glowing solar arc, daylight delta
 *       2. Moon & Cycle : 3D Lambertian-shaded Moon disk, rise/set, next full
 *       3. Schedule     : upcoming H/L rows + sensor water-level card
 *       With internet also (Open-Meteo), for the ZIP code of the tide station:
 *       Weather Now     : conditions, wind, humidity, rain chance, UV index
 *       7-Day Forecast  : one row per day with a temperature range bar
 *   - Tap anywhere to advance screens; optional AUTO rotation pill.
 *   - Embedded NOAA CO-OPS 37-constituent harmonic engine (238 coastal
 *     stations) + embedded US 3-digit ZIP prefix centroids (896 prefixes).
 *   - When CONFIG_NET_SLIP is online, optionally overlays live observed
 *     water level and refines 5-digit ZIP names via http://10.0.1.1/get?.
 ****************************************************************************/

#ifndef TIDES_HOST_TEST
#  include <nuttx/config.h>
#endif

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef TIDES_HOST_TEST
#  include <pthread.h>
#  include <lvgl/lvgl.h>
#  ifdef CONFIG_NET_SLIP
#    include <netutils/webclient.h>
#    include "netapp.h"
#    include "wx_common.h"
#  endif
#  ifdef CONFIG_EXAMPLES_NUVIGPS
#    include "nuvigps.h"
#  endif
#  include "ui_font.h"
#  include "tides.h"
#endif

#include "tides_astro.h"
#include "tides_stations.h"
#include "tides_zips.h"

#ifndef TIDES_SCR_W
#  ifdef CONFIG_ARCH_CHIP_OMAP16XX
#    define TIDES_SCR_W 320
#    define TIDES_SCR_H 240
#  else
#    define TIDES_SCR_W 480
#    define TIDES_SCR_H 272
#  endif
#endif

#define TIDE_SMALL       (TIDES_SCR_W < 400)
#define TIDE_CFG_SEL     "/mnt/cfg/tides_sel.cfg"
#define TIDE_CFG_SEL_FB  "/mnt/media/tides_sel.cfg"
#define TIDE_CFG_CUSTOM  "/mnt/media/tides.cfg"
#define TIDE_CACHE_PATH  "/mnt/media/tides_cache.txt"
#define TIDE_RELAY       "http://10.0.1.1/get?"
#define TIDE_MAX_HILO    24
#define TIDE_NEAR_N      6
#define TIDE_NSCREENS    7
#define TIDE_ROTATE_MS   20000
#define TIDE_HOME_HIDE_MS 3000
#define TIDE_REFRESH_SEC 900
#define TIDE_RETRY_SEC   25
#define TIDE_CUSTOM_MAX  12
#define TIDE_WX_REFRESH  900
#define TIDE_WX_MAX_AGE  (3 * 3600)    /* weather older than this is hidden */
#define TIDE_HTTP_MAX    4096

struct tide_pt_s
{
  time_t utc;
  float  ft;
  char   type;                   /* 'H' or 'L' */
};

#include "tides_harmonics.h"

static int tide_find_station_idx(const char *id)
{
  for (int i = 0; i < NUVI_NOAA_STATION_COUNT; i++)
    {
      if (strcmp(g_noaa_stations[i].id, id) == 0)
        {
          return i;
        }
    }

  return -1;
}

static bool tide_lookup_zip3(const char *zip, double *lat_out, double *lon_out)
{
  int z3;

  if (zip == NULL || strlen(zip) < 3 ||
      !isdigit((unsigned char)zip[0]) ||
      !isdigit((unsigned char)zip[1]) ||
      !isdigit((unsigned char)zip[2]))
    {
      return false;
    }

  z3 = (zip[0] - '0') * 100 + (zip[1] - '0') * 10 + (zip[2] - '0');
  if (z3 < 0 || z3 >= 1000)
    {
      return false;
    }

  if (g_zip3_ll[z3][0] == 0 && g_zip3_ll[z3][1] == 0)
    {
      return false;
    }

  *lat_out = (double)g_zip3_ll[z3][0] * 0.01;
  *lon_out = (double)g_zip3_ll[z3][1] * 0.01;
  return true;
}

struct tide_sel_s
{
  char   id[12];
  char   name[28];
  char   st[4];
  double lat;
  double lon;
  char   zip[8];
  bool   autorotate;
  bool   wx_ok;                  /* the ZIP code's place is known: */
  char   wx_place[28];
  double wx_lat;
  double wx_lon;
};

/* Screens.  The two weather screens take part only while there is weather to
 * show; everything else works offline.
 */

enum tide_screen_e
{
  TS_WAVE,
  TS_SUN,
  TS_SOLAR30,
  TS_MOON,
  TS_SCHED,
  TS_WXNOW,
  TS_WXWEEK,
};

static const uint8_t g_screen_order[TIDE_NSCREENS] =
{
  TS_WAVE, TS_WXNOW, TS_WXWEEK, TS_SUN, TS_SOLAR30, TS_MOON, TS_SCHED
};

static bool g_wx_on;                   /* weather screens are available */

static bool tide_screen_on(int screen)
{
  return g_wx_on || (screen != TS_WXNOW && screen != TS_WXWEEK);
}

static int tide_next_screen(int screen)
{
  int i = 0;

  while (i < TIDE_NSCREENS - 1 && g_screen_order[i] != screen)
    {
      i++;
    }

  do
    {
      i = (i + 1) % TIDE_NSCREENS;
    }
  while (!tide_screen_on(g_screen_order[i]));

  return g_screen_order[i];
}

struct tide_data_s
{
  bool             valid;
  char             station_id[12];
  int              npts;
  struct tide_pt_s pts[TIDE_MAX_HILO];
  bool             live_valid;
  float            live_ft;
  time_t           live_utc;
  time_t           fetched_utc;
  time_t           fetched_mono;
};

struct tide_near_s
{
  char   id[12];
  char   name[28];
  char   st[4];
  double lat;
  double lon;
  double dist_mi;
};

/* =========================================================================
 * Pure-C helpers: Haversine, JSON parsers, tide curve interpolation
 * ========================================================================= */

static double tide_haversine_mi(double lat1, double lon1,
                                double lat2, double lon2)
{
  double rlat1 = ASTRO_DEG2RAD(lat1);
  double rlat2 = ASTRO_DEG2RAD(lat2);
  double dlat = ASTRO_DEG2RAD(lat2 - lat1);
  double dlon = ASTRO_DEG2RAD(lon2 - lon1);
  double a = sin(dlat * 0.5) * sin(dlat * 0.5)
           + cos(rlat1) * cos(rlat2) * sin(dlon * 0.5) * sin(dlon * 0.5);
  double c = 2.0 * atan2(sqrt(a), sqrt(1.0 - a));

  return 3958.7613 * c;
}

static time_t tide_utc_from_ymdhm(int y, int mo, int d, int h, int mi)
{
  /* Howard Hinnant civil-from-days inverse: UTC epoch seconds, no TZ deps */

  int64_t yr = y - (mo <= 2 ? 1 : 0);
  int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
  int64_t yoe = yr - era * 400;
  int64_t mp = mo + (mo > 2 ? -3 : 9);
  int64_t doy = (153 * mp + 2) / 5 + d - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = era * 146097 + doe - 719468;

  return (time_t)(days * 86400 + (int64_t)h * 3600 + (int64_t)mi * 60);
}

#if defined(CONFIG_NET_SLIP) || defined(TIDES_HOST_TEST)
static bool tide_json_str(const char *obj, const char *end,
                          const char *key, char *out, size_t outsz)
{
  char pat[32];
  const char *p;
  const char *q;
  size_t n = 0;

  snprintf(pat, sizeof(pat), "\"%s\"", key);
  p = strstr(obj, pat);
  if (p == NULL || p >= end)
    {
      return false;
    }

  p += strlen(pat);
  while (p < end && isspace((unsigned char)*p))
    {
      p++;
    }

  if (p >= end || *p != ':')
    {
      return false;
    }

  p++;
  while (p < end && isspace((unsigned char)*p))
    {
      p++;
    }

  if (p >= end || *p != '"')
    {
      return false;
    }

  p++;
  q = p;
  while (q < end && *q != '"' && n + 1 < outsz)
    {
      out[n++] = *q++;
    }

  out[n] = '\0';
  return true;
}

static int tide_parse_hilo_json(const char *json, struct tide_pt_s *pts,
                                int max_pts)
{
  const char *p = strstr(json, "\"predictions\"");
  int n = 0;

  if (p == NULL)
    {
      return 0;
    }

  p = strchr(p, '[');
  if (p == NULL)
    {
      return 0;
    }

  while (n < max_pts)
    {
      const char *o0 = strchr(p, '{');
      const char *o1;
      char ts[24];
      char vs[24];
      char ty[8];
      int y = 0;
      int mo = 0;
      int d = 0;
      int h = 0;
      int mi = 0;

      if (o0 == NULL)
        {
          break;
        }

      o1 = strchr(o0, '}');
      if (o1 == NULL)
        {
          break;
        }

      if (tide_json_str(o0, o1, "t", ts, sizeof(ts)) &&
          tide_json_str(o0, o1, "v", vs, sizeof(vs)) &&
          tide_json_str(o0, o1, "type", ty, sizeof(ty)) &&
          sscanf(ts, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) == 5 &&
          (ty[0] == 'H' || ty[0] == 'L'))
        {
          pts[n].utc = tide_utc_from_ymdhm(y, mo, d, h, mi);
          pts[n].ft = (float)atof(vs);
          pts[n].type = ty[0];
          n++;
        }

      p = o1 + 1;
    }

  return n;
}

static bool tide_parse_water_level_json(const char *json, float *ft_out,
                                        time_t *utc_out)
{
  const char *p = strstr(json, "\"data\"");
  const char *o0;
  const char *o1;
  char ts[24];
  char vs[24];
  int y = 0;
  int mo = 0;
  int d = 0;
  int h = 0;
  int mi = 0;

  if (p == NULL)
    {
      return false;
    }

  o0 = strchr(p, '{');
  if (o0 == NULL)
    {
      return false;
    }

  o1 = strchr(o0, '}');
  if (o1 == NULL)
    {
      return false;
    }

  if (!tide_json_str(o0, o1, "t", ts, sizeof(ts)) ||
      !tide_json_str(o0, o1, "v", vs, sizeof(vs)) ||
      vs[0] == '\0' ||
      sscanf(ts, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5)
    {
      return false;
    }

  *ft_out = (float)atof(vs);
  *utc_out = tide_utc_from_ymdhm(y, mo, d, h, mi);
  return true;
}

static bool tide_parse_zip_json(const char *json, double *lat_out,
                                double *lon_out, char *place_out,
                                size_t place_sz)
{
  const char *p = strstr(json, "\"places\"");
  const char *o0;
  const char *o1;
  char sl[24];
  char so[24];
  char pn[32];

  if (p == NULL)
    {
      return false;
    }

  o0 = strchr(p, '{');
  if (o0 == NULL)
    {
      return false;
    }

  o1 = strchr(o0, '}');
  if (o1 == NULL)
    {
      return false;
    }

  if (!tide_json_str(o0, o1, "latitude", sl, sizeof(sl)) ||
      !tide_json_str(o0, o1, "longitude", so, sizeof(so)))
    {
      return false;
    }

  *lat_out = atof(sl);
  *lon_out = atof(so);
  if (*lat_out < -90.0 || *lat_out > 90.0 ||
      *lon_out < -180.0 || *lon_out > 180.0)
    {
      return false;
    }

  if (place_out != NULL && place_sz > 0)
    {
      if (tide_json_str(o0, o1, "place name", pn, sizeof(pn)))
        {
          snprintf(place_out, place_sz, "%s", pn);
        }
      else
        {
          place_out[0] = '\0';
        }
    }

  return true;
}
#endif /* CONFIG_NET_SLIP || TIDES_HOST_TEST */

static void tide_insert_near(struct tide_near_s *out, int max_n, int *cur_n,
                             const struct tide_near_s *cand)
{
  int pos = *cur_n;

  if (pos < max_n)
    {
      (*cur_n)++;
    }
  else if (cand->dist_mi >= out[max_n - 1].dist_mi)
    {
      return;
    }
  else
    {
      pos = max_n - 1;
    }

  while (pos > 0 && cand->dist_mi < out[pos - 1].dist_mi)
    {
      out[pos] = out[pos - 1];
      pos--;
    }

  out[pos] = *cand;
}

static int tide_find_nearest(double lat, double lon,
                             const struct tide_near_s *extra, int n_extra,
                             struct tide_near_s *out, int max_n)
{
  int n = 0;

  for (int i = 0; i < NUVI_NOAA_STATION_COUNT; i++)
    {
      struct tide_near_s c;
      memset(&c, 0, sizeof(c));
      memcpy(c.id, g_noaa_stations[i].id, sizeof(g_noaa_stations[i].id));
      memcpy(c.name, g_noaa_stations[i].name, sizeof(g_noaa_stations[i].name));
      memcpy(c.st, g_noaa_stations[i].st, sizeof(g_noaa_stations[i].st));
      c.id[sizeof(c.id) - 1] = '\0';
      c.name[sizeof(c.name) - 1] = '\0';
      c.st[sizeof(c.st) - 1] = '\0';
      c.lat = (double)g_noaa_stations[i].lat100 * 0.01;
      c.lon = (double)g_noaa_stations[i].lon100 * 0.01;
      c.dist_mi = tide_haversine_mi(lat, lon, c.lat, c.lon);
      tide_insert_near(out, max_n, &n, &c);
    }

  for (int i = 0; i < n_extra; i++)
    {
      struct tide_near_s c = extra[i];
      c.dist_mi = tide_haversine_mi(lat, lon, c.lat, c.lon);
      tide_insert_near(out, max_n, &n, &c);
    }

  return n;
}

/* Raised-cosine interpolation between NOAA High/Low turning points */

static bool tide_eval_height(const struct tide_data_s *d, time_t utc,
                             float *ft_out, int *trend_out)
{
  if (!d->valid || d->npts < 2)
    {
      return false;
    }

  for (int i = 0; i < d->npts - 1; i++)
    {
      if (utc >= d->pts[i].utc && utc <= d->pts[i + 1].utc)
        {
          double dt = (double)(d->pts[i + 1].utc - d->pts[i].utc);
          double u = dt > 1.0 ? (double)(utc - d->pts[i].utc) / dt : 0.0;
          double h1 = d->pts[i].ft;
          double h2 = d->pts[i + 1].ft;
          *ft_out = (float)(0.5 * (h1 + h2) + 0.5 * (h1 - h2) * cos(M_PI * u));
          if (trend_out != NULL)
            {
              *trend_out = (h2 >= h1) ? 1 : -1;
            }

          return true;
        }
    }

  /* Smoothly extrapolate up to 6 h past either end using a 6.2 h half-period */
  if (utc < d->pts[0].utc)
    {
      double dt = (double)(d->pts[0].utc - utc);
      double u = dt / (6.2 * 3600.0);
      if (u > 1.0) u = 1.0;
      double h0 = d->pts[0].ft;
      double h1 = d->pts[1].ft;
      *ft_out = (float)(0.5 * (h0 + h1) + 0.5 * (h0 - h1) * cos(M_PI * u));
      if (trend_out != NULL) *trend_out = (h0 >= h1) ? 1 : -1;
      return true;
    }

  if (utc > d->pts[d->npts - 1].utc)
    {
      double dt = (double)(utc - d->pts[d->npts - 1].utc);
      double u = dt / (6.2 * 3600.0);
      if (u > 1.0) u = 1.0;
      double h0 = d->pts[d->npts - 1].ft;
      double h1 = d->pts[d->npts - 2].ft;
      *ft_out = (float)(0.5 * (h0 + h1) + 0.5 * (h0 - h1) * cos(M_PI * u));
      if (trend_out != NULL) *trend_out = (h1 >= h0) ? 1 : -1;
      return true;
    }

  return false;
}

/* Evaluate tide height using the true harmonic curve when available,
 * falling back to raised-cosine interpolation for custom/cached stations.
 */

static bool tide_eval_curve(const struct tide_harm_day_s *hd,
                            const struct tide_data_s *d, time_t utc,
                            float *ft_out, int *trend_out)
{
  if (hd != NULL && hd->valid)
    {
      float dh = 0.0f;
      *ft_out = tide_harm_eval(hd, utc, &dh);
      if (trend_out != NULL)
        {
          *trend_out = (dh >= 0.0f) ? 1 : -1;
        }

      return true;
    }

  return tide_eval_height(d, utc, ft_out, trend_out);
}

static void tide_fmt_hm(int min_from_mid, char *out, size_t sz, bool short_fmt)
{
  int m;
  int h;
  int mi;
  const char *ap;

  if (min_from_mid < 0)
    {
      snprintf(out, sz, "--:--");
      return;
    }

  m = ((min_from_mid % 1440) + 1440) % 1440;
  h = m / 60;
  mi = m % 60;
  ap = h >= 12 ? (short_fmt ? "p" : " PM") : (short_fmt ? "a" : " AM");
  h = h % 12;
  if (h == 0)
    {
      h = 12;
    }

  snprintf(out, sz, "%d:%02d%s", h, mi, ap);
}

/* Exact US DST rule: 2nd Sunday of March 02:00 std -> 1st Sunday of Nov 01:00 std */

static int tide_dow(int y, int m, int d)
{
  static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
  if (m < 3) y--;
  return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

static bool tide_is_us_dst(time_t utc, int std_min)
{
  time_t std = utc + (time_t)std_min * 60;
  struct tm tm;
  int y;
  int mar_sun2;
  int nov_sun1;
  int hm;

  gmtime_r(&std, &tm);
  y = tm.tm_year + 1900;
  hm = tm.tm_hour * 60 + tm.tm_min;

  if (tm.tm_mon + 1 < 3 || tm.tm_mon + 1 > 11)
    {
      return false;
    }

  if (tm.tm_mon + 1 > 3 && tm.tm_mon + 1 < 11)
    {
      return true;
    }

  if (tm.tm_mon + 1 == 3)
    {
      mar_sun2 = 8 + ((7 - tide_dow(y, 3, 1)) % 7);
      return tm.tm_mday > mar_sun2 || (tm.tm_mday == mar_sun2 && hm >= 120);
    }

  nov_sun1 = 1 + ((7 - tide_dow(y, 11, 1)) % 7);
  return tm.tm_mday < nov_sun1 || (tm.tm_mday == nov_sun1 && hm < 60);
}

static int tide_station_utcoff_min(const char *st, double lon, time_t utc)
{
  int std_min;
  bool use_dst = false;

  if (st != NULL && st[0] != '\0')
    {
      if (strcmp(st, "HI") == 0)
        {
          std_min = -600;
        }
      else if (strcmp(st, "AK") == 0)
        {
          std_min = (lon < -169.5) ? -600 : -540;
          use_dst = true;
        }
      else if (strcmp(st, "PR") == 0 || strcmp(st, "VI") == 0)
        {
          std_min = -240;
        }
      else if (strcmp(st, "BE") == 0)
        {
          std_min = -240;
          use_dst = true;
        }
      else if (strcmp(st, "CA") == 0 || strcmp(st, "WA") == 0 ||
               strcmp(st, "OR") == 0)
        {
          std_min = -480;
          use_dst = true;
        }
      else if (strcmp(st, "TX") == 0 || strcmp(st, "LA") == 0 ||
               strcmp(st, "MS") == 0 || strcmp(st, "AL") == 0)
        {
          std_min = -360;
          use_dst = true;
        }
      else if (strcmp(st, "FL") == 0)
        {
          std_min = (lon < -85.2) ? -360 : -300;
          use_dst = true;
        }
      else if (strcmp(st, "ME") == 0 || strcmp(st, "NH") == 0 ||
               strcmp(st, "MA") == 0 || strcmp(st, "RI") == 0 ||
               strcmp(st, "CT") == 0 || strcmp(st, "NY") == 0 ||
               strcmp(st, "NJ") == 0 || strcmp(st, "PA") == 0 ||
               strcmp(st, "DE") == 0 || strcmp(st, "MD") == 0 ||
               strcmp(st, "DC") == 0 || strcmp(st, "VA") == 0 ||
               strcmp(st, "NC") == 0 || strcmp(st, "SC") == 0 ||
               strcmp(st, "GA") == 0)
        {
          std_min = -300;
          use_dst = true;
        }
      else
        {
          std_min = (int)floor(lon / 15.0 + 0.5) * 60;
        }
    }
  else
    {
      std_min = (int)floor(lon / 15.0 + 0.5) * 60;
    }

  if (use_dst && tide_is_us_dst(utc, std_min))
    {
      return std_min + 60;
    }

  return std_min;
}

/* 31-day solar summary centered on today (index 15 = today, 0 = -15d, 30 = +15d) */

#define TIDE_SOLAR_DAYS 31

struct tide_solar30_s
{
  int    rise_min[TIDE_SOLAR_DAYS];
  int    set_min[TIDE_SOLAR_DAYS];
  int    dawn_min[TIDE_SOLAR_DAYS];
  int    dusk_min[TIDE_SOLAR_DAYS];
  int    daylight_sec[TIDE_SOLAR_DAYS];
  time_t day_mid_local[TIDE_SOLAR_DAYS];
  float  min_dl_min;
  float  max_dl_min;
  int    delta_30d_min;
};

/* OUT keeps its contents between calls */

static void tide_compute_solar30(time_t now_utc, const char *st,
                                 double lat, double lon,
                                 struct tide_solar30_s *out)
{
  static time_t for_day = -1;
  static double for_lat;
  static double for_lon;
  static int for_off;
  int off0 = tide_station_utcoff_min(st, lon, now_utc);
  time_t day = (now_utc + (time_t)off0 * 60) / 86400;
  bool first = true;

  /* 30 days of sun times take over a second: once a day and place */

  if (day == for_day && lat == for_lat && lon == for_lon && off0 == for_off)
    {
      return;
    }

  for_day = day;
  for_lat = lat;
  for_lon = lon;
  for_off = off0;
  memset(out, 0, sizeof(*out));
  for (int i = 0; i < TIDE_SOLAR_DAYS; i++)
    {
      int day_off = i - 15;
      time_t day_utc = now_utc + (time_t)day_off * 86400;
      int off = tide_station_utcoff_min(st, lon, day_utc);
      time_t loc = day_utc + (time_t)off * 60;
      time_t mid_loc = loc - (loc % 86400);
      time_t mid_utc;
      float dl_m;

      if (loc < 0 && (loc % 86400) != 0)
        {
          mid_loc -= 86400;
        }

      mid_utc = mid_loc - (time_t)off * 60;
      out->day_mid_local[i] = mid_loc;
      astro_solar_times_for_day(mid_utc, lat, lon, off,
                                &out->rise_min[i], &out->set_min[i], NULL,
                                &out->dawn_min[i], &out->dusk_min[i],
                                &out->daylight_sec[i]);

      dl_m = (float)out->daylight_sec[i] / 60.0f;
      if (first)
        {
          out->min_dl_min = dl_m;
          out->max_dl_min = dl_m;
          first = false;
        }
      else
        {
          if (dl_m < out->min_dl_min) out->min_dl_min = dl_m;
          if (dl_m > out->max_dl_min) out->max_dl_min = dl_m;
        }
    }

  out->delta_30d_min =
    (out->daylight_sec[TIDE_SOLAR_DAYS - 1] - out->daylight_sec[0]) / 60;
}

#ifndef TIDES_HOST_TEST
static void tide_fmt_utc(time_t utc, int utcoff_min, char *out, size_t sz,
                         bool short_fmt)
{
  time_t local = utc + (time_t)utcoff_min * 60;
  struct tm tm;

  gmtime_r(&local, &tm);
  tide_fmt_hm(tm.tm_hour * 60 + tm.tm_min, out, sz, short_fmt);
}
#endif

/* =========================================================================
 * Velvet-smooth Bayer-dithered RGB565 rendering primitives
 * ========================================================================= */

static inline uint16_t rgb565_dither(int x, int y, int r, int g, int b)
{
  static const int8_t bayer[4] = { 0, 2, 3, 1 };
  int d = bayer[((y & 1) << 1) | (x & 1)];
  int r5 = (r + d * 2);
  int g6 = (g + d);
  int b5 = (b + d * 2);

  if (r5 < 0) r5 = 0; else if (r5 > 255) r5 = 255;
  if (g6 < 0) g6 = 0; else if (g6 > 255) g6 = 255;
  if (b5 < 0) b5 = 0; else if (b5 > 255) b5 = 255;

  return (uint16_t)(((r5 >> 3) << 11) | ((g6 >> 2) << 5) | (b5 >> 3));
}

static inline void px_set(uint16_t *fb, int w, int h, int x, int y,
                          int r, int g, int b)
{
  if (x >= 0 && x < w && y >= 0 && y < h)
    {
      fb[y * w + x] = rgb565_dither(x, y, r, g, b);
    }
}

static inline void px_blend(uint16_t *fb, int w, int h, int x, int y,
                            int r, int g, int b, int a)
{
  uint16_t dst;
  int dr;
  int dg;
  int db;
  int ia;

  if (x < 0 || x >= w || y < 0 || y >= h || a <= 0)
    {
      return;
    }

  if (a >= 255)
    {
      fb[y * w + x] = rgb565_dither(x, y, r, g, b);
      return;
    }

  dst = fb[y * w + x];
  dr = ((dst >> 11) & 31) * 255 / 31;
  dg = ((dst >> 5) & 63) * 255 / 63;
  db = (dst & 31) * 255 / 31;
  ia = 255 - a;
  fb[y * w + x] = rgb565_dither(x, y,
                                (r * a + dr * ia) >> 8,
                                (g * a + dg * ia) >> 8,
                                (b * a + db * ia) >> 8);
}

static void draw_vgrad3(uint16_t *fb, int w, int h,
                        int r0, int g0, int b0,
                        int r1, int g1, int b1,
                        int r2, int g2, int b2)
{
  int mid = h / 2;

  for (int y = 0; y < h; y++)
    {
      int r;
      int g;
      int b;

      if (y < mid)
        {
          int t = (y * 256) / (mid > 0 ? mid : 1);
          r = r0 + (((r1 - r0) * t) >> 8);
          g = g0 + (((g1 - g0) * t) >> 8);
          b = b0 + (((b1 - b0) * t) >> 8);
        }
      else
        {
          int span = h - mid;
          int t = ((y - mid) * 256) / (span > 0 ? span : 1);
          r = r1 + (((r2 - r1) * t) >> 8);
          g = g1 + (((g2 - g1) * t) >> 8);
          b = b1 + (((b2 - b1) * t) >> 8);
        }

      /* The dither pattern repeats every second pixel */

      uint16_t c[2];
      uint16_t *row = fb + y * w;

      c[0] = rgb565_dither(0, y, r, g, b);
      c[1] = rgb565_dither(1, y, r, g, b);
      for (int x = 0; x < w; x++)
        {
          row[x] = c[x & 1];
        }
    }
}

/* k = 256 - d2 * 256 / r2 needs a division per pixel, slow without a divide
 * instruction (all four CPUs).  d2 grows by 2 * dx + 1 from the centre line
 * outwards, so quotient and remainder are carried along instead.
 */

static void draw_glow(uint16_t *fb, int w, int h, int cx, int cy, int rad,
                      int r, int g, int b, int max_a)
{
  int r2 = rad * rad;
  int x0 = cx - rad;
  int x1 = cx + rad;
  int y0 = cy - rad;
  int y1 = cy + rad;

  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= w) x1 = w - 1;
  if (y1 >= h) y1 = h - 1;

  for (int y = y0; y <= y1; y++)
    {
      int dy = y - cy;
      int d2 = dy * dy;
      int q = d2 * 256 / r2;
      int rem = d2 * 256 - q * r2;

      for (int dx = 0; d2 < r2; dx++)
        {
          int k = 256 - q;
          int a = (max_a * k * k) >> 16;

          if (a <= 0)
            {
              break;                       /* only gets weaker further out */
            }

          if (cx + dx >= x0 && cx + dx <= x1)
            {
              px_blend(fb, w, h, cx + dx, y, r, g, b, a);
            }

          if (dx > 0 && cx - dx >= x0 && cx - dx <= x1)
            {
              px_blend(fb, w, h, cx - dx, y, r, g, b, a);
            }

          d2 += 2 * dx + 1;
          rem += (2 * dx + 1) * 256;
          while (rem >= r2)
            {
              rem -= r2;
              q++;
            }
        }
    }
}

static void draw_aa_circle(uint16_t *fb, int w, int h, float cx, float cy,
                           float rad, int r, int g, int b, int max_a)
{
  int x0 = (int)floorf(cx - rad - 1.5f);
  int x1 = (int)ceilf(cx + rad + 1.5f);
  int y0 = (int)floorf(cy - rad - 1.5f);
  int y1 = (int)ceilf(cy + rad + 1.5f);

  for (int y = y0; y <= y1; y++)
    {
      for (int x = x0; x <= x1; x++)
        {
          float dx = (float)x - cx;
          float dy = (float)y - cy;
          float dist = sqrtf(dx * dx + dy * dy);
          float cov = rad + 0.5f - dist;
          if (cov > 0.0f)
            {
              if (cov > 1.0f)
                {
                  cov = 1.0f;
                }

              px_blend(fb, w, h, x, y, r, g, b, (int)(cov * (float)max_a));
            }
        }
    }
}

static void draw_glass_card(uint16_t *fb, int w, int h,
                            int x, int y, int cw, int ch, int rad,
                            int fr, int fg, int fb_, int fa,
                            int br, int bg, int bb, int ba)
{
  int x0 = x;
  int y0 = y;
  int x1 = x + cw - 1;
  int y1 = y + ch - 1;

  for (int py = y0; py <= y1; py++)
    {
      for (int px = x0; px <= x1; px++)
        {
          int lx = px < x0 + rad ? (x0 + rad - px) :
                   px > x1 - rad ? (px - (x1 - rad)) : 0;
          int ly = py < y0 + rad ? (y0 + rad - py) :
                   py > y1 - rad ? (py - (y1 - rad)) : 0;
          bool corner = lx > 0 && ly > 0;
          float dist = corner ? sqrtf((float)(lx * lx + ly * ly)) : 0.0f;

          if (corner && dist > (float)rad + 0.5f)
            {
              continue;
            }

          if (py == y0 || py == y1 || px == x0 || px == x1 ||
              (corner && dist > (float)rad - 0.8f))
            {
              int ta = (py <= y0 + rad) ? ba : (ba * 55 / 100);
              px_blend(fb, w, h, px, py, br, bg, bb, ta);
            }
          else
            {
              px_blend(fb, w, h, px, py, fr, fg, fb_, fa);
            }
        }
    }
}

/* Photorealistic 3D-lit Moon disk with procedural lunar maria & earthshine */

static float moon_maria_shade(float nx, float ny, float nz)
{
  /* Smooth harmonic basin approximation suggesting real lunar maria */

  float m1 = sinf(nx * 3.1f + 0.6f) * cosf(ny * 2.7f - 0.4f);
  float m2 = sinf(nx * 5.7f - ny * 3.4f + 1.1f) * 0.45f;
  float m3 = cosf(nx * 9.3f + ny * 8.1f - nz * 2.5f) * 0.22f;
  float m4 = sinf(nx * 17.0f - ny * 15.0f) * 0.10f;
  float b1 = expf(-((nx + 0.26f) * (nx + 0.26f) * 9.0f
                  + (ny + 0.18f) * (ny + 0.18f) * 9.0f));  /* Imbrium */
  float b2 = expf(-((nx - 0.22f) * (nx - 0.22f) * 14.0f
                  + (ny + 0.12f) * (ny + 0.12f) * 14.0f)); /* Serenitatis */
  float b3 = expf(-((nx - 0.36f) * (nx - 0.36f) * 15.0f
                  + (ny - 0.08f) * (ny - 0.08f) * 15.0f)); /* Tranquillitatis */
  float b4 = expf(-((nx + 0.48f) * (nx + 0.48f) * 6.0f
                  + (ny - 0.05f) * (ny - 0.05f) * 4.5f));  /* Procellarum */
  float albedo = 0.88f + 0.09f * (m1 + m2 + m3 + m4)
               - 0.24f * (b1 + 0.85f * b2 + 0.90f * b3 + 0.72f * b4);

  if (albedo < 0.44f) albedo = 0.44f;
  if (albedo > 1.0f)  albedo = 1.0f;
  return albedo;
}

/* Surface brightness of the moon, the same for every phase: computed once per
 * disk size (about ten sine, exponential and power functions per pixel).
 * Without memory for the table it is computed each time.
 */

static float moon_surface(int dx, int dy, int rad, float nx, float ny,
                          float nz, float *limb)
{
  static float *tab;
  static int tab_rad;
  int side = 2 * rad + 3;
  float *e;

  if (tab_rad != rad)
    {
      free(tab);
      tab = calloc((size_t)(side * side), 2 * sizeof(float));
      tab_rad = rad;
    }

  if (tab == NULL)
    {
      *limb = 0.80f + 0.20f * powf(nz, 0.45f);
      return moon_maria_shade(nx, ny, nz);
    }

  e = tab + 2 * ((dy + rad + 1) * side + dx + rad + 1);
  if (e[0] == 0.0f)                        /* a real value is >= 0.44 */
    {
      e[1] = 0.80f + 0.20f * powf(nz, 0.45f);
      e[0] = moon_maria_shade(nx, ny, nz);
    }

  *limb = e[1];
  return e[0];
}

static void draw_moon_disk(uint16_t *fb, int w, int h,
                           int cx, int cy, int rad, double phase_deg)
{
  double phi = ASTRO_DEG2RAD(phase_deg);
  float lx = (float)sin(phi);
  float ly = -0.08f;
  float lz = (float)(-cos(phi));
  float lnorm = sqrtf(lx * lx + ly * ly + lz * lz);
  int lit_pct = (int)(50.0 * (1.0 - cos(phi)) + 0.5);

  lx /= lnorm;
  ly /= lnorm;
  lz /= lnorm;

  /* Outer silver-blue halo scaled gently by illumination */

  draw_glow(fb, w, h, cx, cy, rad + rad * 75 / 100,
            175, 200, 245, 24 + lit_pct * 48 / 100);

  for (int dy = -rad - 1; dy <= rad + 1; dy++)
    {
      for (int dx = -rad - 1; dx <= rad + 1; dx++)
        {
          float nx = (float)dx / (float)rad;
          float ny = (float)dy / (float)rad;
          float r2 = nx * nx + ny * ny;

          if (r2 > 1.06f)
            {
              continue;
            }

          float dist = sqrtf(r2);
          float cov = ((float)rad + 0.5f - dist * (float)rad);
          if (cov <= 0.0f)
            {
              continue;
            }

          if (cov > 1.0f) cov = 1.0f;

          float nz = r2 < 1.0f ? sqrtf(1.0f - r2) : 0.0f;
          float ndotl = nx * lx + ny * ly + nz * lz;
          float lit = 0.0f;
          if (ndotl > 0.0f)
            {
              /* Soft lunar Lommel-Seeliger-like roll-off near terminator */
              lit = powf(ndotl, 0.58f);
            }

          float limb;
          float alb = moon_surface(dx, dy, rad, nx, ny, nz, &limb);
          float shade = 0.075f + 0.925f * lit;
          float val = shade * alb * limb;

          /* Slightly cool earthshine on dark side, warm cream on lit side */
          int rr = (int)((160.0f * 0.075f + 244.0f * 0.925f * lit) * alb * limb);
          int gg = (int)((182.0f * 0.075f + 240.0f * 0.925f * lit) * alb * limb);
          int bb = (int)((225.0f * 0.075f + 228.0f * 0.925f * lit) * alb * limb);
          (void)val;

          if (rr > 255) rr = 255;
          if (gg > 255) gg = 255;
          if (bb > 255) bb = 255;

          px_blend(fb, w, h, cx + dx, cy + dy, rr, gg, bb,
                   (int)(cov * 255.0f));
        }
    }
}

/* =========================================================================
 * Scene renderers (pure RGB565 pixel buffers, shared with host visual test)
 * ========================================================================= */

static void draw_page_dots_bg(uint16_t *fb, int w, int h, int screen)
{
  int y = h - 13;
  int n = g_wx_on ? TIDE_NSCREENS : TIDE_NSCREENS - 2;
  int total_w = 16 + (n - 1) * 6 + (n - 1) * 8;
  int x = (w - total_w) / 2;

  for (int i = 0; i < TIDE_NSCREENS; i++)
    {
      if (!tide_screen_on(g_screen_order[i]))
        {
          continue;
        }

      if (g_screen_order[i] == screen)
        {
          draw_glass_card(fb, w, h, x, y - 3, 16, 6, 3,
                          255, 255, 255, 235, 255, 255, 255, 235);
          x += 16 + 8;
        }
      else
        {
          draw_aa_circle(fb, w, h, (float)(x + 3), (float)y, 2.7f,
                         255, 255, 255, 95);
          x += 6 + 8;
        }
    }
}

static void tide_wave_metrics(int w, int h, int *x0, int *x1,
                              int *ytop, int *ybot)
{
  *x0 = TIDE_SMALL ? 38 : 46;
  *x1 = w - (TIDE_SMALL ? 12 : 16);
  *ytop = TIDE_SMALL ? 104 : 112;
  *ybot = h - (TIDE_SMALL ? 40 : 44);
}

static float tide_y_step(float min_ft, float max_ft, int plot_h, bool imperial)
{
  static const float imp_steps[] = { 0.5f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 10.0f, 20.0f };
  static const float met_steps[] = { 0.2f, 0.5f, 1.0f, 2.0f, 5.0f };
  const float *steps = imperial ? imp_steps : met_steps;
  int n = imperial ? (int)(sizeof(imp_steps) / sizeof(imp_steps[0]))
                   : (int)(sizeof(met_steps) / sizeof(met_steps[0]));
  float scale = imperial ? 1.0f : 0.3048f;
  float span = (max_ft - min_ft) * scale;
  float need;

  if (plot_h < 20) plot_h = 20;
  if (span < 0.2f) span = 0.2f;
  need = span * 18.0f / (float)plot_h;

  for (int i = 0; i < n; i++)
    {
      if (steps[i] >= need)
        {
          return steps[i];
        }
    }

  return steps[n - 1];
}

static void tide_fmt_y_tick(float val, float step, bool imperial,
                            char *out, size_t sz)
{
  if (fabsf(val) < 0.01f)
    {
      snprintf(out, sz, imperial ? "0'" : "0m");
      return;
    }

  if (imperial)
    {
      if (step >= 1.0f)
        {
          snprintf(out, sz, "%+.0f'", (double)val);
        }
      else
        {
          snprintf(out, sz, "%+.1f'", (double)val);
        }
    }
  else
    {
      if (step >= 1.0f)
        {
          snprintf(out, sz, "%+.0fm", (double)val);
        }
      else
        {
          snprintf(out, sz, "%+.1f", (double)val);
        }
    }
}

static void render_scene_wave(uint16_t *fb, int w, int h,
                              const struct tide_harm_day_s *hd,
                              const struct tide_data_s *data,
                              time_t now_utc, int utcoff_min,
                              bool imperial,
                              int *now_px_x, int *now_px_y,
                              float *min_ft_out, float *max_ft_out)
{
  int x0;
  int x1;
  int ytop;
  int ybot;
  time_t local_sec = now_utc + (time_t)utcoff_min * 60;
  time_t mid_local = local_sec - (local_sec % 86400);
  time_t mid_utc;
  float min_ft = -0.5f;
  float max_ft = 6.0f;
  float span;
  int n_cols;

  if (local_sec < 0 && (local_sec % 86400) != 0)
    {
      mid_local -= 86400;
    }

  mid_utc = mid_local - (time_t)utcoff_min * 60;

  draw_vgrad3(fb, w, h,
              4, 15, 32,      /* abyssal indigo top */
              8, 34, 62,      /* pelagic midnight mid */
              11, 56, 86);    /* deep teal horizon bottom */
  draw_glow(fb, w, h, w / 3, 28, w / 2, 36, 130, 195, 34);

  tide_wave_metrics(w, h, &x0, &x1, &ytop, &ybot);
  n_cols = x1 - x0;

  /* Auto-scale vertical range from today's turning points */

  if (data->valid && data->npts >= 2)
    {
      bool first = true;
      for (int i = 0; i < data->npts; i++)
        {
          if (data->pts[i].utc >= mid_utc - 6 * 3600 &&
              data->pts[i].utc <= mid_utc + 30 * 3600)
            {
              if (first)
                {
                  min_ft = data->pts[i].ft;
                  max_ft = data->pts[i].ft;
                  first = false;
                }
              else
                {
                  if (data->pts[i].ft < min_ft) min_ft = data->pts[i].ft;
                  if (data->pts[i].ft > max_ft) max_ft = data->pts[i].ft;
                }
            }
        }

      float pad = (max_ft - min_ft) * 0.16f;
      if (pad < 0.8f) pad = 0.8f;
      min_ft -= pad;
      max_ft += pad;
    }

  /* Ensure a negative tick label fits neatly when lows drop below MLLW */
  {
    float scale = imperial ? 1.0f : 0.3048f;
    float step_u = tide_y_step(min_ft, max_ft, ybot - ytop, imperial);
    if (min_ft < 0.0f)
      {
        float min_u = min_ft * scale;
        float tick_lo = floorf(min_u / step_u) * step_u;
        if (min_u - tick_lo > 0.0f && min_u - tick_lo <= 0.35f * step_u)
          {
            min_ft = (tick_lo - 0.05f * step_u) / scale;
          }
      }
  }

  span = max_ft - min_ft;
  if (span < 1.0f) span = 1.0f;
  if (min_ft_out != NULL) *min_ft_out = min_ft;
  if (max_ft_out != NULL) *max_ft_out = max_ft;

  /* Horizontal Y-axis gridlines (brighter dashed line at MLLW = 0) */
  {
    float scale = imperial ? 1.0f : 0.3048f;
    float step_u = tide_y_step(min_ft, max_ft, ybot - ytop, imperial);
    float min_u = min_ft * scale;
    float max_u = max_ft * scale;
    int k0 = (int)ceilf(min_u / step_u);
    int k1 = (int)floorf(max_u / step_u);

    for (int k = k0; k <= k1; k++)
      {
        float v_ft = ((float)k * step_u) / scale;
        int gy = ybot - (int)((v_ft - min_ft) / span * (float)(ybot - ytop));

        if (gy < ytop || gy > ybot)
          {
            continue;
          }

        if (k == 0)
          {
            for (int x = x0; x <= x1; x += 6)
              {
                px_blend(fb, w, h, x, gy, 130, 195, 230, 72);
                if (x + 1 <= x1) px_blend(fb, w, h, x + 1, gy, 130, 195, 230, 72);
                if (x + 2 <= x1) px_blend(fb, w, h, x + 2, gy, 130, 195, 230, 72);
              }
          }
        else
          {
            for (int x = x0; x <= x1; x += 4)
              {
                px_blend(fb, w, h, x, gy, 145, 205, 238, 30);
              }
          }
      }
  }

  for (int x = x0; x <= x1; x++)
    {
      px_blend(fb, w, h, x, ybot, 150, 210, 240, 58);
    }

  /* Soft vertical hour ticks (6a, 12p, 6p) */

  for (int hr = 6; hr <= 18; hr += 6)
    {
      int tx = x0 + (n_cols * hr) / 24;
      for (int y = ytop; y <= ybot; y += 5)
        {
          px_blend(fb, w, h, tx, y, 160, 215, 245, 28);
        }
    }

  /* Draw smooth tide curve with gradient ocean fill & luminous stroke */

  float prev_y = -1.0f;
  int nx = -1;
  int ny = -1;

  for (int x = x0; x <= x1; x++)
    {
      double frac = (double)(x - x0) / (double)(n_cols > 0 ? n_cols : 1);
      time_t t = mid_utc + (time_t)(frac * 86400.0);
      float ft = 0.0f;
      bool ok = tide_eval_curve(hd, data, t, &ft, NULL);
      if (!ok)
        {
          /* Graceful sine preview while offline / fetching */
          ft = (min_ft + max_ft) * 0.5f
             + (max_ft - min_ft) * 0.25f * sinf((float)(frac * 4.0 * M_PI));
        }

      float cy = (float)ybot - ((ft - min_ft) / span) * (float)(ybot - ytop);
      if (cy < (float)ytop) cy = (float)ytop;
      if (cy > (float)ybot) cy = (float)ybot;

      int iy = (int)(cy + 0.5f);
      bool past = (t <= now_utc);

      /* Translucent fill beneath curve */
      for (int y = iy; y <= ybot; y++)
        {
          int dy = y - iy;
          int depth = ybot - iy;
          int k = depth > 0 ? (255 - (dy * 210) / depth) : 120;
          int a = (past ? 95 : 130) * k / 255;
          px_blend(fb, w, h, x, y, 42, 188, 232, a);
        }

      /* Soft outer glow around curve */
      for (int g = -3; g <= 3; g++)
        {
          int ga = (4 - abs(g)) * (past ? 20 : 32);
          px_blend(fb, w, h, x, iy + g, 90, 230, 255, ga);
        }

      /* Crisp anti-aliased curve core */
      float fy0 = prev_y < 0.0f ? cy : prev_y;
      float ylo = fy0 < cy ? fy0 : cy;
      float yhi = fy0 > cy ? fy0 : cy;
      for (float sy = ylo - 1.0f; sy <= yhi + 1.0f; sy += 0.5f)
        {
          int isy = (int)floorf(sy);
          float d = fabsf(sy - cy);
          int ca = d < 1.0f ? 255 : 190;
          if (past)
            {
              px_blend(fb, w, h, x, isy, 125, 225, 250, ca * 82 / 100);
            }
          else
            {
              px_blend(fb, w, h, x, isy, 115, 240, 255, ca);
            }
        }

      if (abs((int)(t - now_utc)) <= (86400 / (n_cols > 0 ? n_cols : 1)))
        {
          nx = x;
          ny = iy;
        }

      prev_y = cy;
    }

  /* High/Low pins on today's curve */

  if (data->valid)
    {
      for (int i = 0; i < data->npts; i++)
        {
          if (data->pts[i].utc >= mid_utc &&
              data->pts[i].utc <= mid_utc + 86400)
            {
              double frac = (double)(data->pts[i].utc - mid_utc) / 86400.0;
              int px = x0 + (int)(frac * (double)n_cols + 0.5);
              float py = (float)ybot
                       - ((data->pts[i].ft - min_ft) / span)
                       * (float)(ybot - ytop);
              if (data->pts[i].type == 'H')
                {
                  draw_aa_circle(fb, w, h, (float)px, py, 3.8f,
                                 96, 238, 255, 255);
                }
              else
                {
                  draw_aa_circle(fb, w, h, (float)px, py, 3.8f,
                                 255, 178, 92, 255);
                }

              draw_aa_circle(fb, w, h, (float)px, py, 1.8f,
                             255, 255, 255, 245);
            }
        }
    }

  /* Current time vertical hairline + luminous orb */

  if (nx >= x0 && nx <= x1 && ny >= ytop && ny <= ybot)
    {
      for (int y = ytop; y <= ybot; y++)
        {
          px_blend(fb, w, h, nx, y, 255, 255, 255, 48);
        }

      draw_glow(fb, w, h, nx, ny, 16, 110, 240, 255, 150);
      draw_aa_circle(fb, w, h, (float)nx, (float)ny, 5.0f, 110, 240, 255, 255);
      draw_aa_circle(fb, w, h, (float)nx, (float)ny, 3.0f, 255, 255, 255, 255);
    }

  if (now_px_x != NULL) *now_px_x = nx;
  if (now_px_y != NULL) *now_px_y = ny;

  draw_page_dots_bg(fb, w, h, TS_WAVE);
}

static void render_scene_sun(uint16_t *fb, int w, int h,
                             const struct astro_day_s *astro,
                             int *card_y_out, int *card_h_out)
{
  double alt = astro->sun_alt_deg;
  int x0 = TIDE_SMALL ? 18 : 28;
  int x1 = w - (TIDE_SMALL ? 18 : 28);
  int horiz_y = TIDE_SMALL ? 122 : 138;
  int amp = TIDE_SMALL ? 62 : 76;
  int card_h = TIDE_SMALL ? 64 : 74;
  int card_y = h - (TIDE_SMALL ? 90 : 102);

  if (alt < -6.0)
    {
      /* Deep indigo night */
      draw_vgrad3(fb, w, h, 5, 9, 24, 10, 20, 48, 22, 34, 68);
      draw_glow(fb, w, h, w / 2, horiz_y, w / 2, 60, 95, 165, 36);
    }
  else if (alt < 8.0)
    {
      /* Golden hour / dawn / dusk */
      draw_vgrad3(fb, w, h, 18, 22, 54, 78, 46, 86, 182, 92, 68);
      draw_glow(fb, w, h, w / 2, horiz_y, w * 55 / 100, 255, 168, 92, 65);
    }
  else
    {
      /* Rich clear sky daylight */
      draw_vgrad3(fb, w, h, 12, 42, 82, 22, 76, 126, 48, 118, 168);
      draw_glow(fb, w, h, w / 2, horiz_y - amp / 2, w / 2, 255, 225, 150, 40);
    }

  /* Horizon line */

  for (int x = x0; x <= x1; x++)
    {
      px_blend(fb, w, h, x, horiz_y, 255, 240, 210, 95);
    }

  /* Solar arc across 24 hours: sunrise at 0.25..sunset at 0.75 */

  int rise_m = astro->sun_valid ? astro->sunrise_min : 360;
  int set_m  = astro->sun_valid ? astro->sunset_min  : 1080;
  int now_m  = -1;

  if (astro->sun_valid && set_m > rise_m)
    {
      now_m = rise_m + (int)(astro->sun_progress * (double)(set_m - rise_m));
    }

  int n_cols = x1 - x0;
  int sun_x = -1;
  int sun_y = -1;
  bool sun_up = false;

  for (int x = x0; x <= x1; x++)
    {
      double u = (double)(x - x0) / (double)(n_cols > 0 ? n_cols : 1);
      int y;

      if (u >= 0.20 && u <= 0.80)
        {
          double s = (u - 0.20) / 0.60;
          y = horiz_y - (int)(sin(s * M_PI) * (double)amp);
          bool passed = (astro->sun_valid && astro->sun_progress >= s);
          int ar = passed ? 255 : 255;
          int ag = passed ? 214 : 230;
          int ab = passed ? 102 : 185;
          int aa = passed ? 235 : 92;

          for (int g = -2; g <= 2; g++)
            {
              if (passed)
                {
                  px_blend(fb, w, h, x, y + g, 255, 200, 80, (3 - abs(g)) * 28);
                }
            }

          px_blend(fb, w, h, x, y, ar, ag, ab, aa);
          px_blend(fb, w, h, x, y + 1, ar, ag, ab, aa * 75 / 100);
        }
      else
        {
          /* Subtle night arc below horizon */
          double s = (u < 0.20) ? (u / 0.20 * 0.5) : (0.5 + (u - 0.80) / 0.20 * 0.5);
          y = horiz_y + (int)(sin(s * M_PI) * (double)(TIDE_SMALL ? 16 : 20));
          if ((x & 3) == 0)
            {
              px_blend(fb, w, h, x, y, 160, 195, 235, 70);
            }
        }
    }

  /* Sunrise & Sunset horizon dots */

  int rx = x0 + (n_cols * 20) / 100;
  int sx = x0 + (n_cols * 80) / 100;
  draw_aa_circle(fb, w, h, (float)rx, (float)horiz_y, 3.2f, 255, 206, 98, 255);
  draw_aa_circle(fb, w, h, (float)sx, (float)horiz_y, 3.2f, 255, 148, 86, 255);

  /* Glowing Sun orb */

  if (astro->sun_valid && astro->sun_progress >= 0.0 &&
      astro->sun_progress <= 1.0)
    {
      double u = 0.20 + astro->sun_progress * 0.60;
      sun_x = x0 + (int)(u * (double)n_cols);
      sun_y = horiz_y - (int)(sin(astro->sun_progress * M_PI) * (double)amp);
      sun_up = true;
    }
  else
    {
      sun_x = (astro->sun_progress < 0.0) ? rx : sx;
      sun_y = horiz_y + 2;
    }

  (void)now_m;
  if (sun_up)
    {
      draw_glow(fb, w, h, sun_x, sun_y, TIDE_SMALL ? 26 : 32,
                255, 200, 72, 165);
      draw_aa_circle(fb, w, h, (float)sun_x, (float)sun_y,
                     TIDE_SMALL ? 7.0f : 8.5f, 255, 224, 118, 255);
      draw_aa_circle(fb, w, h, (float)sun_x, (float)sun_y,
                     TIDE_SMALL ? 4.5f : 5.5f, 255, 250, 224, 255);
    }
  else
    {
      draw_glow(fb, w, h, sun_x, sun_y, 14, 255, 168, 92, 95);
      draw_aa_circle(fb, w, h, (float)sun_x, (float)sun_y, 4.0f,
                     255, 198, 128, 220);
    }

  /* Three frosted glass stat cards at bottom */

  int gap = TIDE_SMALL ? 8 : 12;
  int pad = TIDE_SMALL ? 12 : 18;
  int cw = (w - 2 * pad - 2 * gap) / 3;

  for (int i = 0; i < 3; i++)
    {
      draw_glass_card(fb, w, h, pad + i * (cw + gap), card_y, cw, card_h, 12,
                      255, 255, 255, i == 1 ? 30 : 20,
                      255, 255, 255, 65);
    }

  if (card_y_out != NULL) *card_y_out = card_y;
  if (card_h_out != NULL) *card_h_out = card_h;

  draw_page_dots_bg(fb, w, h, TS_SUN);
}

struct tide_solar30_bounds_s
{
  float t_lo;
  float t_hi;
  float dl_lo;
  float dl_hi;
};

static void tide_solar30_metrics(int w, int h, int *x0, int *x1,
                                 int *ytop, int *ybot)
{
  *x0 = TIDE_SMALL ? 36 : 44;
  *x1 = w - (TIDE_SMALL ? 42 : 48);
  *ytop = TIDE_SMALL ? 54 : 62;
  *ybot = TIDE_SMALL ? 196 : 224;
  (void)h;
}

static float tide_time_y_step(float t_lo, float t_hi, int plot_h)
{
  static const float steps[] = { 120.0f, 180.0f, 240.0f, 360.0f };
  float span = t_hi - t_lo;
  float need;

  if (plot_h < 24) plot_h = 24;
  if (span < 60.0f) span = 60.0f;
  need = span * 24.0f / (float)plot_h;

  for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
    {
      if (steps[i] >= need)
        {
          return steps[i];
        }
    }

  return 360.0f;
}

static float tide_dl_y_step(float dl_min, float dl_max, int plot_h)
{
  static const float steps[] = { 5.0f, 10.0f, 15.0f, 20.0f, 30.0f, 60.0f, 120.0f };
  float span = dl_max - dl_min;
  float need;

  if (plot_h < 24) plot_h = 24;
  if (span < 1.0f) span = 1.0f;
  need = span * 24.0f / (float)plot_h;

  for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
    {
      if (steps[i] >= need)
        {
          return steps[i];
        }
    }

  return 120.0f;
}

static void tide_fmt_hour_tick(int min_from_mid, char *out, size_t sz)
{
  int m = min_from_mid;
  int h;
  int mi;
  const char *ap;

  if (m < 0) m = 0;
  if (m >= 1440) m = 0;
  h = m / 60;
  mi = m % 60;
  ap = h >= 12 ? "p" : "a";
  h %= 12;
  if (h == 0) h = 12;

  if (mi == 0)
    {
      snprintf(out, sz, "%d%s", h, ap);
    }
  else
    {
      snprintf(out, sz, "%d:%02d%s", h, mi, ap);
    }
}

static void draw_curve_glow_aa(uint16_t *fb, int w, int h, int x,
                               float py, float prev_y, int ytop, int ybot,
                               int r, int g, int b, int core_a, int glow_a)
{
  int iy = (int)(py + 0.5f);
  float fy0 = prev_y < 0.0f ? py : prev_y;
  float ylo = fy0 < py ? fy0 : py;
  float yhi = fy0 > py ? fy0 : py;

  for (int d = -2; d <= 2; d++)
    {
      int gy = iy + d;
      if (gy >= ytop && gy <= ybot)
        {
          int a = (3 - abs(d)) * glow_a / 3;
          px_blend(fb, w, h, x, gy, r, g, b, a);
        }
    }

  for (float sy = ylo - 0.7f; sy <= yhi + 0.7f; sy += 0.5f)
    {
      int isy = (int)floorf(sy);
      if (isy >= ytop && isy <= ybot)
        {
          px_blend(fb, w, h, x, isy, r, g, b, core_a);
        }
    }
}

static void render_scene_solar30(uint16_t *fb, int w, int h,
                                 const struct tide_solar30_s *s30,
                                 struct tide_solar30_bounds_s *bounds_out)
{
  int x0, x1, ytop, ybot;
  int n_cols;
  int plot_h;
  float t_lo = 1440.0f;
  float t_hi = 0.0f;
  float t_span;
  float dl_lo = s30->min_dl_min;
  float dl_hi = s30->max_dl_min;
  float dl_pad;
  float dl_span;
  bool have_t = false;

  draw_vgrad3(fb, w, h, 6, 12, 30, 11, 22, 48, 17, 29, 56);
  tide_solar30_metrics(w, h, &x0, &x1, &ytop, &ybot);
  n_cols = x1 - x0;
  plot_h = ybot - ytop;

  /* Legend color dots matching the 3 plotted curves */
  {
    int leg_y = TIDE_SMALL ? 31 : 34;
    int lx[3] =
    {
      12,
      TIDE_SMALL ? 112 : 158,
      TIDE_SMALL ? 222 : 316
    };
    draw_aa_circle(fb, w, h, (float)(lx[0] + 3), (float)(leg_y + 7), 3.1f,
                   114, 226, 255, 255);
    draw_aa_circle(fb, w, h, (float)(lx[1] + 3), (float)(leg_y + 7), 3.1f,
                   255, 226, 106, 255);
    draw_aa_circle(fb, w, h, (float)(lx[2] + 3), (float)(leg_y + 7), 3.1f,
                   255, 150, 98, 255);
  }

  /* Subtle dark plot backdrop */
  draw_glass_card(fb, w, h, x0 - 1, ytop - 1, n_cols + 3, plot_h + 3, 6,
                  8, 16, 36, 95, 255, 255, 255, 34);

  /* Soft golden halo behind TODAY */
  draw_glow(fb, w, h, (x0 + x1) / 2, (ytop + ybot) / 2,
            TIDE_SMALL ? 74 : 98, 255, 198, 96, 28);

  /* Left Y-axis clock-time bounds covering all rise & set values */
  for (int i = 0; i < TIDE_SOLAR_DAYS; i++)
    {
      if (s30->rise_min[i] >= 0 && s30->set_min[i] >= 0)
        {
          float r = (float)s30->rise_min[i];
          float s = (float)s30->set_min[i];
          if (!have_t)
            {
              t_lo = r;
              t_hi = s;
              have_t = true;
            }
          else
            {
              if (r < t_lo) t_lo = r;
              if (s > t_hi) t_hi = s;
            }
        }
    }

  if (!have_t)
    {
      t_lo = 360.0f;
      t_hi = 1080.0f;
    }

  t_lo = floorf((t_lo - 45.0f) / 120.0f) * 120.0f;
  t_hi = ceilf((t_hi + 45.0f) / 120.0f) * 120.0f;
  if (t_lo < 0.0f) t_lo = 0.0f;
  if (t_hi > 1440.0f) t_hi = 1440.0f;
  if (t_hi - t_lo < 240.0f)
    {
      float mid = 0.5f * (t_lo + t_hi);
      t_lo = mid - 120.0f;
      t_hi = mid + 120.0f;
      if (t_lo < 0.0f)
        {
          t_lo = 0.0f;
          t_hi = 240.0f;
        }
      else if (t_hi > 1440.0f)
        {
          t_hi = 1440.0f;
          t_lo = 1200.0f;
        }
    }

  t_span = t_hi - t_lo;

  /* Right Y-axis auto-zoomed daylight duration bounds (min 20 min span) */
  dl_pad = (dl_hi - dl_lo) * 0.18f;
  if (dl_pad < 4.0f) dl_pad = 4.0f;
  dl_lo -= dl_pad;
  dl_hi += dl_pad;
  if (dl_hi - dl_lo < 20.0f)
    {
      float mid = 0.5f * (dl_lo + dl_hi);
      dl_lo = mid - 10.0f;
      dl_hi = mid + 10.0f;
    }

  dl_span = dl_hi - dl_lo;
  if (bounds_out != NULL)
    {
      bounds_out->t_lo = t_lo;
      bounds_out->t_hi = t_hi;
      bounds_out->dl_lo = dl_lo;
      bounds_out->dl_hi = dl_hi;
    }

  /* Horizontal dotted gridlines for left clock-time axis */
  {
    float step = tide_time_y_step(t_lo, t_hi, plot_h);
    int k0 = (int)ceilf(t_lo / step);
    int k1 = (int)floorf(t_hi / step);

    for (int k = k0; k <= k1; k++)
      {
        float v = (float)k * step;
        int gy = ybot - (int)((v - t_lo) / t_span * (float)plot_h);
        if (gy >= ytop && gy <= ybot)
          {
            for (int x = x0; x <= x1; x += 4)
              {
                px_blend(fb, w, h, x, gy, 210, 228, 255, 28);
              }
          }
      }
  }

  /* Small right-axis tick notches for daylight scale */
  {
    float step = tide_dl_y_step(dl_lo, dl_hi, plot_h);
    int k0 = (int)ceilf(dl_lo / step);
    int k1 = (int)floorf(dl_hi / step);

    for (int k = k0; k <= k1; k++)
      {
        float v = (float)k * step;
        int gy = ybot - (int)((v - dl_lo) / dl_span * (float)plot_h);
        if (gy >= ytop && gy <= ybot)
          {
            px_blend(fb, w, h, x1 + 1, gy, 222, 196, 130, 125);
            px_blend(fb, w, h, x1 + 2, gy, 222, 196, 130, 125);
          }
      }
  }

  /* Vertical reference ticks at -15d, -7d, TODAY, +7d, +15d */
  for (int i = 0; i <= 4; i++)
    {
      int tx = x0 + (n_cols * i) / 4;
      int alpha = (i == 2) ? 56 : (i == 0 || i == 4) ? 28 : 14;
      for (int y = ytop; y <= ybot; y += (i == 2 ? 2 : 5))
        {
          px_blend(fb, w, h, tx, y, 255, 244, 215, alpha);
        }
    }

  /* Translucent sunlit envelope between Sunrise (bottom) & Sunset (top) */
  for (int x = x0; x <= x1; x++)
    {
      float fidx = (float)(x - x0) / (float)(n_cols > 0 ? n_cols : 1)
                 * (float)(TIDE_SOLAR_DAYS - 1);
      int i0 = (int)floorf(fidx);
      int i1 = i0 + 1;
      float frac = fidx - (float)i0;
      float r_m, s_m, yr, ys;
      int iy_top, iy_bot, env_h;
      bool past = (fidx <= 15.0f);

      if (i0 < 0) i0 = 0;
      if (i1 >= TIDE_SOLAR_DAYS) i1 = TIDE_SOLAR_DAYS - 1;
      if (s30->rise_min[i0] < 0 || s30->rise_min[i1] < 0 ||
          s30->set_min[i0] < 0 || s30->set_min[i1] < 0)
        {
          continue;
        }

      r_m = (float)s30->rise_min[i0] * (1.0f - frac)
          + (float)s30->rise_min[i1] * frac;
      s_m = (float)s30->set_min[i0] * (1.0f - frac)
          + (float)s30->set_min[i1] * frac;
      yr = (float)ybot - ((r_m - t_lo) / t_span) * (float)plot_h;
      ys = (float)ybot - ((s_m - t_lo) / t_span) * (float)plot_h;
      iy_top = (int)(ys + 0.5f);
      iy_bot = (int)(yr + 0.5f);
      if (iy_top < ytop) iy_top = ytop;
      if (iy_bot > ybot) iy_bot = ybot;
      env_h = iy_bot - iy_top;

      for (int y = iy_top; y <= iy_bot; y++)
        {
          float u = env_h > 0 ? (float)(y - iy_top) / (float)env_h : 0.5f;
          /* Subtle peach near sunset, amber near sunrise, soft blue-gold middle */
          int rr = (int)(255.0f * (1.0f - u) + 122.0f * u);
          int gg = (int)(164.0f * (1.0f - u) + 214.0f * u);
          int bb = (int)(108.0f * (1.0f - u) + 245.0f * u);
          int edge = (int)(fabsf(u - 0.5f) * 2.0f * 100.0f);
          int a = (past ? 18 : 26) + edge * (past ? 14 : 22) / 100;
          px_blend(fb, w, h, x, y, rr, gg, bb, a);
        }
    }

  /* Baseline */
  for (int x = x0; x <= x1; x++)
    {
      px_blend(fb, w, h, x, ybot, 220, 214, 198, 62);
    }

  /* Plot the 3 anti-aliased glowing curves across all 31 days */
  {
    float prev_r = -1.0f;
    float prev_s = -1.0f;
    float prev_dl = -1.0f;
    int today_x = x0 + n_cols / 2;
    int today_ry = ybot;
    int today_sy = ytop;
    int today_dy = (ytop + ybot) / 2;

    for (int x = x0; x <= x1; x++)
      {
        float fidx = (float)(x - x0) / (float)(n_cols > 0 ? n_cols : 1)
                   * (float)(TIDE_SOLAR_DAYS - 1);
        int i0 = (int)floorf(fidx);
        int i1 = i0 + 1;
        float frac = fidx - (float)i0;
        bool past = (fidx <= 15.0f);
        float dl_m, py_dl;

        if (i0 < 0) i0 = 0;
        if (i1 >= TIDE_SOLAR_DAYS) i1 = TIDE_SOLAR_DAYS - 1;

        if (s30->rise_min[i0] >= 0 && s30->rise_min[i1] >= 0)
          {
            float r_m = (float)s30->rise_min[i0] * (1.0f - frac)
                      + (float)s30->rise_min[i1] * frac;
            float py_r = (float)ybot - ((r_m - t_lo) / t_span) * (float)plot_h;
            if (py_r < (float)ytop) py_r = (float)ytop;
            if (py_r > (float)ybot) py_r = (float)ybot;
            draw_curve_glow_aa(fb, w, h, x, py_r, prev_r, ytop, ybot,
                               114, 226, 255, past ? 205 : 245, past ? 36 : 56);
            if (x == today_x) today_ry = (int)(py_r + 0.5f);
            prev_r = py_r;
          }

        if (s30->set_min[i0] >= 0 && s30->set_min[i1] >= 0)
          {
            float s_m = (float)s30->set_min[i0] * (1.0f - frac)
                      + (float)s30->set_min[i1] * frac;
            float py_s = (float)ybot - ((s_m - t_lo) / t_span) * (float)plot_h;
            if (py_s < (float)ytop) py_s = (float)ytop;
            if (py_s > (float)ybot) py_s = (float)ybot;
            draw_curve_glow_aa(fb, w, h, x, py_s, prev_s, ytop, ybot,
                               255, 150, 98, past ? 205 : 245, past ? 36 : 56);
            if (x == today_x) today_sy = (int)(py_s + 0.5f);
            prev_s = py_s;
          }

        dl_m = ((float)s30->daylight_sec[i0] * (1.0f - frac)
              + (float)s30->daylight_sec[i1] * frac) / 60.0f;
        py_dl = (float)ybot - ((dl_m - dl_lo) / dl_span) * (float)plot_h;
        if (py_dl < (float)ytop) py_dl = (float)ytop;
        if (py_dl > (float)ybot) py_dl = (float)ybot;

        /* Hero gold glow for Total Sunlight (brighter future 15d) */
        for (int g = -3; g <= 3; g++)
          {
            int gy = (int)(py_dl + 0.5f) + g;
            if (gy >= ytop && gy <= ybot)
              {
                int ga = (4 - abs(g)) * (past ? 18 : 28);
                px_blend(fb, w, h, x, gy, 255, 222, 102, ga);
              }
          }

        draw_curve_glow_aa(fb, w, h, x, py_dl, prev_dl, ytop, ybot,
                           past ? 242 : 255, past ? 206 : 230, past ? 98 : 118,
                           past ? 225 : 255, past ? 34 : 52);
        if (x == today_x) today_dy = (int)(py_dl + 0.5f);
        prev_dl = py_dl;
      }

    /* Crisp TODAY markers on all 3 curves */
    for (int y = ytop; y <= ybot; y++)
      {
        px_blend(fb, w, h, today_x, y, 255, 248, 224, 54);
      }

    draw_glow(fb, w, h, today_x, today_ry, 8, 114, 226, 255, 130);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_ry, 3.2f,
                   114, 226, 255, 255);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_ry, 1.5f,
                   238, 252, 255, 255);

    draw_glow(fb, w, h, today_x, today_sy, 8, 255, 150, 98, 130);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_sy, 3.2f,
                   255, 150, 98, 255);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_sy, 1.5f,
                   255, 244, 232, 255);

    draw_glow(fb, w, h, today_x, today_dy, 13, 255, 218, 96, 175);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_dy, 4.6f,
                   255, 226, 106, 255);
    draw_aa_circle(fb, w, h, (float)today_x, (float)today_dy, 2.4f,
                   255, 253, 238, 255);
  }

  draw_page_dots_bg(fb, w, h, TS_SOLAR30);
}

static void render_scene_moon(uint16_t *fb, int w, int h,
                              const struct astro_day_s *astro)
{
  /* Deterministic subtle starfield */

  static const uint16_t star_xy[][2] =
  {
    { 12, 18 }, { 42, 48 }, { 88, 22 }, { 145, 36 }, { 196, 14 },
    { 244, 42 }, { 288, 26 }, { 340, 18 }, { 408, 34 }, { 456, 22 },
    { 22, 164 }, { 64, 198 }, { 118, 182 }, { 166, 206 }, { 212, 152 },
    { 276, 188 }, { 318, 160 }, { 378, 208 }, { 430, 174 }, { 464, 210 },
    { 54, 92 }, { 132, 68 }, { 258, 76 }, { 366, 86 }, { 442, 108 },
    { 18, 124 }, { 102, 144 }, { 184, 58 }, { 294, 118 }, { 402, 134 }
  };

  draw_vgrad3(fb, w, h, 4, 7, 18, 9, 17, 36, 15, 28, 56);

  for (size_t i = 0; i < sizeof(star_xy) / sizeof(star_xy[0]); i++)
    {
      int sx = star_xy[i][0] * w / 480;
      int sy = star_xy[i][1] * h / 272;
      int a = (i % 4 == 0) ? 210 : (i % 2 == 0) ? 140 : 85;
      px_blend(fb, w, h, sx, sy, 232, 240, 255, a);
      if (i % 7 == 0)
        {
          px_blend(fb, w, h, sx - 1, sy, 200, 220, 255, a / 3);
          px_blend(fb, w, h, sx + 1, sy, 200, 220, 255, a / 3);
          px_blend(fb, w, h, sx, sy - 1, 200, 220, 255, a / 3);
          px_blend(fb, w, h, sx, sy + 1, 200, 220, 255, a / 3);
        }
    }

  int mrad = TIDE_SMALL ? 44 : 58;
  int mcx = TIDE_SMALL ? 68 : 108;
  int mcy = TIDE_SMALL ? 124 : 138;
  draw_moon_disk(fb, w, h, mcx, mcy, mrad, astro->moon_phase_deg);

  /* Right-side glassmorphic stat panel */

  int rx = TIDE_SMALL ? 132 : 204;
  int rw = w - rx - (TIDE_SMALL ? 12 : 20);
  int ry0 = TIDE_SMALL ? 114 : 130;
  int rh = TIDE_SMALL ? 26 : 32;
  int rgap = TIDE_SMALL ? 6 : 8;

  for (int i = 0; i < 3; i++)
    {
      draw_glass_card(fb, w, h, rx, ry0 + i * (rh + rgap), rw, rh, 9,
                      255, 255, 255, 22, 255, 255, 255, 62);
    }

  draw_page_dots_bg(fb, w, h, TS_MOON);
}

static void render_scene_sched(uint16_t *fb, int w, int h, int n_rows)
{
  int pad = TIDE_SMALL ? 12 : 18;
  int cw = w - 2 * pad;
  int ry = TIDE_SMALL ? 42 : 48;
  int rh = TIDE_SMALL ? 23 : 27;
  int gap = 4;

  draw_vgrad3(fb, w, h, 4, 18, 28, 8, 34, 48, 12, 48, 66);
  draw_glow(fb, w, h, w / 4, 24, w / 2, 40, 175, 195, 28);

  if (n_rows > 5) n_rows = 5;
  for (int i = 0; i < n_rows; i++)
    {
      draw_glass_card(fb, w, h, pad, ry + i * (rh + gap), cw, rh, 7,
                      255, 255, 255, 20, 255, 255, 255, 52);
    }

  /* Bottom live sensor card */

  int sc_h = TIDE_SMALL ? 38 : 44;
  int sc_y = h - (TIDE_SMALL ? 64 : 72);
  draw_glass_card(fb, w, h, pad, sc_y, cw, sc_h, 10,
                  80, 210, 240, 28, 120, 225, 255, 80);

  draw_page_dots_bg(fb, w, h, TS_SCHED);
}

#if defined(CONFIG_NET_SLIP) && !defined(TIDES_HOST_TEST)
/* Sky colours for a WMO weather code: top, middle, bottom */

static void wx_sky(int wmo, bool is_day, uint8_t c[9])
{
  static const uint8_t sky[6][9] =
  {
    { 22,  84, 150,  52, 126, 188,  96, 160, 204 },   /* clear day */
    {  5,   9,  26,  12,  22,  52,  26,  40,  82 },   /* clear night */
    { 46,  62,  82,  66,  84, 104,  88, 104, 120 },   /* clouds, fog */
    { 18,  28,  44,  30,  46,  68,  46,  66,  88 },   /* rain */
    { 50,  72,  98,  76, 100, 126, 108, 130, 152 },   /* snow */
    { 14,  14,  28,  30,  30,  52,  52,  48,  72 },   /* thunderstorm */
  };

  int k = wmo >= 95 ? 5 :
          (wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86 ? 4 :
          wmo >= 51 ? 3 : wmo >= 3 ? 2 : is_day ? 0 : 1;

  memcpy(c, sky[k], 9);
  if (!is_day && k >= 2)
    {
      for (int i = 0; i < 9; i++)
        {
          c[i] = c[i] * 6 / 10;
        }
    }
}

#define WXN_CARDS   4
#define WXN_PAD     (TIDE_SMALL ? 12 : 20)
#define WXN_GAP     (TIDE_SMALL ? 6 : 8)
#define WXN_CARD_W  ((TIDES_SCR_W - 2 * WXN_PAD - 3 * WXN_GAP) / WXN_CARDS)
#define WXN_CARD_Y  (TIDE_SMALL ? 134 : 162)
#define WXN_CARD_H  (TIDE_SMALL ? 52 : 62)

static void render_scene_wxnow(uint16_t *fb, int w, int h, int wmo,
                               bool is_day)
{
  uint8_t c[9];

  wx_sky(wmo, is_day, c);
  draw_vgrad3(fb, w, h, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8]);
  for (int i = 0; i < WXN_CARDS; i++)
    {
      draw_glass_card(fb, w, h, WXN_PAD + i * (WXN_CARD_W + WXN_GAP),
                      WXN_CARD_Y, WXN_CARD_W, WXN_CARD_H, 9,
                      255, 255, 255, 26, 255, 255, 255, 70);
    }

  draw_page_dots_bg(fb, w, h, TS_WXNOW);
}

#define WXW_X       (TIDE_SMALL ? 8 : 12)
#define WXW_Y       (TIDE_SMALL ? 31 : 38)
#define WXW_ROW     (TIDE_SMALL ? 26 : 29)
#define WXW_BAR_X0  (TIDE_SMALL ? 184 : 238)
#define WXW_BAR_X1  (TIDE_SMALL ? 262 : 398)

/* Colour of a temperature: blue (cold) over green to red (hot) */

static void wx_temp_rgb(int c10, int rgb[3])
{
  static const int16_t stop[7][4] =
  {
    { -100, 120, 120, 235 }, {   0,  80, 160, 245 }, {  80,  70, 205, 225 },
    {  150,  95, 215, 130 }, { 220, 250, 210,  80 }, { 290, 250, 145,  55 },
    {  370, 235,  70,  60 }
  };

  int i = 0;
  int t;

  if (c10 < stop[0][0]) c10 = stop[0][0];
  if (c10 > stop[6][0]) c10 = stop[6][0];
  while (i < 5 && c10 > stop[i + 1][0]) i++;
  t = (c10 - stop[i][0]) * 256 / (stop[i + 1][0] - stop[i][0]);
  for (int k = 0; k < 3; k++)
    {
      rgb[k] = stop[i][k + 1] +
               (stop[i + 1][k + 1] - stop[i][k + 1]) * t / 256;
    }
}

static void render_scene_wxweek(uint16_t *fb, int w, int h,
                                const struct wx_day_s *days, int n)
{
  int lo = 9999;
  int hi = -9999;
  int bw = WXW_BAR_X1 - WXW_BAR_X0;

  draw_vgrad3(fb, w, h, 10, 26, 50, 18, 44, 78, 30, 62, 98);
  draw_glass_card(fb, w, h, WXW_X, WXW_Y, w - 2 * WXW_X, 7 * WXW_ROW + 2, 10,
                  255, 255, 255, 18, 255, 255, 255, 52);

  for (int i = 0; i < n; i++)
    {
      if (days[i].tmin_c10 < lo) lo = days[i].tmin_c10;
      if (days[i].tmax_c10 > hi) hi = days[i].tmax_c10;
    }

  if (hi <= lo) hi = lo + 10;
  for (int i = 0; i < n; i++)
    {
      int y = WXW_Y + 1 + i * WXW_ROW;
      int by = y + WXW_ROW / 2 - 3;
      int xa = WXW_BAR_X0 + (days[i].tmin_c10 - lo) * bw / (hi - lo);
      int xb = WXW_BAR_X0 + (days[i].tmax_c10 - lo) * bw / (hi - lo);

      if (xb < xa + 6) xb = xa + 6;
      if (xb > WXW_BAR_X1)
        {
          xb = WXW_BAR_X1;
          xa = xb - 6 < xa ? xb - 6 : xa;
        }

      if (i > 0)
        {
          for (int x = WXW_X + 8; x < w - WXW_X - 8; x++)
            {
              px_blend(fb, w, h, x, y, 255, 255, 255, 28);
            }
        }

      draw_glass_card(fb, w, h, WXW_BAR_X0, by, bw, 6, 3,
                      0, 0, 0, 70, 0, 0, 0, 70);
      for (int x = xa; x < xb; x++)
        {
          int rgb[3];
          int e = x - xa < xb - 1 - x ? x - xa : xb - 1 - x;
          int in = e == 0 ? 2 : e == 1 ? 1 : 0;     /* round ends */

          wx_temp_rgb(lo + (x - WXW_BAR_X0) * (hi - lo) / bw, rgb);
          for (int k = in; k < 6 - in; k++)
            {
              px_blend(fb, w, h, x, by + k, rgb[0], rgb[1], rgb[2], 255);
            }
        }
    }

  draw_page_dots_bg(fb, w, h, TS_WXWEEK);
}
#endif

#ifndef TIDES_HOST_TEST

/* =========================================================================
 * NuttX LVGL runtime state, persistence, and background HTTP worker
 * ========================================================================= */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct tide_sel_s g_sel =
{
  "9414290", "San Francisco", "CA", 37.81, -122.47, "", true,
  false, "", 0.0, 0.0
};
static struct tide_data_s g_data;
static struct tide_harm_day_s g_harm_day;
static struct tide_near_s g_custom[TIDE_CUSTOM_MAX];
static int g_ncustom;
static struct tide_near_s g_zip_results[TIDE_NEAR_N];
static int g_nzip_results;
static char g_zip_query[8];
static char g_zip_status[40] = "";
static bool g_sel_loaded;
static bool g_imperial = true;
static bool g_unit_init;
static int g_utcoff_min;
static uint32_t g_gen;
static char g_status[48] = "";
#ifdef CONFIG_NET_SLIP
static char g_zip_place[32];
static bool g_zip_pending;
static bool g_zip_busy;
static bool g_busy;
static char g_http_buf[TIDE_HTTP_MAX];
static char g_http_io[768];
static bool g_was_online;

/* g_http_buf has one user at a time: held from the request to the end of
 * parsing.  Never taken with g_lock held.
 */

static pthread_mutex_t g_http_lock = PTHREAD_MUTEX_INITIALIZER;

static struct wx_data_s g_wx;          /* g_lock */
static char g_wx_name[28];             /* place g_wx is for */
static uint32_t g_wx_place_gen;        /* changes with the selected place */
static bool g_wx_busy;
static bool g_sel_dirty;               /* a worker changed g_sel: save it */
static time_t g_wx_next;               /* UI thread: earliest next request */
#endif

static struct
{
  lv_obj_t      *scr;
  lv_obj_t      *homebtn;
  lv_obj_t      *bg_img;
  lv_image_dsc_t dsc;
  uint16_t      *fb;
  lv_obj_t      *overlay;       /* screen-specific text/widgets */
  lv_obj_t      *auto_lbl;
  lv_obj_t      *picker;        /* modal ZIP / station picker */
  lv_obj_t      *zip_lbl;
  lv_obj_t      *zip_stat;
  lv_obj_t      *zip_list;
  lv_obj_t      *tab_zip;
  lv_obj_t      *tab_near;
  lv_timer_t    *timer;
  int            screen;
  int            picker_tab;    /* 0 = ZIP, 1 = Nearby */
  char           zip_edit[6];
  uint32_t       shown_gen;
  uint32_t       shown_rot_tick;
  time_t         shown_min;
  int            shown_screen;
  bool           shown_imp;
  bool           shown_auto;
  bool           home_visible;
  uint32_t       home_show_tick;
  char           shown_status[48];
  char           shown_zip_stat[40];
  int            shown_nzip;
} g_ui;

static time_t mono_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

static bool tide_compute_offline(time_t now_utc)
{
  static struct tide_harm_day_s hd;    /* static: large, UI thread only */
  static struct tide_data_s next;
  int idx;
  bool ok = false;

  idx = tide_find_station_idx(g_sel.id);
  if (idx < 0 || !tide_harm_prepare(idx, now_utc, &hd))
    {
      pthread_mutex_lock(&g_lock);
      g_harm_day.valid = false;
      pthread_mutex_unlock(&g_lock);
      return false;
    }

  memset(&next, 0, sizeof(next));
  strlcpy(next.station_id, g_sel.id, sizeof(next.station_id));
  next.npts = tide_harm_find_hilo(&hd, now_utc - 12 * 3600,
                                  now_utc + 36 * 3600,
                                  next.pts, TIDE_MAX_HILO);
  if (next.npts >= 2)
    {
      next.valid = true;
      next.fetched_utc = now_utc;
      next.fetched_mono = mono_s();

      pthread_mutex_lock(&g_lock);
      if (strcmp(g_data.station_id, g_sel.id) == 0 && g_data.live_valid)
        {
          next.live_valid = g_data.live_valid;
          next.live_ft = g_data.live_ft;
          next.live_utc = g_data.live_utc;
        }

      g_harm_day = hd;
      g_data = next;
      g_status[0] = '\0';
      g_gen++;
      pthread_mutex_unlock(&g_lock);
      ok = true;
    }

  return ok;
}

static void load_custom_stations(void)
{
  FILE *f = fopen(TIDE_CFG_CUSTOM, "r");
  char line[96];

  g_ncustom = 0;
  if (f == NULL)
    {
      return;
    }

  while (fgets(line, sizeof(line), f) != NULL && g_ncustom < TIDE_CUSTOM_MAX)
    {
      char *p = line;
      char *c1;
      char *c2;
      char *c3;

      while (*p && isspace((unsigned char)*p)) p++;
      if (*p == '\0' || *p == '#') continue;
      c1 = strchr(p, ',');
      if (c1 == NULL) continue;
      c2 = strchr(c1 + 1, ',');
      if (c2 == NULL) continue;
      c3 = strchr(c2 + 1, ',');
      if (c3 == NULL) continue;
      *c1 = '\0';
      *c2 = '\0';
      *c3 = '\0';

      struct tide_near_s *s = &g_custom[g_ncustom];
      memset(s, 0, sizeof(*s));
      strlcpy(s->id, p, sizeof(s->id));
      strlcpy(s->name, c1 + 1, sizeof(s->name));
      s->lat = atof(c2 + 1);
      s->lon = atof(c3 + 1);
      if (strlen(s->id) >= 5 && s->lat >= -90.0 && s->lat <= 90.0 &&
          s->lon >= -180.0 && s->lon <= 180.0)
        {
          g_ncustom++;
        }
    }

  fclose(f);
}

static void save_sel(void)
{
  FILE *f = fopen(TIDE_CFG_SEL, "w");

  if (f == NULL)
    {
      return;
    }

  fprintf(f, "%s|%s|%s|%.4f|%.4f|%s|%d|%d",
          g_sel.id, g_sel.name, g_sel.st, g_sel.lat, g_sel.lon,
          g_sel.zip, g_sel.autorotate ? 1 : 0, g_imperial ? 1 : 0);
  if (g_sel.wx_ok)
    {
      fprintf(f, "|%s|%.4f|%.4f", g_sel.wx_place, g_sel.wx_lat,
              g_sel.wx_lon);
    }

  fputc('\n', f);
  fclose(f);
}

static void load_sel(void)
{
  FILE *f;
  char line[192];

  if (g_sel_loaded)
    {
      return;
    }

  g_sel_loaded = true;
  load_custom_stations();

  f = fopen(TIDE_CFG_SEL, "r");
  if (f == NULL)
    {
      f = fopen(TIDE_CFG_SEL_FB, "r");
    }

  if (f == NULL)
    {
      return;
    }

  if (fgets(line, sizeof(line), f) != NULL)
    {
      char *tok[11];
      int nt = 0;
      char *p = line;

      while (nt < 11)
        {
          tok[nt++] = p;
          p = strchr(p, '|');
          if (p == NULL) break;
          *p++ = '\0';
        }

      if (nt >= 5 && strlen(tok[0]) >= 5)
        {
          strlcpy(g_sel.id, tok[0], sizeof(g_sel.id));
          strlcpy(g_sel.name, tok[1], sizeof(g_sel.name));
          strlcpy(g_sel.st, tok[2], sizeof(g_sel.st));
          g_sel.lat = atof(tok[3]);
          g_sel.lon = atof(tok[4]);
          if (nt >= 6) strlcpy(g_sel.zip, tok[5], sizeof(g_sel.zip));
          if (nt >= 7) g_sel.autorotate = atoi(tok[6]) != 0;
          if (nt >= 8)
            {
              g_imperial = atoi(tok[7]) != 0;
              g_unit_init = true;
            }

          if (nt >= 11)
            {
              strlcpy(g_sel.wx_place, tok[8], sizeof(g_sel.wx_place));
              g_sel.wx_lat = atof(tok[9]);
              g_sel.wx_lon = atof(tok[10]);
              g_sel.wx_ok = true;
            }
        }
    }

  fclose(f);
}

static void save_cache(const struct tide_data_s *d)
{
  FILE *f = fopen(TIDE_CACHE_PATH, "w");

  if (f == NULL || !d->valid)
    {
      return;
    }

  fprintf(f, "ST %s %lld %d %d %.3f\n",
          d->station_id, (long long)d->fetched_utc, d->npts,
          d->live_valid ? 1 : 0, (double)d->live_ft);
  for (int i = 0; i < d->npts; i++)
    {
      fprintf(f, "%lld %.3f %c\n", (long long)d->pts[i].utc,
              (double)d->pts[i].ft, d->pts[i].type);
    }

  fclose(f);
}

static void load_cache(void)
{
  FILE *f = fopen(TIDE_CACHE_PATH, "r");
  char line[80];
  char sid[16];
  long long fetched = 0;
  int npts = 0;
  int lv = 0;
  float lft = 0.0f;

  if (f == NULL)
    {
      return;
    }

  if (fgets(line, sizeof(line), f) == NULL ||
      sscanf(line, "ST %15s %lld %d %d %f",
             sid, &fetched, &npts, &lv, &lft) != 5 ||
      strcmp(sid, g_sel.id) != 0 || npts < 2 || npts > TIDE_MAX_HILO)
    {
      fclose(f);
      return;
    }

  struct tide_data_s tmp;
  memset(&tmp, 0, sizeof(tmp));
  strlcpy(tmp.station_id, sid, sizeof(tmp.station_id));
  tmp.fetched_utc = (time_t)fetched;
  tmp.live_valid = (lv != 0);
  tmp.live_ft = lft;

  while (tmp.npts < npts && fgets(line, sizeof(line), f) != NULL)
    {
      long long tu = 0;
      float ft = 0.0f;
      char ty = 0;
      if (sscanf(line, "%lld %f %c", &tu, &ft, &ty) == 3 &&
          (ty == 'H' || ty == 'L'))
        {
          tmp.pts[tmp.npts].utc = (time_t)tu;
          tmp.pts[tmp.npts].ft = ft;
          tmp.pts[tmp.npts].type = ty;
          tmp.npts++;
        }
    }

  fclose(f);
  if (tmp.npts >= 2)
    {
      tmp.valid = true;
      pthread_mutex_lock(&g_lock);
      g_data = tmp;
      g_gen++;
      pthread_mutex_unlock(&g_lock);
    }
}

#ifdef CONFIG_NET_SLIP
static int http_cb(FAR char **buffer, int offset, int datend,
                   FAR int *buflen, FAR void *arg)
{
  size_t *used = arg;
  size_t n = datend > offset ? (size_t)(datend - offset) : 0;

  if (n > 0 && *used + n < sizeof(g_http_buf) - 1)
    {
      memcpy(g_http_buf + *used, *buffer + offset, n);
      *used += n;
      g_http_buf[*used] = '\0';
    }

  return 0;
}

static bool http_get_relay(const char *url)
{
  struct webclient_context ctx;
  size_t used = 0;
  int ret;

  g_http_buf[0] = '\0';
  webclient_set_defaults(&ctx);
  ctx.method = "GET";
  ctx.url = url;
  ctx.buffer = g_http_io;
  ctx.buflen = sizeof(g_http_io);
  ctx.sink_callback = http_cb;
  ctx.sink_callback_arg = &used;
  ret = webclient_perform(&ctx);
  return ret == 0 && used > 10 &&
         (ctx.http_status == 200 || ctx.http_status == 0);
}

static void fmt_yyyymmdd(time_t utc, char out[16])
{
  struct tm tm;

  gmtime_r(&utc, &tm);
  snprintf(out, 16, "%04d%02d%02d",
           (tm.tm_year + 1900) & 0x3fff,
           (tm.tm_mon + 1) & 0x1f,
           tm.tm_mday & 0x3f);
}

static void *tide_worker(void *arg)
{
  char sid[12];
  char d0[16];
  char d1[16];
  char url[320];
  time_t now;
  bool have_harm;
  struct tide_data_s next;

  (void)arg;
  if (!netapp_online())
    {
      pthread_mutex_lock(&g_lock);
      if (!g_harm_day.valid && !g_data.valid)
        {
          strlcpy(g_status, "Offline — connect network", sizeof(g_status));
        }

      g_busy = false;
      g_gen++;
      pthread_mutex_unlock(&g_lock);
      return NULL;
    }

  netapp_ensure_up();
  netapp_sync_time_async();

  pthread_mutex_lock(&g_lock);
  strlcpy(sid, g_sel.id, sizeof(sid));
  have_harm = g_harm_day.valid && strcmp(g_data.station_id, sid) == 0;
  next = g_data;
  pthread_mutex_unlock(&g_lock);

  now = time(NULL);

  if (!have_harm)
    {
      fmt_yyyymmdd(now - 86400, d0);
      fmt_yyyymmdd(now + 2 * 86400, d1);

      snprintf(url, sizeof(url),
               TIDE_RELAY
               "https://api.tidesandcurrents.noaa.gov/api/prod/datagetter"
               "?begin_date=%s&end_date=%s&station=%s&product=predictions"
               "&datum=MLLW&units=english&time_zone=gmt&interval=hilo"
               "&format=json",
               d0, d1, sid);

      memset(&next, 0, sizeof(next));
      strlcpy(next.station_id, sid, sizeof(next.station_id));

      pthread_mutex_lock(&g_http_lock);
      if (http_get_relay(url))
        {
          next.npts = tide_parse_hilo_json(g_http_buf, next.pts,
                                           TIDE_MAX_HILO);
          next.valid = (next.npts >= 2);
        }

      pthread_mutex_unlock(&g_http_lock);
    }

  if (next.valid)
    {
      snprintf(url, sizeof(url),
               TIDE_RELAY
               "https://api.tidesandcurrents.noaa.gov/api/prod/datagetter"
               "?date=latest&station=%s&product=water_level"
               "&datum=MLLW&units=english&time_zone=gmt&format=json",
               sid);
      pthread_mutex_lock(&g_http_lock);
      if (http_get_relay(url))
        {
          next.live_valid = tide_parse_water_level_json(
              g_http_buf, &next.live_ft, &next.live_utc);
        }

      pthread_mutex_unlock(&g_http_lock);

      next.fetched_utc = now;
      next.fetched_mono = mono_s();
      save_cache(&next);
    }

  pthread_mutex_lock(&g_lock);
  if (strcmp(g_sel.id, sid) == 0)
    {
      if (next.valid)
        {
          if (have_harm && g_data.valid)
            {
              g_data.live_valid = next.live_valid;
              g_data.live_ft = next.live_ft;
              g_data.live_utc = next.live_utc;
              g_data.fetched_utc = next.fetched_utc;
              g_data.fetched_mono = next.fetched_mono;
            }
          else
            {
              g_data = next;
            }

          g_status[0] = '\0';
        }
      else if (!g_harm_day.valid)
        {
          strlcpy(g_status, "NOAA fetch failed", sizeof(g_status));
        }
    }

  g_busy = false;
  g_gen++;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

/* Position and name of a 5-digit ZIP code (network) */

static bool zip_resolve(const char *zip, double *lat, double *lon,
                        char *place, size_t placesz)
{
  char url[160];
  bool ok;

  snprintf(url, sizeof(url),
           TIDE_RELAY "https://api.zippopotam.us/us/%s", zip);
  pthread_mutex_lock(&g_http_lock);
  ok = http_get_relay(url) &&
       tide_parse_zip_json(g_http_buf, lat, lon, place, placesz);
  pthread_mutex_unlock(&g_http_lock);
  return ok;
}

static void *zip_worker(void *arg)
{
  char zip[8];
  double lat = 0.0;
  double lon = 0.0;
  char place[32];
  struct tide_near_s res[TIDE_NEAR_N];
  int nr = 0;

  (void)arg;
  pthread_mutex_lock(&g_lock);
  strlcpy(zip, g_zip_query, sizeof(zip));
  pthread_mutex_unlock(&g_lock);

  netapp_ensure_up();
  if (zip_resolve(zip, &lat, &lon, place, sizeof(place)))
    {
      nr = tide_find_nearest(lat, lon, g_custom, g_ncustom, res, TIDE_NEAR_N);
    }

  pthread_mutex_lock(&g_lock);
  g_zip_busy = false;
  g_zip_pending = false;
  if (nr > 0)
    {
      memcpy(g_zip_results, res, sizeof(res));
      g_nzip_results = nr;
      strlcpy(g_zip_place, place, sizeof(g_zip_place));
      snprintf(g_zip_status, sizeof(g_zip_status),
               "Near %.22s (%.5s)",
               place[0] ? place : "ZIP", zip);
    }

  g_gen++;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

/* Weather for the ZIP code the tide station was chosen with.  Without a ZIP
 * code, or while its place cannot be looked up: for the station itself.
 */

static void *wx_worker(void *arg)
{
  struct tide_sel_s sel;
  struct wx_data_s next;
  uint32_t place_gen;
  char status[48];
  bool found = false;
  bool ok;

  (void)arg;
  pthread_mutex_lock(&g_lock);
  sel = g_sel;
  place_gen = g_wx_place_gen;
  pthread_mutex_unlock(&g_lock);

  netapp_ensure_up();
  if (!sel.wx_ok && strlen(sel.zip) == 5)
    {
      found = zip_resolve(sel.zip, &sel.wx_lat, &sel.wx_lon,
                          sel.wx_place, sizeof(sel.wx_place));
      sel.wx_ok = found;
    }

  ok = wx_fetch(sel.wx_ok ? sel.wx_lat : sel.lat,
                sel.wx_ok ? sel.wx_lon : sel.lon,
                &next, status, sizeof(status)) == 0;

  pthread_mutex_lock(&g_lock);
  if (place_gen == g_wx_place_gen)
    {
      if (found)
        {
          g_sel.wx_ok = true;
          g_sel.wx_lat = sel.wx_lat;
          g_sel.wx_lon = sel.wx_lon;
          strlcpy(g_sel.wx_place, sel.wx_place, sizeof(g_sel.wx_place));
          g_sel_dirty = true;
        }

      if (ok)
        {
          g_wx = next;
          strlcpy(g_wx_name, sel.wx_ok && sel.wx_place[0] ? sel.wx_place
                                                          : sel.name,
                  sizeof(g_wx_name));
          g_gen++;
        }
    }

  g_wx_busy = false;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

/* Called every 0.5 s while the app is open: starts a request when one is due
 * and decides whether the weather screens are shown.
 */

static void wx_poll(bool online)
{
  time_t now = mono_s();
  bool start;
  bool save;

  pthread_mutex_lock(&g_lock);
  g_wx_on = g_wx.valid && now - g_wx.fetched_mono < TIDE_WX_MAX_AGE;
  start = online && !g_wx_busy && now >= g_wx_next &&
          (!g_wx.valid || now - g_wx.fetched_mono >= TIDE_WX_REFRESH);
  if (start)
    {
      g_wx_busy = true;
    }

  save = g_sel_dirty;
  g_sel_dirty = false;
  pthread_mutex_unlock(&g_lock);

  if (save)
    {
      save_sel();
    }

  if (start)
    {
      pthread_attr_t attr;
      pthread_t th;

      g_wx_next = now + TIDE_RETRY_SEC;
      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 8192);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      if (pthread_create(&th, &attr, wx_worker, NULL) != 0)
        {
          pthread_mutex_lock(&g_lock);
          g_wx_busy = false;
          pthread_mutex_unlock(&g_lock);
        }

      pthread_attr_destroy(&attr);
    }
}

static void start_fetch(void)
{
  pthread_t th;
  pthread_attr_t attr;

  pthread_mutex_lock(&g_lock);
  if (g_busy)
    {
      pthread_mutex_unlock(&g_lock);
      return;
    }

  g_busy = true;
  if (!g_harm_day.valid && !g_data.valid)
    {
      strlcpy(g_status, "Updating...", sizeof(g_status));
    }

  g_gen++;
  pthread_mutex_unlock(&g_lock);

  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 6144);
  if (pthread_create(&th, &attr, tide_worker, NULL) == 0)
    {
      pthread_detach(th);
    }
  else
    {
      pthread_mutex_lock(&g_lock);
      g_busy = false;
      if (!g_harm_day.valid && !g_data.valid)
        {
          strlcpy(g_status, "Worker start failed", sizeof(g_status));
        }

      pthread_mutex_unlock(&g_lock);
    }

  pthread_attr_destroy(&attr);
}
#else
static void start_fetch(void)
{
}
#endif /* CONFIG_NET_SLIP */

static void picker_refresh_list(void);

static void start_zip_lookup(const char *zip)
{
  double lat = 0.0;
  double lon = 0.0;
  struct tide_near_s res[TIDE_NEAR_N];
  size_t len = strlen(zip);
  int nr = 0;

  if (len < 3 || len > 5)
    {
      return;
    }

  /* Instant offline 3-digit US ZIP prefix lookup */

  if (tide_lookup_zip3(zip, &lat, &lon))
    {
      nr = tide_find_nearest(lat, lon, g_custom, g_ncustom, res, TIDE_NEAR_N);
    }

  pthread_mutex_lock(&g_lock);
  strlcpy(g_zip_query, zip, sizeof(g_zip_query));
  if (nr > 0)
    {
      memcpy(g_zip_results, res, sizeof(res));
      g_nzip_results = nr;
      snprintf(g_zip_status, sizeof(g_zip_status),
               len == 5 ? "Near ZIP %.5s" : "Near ZIP %.3sxx", zip);
    }
  else
    {
      strlcpy(g_zip_status, "ZIP prefix not found", sizeof(g_zip_status));
    }

  g_gen++;
  pthread_mutex_unlock(&g_lock);

  g_ui.shown_nzip = -1;
  picker_refresh_list();
  if (g_ui.zip_stat != NULL)
    {
      lv_label_set_text(g_ui.zip_stat, g_zip_status);
    }

#ifdef CONFIG_NET_SLIP
  /* If online with a full 5-digit ZIP, refine town name & centroid */

  if (len == 5 && netapp_online())
    {
      pthread_t th;
      pthread_attr_t attr;

      pthread_mutex_lock(&g_lock);
      if (g_zip_busy)
        {
          pthread_mutex_unlock(&g_lock);
          return;
        }

      g_zip_busy = true;
      g_zip_pending = true;
      pthread_mutex_unlock(&g_lock);

      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 6144);
      if (pthread_create(&th, &attr, zip_worker, NULL) == 0)
        {
          pthread_detach(th);
        }
      else
        {
          pthread_mutex_lock(&g_lock);
          g_zip_busy = false;
          g_zip_pending = false;
          pthread_mutex_unlock(&g_lock);
        }

      pthread_attr_destroy(&attr);
    }
#endif
}

/* =========================================================================
 * LVGL overlay builder & interactive callbacks
 * ========================================================================= */

static lv_obj_t *make_lbl(lv_obj_t *p, int x, int y, const lv_font_t *font,
                          uint32_t hex, const char *txt)
{
  lv_obj_t *l = lv_label_create(p);

  lv_obj_set_pos(l, x, y);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(hex), 0);
  lv_label_set_text(l, txt);
  return l;
}

static lv_obj_t *make_pill(lv_obj_t *p, int x, int y, int w, int h,
                           uint32_t bg, uint32_t brd, int opa,
                           lv_event_cb_t cb, void *ud)
{
  lv_obj_t *b = lv_button_create(p);

  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, h / 2, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
  lv_obj_set_style_bg_opa(b, opa, 0);
  lv_obj_set_style_border_width(b, 1, 0);
  lv_obj_set_style_border_color(b, lv_color_hex(brd), 0);
  lv_obj_set_style_border_opa(b, LV_OPA_50, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 0, 0);
  if (cb != NULL)
    {
      lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    }
  else
    {
      lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);   /* the tap goes on */
    }

  return b;
}

static void redraw_current(void);
static void picker_open(void);
static void picker_close(void);
static void picker_refresh_list(void);

static void fmt_height(float ft, char *out, size_t sz, bool unit)
{
  if (g_imperial)
    {
      snprintf(out, sz, unit ? "%.1f ft" : "%.1f'", (double)ft);
    }
  else
    {
      snprintf(out, sz, unit ? "%.2f m" : "%.2fm", (double)(ft * 0.3048f));
    }
}

static void tide_home_hide(void)
{
  if (g_ui.homebtn != NULL)
    {
      lv_obj_add_flag(g_ui.homebtn, LV_OBJ_FLAG_HIDDEN);
      g_ui.home_visible = false;
    }
}

static void tide_home_peek(void)
{
  if (g_ui.homebtn != NULL)
    {
      lv_obj_remove_flag(g_ui.homebtn, LV_OBJ_FLAG_HIDDEN);
      lv_obj_move_foreground(g_ui.homebtn);
      g_ui.home_visible = true;
      g_ui.home_show_tick = lv_tick_get();
    }
}

static void screen_tap_cb(lv_event_t *e)
{
  (void)e;
  if (g_ui.picker != NULL)
    {
      return;
    }

  g_ui.screen = tide_next_screen(g_ui.screen);
  g_ui.shown_rot_tick = lv_tick_get();
  redraw_current();
  tide_home_peek();
}

static void unit_tap_cb(lv_event_t *e)
{
  lv_event_stop_bubbling(e);
  g_imperial = !g_imperial;
  save_sel();
  redraw_current();
}

static void auto_tap_cb(lv_event_t *e)
{
  lv_event_stop_bubbling(e);
  g_sel.autorotate = !g_sel.autorotate;
  g_ui.shown_rot_tick = lv_tick_get();
  save_sel();
  redraw_current();
}

static void station_tap_cb(lv_event_t *e)
{
  lv_event_stop_bubbling(e);
  picker_open();
}

static void build_bottom_auto_pill(void)
{
  if (g_ui.auto_lbl == NULL)
    {
      return;
    }

  lv_label_set_text(g_ui.auto_lbl, g_sel.autorotate ? "AUTO" : "HOLD");
  lv_obj_set_style_text_color(
      g_ui.auto_lbl,
      lv_color_hex(g_sel.autorotate ? 0x6ae8ff : 0x9aaec0), 0);
}

static void build_wave_overlay(const struct tide_harm_day_s *hd,
                               const struct tide_data_s *data, time_t now_utc,
                               float min_ft, float max_ft)
{
  int x0;
  int x1;
  int ytop;
  int ybot;
  int w = TIDES_SCR_W;
  int max_pill_w = w - 82 - (TIDE_SMALL ? 46 : 56);
  char buf[48];
  float cur_ft = 0.0f;
  int trend = 0;
  bool have_now = tide_eval_curve(hd, data, now_utc, &cur_ft, &trend);
  time_t local_sec = now_utc + (time_t)g_utcoff_min * 60;
  time_t mid_local = local_sec - (local_sec % 86400);
  time_t mid_utc;

  if (local_sec < 0 && (local_sec % 86400) != 0)
    {
      mid_local -= 86400;
    }

  mid_utc = mid_local - (time_t)g_utcoff_min * 60;

  /* Top-left station pill + unit toggle pill */

  lv_obj_t *sp = make_pill(g_ui.overlay, 10, 8,
                           max_pill_w > 120 ? max_pill_w : 120, 28,
                           0x14324d, 0x7ad6ff, LV_OPA_70,
                           station_tap_cb, NULL);
  lv_obj_t *sl = lv_label_create(sp);
  snprintf(buf, sizeof(buf), "%s%s%s",
           g_sel.name, g_sel.st[0] ? ", " : "", g_sel.st);
  lv_obj_set_style_text_font(sl, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(sl, lv_color_hex(0xdaf4ff), 0);
  lv_obj_set_width(sl, (max_pill_w > 120 ? max_pill_w : 120) - 18);
  lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
  lv_label_set_text(sl, buf);
  lv_obj_align(sl, LV_ALIGN_LEFT_MID, 10, 0);

  int ux = 10 + (max_pill_w > 120 ? max_pill_w : 120) + 6;
  lv_obj_t *up = make_pill(g_ui.overlay, ux, 8, TIDE_SMALL ? 38 : 44, 28,
                           0x14324d, 0x7ad6ff, LV_OPA_70, unit_tap_cb, NULL);
  lv_obj_t *ul = lv_label_create(up);
  lv_obj_set_style_text_font(ul, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(ul, lv_color_hex(0x9eeaff), 0);
  lv_label_set_text(ul, g_imperial ? "ft" : "m");
  lv_obj_center(ul);

  /* Hero current tide height + trend + next tide countdown */

  if (have_now)
    {
      fmt_height(cur_ft, buf, sizeof(buf), true);
    }
  else
    {
      snprintf(buf, sizeof(buf), "--.-");
    }

  make_lbl(g_ui.overlay, TIDE_SMALL ? 14 : 20, TIDE_SMALL ? 42 : 44,
           &UI_FONT_48, 0xffffff, buf);

  int tx = TIDE_SMALL ? 158 : 206;
  if (have_now)
    {
      bool rising = (trend >= 0);
      lv_obj_t *tb = make_pill(g_ui.overlay, tx, TIDE_SMALL ? 48 : 54,
                               TIDE_SMALL ? 82 : 96, 24,
                               rising ? 0x0b4b60 : 0x5c361a,
                               rising ? 0x62e8ff : 0xffab5e,
                               LV_OPA_80, NULL, NULL);
      lv_obj_t *tl = lv_label_create(tb);
      lv_obj_set_style_text_font(tl, &UI_FONT_14, 0);
      lv_obj_set_style_text_color(
          tl, lv_color_hex(rising ? 0x78eeff : 0xffbe7d), 0);
      lv_label_set_text(tl, rising ? LV_SYMBOL_UP " Rising"
                                   : LV_SYMBOL_DOWN " Falling");
      lv_obj_center(tl);
    }

  /* Next turning point line */

  buf[0] = '\0';
  if (data->valid)
    {
      for (int i = 0; i < data->npts; i++)
        {
          if (data->pts[i].utc > now_utc)
            {
              int dmin = (int)((data->pts[i].utc - now_utc + 30) / 60);
              char ht[16];
              fmt_height(data->pts[i].ft, ht, sizeof(ht), true);
              snprintf(buf, sizeof(buf), "%s %s in %dh %02dm",
                       data->pts[i].type == 'H' ? "High" : "Low",
                       ht, dmin / 60, dmin % 60);
              break;
            }
        }
    }

  if (buf[0] == '\0')
    {
      strlcpy(buf, g_status[0] ? g_status : "Tap station to pick NOAA sensor",
              sizeof(buf));
    }

  make_lbl(g_ui.overlay, TIDE_SMALL ? 14 : 20, TIDE_SMALL ? 84 : 90,
           &UI_FONT_14, 0x9ed0e8, buf);

  /* Y-axis height scale labels in the left gutter */

  tide_wave_metrics(w, TIDES_SCR_H, &x0, &x1, &ytop, &ybot);
  {
    float span = max_ft - min_ft;
    float scale = g_imperial ? 1.0f : 0.3048f;
    float step_u;
    float min_u;
    float max_u;
    int k0;
    int k1;

    if (span < 1.0f) span = 1.0f;
    step_u = tide_y_step(min_ft, max_ft, ybot - ytop, g_imperial);
    min_u = min_ft * scale;
    max_u = max_ft * scale;
    k0 = (int)ceilf(min_u / step_u);
    k1 = (int)floorf(max_u / step_u);

    for (int k = k0; k <= k1; k++)
      {
        float v_u = (float)k * step_u;
        float v_ft = v_u / scale;
        int gy = ybot - (int)((v_ft - min_ft) / span * (float)(ybot - ytop));
        int ly = gy - 7;
        char tbuf[12];
        lv_obj_t *yl;

        if (gy < ytop || gy > ybot)
          {
            continue;
          }

        if (ly < ytop - 6) ly = ytop - 6;
        if (ly > ybot - 12) ly = ybot - 12;
        tide_fmt_y_tick(v_u, step_u, g_imperial, tbuf, sizeof(tbuf));
        yl = make_lbl(g_ui.overlay, 2, ly, &UI_FONT_14,
                      k == 0 ? 0x9ad4ee : 0x7ca6c4, tbuf);
        lv_obj_set_width(yl, x0 - 6);
        lv_obj_set_style_text_align(yl, LV_TEXT_ALIGN_RIGHT, 0);
      }
  }

  /* Tide peak labels positioned cleanly above highs / below lows */

  if (data->valid)
    {
      float span = max_ft - min_ft;
      int n_cols = x1 - x0;
      if (span < 1.0f) span = 1.0f;

      for (int i = 0; i < data->npts; i++)
        {
          if (data->pts[i].utc >= mid_utc &&
              data->pts[i].utc <= mid_utc + 86400)
            {
              double frac = (double)(data->pts[i].utc - mid_utc) / 86400.0;
              int px = x0 + (int)(frac * (double)n_cols + 0.5);
              int py = ybot - (int)((data->pts[i].ft - min_ft) / span
                                    * (float)(ybot - ytop));
              char ht[12];
              char tm[10];
              int ly;

              fmt_height(data->pts[i].ft, ht, sizeof(ht), false);
              tide_fmt_utc(data->pts[i].utc, g_utcoff_min, tm, sizeof(tm),
                           true);
              snprintf(buf, sizeof(buf), "%s %s", ht, tm);
              ly = (data->pts[i].type == 'H') ? py - 18 : py + 6;
              if (ly < ytop - 4) ly = ytop - 4;
              if (ly > ybot - 14) ly = ybot - 14;
              int lx = px - 28;
              if (lx < x0) lx = x0;
              if (lx > x1 - 58) lx = x1 - 58;
              make_lbl(g_ui.overlay, lx, ly, &UI_FONT_14,
                       data->pts[i].type == 'H' ? 0xc2f6ff : 0xffd09a, buf);
            }
        }
    }

  /* Time axis labels */

  static const char * const ticks[5] = { "12a", "6a", "12p", "6p", "12a" };
  for (int i = 0; i < 5; i++)
    {
      int ax = x0 + ((x1 - x0) * i) / 4 - (i == 4 ? 22 : i == 0 ? 0 : 10);
      make_lbl(g_ui.overlay, ax, ybot + 3, &UI_FONT_14,
               0x7ca6c4, ticks[i]);
    }
}

static void build_sun_overlay(const struct astro_day_s *astro,
                              int card_y, int card_h)
{
  char sr[16];
  char ss[16];
  char dl[20];
  char dlt[20];
  char tw[64];
  int gap = TIDE_SMALL ? 8 : 12;
  int pad = TIDE_SMALL ? 12 : 18;
  int cw = (TIDES_SCR_W - 2 * pad - 2 * gap) / 3;
  int dm = astro->daylight_min;
  int ds = astro->daylight_delta_sec;
  int abs_ds = ds < 0 ? -ds : ds;

  make_lbl(g_ui.overlay, 14, 10, &UI_FONT_16, 0xffe4a8, "SUN & DAYLIGHT");
  make_lbl(g_ui.overlay, 14, 29, &UI_FONT_14, 0xcad6e8, g_sel.name);

  tide_fmt_hm(astro->sunrise_min, sr, sizeof(sr), false);
  tide_fmt_hm(astro->sunset_min,  ss, sizeof(ss), false);
  snprintf(dl, sizeof(dl), "%dh %02dm", dm / 60, dm % 60);
  if (abs_ds >= 60)
    {
      snprintf(dlt, sizeof(dlt), "%c%dm %02ds",
               ds >= 0 ? '+' : '-', abs_ds / 60, abs_ds % 60);
    }
  else
    {
      snprintf(dlt, sizeof(dlt), "%c%ds today", ds >= 0 ? '+' : '-', abs_ds);
    }

  char dn[12];
  char nn[12];
  char dk[12];
  tide_fmt_hm(astro->dawn_min, dn, sizeof(dn), true);
  tide_fmt_hm(astro->noon_min, nn, sizeof(nn), true);
  tide_fmt_hm(astro->dusk_min, dk, sizeof(dk), true);
  snprintf(tw, sizeof(tw), "Dawn %s   Noon %s   Dusk %s", dn, nn, dk);
  make_lbl(g_ui.overlay, TIDE_SMALL ? 14 : 20, card_y - 18,
           &UI_FONT_14, 0xd8e2f0, tw);

  static const char * const titles[3] = { "SUNRISE", "DAYLIGHT", "SUNSET" };
  const char *vals[3] = { sr, dl, ss };
  const uint32_t vcol[3] = { 0xffd27a, 0xffffff, 0xffad70 };

  for (int i = 0; i < 3; i++)
    {
      int cx = pad + i * (cw + gap);
      make_lbl(g_ui.overlay, cx + 10, card_y + 8,
               &UI_FONT_14, 0xb6c8de, titles[i]);
      make_lbl(g_ui.overlay, cx + 10, card_y + (TIDE_SMALL ? 26 : 30),
               TIDE_SMALL ? &UI_FONT_16 : &UI_FONT_20, vcol[i], vals[i]);
      if (i == 1)
        {
          make_lbl(g_ui.overlay, cx + 10, card_y + card_h - 17,
                   &UI_FONT_14,
                   ds >= 0 ? 0x8cf0b4 : 0xffb085, dlt);
        }
    }
}

static void build_solar30_overlay(const struct tide_solar30_s *s30,
                                  const struct tide_solar30_bounds_s *bounds)
{
  static const char * const mon_names[12] =
  {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
  };
  int x0, x1, ytop, ybot;
  int plot_h;
  float t_span = bounds->t_hi - bounds->t_lo;
  float dl_span = bounds->dl_hi - bounds->dl_lo;
  char buf[32];

  tide_solar30_metrics(TIDES_SCR_W, TIDES_SCR_H, &x0, &x1, &ytop, &ybot);
  plot_h = ybot - ytop;
  if (t_span < 1.0f) t_span = 1.0f;
  if (dl_span < 1.0f) dl_span = 1.0f;

  /* Top-left title + 30-day daylight change pill */
  make_lbl(g_ui.overlay, 12, 8, &UI_FONT_16, 0xffe4a8, "30-DAY SOLAR");
  {
    int dm = s30->delta_30d_min;
    int adm = dm < 0 ? -dm : dm;
    bool gain = (dm >= 0);
    lv_obj_t *dp = make_pill(g_ui.overlay, TIDE_SMALL ? 142 : 172, 7,
                             TIDE_SMALL ? 96 : 112, 22,
                             gain ? 0x124234 : 0x4b2420,
                             gain ? 0x62e8a0 : 0xff9b76,
                             LV_OPA_90, NULL, NULL);
    lv_obj_t *dl = lv_label_create(dp);

    snprintf(buf, sizeof(buf), "%c%dm / 30d", gain ? '+' : '-', adm);
    lv_obj_set_style_text_font(dl, &UI_FONT_14, 0);
    lv_obj_set_style_text_color(dl, lv_color_hex(gain ? 0x8cf0b4 : 0xffb085), 0);
    lv_label_set_text(dl, buf);
    lv_obj_center(dl);
  }

  /* Compact 1-row inline legend with dots rendered on the framebuffer */
  {
    int leg_y = TIDE_SMALL ? 31 : 34;
    int lx[3] =
    {
      12,
      TIDE_SMALL ? 112 : 158,
      TIDE_SMALL ? 222 : 316
    };
    int dl_m = s30->daylight_sec[15] / 60;
    char tbuf[16];

    tide_fmt_hm(s30->rise_min[15], tbuf, sizeof(tbuf), true);
    snprintf(buf, sizeof(buf), "Rise %s", tbuf);
    make_lbl(g_ui.overlay, lx[0] + 10, leg_y, &UI_FONT_14, 0x9ce8ff, buf);

    snprintf(buf, sizeof(buf), "Day %dh%02dm", dl_m / 60, dl_m % 60);
    make_lbl(g_ui.overlay, lx[1] + 10, leg_y, &UI_FONT_14, 0xffe896, buf);

    tide_fmt_hm(s30->set_min[15], tbuf, sizeof(tbuf), true);
    snprintf(buf, sizeof(buf), "Set %s", tbuf);
    make_lbl(g_ui.overlay, lx[2] + 10, leg_y, &UI_FONT_14, 0xffb896, buf);
  }

  /* Left Y-axis clock-time ticks (Sunrise & Sunset scale) */
  {
    float step = tide_time_y_step(bounds->t_lo, bounds->t_hi, plot_h);
    int k0 = (int)ceilf(bounds->t_lo / step);
    int k1 = (int)floorf(bounds->t_hi / step);

    for (int k = k0; k <= k1; k++)
      {
        float v = (float)k * step;
        int gy = ybot - (int)((v - bounds->t_lo) / t_span * (float)plot_h);
        int ly = gy - 7;
        lv_obj_t *yl;

        if (gy < ytop || gy > ybot)
          {
            continue;
          }

        if (ly < ytop - 4) ly = ytop - 4;
        if (ly > ybot - 12) ly = ybot - 12;
        tide_fmt_hour_tick((int)(v + 0.5f), buf, sizeof(buf));
        yl = make_lbl(g_ui.overlay, 2, ly, &UI_FONT_14, 0x89a8c6, buf);
        lv_obj_set_width(yl, x0 - 6);
        lv_obj_set_style_text_align(yl, LV_TEXT_ALIGN_RIGHT, 0);
      }
  }

  /* Right Y-axis daylight-duration ticks (Total Sunlight scale) */
  {
    float step = tide_dl_y_step(bounds->dl_lo, bounds->dl_hi, plot_h);
    int k0 = (int)ceilf(bounds->dl_lo / step);
    int k1 = (int)floorf(bounds->dl_hi / step);

    for (int k = k0; k <= k1; k++)
      {
        float v = (float)k * step;
        int gy = ybot - (int)((v - bounds->dl_lo) / dl_span * (float)plot_h);
        int ly = gy - 7;
        int tot = (int)(v + 0.5f);

        if (gy < ytop || gy > ybot)
          {
            continue;
          }

        if (ly < ytop - 4) ly = ytop - 4;
        if (ly > ybot - 12) ly = ybot - 12;
        snprintf(buf, sizeof(buf), "%dh%02d", tot / 60, tot % 60);
        make_lbl(g_ui.overlay, x1 + 4, ly, &UI_FONT_14, 0xdec482, buf);
      }
  }

  /* Inline X-axis date labels */
  {
    static const int idxs_s[3] = { 0, 15, TIDE_SOLAR_DAYS - 1 };
    static const int idxs_l[5] = { 0, 8, 15, 23, TIDE_SOLAR_DAYS - 1 };
    int n_lbl = TIDE_SMALL ? 3 : 5;
    int xy = ybot + 3;

    for (int i = 0; i < n_lbl; i++)
      {
        int di = TIDE_SMALL ? idxs_s[i] : idxs_l[i];
        int tx = x0 + (di * (x1 - x0)) / (TIDE_SOLAR_DAYS - 1);
        int lw = 54;
        int lx = tx - lw / 2;
        struct tm tm;
        lv_obj_t *xl;
        uint32_t col = (di == 15) ? 0xffe8a6
                     : (di == 0 || di == TIDE_SOLAR_DAYS - 1) ? 0xb6c8de
                     : 0x89a8c6;

        gmtime_r(&s30->day_mid_local[di], &tm);
        if (di == 15)
          {
            strlcpy(buf, "Today", sizeof(buf));
          }
        else
          {
            snprintf(buf, sizeof(buf), "%s %d",
                     mon_names[tm.tm_mon % 12], tm.tm_mday);
          }

        if (lx < 2) lx = 2;
        if (lx + lw > TIDES_SCR_W - 2) lx = TIDES_SCR_W - 2 - lw;
        xl = make_lbl(g_ui.overlay, lx, xy, &UI_FONT_14, col, buf);
        lv_obj_set_width(xl, lw);
        lv_obj_set_style_text_align(xl, LV_TEXT_ALIGN_CENTER, 0);
      }
  }
}

static void build_moon_overlay(const struct astro_day_s *astro)
{
  int rx = TIDE_SMALL ? 132 : 204;
  int rw = TIDES_SCR_W - rx - (TIDE_SMALL ? 12 : 20);
  int ry0 = TIDE_SMALL ? 114 : 130;
  int rh = TIDE_SMALL ? 26 : 32;
  int rgap = TIDE_SMALL ? 6 : 8;
  int pill_w = 72;
  int pill_h = 22;
  char mr[16];
  char ms[16];
  char buf[40];

  make_lbl(g_ui.overlay, 14, 10, &UI_FONT_16, 0xd8e6ff, "MOON & LUNAR CYCLE");
  make_lbl(g_ui.overlay, rx, TIDE_SMALL ? 36 : 42,
           TIDE_SMALL ? &UI_FONT_16 : &UI_FONT_20, 0xffffff,
           astro->moon_phase_name);

  snprintf(buf, sizeof(buf), "%d%%", astro->moon_illum_pct);
  make_lbl(g_ui.overlay, rx, TIDE_SMALL ? 58 : 66,
           TIDE_SMALL ? &UI_FONT_24 : &UI_FONT_48, 0xeaf2ff, buf);

  /* Right-aligned frosted pill for lunar age */
  {
    lv_obj_t *ap = make_pill(g_ui.overlay, rx + rw - pill_w,
                             TIDE_SMALL ? 58 : 74, pill_w, pill_h,
                             0x162844, 0x6b8ec2, LV_OPA_80, NULL, NULL);
    lv_obj_t *al = lv_label_create(ap);

    snprintf(buf, sizeof(buf), "Day %.1f", astro->moon_age_days);
    lv_obj_set_style_text_font(al, &UI_FONT_14, 0);
    lv_obj_set_style_text_color(al, lv_color_hex(0xc8dcff), 0);
    lv_label_set_text(al, buf);
    lv_obj_center(al);
  }

  /* Quiet illuminated caption */
  if (TIDE_SMALL)
    {
      make_lbl(g_ui.overlay, rx, 86, &UI_FONT_14, 0x8ca6c8, "Illuminated");
    }
  else
    {
      lv_obj_t *il = make_lbl(g_ui.overlay, rx + rw - 92, 100,
                              &UI_FONT_14, 0x8ca6c8, "Illuminated");
      lv_obj_set_width(il, 92);
      lv_obj_set_style_text_align(il, LV_TEXT_ALIGN_RIGHT, 0);
    }

  tide_fmt_hm(astro->moonrise_min, mr, sizeof(mr), false);
  tide_fmt_hm(astro->moonset_min,  ms, sizeof(ms), false);

  const char *keys[3] =
  {
    "MOONRISE",
    "MOONSET",
    astro->days_to_full <= astro->days_to_new ? "FULL MOON" : "NEW MOON"
  };
  char v2[20];
  int dnext = astro->days_to_full <= astro->days_to_new
            ? astro->days_to_full : astro->days_to_new;
  snprintf(v2, sizeof(v2), dnext == 0 ? "Today" : "In %d d", dnext);
  const char *vals[3] = { mr, ms, v2 };

  for (int i = 0; i < 3; i++)
    {
      int y = ry0 + i * (rh + rgap) + (rh - 14) / 2;
      make_lbl(g_ui.overlay, rx + 10, y,
               &UI_FONT_14, 0x9cb4d6, keys[i]);
      lv_obj_t *v = make_lbl(g_ui.overlay, rx + rw - 10, y - 1,
                             &UI_FONT_14, 0xf0f6ff, vals[i]);
      lv_obj_set_pos(v, rx + rw - 82, y - 1);
      lv_obj_set_width(v, 72);
      lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    }
}

static void build_sched_overlay(const struct tide_data_s *data, time_t now_utc)
{
  int pad = TIDE_SMALL ? 12 : 18;
  int cw = TIDES_SCR_W - 2 * pad;
  int ry = TIDE_SMALL ? 42 : 48;
  int rh = TIDE_SMALL ? 23 : 27;
  int gap = 4;
  int shown = 0;
  time_t now_local = now_utc + (time_t)g_utcoff_min * 60;
  struct tm tm_now;

  gmtime_r(&now_local, &tm_now);

  make_lbl(g_ui.overlay, 14, 12, &UI_FONT_16, 0xc8f4ff, "TIDE SCHEDULE");

  if (data->valid)
    {
      for (int i = 0; i < data->npts && shown < 5; i++)
        {
          if (data->pts[i].utc < now_utc - 3600)
            {
              continue;
            }

          time_t tl = data->pts[i].utc + (time_t)g_utcoff_min * 60;
          struct tm tm;
          char tm_s[16];
          char ht_s[16];
          bool hi = (data->pts[i].type == 'H');
          int y = ry + shown * (rh + gap) + (rh - 14) / 2;

          gmtime_r(&tl, &tm);
          tide_fmt_hm(tm.tm_hour * 60 + tm.tm_min, tm_s, sizeof(tm_s), false);
          fmt_height(data->pts[i].ft, ht_s, sizeof(ht_s), true);

          make_lbl(g_ui.overlay, pad + 10, y, &UI_FONT_14,
                   hi ? 0x6ae8ff : 0xffb86c,
                   hi ? LV_SYMBOL_UP " HIGH" : LV_SYMBOL_DOWN " LOW");
          make_lbl(g_ui.overlay, pad + (TIDE_SMALL ? 84 : 110), y,
                   &UI_FONT_14, 0xd8eaf2,
                   tm.tm_mday == tm_now.tm_mday ? "Today" : "Tmrw");
          make_lbl(g_ui.overlay, pad + (TIDE_SMALL ? 136 : 180), y,
                   &UI_FONT_14, 0xffffff, tm_s);
          lv_obj_t *hl = make_lbl(g_ui.overlay, pad + cw - 82, y,
                                  &UI_FONT_14, 0xffffff, ht_s);
          lv_obj_set_width(hl, 72);
          lv_obj_set_style_text_align(hl, LV_TEXT_ALIGN_RIGHT, 0);
          shown++;
        }
    }

  if (shown == 0)
    {
      make_lbl(g_ui.overlay, pad + 10, ry + 8, &UI_FONT_14, 0x9ec4d6,
               g_status[0] ? g_status : "No tide schedule yet");
    }

  /* Bottom live NOAA sensor card + Change Sensor button */

  int sc_h = TIDE_SMALL ? 38 : 44;
  int sc_y = TIDES_SCR_H - (TIDE_SMALL ? 64 : 72);
  char sline[56];
  if (data->live_valid)
    {
      char lh[16];
      fmt_height(data->live_ft, lh, sizeof(lh), true);
      snprintf(sline, sizeof(sline), "Live %s  (#%s)", lh, g_sel.id);
    }
  else
    {
      snprintf(sline, sizeof(sline), "NOAA #%s  (%s)", g_sel.id,
               g_sel.st[0] ? g_sel.st : "US");
    }

  make_lbl(g_ui.overlay, pad + 10, sc_y + 4, &UI_FONT_14,
           0x8fe6ff, g_sel.name);
  make_lbl(g_ui.overlay, pad + 10, sc_y + (TIDE_SMALL ? 20 : 22),
           &UI_FONT_14, 0xffffff, sline);

  lv_obj_t *cb = make_pill(g_ui.overlay, pad + cw - (TIDE_SMALL ? 96 : 124),
                           sc_y + (sc_h - 26) / 2, TIDE_SMALL ? 88 : 114, 26,
                           0x14506a, 0x86eeff, LV_OPA_90,
                           station_tap_cb, NULL);
  lv_obj_t *cl = lv_label_create(cb);
  lv_obj_set_style_text_font(cl, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(cl, lv_color_hex(0xffffff), 0);
  lv_label_set_text(cl, "Change");
  lv_obj_center(cl);
}

#ifdef CONFIG_NET_SLIP
static int wx_temp(int c10)
{
  int t10 = g_imperial ? c10 * 9 / 5 + 320 : c10;

  return t10 >= 0 ? (t10 + 5) / 10 : (t10 - 5) / 10;
}

static int wx_speed(int kmh10)
{
  return g_imperial ? (kmh10 * 621 + 5000) / 10000 : (kmh10 + 5) / 10;
}

static lv_obj_t *wx_icon_box(int x, int y, int w, int h)
{
  lv_obj_t *box = lv_obj_create(g_ui.overlay);

  lv_obj_remove_style_all(box);
  lv_obj_set_pos(box, x, y);
  lv_obj_set_size(box, w, h);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  return box;
}

static lv_obj_t *make_lbl_w(int x, int y, int w, lv_text_align_t align,
                            const lv_font_t *font, uint32_t hex,
                            const char *txt)
{
  lv_obj_t *l = make_lbl(g_ui.overlay, x, y, font, hex, txt);

  lv_obj_set_width(l, w);
  lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
  lv_obj_set_style_text_align(l, align, 0);
  return l;
}

/* First day that is not over yet at the station */

static int wx_today(const struct wx_data_s *d, time_t now_utc)
{
  time_t loc = now_utc + (time_t)g_utcoff_min * 60;
  struct tm tm;
  char ymd[16];
  int i = 0;

  gmtime_r(&loc, &tm);
  snprintf(ymd, sizeof(ymd), "%04d-%02d-%02d", (tm.tm_year + 1900) & 0x1fff,
           (tm.tm_mon + 1) & 0x1f, tm.tm_mday & 0x3f);
  while (i < WX_DAYS - 1 && strcmp(d->days[i].date, ymd) < 0)
    {
      i++;
    }

  /* Clock not set, or data that does not fit it: count from the first day */

  return strcmp(d->days[i].date, ymd) == 0 ? i : 0;
}

static void build_wxnow_overlay(const struct wx_data_s *d, const char *name,
                                bool online, time_t now_utc)
{
  static const char * const uvname[5] =
  {
    "Low", "Moderate", "High", "Very high", "Extreme"
  };

  const struct wx_day_s *day = &d->days[wx_today(d, now_utc)];
  int uv = (day->uv_x10 + 5) / 10;
  int ix = TIDE_SMALL ? 8 : 34;
  int iy = TIDE_SMALL ? 40 : 52;
  int tx = TIDE_SMALL ? 116 : 154;
  int pw = TIDE_SMALL ? 180 : 250;
  char txt[4][3][24];
  char buf[64];
  char hm[16];
  time_t t;

  lv_obj_t *sp = make_pill(g_ui.overlay, 10, 8, pw, 28, 0x14324d, 0x7ad6ff,
                           LV_OPA_70, station_tap_cb, NULL);
  lv_obj_t *sl = make_lbl(sp, 0, 0, &UI_FONT_14, 0xdaf4ff, "");
  snprintf(buf, sizeof(buf), "%s%s%s", name,
           g_sel.wx_ok ? "  " : "", g_sel.wx_ok ? g_sel.zip : "");
  lv_obj_set_width(sl, pw - 18);
  lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
  lv_label_set_text(sl, buf);
  lv_obj_align(sl, LV_ALIGN_LEFT_MID, 10, 0);

  lv_obj_t *up = make_pill(g_ui.overlay, 10 + pw + 6, 8, TIDE_SMALL ? 38 : 44,
                           28, 0x14324d, 0x7ad6ff, LV_OPA_70, unit_tap_cb,
                           NULL);
  lv_obj_t *ul = make_lbl(up, 0, 0, &UI_FONT_14, 0x9eeaff,
                          g_imperial ? "\xc2\xb0" "F" : "\xc2\xb0" "C");
  lv_obj_center(ul);

  /* The icon cuts the crescent moon out with the colour behind it */

  uint16_t px = g_ui.fb[(iy + 40) * TIDES_SCR_W + ix + 46];
  wx_draw_icon(wx_icon_box(ix, iy, 100, 92), d->wmo, d->is_day != 0, true,
               (uint32_t)(px >> 11) << 19 | (uint32_t)(px >> 5 & 63) << 10 |
               (uint32_t)(px & 31) << 3);

  snprintf(buf, sizeof(buf), "%d\xc2\xb0", wx_temp(d->temp_c10));
  make_lbl(g_ui.overlay, tx, TIDE_SMALL ? 40 : 46, &UI_FONT_48, 0xffffff,
           buf);
  make_lbl(g_ui.overlay, tx, TIDE_SMALL ? 86 : 102, &UI_FONT_20, 0xffffff,
           wx_desc(d->wmo, d->is_day != 0));
  snprintf(buf, sizeof(buf), "Feels %d\xc2\xb0   H %d\xc2\xb0   "
           "L %d\xc2\xb0", wx_temp(d->feels_c10), wx_temp(day->tmax_c10),
           wx_temp(day->tmin_c10));
  make_lbl(g_ui.overlay, tx, TIDE_SMALL ? 108 : 130, &UI_FONT_14, 0xdcebf8,
           buf);

  strlcpy(txt[0][0], TIDE_SMALL ? "WIND" :
                     g_imperial ? "WIND MPH" : "WIND KM/H", 24);
  snprintf(txt[0][1], 24, "%s %d", wx_compass(d->wind_deg),
           wx_speed(d->wind_kmh10));
  snprintf(txt[0][2], 24, "Gusts %d", wx_speed(d->gust_kmh10));

  strlcpy(txt[1][0], "HUMIDITY", 24);
  snprintf(txt[1][1], 24, "%d%%", d->humidity);
  if (g_imperial)
    {
      int in100 = (int)((long)d->press_hpa10 * 2953 / 10000);
      snprintf(txt[1][2], 24, "%d.%02d in", in100 / 100, in100 % 100);
    }
  else
    {
      snprintf(txt[1][2], 24, "%d hPa", (d->press_hpa10 + 5) / 10);
    }

  strlcpy(txt[2][0], "RAIN", 24);
  snprintf(txt[2][1], 24, "%d%%", day->pop);
  strlcpy(txt[2][2], "Today", 24);

  strlcpy(txt[3][0], "UV INDEX", 24);
  snprintf(txt[3][1], 24, "%d", uv);
  strlcpy(txt[3][2], uvname[uv < 3 ? 0 : uv < 6 ? 1 : uv < 8 ? 2 :
                            uv < 11 ? 3 : 4], 24);

  for (int i = 0; i < WXN_CARDS; i++)
    {
      int x = WXN_PAD + i * (WXN_CARD_W + WXN_GAP);

      make_lbl_w(x, WXN_CARD_Y + 4, WXN_CARD_W, LV_TEXT_ALIGN_CENTER,
                 &UI_FONT_14, 0xbcd6ea, txt[i][0]);
      make_lbl_w(x, WXN_CARD_Y + (TIDE_SMALL ? 18 : 20), WXN_CARD_W,
                 LV_TEXT_ALIGN_CENTER, &UI_FONT_20, 0xffffff, txt[i][1]);
      make_lbl_w(x, WXN_CARD_Y + (TIDE_SMALL ? 36 : 43), WXN_CARD_W,
                 LV_TEXT_ALIGN_CENTER, &UI_FONT_14, 0xdcebf8, txt[i][2]);
    }

  t = d->fetched_wall + (time_t)g_utcoff_min * 60;
  tide_fmt_hm((int)(t % 86400) / 60, hm, sizeof(hm), false);
  snprintf(buf, sizeof(buf), "%s %s", online ? "Updated" : "Offline, from",
           hm);
  make_lbl_w(0, TIDE_SMALL ? 194 : 230, TIDES_SCR_W, LV_TEXT_ALIGN_CENTER,
             &UI_FONT_14, 0xc4d8e8, buf);
}

static void build_wxweek_overlay(const struct wx_day_s *days, int n,
                                 const char *name)
{
  char buf[16];

  make_lbl(g_ui.overlay, 14, TIDE_SMALL ? 8 : 12, &UI_FONT_16, 0xc8f4ff,
           "7-DAY FORECAST");
  make_lbl_w(TIDES_SCR_W / 2, TIDE_SMALL ? 9 : 13, TIDES_SCR_W / 2 - 14,
             LV_TEXT_ALIGN_RIGHT, &UI_FONT_14, 0x9ed0e8, name);

  for (int i = 0; i < n; i++)
    {
      int y = WXW_Y + 1 + i * WXW_ROW;
      int ty = y + (WXW_ROW - (TIDE_SMALL ? 14 : 16)) / 2;

      make_lbl(g_ui.overlay, TIDE_SMALL ? 16 : 24, ty, &UI_FONT_14, 0xffffff,
               i == 0 ? "Today" : days[i].day);
      wx_draw_icon(wx_icon_box(TIDE_SMALL ? 58 : 84,
                               y + (WXW_ROW - 28) / 2, 42, 28),
                   days[i].wmo, true, false, 0x203a58);
      if (days[i].pop > 0)
        {
          snprintf(buf, sizeof(buf), "%d%%", days[i].pop);
          make_lbl_w(TIDE_SMALL ? 102 : 134, ty, TIDE_SMALL ? 36 : 44,
                     LV_TEXT_ALIGN_RIGHT, &UI_FONT_14, 0x74ccff, buf);
        }

      snprintf(buf, sizeof(buf), "%d\xc2\xb0", wx_temp(days[i].tmin_c10));
      make_lbl_w(WXW_BAR_X0 - 46, ty, 38, LV_TEXT_ALIGN_RIGHT, &UI_FONT_14,
                 0xa8c4dc, buf);
      snprintf(buf, sizeof(buf), "%d\xc2\xb0", wx_temp(days[i].tmax_c10));
      make_lbl_w(WXW_BAR_X1 + 8, ty, 42, LV_TEXT_ALIGN_LEFT, &UI_FONT_14,
                 0xffffff, buf);
    }
}
#endif /* CONFIG_NET_SLIP */

static void redraw_current(void)
{
  static struct tide_data_s snap;      /* static: large, UI thread only */
  static struct tide_harm_day_s hd_snap;
  struct astro_day_s astro;
  time_t now_utc = time(NULL);

  if (g_ui.fb == NULL || g_ui.overlay == NULL)
    {
      return;
    }

  /* Refresh offline harmonic predictions if day rolled over or station changed */

  if (tide_find_station_idx(g_sel.id) >= 0 &&
      (!g_harm_day.valid ||
       strcmp(g_data.station_id, g_sel.id) != 0 ||
       now_utc < g_harm_day.t0_utc - 6 * 3600 ||
       now_utc > g_harm_day.t0_utc + 6 * 3600))
    {
      tide_compute_offline(now_utc);
    }

  if (!tide_screen_on(g_ui.screen))
    {
      g_ui.screen = TS_WAVE;           /* the weather became too old */
    }

  pthread_mutex_lock(&g_lock);
  snap = g_data;
  hd_snap = g_harm_day;
#ifdef CONFIG_NET_SLIP
  struct wx_data_s wx = g_wx;
  char wx_name[28];
  strlcpy(wx_name, g_wx_name, sizeof(wx_name));
#endif
  g_ui.shown_gen = g_gen;
  strlcpy(g_ui.shown_status, g_status, sizeof(g_ui.shown_status));
  pthread_mutex_unlock(&g_lock);

  g_ui.shown_min = now_utc / 60;
  g_ui.shown_screen = g_ui.screen;
  g_ui.shown_imp = g_imperial;
  g_ui.shown_auto = g_sel.autorotate;

  g_utcoff_min = tide_station_utcoff_min(g_sel.st, g_sel.lon, now_utc);
  astro_compute(now_utc, g_sel.lat, g_sel.lon, g_utcoff_min, &astro);
  lv_obj_clean(g_ui.overlay);

  if (g_ui.screen == TS_WAVE)
    {
      float mn = 0.0f;
      float mx = 6.0f;
      render_scene_wave(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, &hd_snap, &snap,
                        now_utc, g_utcoff_min, g_imperial,
                        NULL, NULL, &mn, &mx);
      build_wave_overlay(&hd_snap, &snap, now_utc, mn, mx);
    }
  else if (g_ui.screen == TS_SUN)
    {
      int cy = 0;
      int ch = 0;
      render_scene_sun(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, &astro, &cy, &ch);
      build_sun_overlay(&astro, cy, ch);
    }
  else if (g_ui.screen == TS_SOLAR30)
    {
      static struct tide_solar30_s s30;
      struct tide_solar30_bounds_s bounds;
      tide_compute_solar30(now_utc, g_sel.st, g_sel.lat, g_sel.lon, &s30);
      render_scene_solar30(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, &s30, &bounds);
      build_solar30_overlay(&s30, &bounds);
    }
  else if (g_ui.screen == TS_MOON)
    {
      render_scene_moon(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, &astro);
      build_moon_overlay(&astro);
    }
#ifdef CONFIG_NET_SLIP
  else if (g_ui.screen == TS_WXNOW)
    {
      render_scene_wxnow(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, wx.wmo,
                         wx.is_day != 0);
      build_wxnow_overlay(&wx, wx_name, g_was_online, now_utc);
    }
  else if (g_ui.screen == TS_WXWEEK)
    {
      int first = wx_today(&wx, now_utc);

      render_scene_wxweek(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H,
                          &wx.days[first], WX_DAYS - first);
      build_wxweek_overlay(&wx.days[first], WX_DAYS - first, wx_name);
    }
#endif
  else
    {
      int nr = snap.valid ? 5 : 1;
      render_scene_sched(g_ui.fb, TIDES_SCR_W, TIDES_SCR_H, nr);
      build_sched_overlay(&snap, now_utc);
    }

  build_bottom_auto_pill();
  lv_obj_invalidate(g_ui.bg_img);
}

/* =========================================================================
 * ZIP code & nearby station picker modal
 * ========================================================================= */

static void select_station_cb(lv_event_t *e)
{
  const struct tide_near_s *s = lv_event_get_user_data(e);

  if (s == NULL)
    {
      return;
    }

  pthread_mutex_lock(&g_lock);
  strlcpy(g_sel.id, s->id, sizeof(g_sel.id));
  strlcpy(g_sel.name, s->name, sizeof(g_sel.name));
  strlcpy(g_sel.st, s->st, sizeof(g_sel.st));
  g_sel.lat = s->lat;
  g_sel.lon = s->lon;
  if (g_ui.picker_tab != 0)
    {
      g_sel.zip[0] = '\0';             /* not chosen by ZIP code */
      g_sel.wx_ok = false;
    }
  else if (strlen(g_zip_query) >= 3 && strcmp(g_sel.zip, g_zip_query) != 0)
    {
      strlcpy(g_sel.zip, g_zip_query, sizeof(g_sel.zip));
      g_sel.wx_ok = false;
    }

#ifdef CONFIG_NET_SLIP
  g_wx.valid = false;                  /* fetched again for the new place */
  g_wx_place_gen++;
  g_wx_next = 0;
  g_wx_on = false;
#endif

  g_data.valid = false;
  g_data.live_valid = false;
  g_harm_day.valid = false;
  g_gen++;
  pthread_mutex_unlock(&g_lock);

  {
    time_t now = time(NULL);
    g_utcoff_min = tide_station_utcoff_min(g_sel.st, g_sel.lon, now);
    tide_compute_offline(now);
  }
  save_sel();
  picker_close();
  g_ui.screen = TS_WAVE;
  redraw_current();
  start_fetch();
}

static struct tide_near_s g_list_buf[TIDE_NEAR_N];

static void populate_station_list(const struct tide_near_s *items, int n)
{
  if (g_ui.zip_list == NULL)
    {
      return;
    }

  lv_obj_clean(g_ui.zip_list);
  for (int i = 0; i < n && i < TIDE_NEAR_N; i++)
    {
      g_list_buf[i] = items[i];
      lv_obj_t *row = lv_button_create(g_ui.zip_list);
      char txt[64];

      lv_obj_set_size(row, lv_pct(100), TIDE_SMALL ? 26 : 30);
      lv_obj_set_style_bg_color(row, lv_color_hex(0x16324a), 0);
      lv_obj_set_style_border_width(row, 1, 0);
      lv_obj_set_style_border_color(row, lv_color_hex(0x3a6f92), 0);
      lv_obj_set_style_radius(row, 7, 0);
      lv_obj_set_style_shadow_width(row, 0, 0);
      lv_obj_set_style_pad_hor(row, 8, 0);
      lv_obj_add_event_cb(row, select_station_cb, LV_EVENT_CLICKED,
                          &g_list_buf[i]);

      if (items[i].dist_mi >= 0.0)
        {
          double dist = g_imperial ? items[i].dist_mi
                                   : items[i].dist_mi * 1.60934;
          snprintf(txt, sizeof(txt), "%s%s%s  (%.0f %s)",
                   items[i].name, items[i].st[0] ? ", " : "", items[i].st,
                   dist, g_imperial ? "mi" : "km");
        }
      else
        {
          snprintf(txt, sizeof(txt), "%s%s%s  #%s",
                   items[i].name, items[i].st[0] ? ", " : "", items[i].st,
                   items[i].id);
        }

      lv_obj_t *l = lv_label_create(row);
      lv_obj_set_style_text_font(l, &UI_FONT_14, 0);
      lv_obj_set_style_text_color(l, lv_color_hex(0xeaf8ff), 0);
      lv_obj_set_width(l, lv_pct(100));
      lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
      lv_label_set_text(l, txt);
      lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

static void picker_refresh_list(void)
{
  if (g_ui.picker == NULL)
    {
      return;
    }

  if (g_ui.picker_tab == 0)
    {
      if (g_nzip_results > 0)
        {
          populate_station_list(g_zip_results, g_nzip_results);
        }
      else
        {
          struct tide_near_s tmp[TIDE_NEAR_N];
          int n = tide_find_nearest(g_sel.lat, g_sel.lon, g_custom, g_ncustom,
                                    tmp, TIDE_NEAR_N);
          populate_station_list(tmp, n);
        }
    }
  else
    {
      double q_lat = g_sel.lat;
      double q_lon = g_sel.lon;
      const char *msg = "Nearest to current station";

#ifdef CONFIG_EXAMPLES_NUVIGPS
      struct gnav snap;
      gps_snapshot(&snap);
      const struct gnav_fix *fx = snap.fix.valid ? &snap.fix
                                : snap.last_good.valid ? &snap.last_good
                                : NULL;
      if (fx != NULL)
        {
          q_lat = fx->lat;
          q_lon = fx->lon;
          msg = "Nearest to GPS fix";
        }
#endif
      struct tide_near_s tmp[TIDE_NEAR_N];
      int n = tide_find_nearest(q_lat, q_lon, g_custom, g_ncustom,
                                tmp, TIDE_NEAR_N);
      if (g_ui.zip_stat != NULL)
        {
          lv_label_set_text(g_ui.zip_stat, msg);
        }

      populate_station_list(tmp, n);
    }
}

static void key_cb(lv_event_t *e)
{
  const char *k = lv_event_get_user_data(e);
  size_t len = strlen(g_ui.zip_edit);

  if (strcmp(k, "B") == 0)
    {
      if (len > 0) g_ui.zip_edit[len - 1] = '\0';
    }
  else if (strcmp(k, "G") == 0)
    {
      if (len >= 3)
        {
          start_zip_lookup(g_ui.zip_edit);
        }
      else if (g_ui.zip_stat != NULL)
        {
          lv_label_set_text(g_ui.zip_stat, "Enter 3-5 digits");
        }
    }
  else if (len < 5)
    {
      g_ui.zip_edit[len] = k[0];
      g_ui.zip_edit[len + 1] = '\0';
    }

  if (g_ui.zip_lbl != NULL)
    {
      lv_label_set_text(g_ui.zip_lbl,
                        g_ui.zip_edit[0] ? g_ui.zip_edit : "ZIP code");
    }
}

static void picker_close_cb(lv_event_t *e)
{
  (void)e;
  picker_close();
}

static void picker_tab_cb(lv_event_t *e)
{
  g_ui.picker_tab = (int)(intptr_t)lv_event_get_user_data(e);
  lv_obj_set_style_bg_color(
      g_ui.tab_zip,
      lv_color_hex(g_ui.picker_tab == 0 ? 0x1b6d8e : 0x112536), 0);
  lv_obj_set_style_bg_color(
      g_ui.tab_near,
      lv_color_hex(g_ui.picker_tab == 1 ? 0x1b6d8e : 0x112536), 0);
  picker_refresh_list();
}

static void picker_close(void)
{
  if (g_ui.picker != NULL)
    {
      lv_obj_delete(g_ui.picker);
      g_ui.picker = NULL;
      g_ui.zip_lbl = NULL;
      g_ui.zip_stat = NULL;
      g_ui.zip_list = NULL;
      g_ui.tab_zip = NULL;
      g_ui.tab_near = NULL;
    }
}

static void picker_open(void)
{
  if (g_ui.picker != NULL)
    {
      return;
    }

  tide_home_hide();
  g_ui.picker_tab = 0;
  strlcpy(g_ui.zip_edit, g_sel.zip, sizeof(g_ui.zip_edit));

  g_ui.picker = lv_obj_create(g_ui.scr);
  lv_obj_set_pos(g_ui.picker, 0, 0);
  lv_obj_set_size(g_ui.picker, TIDES_SCR_W, TIDES_SCR_H);
  lv_obj_set_style_bg_color(g_ui.picker, lv_color_hex(0x061321), 0);
  lv_obj_set_style_bg_opa(g_ui.picker, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(g_ui.picker, 0, 0);
  lv_obj_set_style_radius(g_ui.picker, 0, 0);
  lv_obj_set_style_pad_all(g_ui.picker, 0, 0);
  lv_obj_remove_flag(g_ui.picker, LV_OBJ_FLAG_SCROLLABLE);

  /* Tabs + Close */

  g_ui.tab_zip = make_pill(g_ui.picker, 10, 8, 86, 26, 0x1b6d8e, 0x76e0ff,
                           LV_OPA_COVER, picker_tab_cb, (void *)0);
  lv_obj_t *tz = lv_label_create(g_ui.tab_zip);
  lv_obj_set_style_text_font(tz, &UI_FONT_14, 0);
  lv_label_set_text(tz, "ZIP Code");
  lv_obj_center(tz);

  g_ui.tab_near = make_pill(g_ui.picker, 102, 8, 86, 26, 0x112536, 0x76e0ff,
                            LV_OPA_COVER, picker_tab_cb, (void *)1);
  lv_obj_t *tn = lv_label_create(g_ui.tab_near);
  lv_obj_set_style_text_font(tn, &UI_FONT_14, 0);
  lv_label_set_text(tn, "Nearby");
  lv_obj_center(tn);

  lv_obj_t *cl = make_pill(g_ui.picker, 194, 8, 52, 26, 0x3b242c, 0xff9aa8,
                           LV_OPA_COVER, picker_close_cb, NULL);
  lv_obj_t *cll = lv_label_create(cl);
  lv_obj_set_style_text_font(cll, &UI_FONT_14, 0);
  lv_label_set_text(cll, "Done");
  lv_obj_center(cll);

  /* Left: ZIP display + 3x4 keypad */

  int kw = TIDE_SMALL ? 38 : 48;
  int kh = TIDE_SMALL ? 34 : 40;
  int kg = 4;
  int kx0 = 10;
  int ky0 = TIDE_SMALL ? 76 : 82;

  lv_obj_t *zb = lv_obj_create(g_ui.picker);
  lv_obj_set_pos(zb, kx0, 42);
  lv_obj_set_size(zb, 3 * kw + 2 * kg, 28);
  lv_obj_set_style_bg_color(zb, lv_color_hex(0x0f253a), 0);
  lv_obj_set_style_border_color(zb, lv_color_hex(0x4ba0c8), 0);
  lv_obj_set_style_border_width(zb, 1, 0);
  lv_obj_set_style_radius(zb, 7, 0);
  lv_obj_set_style_pad_all(zb, 0, 0);
  lv_obj_remove_flag(zb, LV_OBJ_FLAG_SCROLLABLE);
  g_ui.zip_lbl = lv_label_create(zb);
  lv_obj_set_style_text_font(g_ui.zip_lbl, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_ui.zip_lbl, lv_color_hex(0xffffff), 0);
  lv_label_set_text(g_ui.zip_lbl,
                    g_ui.zip_edit[0] ? g_ui.zip_edit : "ZIP code");
  lv_obj_center(g_ui.zip_lbl);

  static const char * const klabels[12] =
  {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "<", "0", "Go"
  };
  static const char * const kvals[12] =
  {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "B", "0", "G"
  };

  for (int i = 0; i < 12; i++)
    {
      int r = i / 3;
      int c = i % 3;
      lv_obj_t *b = lv_button_create(g_ui.picker);
      lv_obj_set_pos(b, kx0 + c * (kw + kg), ky0 + r * (kh + kg));
      lv_obj_set_size(b, kw, kh);
      lv_obj_set_style_radius(b, 8, 0);
      lv_obj_set_style_shadow_width(b, 0, 0);
      lv_obj_set_style_bg_color(
          b, lv_color_hex(i == 11 ? 0x168098 : 0x162d42), 0);
      lv_obj_add_event_cb(b, key_cb, LV_EVENT_CLICKED, (void *)kvals[i]);
      lv_obj_t *l = lv_label_create(b);
      lv_obj_set_style_text_font(l, &UI_FONT_14, 0);
      lv_label_set_text(l, klabels[i]);
      lv_obj_center(l);
    }

  /* Right: status + scrollable list of nearest NOAA gauges */

  int lx = kx0 + 3 * kw + 2 * kg + 10;
  int lw = TIDES_SCR_W - lx - 10;
  g_ui.zip_stat = make_lbl(g_ui.picker, lx, 44, &UI_FONT_14,
                           0x8fd6f2,
                           g_zip_status[0] ? g_zip_status
                                           : "Pick nearest NOAA sensor");
  lv_obj_set_width(g_ui.zip_stat, lw);

  g_ui.zip_list = lv_obj_create(g_ui.picker);
  lv_obj_set_pos(g_ui.zip_list, lx, 64);
  lv_obj_set_size(g_ui.zip_list, lw, TIDES_SCR_H - 72);
  lv_obj_set_style_bg_opa(g_ui.zip_list, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(g_ui.zip_list, 0, 0);
  lv_obj_set_style_pad_all(g_ui.zip_list, 0, 0);
  lv_obj_set_style_pad_row(g_ui.zip_list, 4, 0);
  lv_obj_set_flex_flow(g_ui.zip_list, LV_FLEX_FLOW_COLUMN);

  picker_refresh_list();
}

static void tides_timer_cb(lv_timer_t *t)
{
  bool need_redraw = false;
  uint32_t gen;
  time_t now_utc = time(NULL);
  time_t cur_min = now_utc / 60;

  (void)t;
#ifdef CONFIG_NET_SLIP
  bool online = netapp_online();

  if (online && !g_was_online)
    {
      start_fetch();
    }

  g_was_online = online;
  wx_poll(online);

  if (!g_busy && online)
    {
      time_t age = mono_s() - g_data.fetched_mono;
      if (!g_data.valid && age >= TIDE_RETRY_SEC)
        {
          start_fetch();
        }
      else if (g_data.valid && age >= TIDE_REFRESH_SEC)
        {
          start_fetch();
        }
    }
#endif

  if (g_ui.home_visible &&
      lv_tick_elaps(g_ui.home_show_tick) >= TIDE_HOME_HIDE_MS)
    {
      tide_home_hide();
    }

  if (g_ui.picker == NULL && g_sel.autorotate &&
      lv_tick_elaps(g_ui.shown_rot_tick) >= TIDE_ROTATE_MS)
    {
      g_ui.screen = tide_next_screen(g_ui.screen);
      g_ui.shown_rot_tick = lv_tick_get();
      need_redraw = true;
    }

  pthread_mutex_lock(&g_lock);
  gen = g_gen;
  if (g_ui.picker != NULL && g_ui.zip_stat != NULL)
    {
      if (strcmp(g_ui.shown_zip_stat, g_zip_status) != 0)
        {
          strlcpy(g_ui.shown_zip_stat, g_zip_status,
                  sizeof(g_ui.shown_zip_stat));
          lv_label_set_text(g_ui.zip_stat, g_zip_status);
        }

      if (g_ui.picker_tab == 0 && g_ui.shown_nzip != g_nzip_results)
        {
          g_ui.shown_nzip = g_nzip_results;
          picker_refresh_list();
        }
    }
  pthread_mutex_unlock(&g_lock);

  if (need_redraw || gen != g_ui.shown_gen || cur_min != g_ui.shown_min ||
      g_ui.screen != g_ui.shown_screen || g_imperial != g_ui.shown_imp ||
      g_sel.autorotate != g_ui.shown_auto)
    {
      if (g_ui.picker == NULL)
        {
          redraw_current();
        }
    }
}

static void tides_delete_cb(lv_event_t *e)
{
  (void)e;
  if (g_ui.timer != NULL)
    {
      lv_timer_delete(g_ui.timer);
      g_ui.timer = NULL;
    }

  free(g_ui.fb);
  memset(&g_ui, 0, sizeof(g_ui));
}

void tides_build(lv_obj_t *scr, lv_obj_t *homebtn, bool imperial_default,
                 int utcoff_min)
{
  time_t now = time(NULL);

  (void)imperial_default;
  (void)utcoff_min;
  load_sel();
  if (!g_unit_init)
    {
      g_imperial = true;        /* NOAA native datum is feet */
      g_unit_init = true;
    }

  g_utcoff_min = tide_station_utcoff_min(g_sel.st, g_sel.lon, now);
  if (!tide_compute_offline(now) && !g_data.valid)
    {
      load_cache();
    }

  memset(&g_ui, 0, sizeof(g_ui));
  g_ui.scr = scr;
  g_ui.homebtn = homebtn;
  tide_home_hide();
  g_ui.fb = malloc((size_t)TIDES_SCR_W * TIDES_SCR_H * sizeof(uint16_t));
  if (g_ui.fb == NULL)
    {
      make_lbl(scr, 20, 40, &UI_FONT_16, 0xff8080, "Tides: out of memory");
      return;
    }

  memset(g_ui.fb, 0, (size_t)TIDES_SCR_W * TIDES_SCR_H * sizeof(uint16_t));
  g_ui.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  g_ui.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  g_ui.dsc.header.w = TIDES_SCR_W;
  g_ui.dsc.header.h = TIDES_SCR_H;
  g_ui.dsc.data_size = (uint32_t)TIDES_SCR_W * TIDES_SCR_H * 2u;
  g_ui.dsc.data = (const uint8_t *)g_ui.fb;

  g_ui.bg_img = lv_image_create(scr);
  lv_image_set_src(g_ui.bg_img, &g_ui.dsc);
  lv_obj_set_pos(g_ui.bg_img, 0, 0);
  lv_obj_remove_flag(g_ui.bg_img, LV_OBJ_FLAG_SCROLLABLE);

  g_ui.overlay = lv_obj_create(scr);
  lv_obj_set_pos(g_ui.overlay, 0, 0);
  lv_obj_set_size(g_ui.overlay, TIDES_SCR_W, TIDES_SCR_H);
  lv_obj_set_style_bg_opa(g_ui.overlay, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(g_ui.overlay, 0, 0);
  lv_obj_set_style_pad_all(g_ui.overlay, 0, 0);
  lv_obj_remove_flag(g_ui.overlay, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(g_ui.overlay, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_ui.overlay, screen_tap_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_t *ap = make_pill(scr, TIDES_SCR_W - 58, TIDES_SCR_H - 24, 48, 20,
                           0x142c44, 0x7ad6ff, LV_OPA_80, auto_tap_cb, NULL);
  g_ui.auto_lbl = lv_label_create(ap);
  lv_obj_set_style_text_font(g_ui.auto_lbl, &UI_FONT_14, 0);
  lv_obj_center(g_ui.auto_lbl);

  g_ui.shown_rot_tick = lv_tick_get();
  redraw_current();

#ifdef CONFIG_NET_SLIP
  g_was_online = netapp_online();
  wx_poll(g_was_online);
  if (g_was_online &&
      (!g_data.valid || strcmp(g_data.station_id, g_sel.id) != 0 ||
       !g_data.live_valid ||
       mono_s() - g_data.fetched_mono >= TIDE_REFRESH_SEC))
    {
      start_fetch();
    }
#endif

  g_ui.timer = lv_timer_create(tides_timer_cb, 500, NULL);
  lv_obj_add_event_cb(scr, tides_delete_cb, LV_EVENT_DELETE, NULL);
}

#endif /* !TIDES_HOST_TEST */
