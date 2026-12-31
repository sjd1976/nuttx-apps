/****************************************************************************
 * apps/examples/nuvihome/wx_common.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Weather data (Open-Meteo) and icons, shared by the Weather and Tides apps.
 ****************************************************************************/

#include <nuttx/config.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netutils/webclient.h>

#include "wx_common.h"

static pthread_mutex_t g_http_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_http_buf[3072];
static char g_http_io[768];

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

const char *wx_desc(int wmo, bool is_day)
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

const char *wx_compass(int deg)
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

void wx_draw_icon(lv_obj_t *box, int wmo, bool is_day, bool large,
                  uint32_t bg_hex)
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
      /* Compact 42x28 icon for forecast rows and cards */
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
  d->gust_kmh10 = 0;
  json_num_x10(cur, "\"wind_gusts_10m\"", &d->gust_kmh10);
  d->wind_deg = 0;
  json_int(cur, "\"wind_direction_10m\"", &d->wind_deg);
  d->press_hpa10 = 10130;
  json_num_x10(cur, "\"surface_pressure\"", &d->press_hpa10);
  d->is_day = 1;
  json_int(cur, "\"is_day\"", &d->is_day);

  /* Daily forecast */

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
      int uvs[WX_DAYS] = { 0 };

      int nd = json_str_array(daily, "\"time\"", dates, WX_DAYS);
      json_num_array_x10(daily, "\"weather_code\"", wmos, WX_DAYS);
      json_num_array_x10(daily, "\"temperature_2m_max\"", tmax, WX_DAYS);
      json_num_array_x10(daily, "\"temperature_2m_min\"", tmin, WX_DAYS);
      json_num_array_x10(daily, "\"precipitation_probability_max\"",
                         pops, WX_DAYS);
      json_num_array_x10(daily, "\"uv_index_max\"", uvs, WX_DAYS);

      for (int i = 0; i < WX_DAYS; i++)
        {
          if (i < nd)
            {
              ymd_to_wday(dates[i], d->days[i].day);
              strlcpy(d->days[i].date, dates[i], sizeof(d->days[i].date));
            }
          else
            {
              strlcpy(d->days[i].day, "---", 4);
            }

          d->days[i].wmo = wmos[i] / 10;
          d->days[i].tmax_c10 = tmax[i];
          d->days[i].tmin_c10 = tmin[i];
          d->days[i].pop = pops[i] / 10;
          d->days[i].uv_x10 = uvs[i];
        }
    }

  d->valid = true;
  return true;
}

int wx_fetch(double lat, double lon, struct wx_data_s *d,
             char *status, size_t statussz)
{
  struct webclient_context ctx;
  struct sink_s sk;
  struct timespec ts;
  char url[416];
  int ret;

  /* The path must stay below WEBCLIENT_MAXFILENAME (384) */

  snprintf(url, sizeof(url),
           "http://api.open-meteo.com/v1/forecast?"
           "latitude=%.2f&longitude=%.2f&"
           "current=temperature_2m,apparent_temperature,"
           "relative_humidity_2m,weather_code,wind_speed_10m,"
           "wind_direction_10m,wind_gusts_10m,surface_pressure,is_day&"
           "daily=weather_code,temperature_2m_max,temperature_2m_min,"
           "precipitation_probability_max,uv_index_max&"
           "forecast_days=7&timezone=auto",
           lat, lon);

  memset(d, 0, sizeof(*d));
  pthread_mutex_lock(&g_http_lock);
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
  if (ret != 0)
    {
      snprintf(status, statussz, "Offline (%d) - check the link", ret);
      ret = ret < 0 ? ret : -1;
    }
  else if (ctx.http_status != 200)
    {
      snprintf(status, statussz, "HTTP %d", ctx.http_status);
      ret = -1;
    }
  else if (sk.len == 0 || !parse_open_meteo(g_http_buf, d))
    {
      snprintf(status, statussz, "Parse err (%u B)", (unsigned)sk.len);
      ret = -1;
    }
  else
    {
      clock_gettime(CLOCK_MONOTONIC, &ts);
      d->fetched_mono = ts.tv_sec;
      d->fetched_wall = time(NULL);
      status[0] = '\0';
    }

  pthread_mutex_unlock(&g_http_lock);
  return ret;
}
