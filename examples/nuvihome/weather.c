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

#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif
#include "netapp.h"
#include "ui_font.h"
#include "weather.h"
#include "wx_common.h"

#define WX_CFG_PATH  "/mnt/media/weather.cfg"

#ifdef CONFIG_ARCH_CHIP_OMAP16XX                 /* 320x240 */
#  define WX(small, large) (small)
#else
#  define WX(small, large) (large)
#endif
#define WX_MAX_LOCS   18
#define WX_SHOW_DAYS  5
#define WX_RETRY_SEC  20     /* after a failed fetch, screen open */
#define WX_CACHE_SEC  600

struct wx_loc_s
{
  char   name[28];
  double lat;
  double lon;
  bool   is_gps;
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
  lv_obj_t *day_card[WX_SHOW_DAYS];
  lv_obj_t *day_name[WX_SHOW_DAYS];
  lv_obj_t *day_icon[WX_SHOW_DAYS];
  lv_obj_t *day_temp[WX_SHOW_DAYS];
  lv_obj_t *day_pop[WX_SHOW_DAYS];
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

struct fetch_arg_s
{
  int    loc_idx;
  double lat;
  double lon;
};

static FAR void *fetch_thread(FAR void *arg)
{
  struct fetch_arg_s fa = *(struct fetch_arg_s *)arg;
  struct wx_data_s parsed;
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

  ret = wx_fetch(fa.lat, fa.lon, &parsed, status, sizeof(status));
  if (ret == 0)
    {
      parsed.loc_idx = fa.loc_idx;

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
  for (int i = 0; i < WX_SHOW_DAYS; i++)
    {
      lv_obj_set_style_bg_color(g_ui.day_card[i], lv_color_hex(card_c), 0);
    }

  if (!have)
    {
      wx_draw_icon(g_ui.icon_box, 1, true, true, hero_c);
      lv_label_set_text(g_ui.temp_l, "--");
      lv_label_set_text(g_ui.cond_l, busy ? "Loading..." : "No Data");
      lv_label_set_text(g_ui.sub_l, WX("Tap refresh", "Tap refresh to load"));
      lv_label_set_text(g_ui.wind_l, "--");
      lv_label_set_text(g_ui.hum_l, "--%");
      lv_label_set_text(g_ui.pres_l, "--");
      lv_label_set_text(g_ui.upd_l, status);
      for (int i = 0; i < WX_SHOW_DAYS; i++)
        {
          lv_label_set_text(g_ui.day_name[i], "---");
          lv_obj_clean(g_ui.day_icon[i]);
          lv_label_set_text(g_ui.day_temp[i], "-- / --");
          lv_label_set_text(g_ui.day_pop[i], "");
        }

      return;
    }

  wx_draw_icon(g_ui.icon_box, d.wmo, d.is_day != 0, true, hero_c);

  lv_label_set_text_fmt(g_ui.temp_l, "%d%s", fmt_temp(d.temp_c10),
                        g_imperial ? "F" : "C");
  lv_label_set_text(g_ui.cond_l, wx_desc(d.wmo, d.is_day != 0));
  lv_label_set_text_fmt(g_ui.sub_l, "Feels %d  H %d  L %d",
                        fmt_temp(d.feels_c10),
                        fmt_temp(d.days[0].tmax_c10),
                        fmt_temp(d.days[0].tmin_c10));

  if (g_imperial)
    {
      int mph = (int)((d.wind_kmh10 * 0.621371) / 10.0 + 0.5);
      int inhg100 = (int)(d.press_hpa10 * 0.2953 + 0.5);
      lv_label_set_text_fmt(g_ui.wind_l, WX("%dmph %s", "%d mph %s"),
                            mph, wx_compass(d.wind_deg));
      lv_label_set_text_fmt(g_ui.pres_l, "%d.%02d inHg",
                            inhg100 / 100, inhg100 % 100);
    }
  else
    {
      int kmh = (d.wind_kmh10 + 5) / 10;
      lv_label_set_text_fmt(g_ui.wind_l, WX("%dkm/h %s", "%d km/h %s"),
                            kmh, wx_compass(d.wind_deg));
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

  for (int i = 0; i < WX_SHOW_DAYS; i++)
    {
      lv_label_set_text(g_ui.day_name[i],
                        i == 0 ? "Today" : d.days[i].day);
      wx_draw_icon(g_ui.day_icon[i], d.days[i].wmo, true, false, card_c);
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

  for (int i = 0; i < WX_SHOW_DAYS; i++)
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
