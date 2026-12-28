/****************************************************************************
 * apps/examples/nuvihome/weather.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "Weather" app (nuvi 1390, CONFIG_NET_SLIP):
 *   - Live current conditions + 5-day forecast from Open-Meteo (HTTP)
 *   - Dynamic day/night/condition sky palette
 *   - Custom vector LVGL weather icons (hero + 5-day strip)
 *   - Instant F / C unit toggle, auto-enables sl0, triggers SNTP sync
 *   - Locations: optional weather.cfg on the drive or SD card (Name,lat,lon),
 *     live GPS fix when valid (never logged), and generic world presets
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_NET_SLIP

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lvgl/lvgl.h>
#include <netutils/webclient.h>

#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif
#include "netapp.h"
#include "nuvi_paths.h"
#include "ui_font.h"
#include "weather.h"

#define WX_CFG_PATH  NUVI_DRIVE "/weather.cfg"

#ifdef CONFIG_ARCH_CHIP_OMAP16XX                 /* 320x240 */
#  define WX(small, large) (small)
#else
#  define WX(small, large) (large)
#endif
#define WX_MAX_LOCS   18
#define WX_DAYS       5
#define WX_RETRY_SEC  20     /* after a failed fetch, screen open */
#define WX_CACHE_SEC  600

struct wx_loc_s
{
  char   name[28];
  double lat;
  double lon;
  bool   is_gps;
};

struct wx_day_s
{
  char day[4];
  int  wmo;
  int  tmax_c10;                 /* tenths of deg C */
  int  tmin_c10;
  int  pop;                      /* precipitation probability % */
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
  int             wind_deg;
  int             press_hpa10;
  int             is_day;
  time_t          fetched_mono;
  time_t          fetched_wall;
  struct wx_day_s days[WX_DAYS];
};

static const struct wx_loc_s g_presets[] =
{
  { "Greenwich",      51.48,    0.00, false },
  { "New York",       40.71,  -74.01, false },
  { "San Francisco",  37.77, -122.42, false },
  { "Denver",         39.74, -104.99, false },
  { "Tokyo",          35.68,  139.65, false },
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct wx_loc_s g_locs[WX_MAX_LOCS];
static int g_nlocs;
static int g_cur_loc;
static bool g_imperial;
static bool g_unit_init;
static int g_utcoff_min;
static bool g_busy;
static uint32_t g_gen;
static char g_status[48] = "";
static struct wx_data_s g_data;
static char g_http_buf[2560];
static char g_http_io[768];
static lv_timer_t *g_wx_timer;
static bool g_was_online;

static struct
{
  lv_obj_t *scr;
  lv_obj_t *city_l;
  lv_obj_t *unit_l;
  lv_obj_t *hero;
  lv_obj_t *icon_box;
  lv_obj_t *temp_l;
  lv_obj_t *cond_l;
  lv_obj_t *sub_l;
  lv_obj_t *wind_l;
  lv_obj_t *hum_l;
  lv_obj_t *pres_l;
  lv_obj_t *upd_l;
  lv_obj_t *day_card[WX_DAYS];
  lv_obj_t *day_name[WX_DAYS];
  lv_obj_t *day_icon[WX_DAYS];
  lv_obj_t *day_temp[WX_DAYS];
  lv_obj_t *day_pop[WX_DAYS];
  uint32_t  shown_gen;
  bool      shown_imp;
  int       shown_loc;
  bool      shown_busy;
  char      shown_status[48];
} g_ui;

static time_t mono_s(void)
{
  struct timespec t;

  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec;
}

static void load_locations(void)
{
  int n = 0;

  /* 1. Custom cities from weather.cfg: "Name,lat,lon" */

  FILE *f = fopen(WX_CFG_PATH, "r");
  if (f != NULL)
    {
      char line[96];

      while (fgets(line, sizeof(line), f) != NULL && n < WX_MAX_LOCS - 6)
        {
          char *p = line;
          while (*p && isspace((unsigned char)*p))
            {
              p++;
            }

          if (*p == '\0' || *p == '#')
            {
              continue;
            }

          char *c1 = strchr(p, ',');
          if (c1 == NULL)
            {
              continue;
            }

          char *c2 = strchr(c1 + 1, ',');
          if (c2 == NULL)
            {
              continue;
            }

          *c1 = '\0';
          *c2 = '\0';
          double lat = atof(c1 + 1);
          double lon = atof(c2 + 1);
          if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0)
            {
              continue;
            }

          while (c1 > p && isspace((unsigned char)c1[-1]))
            {
              *--c1 = '\0';
            }

          if (*p == '\0')
            {
              continue;
            }

          strlcpy(g_locs[n].name, p, sizeof(g_locs[n].name));
          g_locs[n].lat = lat;
          g_locs[n].lon = lon;
          g_locs[n].is_gps = false;
          n++;
        }

      fclose(f);
    }

  /* 2. Live GPS fix (never logged) */

#ifdef CONFIG_EXAMPLES_NUVIGPS
  {
    struct gnav snap;
    gps_snapshot(&snap);
    const struct gnav_fix *fx = snap.fix.valid ? &snap.fix
                              : snap.last_good.valid ? &snap.last_good
                              : NULL;
    if (fx != NULL && n < WX_MAX_LOCS)
      {
        strlcpy(g_locs[n].name, "GPS Fix", sizeof(g_locs[n].name));
        g_locs[n].lat = fx->lat;
        g_locs[n].lon = fx->lon;
        g_locs[n].is_gps = true;
        n++;
      }
  }
#endif

  /* 3. Generic world presets */

  for (size_t i = 0;
       i < sizeof(g_presets) / sizeof(g_presets[0]) && n < WX_MAX_LOCS;
       i++)
    {
      g_locs[n++] = g_presets[i];
    }

  g_nlocs = n;
  if (g_cur_loc >= g_nlocs)
    {
      g_cur_loc = 0;
    }
}

/* Date -> weekday label ("Sun".."Sat") using Sakamoto's algorithm */

static void ymd_to_wday(const char *ymd, char out[4])
{
  static const char * const names[7] =
  {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
  };

  static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
  int y = 0;
  int m = 0;
  int d = 0;

  if (sscanf(ymd, "%d-%d-%d", &y, &m, &d) != 3 ||
      m < 1 || m > 12 || d < 1 || d > 31)
    {
      strlcpy(out, "---", 4);
      return;
    }

  if (m < 3)
    {
      y -= 1;
    }

  int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
  if (w < 0)
    {
      w += 7;
    }

  strlcpy(out, names[w], 4);
}

static const char *wmo_desc(int wmo, bool is_day)
{
  switch (wmo)
    {
      case 0:  return is_day ? "Clear Sky" : "Clear Night";
      case 1:  return is_day ? "Mostly Clear" : "Mostly Clear";
      case 2:  return "Partly Cloudy";
      case 3:  return "Overcast";
      case 45:
      case 48: return "Foggy";
      case 51:
      case 53: return "Drizzle";
      case 55: return "Heavy Drizzle";
      case 56:
      case 57: return "Freezing Drizzle";
      case 61: return "Light Rain";
      case 63: return "Rain";
      case 65: return "Heavy Rain";
      case 66:
      case 67: return "Freezing Rain";
      case 71: return "Light Snow";
      case 73: return "Snow";
      case 75: return "Heavy Snow";
      case 77: return "Snow Grains";
      case 80:
      case 81: return "Rain Showers";
      case 82: return "Heavy Showers";
      case 85:
      case 86: return "Snow Showers";
      case 95: return "Thunderstorm";
      case 96:
      case 99: return "Storm & Hail";
      default: return "Unknown";
    }
}

static const char *wind_compass(int deg)
{
  static const char * const dirs[8] =
  {
    "N", "NE", "E", "SE", "S", "SW", "W", "NW"
  };

  int d = deg % 360;
  if (d < 0)
    {
      d += 360;
    }

  return dirs[((d + 22) / 45) & 7];
}

static int fmt_temp(int c10)
{
  if (g_imperial)
    {
      int f10 = (c10 * 9) / 5 + 320;
      return f10 >= 0 ? (f10 + 5) / 10 : (f10 - 5) / 10;
    }

  return c10 >= 0 ? (c10 + 5) / 10 : (c10 - 5) / 10;
}

static void theme_for(int wmo, bool is_day, uint32_t *bg,
                      uint32_t *hero, uint32_t *card, uint32_t *div)
{
  if (wmo >= 95)
    {
      *bg = 0x101420; *hero = 0x1d2336; *card = 0x181f30; *div = 0x3b455e;
    }
  else if (wmo >= 71 && wmo <= 86 && wmo != 80 && wmo != 81 && wmo != 82)
    {
      *bg = 0x142230; *hero = 0x22364a; *card = 0x1c2c3c; *div = 0x456078;
    }
  else if ((wmo >= 51 && wmo <= 67) || (wmo >= 80 && wmo <= 82))
    {
      *bg = 0x0f1a28; *hero = 0x1a2c42; *card = 0x152336; *div = 0x354d69;
    }
  else if (wmo >= 3)
    {
      *bg = 0x151d26; *hero = 0x222e3b; *card = 0x1c2632; *div = 0x3d4d5e;
    }
  else if (is_day)
    {
      *bg = 0x102840; *hero = 0x1a4168; *card = 0x163350; *div = 0x386694;
    }
  else
    {
      *bg = 0x0b1020; *hero = 0x15203c; *card = 0x111930; *div = 0x2d3f66;
    }
}

/* Custom vector weather icon builder using lightweight LVGL primitives */

static lv_obj_t *make_dot(lv_obj_t *p, int x, int y, int w, int h,
                          uint32_t color, int radius)
{
  lv_obj_t *o = lv_obj_create(p);

  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_set_style_pad_all(o, 0, 0);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

static void add_sun(lv_obj_t *box, int cx, int cy, int r, bool rays)
{
  if (rays)
    {
      int len = r + r / 2 + 2;
      int ri = r + 3;
      /* 8 cardinal/diagonal rays via tiny rounded dots or bars */
      make_dot(box, cx - 2, cy - len, 4, len - ri, 0xffd24a, 2);
      make_dot(box, cx - 2, cy + ri, 4, len - ri, 0xffd24a, 2);
      make_dot(box, cx - len, cy - 2, len - ri, 4, 0xffd24a, 2);
      make_dot(box, cx + ri, cy - 2, len - ri, 4, 0xffd24a, 2);
      int d = (ri + len) / 2 * 707 / 1000;
      make_dot(box, cx + d - 2, cy - d - 2, 5, 5, 0xffd24a, LV_RADIUS_CIRCLE);
      make_dot(box, cx - d - 2, cy - d - 2, 5, 5, 0xffd24a, LV_RADIUS_CIRCLE);
      make_dot(box, cx + d - 2, cy + d - 2, 5, 5, 0xffd24a, LV_RADIUS_CIRCLE);
      make_dot(box, cx - d - 2, cy + d - 2, 5, 5, 0xffd24a, LV_RADIUS_CIRCLE);
    }

  lv_obj_t *glow = make_dot(box, cx - r - 3, cy - r - 3,
                            (r + 3) * 2, (r + 3) * 2,
                            0xffb830, LV_RADIUS_CIRCLE);
  lv_obj_set_style_bg_opa(glow, LV_OPA_30, 0);
  make_dot(box, cx - r, cy - r, r * 2, r * 2, 0xffd24a, LV_RADIUS_CIRCLE);
}

static void add_moon(lv_obj_t *box, int cx, int cy, int r, uint32_t bg_hex)
{
  make_dot(box, cx - r, cy - r, r * 2, r * 2, 0xdbe7ff, LV_RADIUS_CIRCLE);
  make_dot(box, cx - r / 3, cy - r - r / 5, r * 2 - 2, r * 2 - 2,
           bg_hex, LV_RADIUS_CIRCLE);
  /* Two tiny stars */
  make_dot(box, cx + r - 1, cy - r - 2, 3, 3, 0xfff4b8, LV_RADIUS_CIRCLE);
  make_dot(box, cx + r + 5, cy - 2, 2, 2, 0xfff4b8, LV_RADIUS_CIRCLE);
}

static void add_cloud(lv_obj_t *box, int x, int y, int w, int h,
                      uint32_t color)
{
  int base_h = h * 55 / 100;
  int r1 = h * 52 / 100;
  int r2 = h * 68 / 100;
  int r3 = h * 46 / 100;

  make_dot(box, x, y + h - base_h, w, base_h, color, base_h / 2);
  make_dot(box, x + w * 12 / 100, y + h - r1 - base_h / 2,
           r1, r1, color, LV_RADIUS_CIRCLE);
  make_dot(box, x + w * 32 / 100, y,
           r2, r2, color, LV_RADIUS_CIRCLE);
  make_dot(box, x + w * 60 / 100, y + h - r3 - base_h * 55 / 100,
           r3, r3, color, LV_RADIUS_CIRCLE);
}

static void draw_wx_icon(lv_obj_t *box, int wmo, bool is_day,
                         bool large, uint32_t bg_hex)
{
  lv_obj_clean(box);

  if (large)
    {
      if (wmo == 0)
        {
          if (is_day)
            {
              add_sun(box, 48, 44, 19, true);
            }
          else
            {
              add_moon(box, 46, 44, 21, bg_hex);
            }
        }
      else if (wmo == 1 || wmo == 2)
        {
          if (is_day)
            {
              add_sun(box, 62, 30, 14, true);
            }
          else
            {
              add_moon(box, 64, 28, 13, bg_hex);
            }

          add_cloud(box, 10, 32, 68, 40, 0xe8eff6);
        }
      else if (wmo == 3)
        {
          add_cloud(box, 22, 18, 58, 34, 0x8ea0b2);
          add_cloud(box, 8, 34, 72, 42, 0xc8d4e0);
        }
      else if (wmo == 45 || wmo == 48)
        {
          add_cloud(box, 12, 14, 68, 36, 0xb6c4d2);
          make_dot(box, 12, 56, 68, 5, 0x8fa4b8, 3);
          make_dot(box, 20, 66, 56, 5, 0x7c92a8, 3);
          make_dot(box, 14, 76, 62, 5, 0x6a8096, 3);
        }
      else if (wmo >= 95)
        {
          add_cloud(box, 10, 12, 74, 42, 0x6f7f94);
          /* Lightning bolt */
          make_dot(box, 44, 52, 12, 5, 0xffe042, 2);
          make_dot(box, 39, 56, 13, 6, 0xffe042, 2);
          make_dot(box, 43, 61, 14, 5, 0xffe042, 2);
          make_dot(box, 38, 66, 10, 7, 0xffe042, 2);
          make_dot(box, 35, 72, 7, 7, 0xffe042, 2);
          /* Side raindrops */
          make_dot(box, 24, 60, 5, 13, 0x4cc2ff, 3);
          make_dot(box, 66, 60, 5, 13, 0x4cc2ff, 3);
        }
      else if (wmo >= 71 && wmo <= 86 && wmo != 80 && wmo != 81 && wmo != 82)
        {
          add_cloud(box, 12, 14, 70, 40, 0xd8e6f4);
          make_dot(box, 24, 60, 7, 7, 0xf2f8ff, LV_RADIUS_CIRCLE);
          make_dot(box, 43, 66, 7, 7, 0xf2f8ff, LV_RADIUS_CIRCLE);
          make_dot(box, 62, 60, 7, 7, 0xf2f8ff, LV_RADIUS_CIRCLE);
          make_dot(box, 34, 74, 6, 6, 0xcce2f6, LV_RADIUS_CIRCLE);
          make_dot(box, 54, 74, 6, 6, 0xcce2f6, LV_RADIUS_CIRCLE);
        }
      else
        {
          /* Rain / drizzle / showers */
          add_cloud(box, 12, 14, 70, 40, 0x9ab0c7);
          make_dot(box, 24, 58, 5, 15, 0x4cc2ff, 3);
          make_dot(box, 44, 62, 5, 17, 0x4cc2ff, 3);
          make_dot(box, 64, 58, 5, 15, 0x4cc2ff, 3);
        }
    }
  else
    {
      /* Compact 42x28 icon for 5-day forecast cards */
      if (wmo == 0)
        {
          add_sun(box, 21, 14, 7, false);
        }
      else if (wmo == 1 || wmo == 2)
        {
          add_sun(box, 27, 9, 5, false);
          add_cloud(box, 6, 9, 26, 15, 0xe2ebf4);
        }
      else if (wmo == 3)
        {
          add_cloud(box, 7, 6, 28, 17, 0xbdcbd8);
        }
      else if (wmo == 45 || wmo == 48)
        {
          add_cloud(box, 7, 3, 28, 14, 0xb0c0d0);
          make_dot(box, 9, 20, 24, 2, 0x8ca2b8, 1);
          make_dot(box, 12, 24, 18, 2, 0x768ca2, 1);
        }
      else if (wmo >= 95)
        {
          add_cloud(box, 7, 2, 28, 15, 0x72849a);
          make_dot(box, 19, 17, 5, 4, 0xffe042, 1);
          make_dot(box, 17, 20, 6, 4, 0xffe042, 1);
          make_dot(box, 15, 23, 4, 4, 0xffe042, 1);
        }
      else if (wmo >= 71 && wmo <= 86 && wmo != 80 && wmo != 81 && wmo != 82)
        {
          add_cloud(box, 7, 2, 28, 15, 0xd8e6f4);
          make_dot(box, 13, 20, 4, 4, 0xf2f8ff, LV_RADIUS_CIRCLE);
          make_dot(box, 21, 22, 4, 4, 0xf2f8ff, LV_RADIUS_CIRCLE);
          make_dot(box, 29, 20, 4, 4, 0xf2f8ff, LV_RADIUS_CIRCLE);
        }
      else
        {
          add_cloud(box, 7, 2, 28, 15, 0x9ab0c7);
          make_dot(box, 13, 19, 3, 7, 0x4cc2ff, 2);
          make_dot(box, 21, 20, 3, 7, 0x4cc2ff, 2);
          make_dot(box, 29, 19, 3, 7, 0x4cc2ff, 2);
        }
    }
}

/* Minimal JSON helpers (no external dependencies) */

static bool json_num_x10(const char *obj, const char *key, int *out)
{
  const char *p = strstr(obj, key);
  if (p == NULL)
    {
      return false;
    }

  p += strlen(key);
  while (*p == ' ' || *p == '\t' || *p == ':')
    {
      p++;
    }

  char *end;
  double v = strtod(p, &end);
  if (end == p)
    {
      return false;
    }

  double s = v * 10.0;
  *out = (int)(s >= 0.0 ? s + 0.5 : s - 0.5);
  return true;
}

static bool json_int(const char *obj, const char *key, int *out)
{
  int x10;
  if (!json_num_x10(obj, key, &x10))
    {
      return false;
    }

  *out = x10 / 10;
  return true;
}

static int json_num_array_x10(const char *obj, const char *key,
                              int *out, int maxn)
{
  const char *p = strstr(obj, key);
  if (p == NULL)
    {
      return 0;
    }

  p = strchr(p + strlen(key), '[');
  if (p == NULL)
    {
      return 0;
    }

  p++;
  int n = 0;
  while (n < maxn && *p && *p != ']')
    {
      while (*p == ' ' || *p == ',' || *p == '\t')
        {
          p++;
        }

      if (*p == ']')
        {
          break;
        }

      char *end;
      double v = strtod(p, &end);
      if (end == p)
        {
          if (strncmp(p, "null", 4) == 0)
            {
              out[n++] = 0;
              p += 4;
              continue;
            }

          break;
        }

      double s = v * 10.0;
      out[n++] = (int)(s >= 0.0 ? s + 0.5 : s - 0.5);
      p = end;
    }

  return n;
}

static int json_str_array(const char *obj, const char *key,
                          char out[][16], int maxn)
{
  const char *p = strstr(obj, key);
  if (p == NULL)
    {
      return 0;
    }

  p = strchr(p + strlen(key), '[');
  if (p == NULL)
    {
      return 0;
    }

  p++;
  int n = 0;
  while (n < maxn && *p && *p != ']')
    {
      const char *q1 = strchr(p, '"');
      const char *br = strchr(p, ']');
      if (q1 == NULL || (br != NULL && br < q1))
        {
          break;
        }

      const char *q2 = strchr(q1 + 1, '"');
      if (q2 == NULL)
        {
          break;
        }

      size_t len = (size_t)(q2 - q1 - 1);
      if (len >= 16)
        {
          len = 15;
        }

      memcpy(out[n], q1 + 1, len);
      out[n][len] = '\0';
      n++;
      p = q2 + 1;
    }

  return n;
}

struct sink_s
{
  char  *buf;
  size_t len;
  size_t cap;
};

static int http_sink(FAR char **buffer, int offset, int datend,
                     FAR int *buflen, FAR void *arg)
{
  struct sink_s *sk = arg;
  int chunk = datend - offset;

  (void)buflen;
  if (chunk <= 0)
    {
      return 0;
    }

  size_t avail = sk->cap - 1 - sk->len;
  if ((size_t)chunk > avail)
    {
      chunk = (int)avail;
    }

  if (chunk > 0)
    {
      memcpy(sk->buf + sk->len, *buffer + offset, (size_t)chunk);
      sk->len += (size_t)chunk;
      sk->buf[sk->len] = '\0';
    }

  return 0;
}

static bool parse_open_meteo(const char *json, struct wx_data_s *d)
{
  const char *cur = strstr(json, "\"current\"");
  if (cur == NULL)
    {
      return false;
    }

  cur = strchr(cur, '{');
  if (cur == NULL)
    {
      return false;
    }

  if (!json_num_x10(cur, "\"temperature_2m\"", &d->temp_c10))
    {
      return false;
    }

  d->feels_c10 = d->temp_c10;
  json_num_x10(cur, "\"apparent_temperature\"", &d->feels_c10);
  d->humidity = 0;
  json_int(cur, "\"relative_humidity_2m\"", &d->humidity);
  d->wmo = 0;
  json_int(cur, "\"weather_code\"", &d->wmo);
  d->wind_kmh10 = 0;
  json_num_x10(cur, "\"wind_speed_10m\"", &d->wind_kmh10);
  d->wind_deg = 0;
  json_int(cur, "\"wind_direction_10m\"", &d->wind_deg);
  d->press_hpa10 = 10130;
  json_num_x10(cur, "\"surface_pressure\"", &d->press_hpa10);
  d->is_day = 1;
  json_int(cur, "\"is_day\"", &d->is_day);

  /* Daily 5-day forecast */

  const char *daily = strstr(json, "\"daily\"");
  if (daily != NULL)
    {
      daily = strchr(daily, '{');
    }

  if (daily != NULL)
    {
      char dates[WX_DAYS][16];
      int wmos[WX_DAYS] = { 0 };
      int tmax[WX_DAYS] = { 0 };
      int tmin[WX_DAYS] = { 0 };
      int pops[WX_DAYS] = { 0 };

      int nd = json_str_array(daily, "\"time\"", dates, WX_DAYS);
      json_num_array_x10(daily, "\"weather_code\"", wmos, WX_DAYS);
      json_num_array_x10(daily, "\"temperature_2m_max\"", tmax, WX_DAYS);
      json_num_array_x10(daily, "\"temperature_2m_min\"", tmin, WX_DAYS);
      json_num_array_x10(daily, "\"precipitation_probability_max\"",
                         pops, WX_DAYS);

      for (int i = 0; i < WX_DAYS; i++)
        {
          if (i < nd)
            {
              ymd_to_wday(dates[i], d->days[i].day);
            }
          else
            {
              strlcpy(d->days[i].day, "---", 4);
            }

          d->days[i].wmo = wmos[i] / 10;
          d->days[i].tmax_c10 = tmax[i];
          d->days[i].tmin_c10 = tmin[i];
          d->days[i].pop = pops[i] / 10;
        }
    }

  d->valid = true;
  return true;
}

struct fetch_arg_s
{
  int    loc_idx;
  double lat;
  double lon;
};

static FAR void *fetch_thread(FAR void *arg)
{
  struct fetch_arg_s fa = *(struct fetch_arg_s *)arg;
  struct webclient_context ctx;
  struct sink_s sk;
  struct wx_data_s parsed;
  char url[416];
  char status[48];
  int ret;

  free(arg);
  ret = netapp_ensure_up();
  if (ret < 0)
    {
      snprintf(status, sizeof(status), "Network failed (%d)", ret);
      pthread_mutex_lock(&g_lock);
      strlcpy(g_status, status, sizeof(g_status));
      g_busy = false;
      pthread_mutex_unlock(&g_lock);
      return NULL;
    }

  snprintf(url, sizeof(url),
           "http://api.open-meteo.com/v1/forecast?"
           "latitude=%.2f&longitude=%.2f&"
           "current=temperature_2m,apparent_temperature,"
           "relative_humidity_2m,weather_code,wind_speed_10m,"
           "wind_direction_10m,surface_pressure,is_day&"
           "daily=weather_code,temperature_2m_max,temperature_2m_min,"
           "precipitation_probability_max&"
           "forecast_days=5&timezone=auto",
           fa.lat, fa.lon);

  memset(&parsed, 0, sizeof(parsed));
  g_http_buf[0] = '\0';
  sk.buf = g_http_buf;
  sk.len = 0;
  sk.cap = sizeof(g_http_buf);

  webclient_set_defaults(&ctx);
  ctx.method = "GET";
  ctx.url = url;
  ctx.buffer = g_http_io;
  ctx.buflen = sizeof(g_http_io);
  ctx.sink_callback = http_sink;
  ctx.sink_callback_arg = &sk;
  ctx.timeout_sec = 12;

  ret = webclient_perform(&ctx);
  if (ret == 0 && ctx.http_status == 200 && sk.len > 0 &&
      parse_open_meteo(g_http_buf, &parsed))
    {
      struct timespec wall;
      clock_gettime(CLOCK_REALTIME, &wall);
      parsed.loc_idx = fa.loc_idx;
      parsed.fetched_mono = mono_s();
      parsed.fetched_wall = wall.tv_sec;
      status[0] = '\0';

      pthread_mutex_lock(&g_lock);
      g_data = parsed;
      g_status[0] = '\0';
      g_gen++;
      g_busy = false;
      pthread_mutex_unlock(&g_lock);

      if (!netapp_time_synced())
        {
          netapp_sync_time_async();
        }

      return NULL;
    }

  if (ret != 0)
    {
      snprintf(status, sizeof(status), "Offline (%d) - check the link", ret);
    }
  else if (ctx.http_status != 200)
    {
      snprintf(status, sizeof(status), "HTTP %d", ctx.http_status);
    }
  else
    {
      snprintf(status, sizeof(status), "Parse err (%u B)", (unsigned)sk.len);
    }

  pthread_mutex_lock(&g_lock);
  strlcpy(g_status, status, sizeof(g_status));
  g_busy = false;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

static time_t g_last_try;                        /* UI thread only */

static void start_fetch(int loc_idx)
{
  pthread_attr_t attr;
  pthread_t th;

  if (loc_idx < 0 || loc_idx >= g_nlocs)
    {
      return;
    }

  if (!netapp_online())
    {
      pthread_mutex_lock(&g_lock);
      if (!g_busy)
        {
          strlcpy(g_status, "No internet link", sizeof(g_status));
        }

      pthread_mutex_unlock(&g_lock);
      return;
    }

  pthread_mutex_lock(&g_lock);
  if (g_busy)
    {
      pthread_mutex_unlock(&g_lock);
      return;
    }

  g_busy = true;
  g_last_try = mono_s();
  strlcpy(g_status, "Fetching...", sizeof(g_status));
  pthread_mutex_unlock(&g_lock);

  struct fetch_arg_s *fa = malloc(sizeof(*fa));
  if (fa == NULL)
    {
      pthread_mutex_lock(&g_lock);
      g_busy = false;
      strlcpy(g_status, "Out of memory", sizeof(g_status));
      pthread_mutex_unlock(&g_lock);
      return;
    }

  fa->loc_idx = loc_idx;
  fa->lat = g_locs[loc_idx].lat;
  fa->lon = g_locs[loc_idx].lon;

  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 8192);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, fetch_thread, fa) != 0)
    {
      free(fa);
      pthread_mutex_lock(&g_lock);
      g_busy = false;
      strlcpy(g_status, "Thread failed", sizeof(g_status));
      pthread_mutex_unlock(&g_lock);
    }

  pthread_attr_destroy(&attr);
}

static void render_ui(bool force)
{
  if (g_ui.scr == NULL)
    {
      return;
    }

  struct wx_data_s d;
  char status[48];
  uint32_t gen;
  bool busy;

  pthread_mutex_lock(&g_lock);
  d = g_data;
  gen = g_gen;
  busy = g_busy;
  strlcpy(status, g_status, sizeof(status));
  pthread_mutex_unlock(&g_lock);

  if (!force && gen == g_ui.shown_gen && g_imperial == g_ui.shown_imp &&
      g_cur_loc == g_ui.shown_loc && busy == g_ui.shown_busy &&
      strcmp(status, g_ui.shown_status) == 0)
    {
      return;
    }

  g_ui.shown_gen = gen;
  g_ui.shown_imp = g_imperial;
  g_ui.shown_loc = g_cur_loc;
  g_ui.shown_busy = busy;
  strlcpy(g_ui.shown_status, status, sizeof(g_ui.shown_status));

  if (g_cur_loc >= 0 && g_cur_loc < g_nlocs)
    {
      lv_label_set_text_fmt(g_ui.city_l, "%s%s",
                            g_locs[g_cur_loc].is_gps ? LV_SYMBOL_GPS " " : "",
                            g_locs[g_cur_loc].name);
    }

  lv_label_set_text(g_ui.unit_l, g_imperial ? "F" : "C");

  uint32_t bg_c;
  uint32_t hero_c;
  uint32_t card_c;
  uint32_t div_c;

  bool have = d.valid && d.loc_idx == g_cur_loc;
  theme_for(have ? d.wmo : 0, have ? (d.is_day != 0) : true,
            &bg_c, &hero_c, &card_c, &div_c);
  lv_obj_set_style_bg_color(g_ui.scr, lv_color_hex(bg_c), 0);
  lv_obj_set_style_bg_color(g_ui.hero, lv_color_hex(hero_c), 0);
  for (int i = 0; i < WX_DAYS; i++)
    {
      lv_obj_set_style_bg_color(g_ui.day_card[i], lv_color_hex(card_c), 0);
    }

  if (!have)
    {
      draw_wx_icon(g_ui.icon_box, 1, true, true, hero_c);
      lv_label_set_text(g_ui.temp_l, "--");
      lv_label_set_text(g_ui.cond_l, busy ? "Loading..." : "No Data");
      lv_label_set_text(g_ui.sub_l, WX("Tap refresh", "Tap refresh to load"));
      lv_label_set_text(g_ui.wind_l, "--");
      lv_label_set_text(g_ui.hum_l, "--%");
      lv_label_set_text(g_ui.pres_l, "--");
      lv_label_set_text(g_ui.upd_l, status);
      for (int i = 0; i < WX_DAYS; i++)
        {
          lv_label_set_text(g_ui.day_name[i], "---");
          lv_obj_clean(g_ui.day_icon[i]);
          lv_label_set_text(g_ui.day_temp[i], "-- / --");
          lv_label_set_text(g_ui.day_pop[i], "");
        }

      return;
    }

  draw_wx_icon(g_ui.icon_box, d.wmo, d.is_day != 0, true, hero_c);

  lv_label_set_text_fmt(g_ui.temp_l, "%d%s", fmt_temp(d.temp_c10),
                        g_imperial ? "F" : "C");
  lv_label_set_text(g_ui.cond_l, wmo_desc(d.wmo, d.is_day != 0));
  lv_label_set_text_fmt(g_ui.sub_l, "Feels %d  H %d  L %d",
                        fmt_temp(d.feels_c10),
                        fmt_temp(d.days[0].tmax_c10),
                        fmt_temp(d.days[0].tmin_c10));

  if (g_imperial)
    {
      int mph = (int)((d.wind_kmh10 * 0.621371) / 10.0 + 0.5);
      int inhg100 = (int)(d.press_hpa10 * 0.2953 + 0.5);
      lv_label_set_text_fmt(g_ui.wind_l, WX("%dmph %s", "%d mph %s"),
                            mph, wind_compass(d.wind_deg));
      lv_label_set_text_fmt(g_ui.pres_l, "%d.%02d inHg",
                            inhg100 / 100, inhg100 % 100);
    }
  else
    {
      int kmh = (d.wind_kmh10 + 5) / 10;
      lv_label_set_text_fmt(g_ui.wind_l, WX("%dkm/h %s", "%d km/h %s"),
                            kmh, wind_compass(d.wind_deg));
      lv_label_set_text_fmt(g_ui.pres_l, "%d hPa",
                            (d.press_hpa10 + 5) / 10);
    }

  lv_label_set_text_fmt(g_ui.hum_l, "%d%%", d.humidity);

  if (status[0] != '\0')
    {
      lv_label_set_text(g_ui.upd_l, status);
    }
  else
    {
      time_t loc = d.fetched_wall + g_utcoff_min * 60;
      struct tm tm;
      gmtime_r(&loc, &tm);
      lv_label_set_text_fmt(g_ui.upd_l, "Updated %02d:%02d",
                            tm.tm_hour, tm.tm_min);
    }

  for (int i = 0; i < WX_DAYS; i++)
    {
      lv_label_set_text(g_ui.day_name[i],
                        i == 0 ? "Today" : d.days[i].day);
      draw_wx_icon(g_ui.day_icon[i], d.days[i].wmo, true, false, card_c);
      lv_label_set_text_fmt(g_ui.day_temp[i], "%d / %d",
                            fmt_temp(d.days[i].tmax_c10),
                            fmt_temp(d.days[i].tmin_c10));
      if (d.days[i].pop > 0)
        {
          lv_label_set_text_fmt(g_ui.day_pop[i], "%d%% rain", d.days[i].pop);
        }
      else
        {
          lv_label_set_text(g_ui.day_pop[i], "Dry");
        }
    }
}

static void prev_cb(lv_event_t *e)
{
  (void)e;
  if (g_nlocs > 1)
    {
      g_cur_loc = (g_cur_loc + g_nlocs - 1) % g_nlocs;
      start_fetch(g_cur_loc);
      render_ui(true);
    }
}

static void next_cb(lv_event_t *e)
{
  (void)e;
  if (g_nlocs > 1)
    {
      g_cur_loc = (g_cur_loc + 1) % g_nlocs;
      start_fetch(g_cur_loc);
      render_ui(true);
    }
}

static void unit_cb(lv_event_t *e)
{
  (void)e;
  g_imperial = !g_imperial;
  render_ui(true);
}

static void refresh_cb(lv_event_t *e)
{
  (void)e;
  start_fetch(g_cur_loc);
  render_ui(true);
}

static void timer_cb(lv_timer_t *t)
{
  bool online = netapp_online();

  (void)t;
  if (online && (!g_was_online || mono_s() - g_last_try >= WX_RETRY_SEC))
    {
      bool busy;
      bool need;

      pthread_mutex_lock(&g_lock);
      busy = g_busy;
      need = !g_data.valid || g_data.loc_idx != g_cur_loc ||
             (mono_s() - g_data.fetched_mono) > WX_CACHE_SEC;
      pthread_mutex_unlock(&g_lock);
      if (need && !busy)
        {
          start_fetch(g_cur_loc);
        }
    }

  g_was_online = online;
  render_ui(false);
}

static void delete_cb(lv_event_t *e)
{
  lv_timer_t *t = lv_event_get_user_data(e);
  if (t != NULL)
    {
      lv_timer_delete(t);
      if (t == g_wx_timer)
        {
          g_wx_timer = NULL;
        }
    }

  if (lv_event_get_target(e) == g_ui.scr)
    {
      memset(&g_ui, 0, sizeof(g_ui));
    }
}

static lv_obj_t *make_btn(lv_obj_t *p, int x, int y, int w, int h,
                          const char *txt, lv_event_cb_t cb,
                          lv_obj_t **lbl_out)
{
  lv_obj_t *b = lv_button_create(p);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x28384a), 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_80, 0);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 0, 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
  lv_obj_set_style_text_font(l, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(l, lv_color_white(), 0);
  lv_label_set_text(l, txt);
  lv_obj_center(l);
  if (lbl_out != NULL)
    {
      *lbl_out = l;
    }

  return b;
}

static lv_obj_t *make_stat(lv_obj_t *p, int y, const char *heading)
{
  lv_obj_t *hl = lv_label_create(p);
  lv_obj_t *vl = lv_label_create(p);

  lv_obj_set_style_text_font(hl, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(hl, lv_color_hex(0x90a8c0), 0);
  lv_obj_set_pos(hl, WX(204, 286), y);
  lv_label_set_text(hl, heading);

  lv_obj_set_style_text_font(vl, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(vl, lv_color_white(), 0);
  lv_obj_set_pos(vl, WX(238, 356), y);
  lv_obj_set_width(vl, WX(72, 100));
  lv_obj_set_style_text_align(vl, LV_TEXT_ALIGN_RIGHT, 0);
  lv_label_set_text(vl, "--");
  return vl;
}

void weather_build(lv_obj_t *scr, bool imperial_default, int utcoff_min)
{
  lv_obj_t *div;
  lv_timer_t *t;

  if (g_wx_timer != NULL)
    {
      lv_timer_delete(g_wx_timer);
      g_wx_timer = NULL;
    }

  memset(&g_ui, 0, sizeof(g_ui));
  g_ui.scr = scr;
  g_was_online = netapp_online();
  g_utcoff_min = utcoff_min;
  if (!g_unit_init)
    {
      g_imperial = imperial_default;
      g_unit_init = true;
    }

  load_locations();

  /* Top bar (y=6..36, stops at x=404 (small: 248) to clear the global Home button) */

  make_btn(scr, WX(4, 8), 6, WX(28, 32), 32, LV_SYMBOL_LEFT, prev_cb, NULL);

  g_ui.city_l = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.city_l, &UI_FONT_20, 0);
  lv_obj_set_style_text_color(g_ui.city_l, lv_color_white(), 0);
  lv_obj_set_pos(g_ui.city_l, WX(34, 44), WX(13, 10));
  lv_obj_set_width(g_ui.city_l, WX(118, 232));
  lv_obj_set_style_text_align(g_ui.city_l, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(g_ui.city_l, LV_LABEL_LONG_DOT);

  make_btn(scr, WX(154, 280), 6, WX(28, 32), 32, LV_SYMBOL_RIGHT, next_cb, NULL);
  make_btn(scr, WX(186, 318), 6, WX(30, 40), 32, g_imperial ? "F" : "C", unit_cb, &g_ui.unit_l);
  make_btn(scr, WX(218, 364), 6, WX(30, 40), 32, LV_SYMBOL_REFRESH, refresh_cb, NULL);

  /* Hero card (x=8..472, y=44..160; small: x=4..316, y=48..142) */

  g_ui.hero = lv_obj_create(scr);
  lv_obj_set_pos(g_ui.hero, WX(4, 8), WX(48, 44));
  lv_obj_set_size(g_ui.hero, WX(312, 464), WX(94, 114));
  lv_obj_set_style_bg_color(g_ui.hero, lv_color_hex(0x1a4168), 0);
  lv_obj_set_style_border_width(g_ui.hero, 0, 0);
  lv_obj_set_style_radius(g_ui.hero, 12, 0);
  lv_obj_set_style_pad_all(g_ui.hero, 0, 0);
  lv_obj_remove_flag(g_ui.hero, LV_OBJ_FLAG_SCROLLABLE);

  g_ui.icon_box = lv_obj_create(g_ui.hero);
  lv_obj_set_pos(g_ui.icon_box, WX(0, 6), WX(3, 12));
  lv_obj_set_size(g_ui.icon_box, 96, 88);
  lv_obj_set_style_bg_opa(g_ui.icon_box, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(g_ui.icon_box, 0, 0);
  lv_obj_set_style_pad_all(g_ui.icon_box, 0, 0);
  lv_obj_remove_flag(g_ui.icon_box, LV_OBJ_FLAG_SCROLLABLE);

  g_ui.temp_l = lv_label_create(g_ui.hero);
  lv_obj_set_style_text_font(g_ui.temp_l, &UI_FONT_48, 0);
  lv_obj_set_style_text_color(g_ui.temp_l, lv_color_white(), 0);
  lv_obj_set_pos(g_ui.temp_l, WX(96, 108), WX(4, 6));
  lv_label_set_text(g_ui.temp_l, "--");

  g_ui.cond_l = lv_label_create(g_ui.hero);
  lv_obj_set_style_text_font(g_ui.cond_l, &UI_FONT_20, 0);
  lv_obj_set_style_text_color(g_ui.cond_l, lv_color_hex(0xdce8f6), 0);
  lv_obj_set_pos(g_ui.cond_l, WX(97, 110), WX(50, 60));
  lv_obj_set_width(g_ui.cond_l, WX(100, 162));
  lv_label_set_long_mode(g_ui.cond_l, LV_LABEL_LONG_DOT);

  g_ui.sub_l = lv_label_create(g_ui.hero);
  lv_obj_set_style_text_font(g_ui.sub_l, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(g_ui.sub_l, lv_color_hex(0x9cb4cc), 0);
  lv_obj_set_pos(g_ui.sub_l, WX(97, 110), WX(72, 88));
  lv_obj_set_width(g_ui.sub_l, WX(100, 162));
  lv_label_set_long_mode(g_ui.sub_l, LV_LABEL_LONG_CLIP);

  div = lv_obj_create(g_ui.hero);
  lv_obj_set_pos(div, WX(199, 276), WX(10, 16));
  lv_obj_set_size(div, 1, WX(74, 82));
  lv_obj_set_style_bg_color(div, lv_color_hex(0x456684), 0);
  lv_obj_set_style_border_width(div, 0, 0);
  lv_obj_set_style_radius(div, 0, 0);

  g_ui.wind_l = make_stat(g_ui.hero, WX(10, 18), WX("WND", "WIND"));
  g_ui.hum_l  = make_stat(g_ui.hero, WX(30, 42), WX("HUM", "HUMID"));
  g_ui.pres_l = make_stat(g_ui.hero, WX(50, 66), WX("BAR", "PRESS"));

  g_ui.upd_l = lv_label_create(g_ui.hero);
  lv_obj_set_style_text_font(g_ui.upd_l, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(g_ui.upd_l, lv_color_hex(0x88b8e6), 0);
  lv_obj_set_pos(g_ui.upd_l, WX(204, 286), WX(72, 88));
  lv_obj_set_width(g_ui.upd_l, WX(104, 170));
  lv_obj_set_style_text_align(g_ui.upd_l, LV_TEXT_ALIGN_RIGHT, 0);
  lv_label_set_long_mode(g_ui.upd_l, LV_LABEL_LONG_DOT);

  /* 5-day forecast strip (y=164..264; small: 146..236) */

  for (int i = 0; i < WX_DAYS; i++)
    {
      lv_obj_t *c = lv_obj_create(scr);
      lv_obj_set_pos(c, WX(4 + i * 63, 8 + i * 94), WX(146, 164));
      lv_obj_set_size(c, WX(60, 88), WX(90, 100));
      lv_obj_set_style_bg_color(c, lv_color_hex(0x163350), 0);
      lv_obj_set_style_border_width(c, 0, 0);
      lv_obj_set_style_radius(c, 10, 0);
      lv_obj_set_style_pad_all(c, 0, 0);
      lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
      g_ui.day_card[i] = c;

      lv_obj_t *dn = lv_label_create(c);
      lv_obj_set_style_text_font(dn, &UI_FONT_14, 0);
      lv_obj_set_style_text_color(dn, lv_color_hex(0xdce8f6), 0);
      lv_obj_align(dn, LV_ALIGN_TOP_MID, 0, WX(3, 6));
      lv_label_set_text(dn, "---");
      g_ui.day_name[i] = dn;

      lv_obj_t *di = lv_obj_create(c);
      lv_obj_set_size(di, 42, 28);
      lv_obj_align(di, LV_ALIGN_TOP_MID, 0, WX(20, 26));
      lv_obj_set_style_bg_opa(di, LV_OPA_TRANSP, 0);
      lv_obj_set_style_border_width(di, 0, 0);
      lv_obj_set_style_pad_all(di, 0, 0);
      lv_obj_remove_flag(di, LV_OBJ_FLAG_SCROLLABLE);
      g_ui.day_icon[i] = di;

      lv_obj_t *dt = lv_label_create(c);
      lv_obj_set_style_text_font(dt, &UI_FONT_14, 0);
      lv_obj_set_style_text_color(dt, lv_color_white(), 0);
      lv_obj_align(dt, LV_ALIGN_TOP_MID, 0, WX(52, 59));
      lv_label_set_text(dt, "-- / --");
      g_ui.day_temp[i] = dt;

      lv_obj_t *dp = lv_label_create(c);
      lv_obj_set_style_text_font(dp, &UI_FONT_14, 0);
      lv_obj_set_style_text_color(dp, lv_color_hex(0x58c8f0), 0);
      lv_obj_align(dp, LV_ALIGN_TOP_MID, 0, WX(69, 78));
      lv_label_set_text(dp, "");
      g_ui.day_pop[i] = dp;
    }

  render_ui(true);

  /* Auto-fetch if cache is empty, different city, or older than 10 minutes */

  if (!g_data.valid || g_data.loc_idx != g_cur_loc ||
      (mono_s() - g_data.fetched_mono) > WX_CACHE_SEC)
    {
      start_fetch(g_cur_loc);
      render_ui(true);
    }

  t = lv_timer_create(timer_cb, 500, NULL);
  g_wx_timer = t;
  lv_obj_add_event_cb(scr, delete_cb, LV_EVENT_DELETE, t);
}

#endif /* CONFIG_NET_SLIP */
