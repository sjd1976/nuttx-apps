/****************************************************************************
 * apps/examples/nuvihome/home.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Home screen
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "powertest.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif
#ifdef CONFIG_NET_SLIP
#  include "netapp.h"
#endif

bool g_clock_from_gps;                  /* clock set from GPS this boot */
static lv_obj_t *g_bat;

/* Home dashboard: clock, date and the GPS state on the left, GPS / Apps /
 * Settings on the right.  home_tick() also sets the clock from GPS time
 * (the RTC loses the time without a battery) and switches the screen off
 * after the idle time from the settings.
 */

static struct
{
  lv_obj_t *card;
  lv_obj_t *time;
  lv_obj_t *date;
  lv_obj_t *dot;
  lv_obj_t *stat;
  lv_obj_t *pos;
  lv_obj_t *info;
} g_d;

#ifdef CONFIG_EXAMPLES_NUVIGPS
static struct gnav g_dsnap;

/* Set the system clock (and with it the RTC) from GPS time once the
 * receiver's time of week advances in step with our own clock.
 */

static void gps_clock_sync(const struct gnav *n)
{
  static double last_gt;
  static double last_mono;
  struct timespec mono;
  struct timespec ts;
  double gt;
  double mt;

  if (gps_phase() != GPS_PHASE_RUN || gps_simulating() || n->week < 0 ||
      n->tow <= 0)
    {
      last_gt = 0;
      return;
    }

  /* tow = transmit time of the last epoch; ~75 ms travel time */

  gt = 315964800.0 + n->week * 604800.0 + n->tow - 18.0 + 0.075;
  clock_gettime(CLOCK_MONOTONIC, &mono);
  mt = mono.tv_sec + mono.tv_nsec / 1e9;

  bool steady = last_gt > 0 && fabs((gt - last_gt) - (mt - last_mono)) < 1.5;

  last_gt = gt;
  last_mono = mt;

  if (!steady || gt < 1735689600.0 || gt > 2208988800.0)  /* 2025..2040 */
    {
      return;
    }

  clock_gettime(CLOCK_REALTIME, &ts);
  if (fabs(gt - (ts.tv_sec + ts.tv_nsec / 1e9)) < 2.0)
    {
      g_clock_from_gps = true;
      return;
    }

  ts.tv_sec = (time_t)gt;
  ts.tv_nsec = (long)((gt - (double)ts.tv_sec) * 1e9);
  if (clock_settime(CLOCK_REALTIME, &ts) == 0)
    {
      g_clock_from_gps = true;
      printf("home: clock set from GPS\n");
    }
}

static void dash_gps(void)
{
  const struct gnav *n = &g_dsnap;
  const struct gnav_fix *f = &n->last_good;
  int ph = gps_phase();
  uint32_t dot = 0x4a5868;
  int tracked = 0;

  if (g_indoor && ph == GPS_PHASE_OFF)
    {
      lv_obj_set_style_bg_color(g_d.dot, lv_color_hex(dot), 0);
      lv_label_set_text(g_d.stat, "Indoor mode");
      lv_label_set_text(g_d.pos, "GPS is off");
      lv_label_set_text(g_d.info, SCR_SMALL ? "Tap to change" :
                        "Tap here for GPS settings.");
      return;
    }

  if (ph != GPS_PHASE_RUN)
    {
      lv_obj_set_style_bg_color(g_d.dot, lv_color_hex(ph == GPS_PHASE_ERROR ?
                                0xe04040 : 0xe0b020), 0);
      lv_label_set_text(g_d.stat, ph == GPS_PHASE_ERROR ?
                        "GPS receiver did not start" :
                        ph == GPS_PHASE_OFF ? "GPS off" : "Starting GPS...");
      lv_label_set_text(g_d.pos, "");
      lv_label_set_text(g_d.info, "");
      return;
    }

  gps_snapshot(&g_dsnap);
  gps_clock_sync(n);
  for (int i = 0; i < GNAV_NSAT; i++)
    {
      tracked += n->sat[i].tracked != 0;
    }

  const char *sim = gps_simulating() ? "Simulated" : "";
  const char *sep = sim[0] ? ", " : "";

  if (f->valid)
    {
      double alt = g_imperial ? f->alt * 3.28084 : f->alt;
      double acc = g_imperial ? f->hdop * 6.0 * 3.28084 : f->hdop * 6.0;
      const char *u = g_imperial ? "ft" : "m";

      lv_label_set_text_fmt(g_d.pos, "%.5f\xc2\xb0 %c\n%.5f\xc2\xb0 %c",
                            fabs(f->lat), f->lat >= 0 ? 'N' : 'S',
                            fabs(f->lon), f->lon >= 0 ? 'E' : 'W');
      if (n->fix.valid)
        {
          dot = 0x30c060;
          lv_label_set_text_fmt(g_d.stat, SCR_SMALL ? "Fix, %d satellites" :
                                "Position fix, %d satellites",
                                f->nsv);
          lv_label_set_text_fmt(g_d.info, SCR_SMALL ? "%s%s%s %.0f %s, ~%.0f %s" :
                                "%s%s%s %.0f %s, accuracy %.0f %s",
                                SCR_SMALL ? "" : sim, SCR_SMALL ? "" : sep,
                                SCR_SMALL ? "Alt." : sim[0] ? "altitude" :
                                "Altitude",
                                alt, u, acc, u);
        }
      else
        {
          int ago = (int)(n->tow - f->tow);

          dot = 0xe0b020;
          lv_label_set_text_fmt(g_d.stat, SCR_SMALL ? "Fix lost (%d)" :
                                "Fix lost, %d satellites",
                                tracked);
          if (ago < 0)
            {
              ago += 604800;
            }

          if (ago < 120)
            {
              lv_label_set_text_fmt(g_d.info, SCR_SMALL ? "%.0s%.0s%.0s"
                                    "Last fix %d s ago" :
                                    "%s%s%s, %d s ago", sim, sep,
                                    sim[0] ? "last position" :
                                    "Last position", ago);
            }
          else
            {
              lv_label_set_text_fmt(g_d.info, SCR_SMALL ? "%.0s%.0s%.0s"
                                    "Last fix %d min ago" :
                                    "%s%s%s, %d min ago", sim,
                                    sep, sim[0] ? "last position" :
                                    "Last position", ago / 60);
            }
        }
    }
  else
    {
      dot = tracked > 0 ? 0xe0b020 : 0x4a5868;
      lv_label_set_text_fmt(g_d.stat, SCR_SMALL ? "Searching (%d%s)" :
                            "Searching, %d satellite%s", tracked,
                            tracked == 1 || SCR_SMALL ? "" : "s");
      lv_label_set_text(g_d.pos, "No position yet");
      lv_label_set_text(g_d.info, sim[0] ? SCR_SMALL ? "Simulated" :
                                  "Simulated satellites (Indoor mode)" :
                                  SCR_SMALL ? "Needs open sky" :
                                  "Needs a clear view of the sky.");
    }

  lv_obj_set_style_bg_color(g_d.dot, lv_color_hex(dot), 0);
}
#endif

static void dash_clock(void)
{
  static const char * const wd[] =
  {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
  };

  static const char * const mo[] =
  {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct",
    "Nov", "Dec"
  };

  time_t now = time(NULL);

  if (now > 1700000000)                  /* clock set (after 2023) */
    {
      struct tm tm;
      int off = utcoff_at(now);
      time_t loc = now + off * 60;
      int m = off < 0 ? -off : off;

      gmtime_r(&loc, &tm);
      lv_label_set_text_fmt(g_d.time, "%02d:%02d", tm.tm_hour, tm.tm_min);
      if (m % 60)
        {
          lv_label_set_text_fmt(g_d.date, "%s, %s %d    UTC%c%d:%02d",
                                wd[tm.tm_wday], mo[tm.tm_mon], tm.tm_mday,
                                off < 0 ? '-' : '+', m / 60,
                                m % 60);
        }
      else
        {
          lv_label_set_text_fmt(g_d.date, "%s, %s %d    UTC%c%d",
                                wd[tm.tm_wday], mo[tm.tm_mon], tm.tm_mday,
                                off < 0 ? '-' : '+', m / 60);
        }
    }
  else
    {
      lv_label_set_text(g_d.time, "--:--");
      lv_label_set_text(g_d.date, "Waiting for GPS time");
    }
}

static void home_tick(lv_timer_t *t)
{
  static int n;
  int pct;
  int ext;
  int mv;
  unsigned long p;
  unsigned long l;

  if ((n++ % 30) == 0)
    {
      utcoff_load();
    }

  if ((n % 60) == 30)                   /* keep the learned capacity */
    {
      char line[440] = { 0 };
      int pfd = open("/dev/power", O_RDONLY);

      if (pfd >= 0)
        {
          read(pfd, line, sizeof(line) - 1);
          close(pfd);

          char *c = strstr(line, "cap_mah=");
          int cap = c ? atoi(c + 8) : 0;

          if (cap >= 300 && cap <= 900 &&
              (cap > g_bat_cap + 4 || cap < g_bat_cap - 4))
            {
              g_bat_cap = cap;
              settings_save();
            }
        }
    }

#ifdef CONFIG_EXAMPLES_NUVIGPS
  dash_gps();
#endif
#ifdef CONFIG_NET_SLIP
  {
    static enum netapp_link_e was_link;
    static int link_delay = -1;
    enum netapp_link_e link = netapp_link();

    if (link != was_link)
      {
        link_delay = link != NETAPP_NONE ? 2 : -1;
      }
    else if (link_delay > 0 && --link_delay == 0)
      {
        netapp_ensure_up();
        link_delay = -1;
      }

    was_link = link;
  }
#endif
  dash_clock();

  if (power_read(&pct, &ext, &p, &l, &mv))
    {
      if (mv < 2000 || pct < 0)          /* no battery, or not known */
        {
          lv_label_set_text(g_bat, ext ? LV_SYMBOL_USB " USB" : "");
          lv_obj_set_style_text_color(g_bat, lv_color_hex(0xa0a8b0), 0);
        }
      else
        {
          const char *sym = pct > 85 ? LV_SYMBOL_BATTERY_FULL :
                            pct > 60 ? LV_SYMBOL_BATTERY_3 :
                            pct > 35 ? LV_SYMBOL_BATTERY_2 :
                            pct > 12 ? LV_SYMBOL_BATTERY_1 :
                                       LV_SYMBOL_BATTERY_EMPTY;

          lv_label_set_text_fmt(g_bat, "%s%s %d%%",
                                ext ? LV_SYMBOL_CHARGE " " : "", sym, pct);
          lv_obj_set_style_text_color(g_bat, pct <= 12 && !ext ?
                                      lv_color_hex(0xff5050) :
                                      lv_color_hex(0xa0a8b0), 0);
        }
    }

  /* Screen off after the idle time (not during an update / playback) */

  if (g_screenoff_min > 0 && g_blank == NULL && g_offscr == NULL &&
      !g_fwu_busy && !g_playing && !powertest_active() &&
      lv_display_get_inactive_time(NULL) >
      (uint32_t)g_screenoff_min * 60000)
    {
      printf("home: screen off (idle %d min)\n", g_screenoff_min);
      screen_off();
    }

#if defined(CONFIG_EXAMPLES_NUVIGPS) && CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0
  /* Long dark (parked, in a pocket): stop the receiver; screen_on() restarts it */

  if (g_blank != NULL && g_offscr == NULL && !g_gps_idle_off &&
#ifdef BATTERY_BY_GPS
      !gps_measuring() &&
#endif
      !gps_stopped() && !powertest_active() &&
      lv_tick_elaps(g_blank_ms) >
      (uint32_t)CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN * 60000)
    {
      printf("home: screen dark %d min, GPS off\n",
             CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN);
      gps_stop();
      g_gps_idle_off = true;
    }
#endif
}

static void dash_card_cb(lv_event_t *e)
{
  snd_click();
  if (g_indoor && !g_gpssim)
    {
      open_settings_page(SET_GPS);
      return;
    }

#ifdef CONFIG_EXAMPLES_NUVIGPS
  open_gps();
#endif
}

static const struct tile_s g_home_tiles[] =
{
#ifdef CONFIG_EXAMPLES_NUVIGPS
  { LV_SYMBOL_GPS,       "GPS",         0x2a9a5e, open_gps },
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
  { LV_SYMBOL_CALL,      "Phone",       0x8e44ad, open_phone },
#endif
  { LV_SYMBOL_LIST,      "Apps",        0x3a72d0, open_apps },
  { LV_SYMBOL_SETTINGS,  "Settings",    0x56606c, open_settings },
};

void build_home(void)
{
  const int cw = SCR_W >= 480 ? 306 : 186;  /* card width */
  const int rx = 8 + cw + 8;                /* right column */
  const int rw = SCR_W - rx - 8;

  g_home = lv_screen_active();
  lv_obj_remove_flag(g_home, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(g_home, lv_color_hex(0x0e1114), 0);

  /* Left: clock + GPS card */

  g_d.card = lv_obj_create(g_home);
  lv_obj_set_pos(g_d.card, 8, 8);
  lv_obj_set_size(g_d.card, cw, SCR_H - 16);
  lv_obj_set_style_radius(g_d.card, 14, 0);
  lv_obj_set_style_border_width(g_d.card, 0, 0);
  lv_obj_set_style_pad_all(g_d.card, 0, 0);
  lv_obj_set_style_bg_color(g_d.card, lv_color_hex(0x1a2027), 0);
  lv_obj_set_style_bg_color(g_d.card, lv_color_hex(0x222a33),
                            LV_STATE_PRESSED);
  lv_obj_remove_flag(g_d.card, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(g_d.card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_d.card, dash_card_cb, LV_EVENT_CLICKED, NULL);

  g_d.time = lv_label_create(g_d.card);
  lv_obj_set_style_text_font(g_d.time, &UI_FONT_48, 0);
  lv_obj_set_style_text_color(g_d.time, lv_color_white(), 0);
  lv_obj_set_pos(g_d.time, 16, 6);

  g_d.date = lv_label_create(g_d.card);
  lv_obj_set_style_text_font(g_d.date, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_d.date, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_pos(g_d.date, 18, 64);

  lv_obj_t *line = lv_obj_create(g_d.card);
  lv_obj_remove_style_all(line);
  lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(line, lv_color_hex(0x2c343d), 0);
  lv_obj_set_pos(line, 16, 96);
  lv_obj_set_size(line, cw - 32, 2);

  g_d.dot = lv_obj_create(g_d.card);
  lv_obj_remove_style_all(g_d.dot);
  lv_obj_set_style_bg_opa(g_d.dot, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(g_d.dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(g_d.dot, lv_color_hex(0x4a5868), 0);
  lv_obj_set_pos(g_d.dot, 18, 115);
  lv_obj_set_size(g_d.dot, 12, 12);

  g_d.stat = lv_label_create(g_d.card);
  lv_obj_set_style_text_font(g_d.stat, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_d.stat, lv_color_hex(0xd0d8e0), 0);
  lv_obj_set_pos(g_d.stat, 38, 111);
#ifdef CONFIG_EXAMPLES_NUVIGPS
  lv_label_set_text(g_d.stat, "");
#else
  lv_label_set_text(g_d.stat, "No GPS yet");
#endif

  g_d.pos = lv_label_create(g_d.card);
  lv_obj_set_style_text_font(g_d.pos, SCR_SMALL ? &UI_FONT_20 :
                             &UI_FONT_24, 0);
  lv_obj_set_style_text_color(g_d.pos, lv_color_white(), 0);
  lv_obj_set_pos(g_d.pos, 16, 140);
  lv_label_set_text(g_d.pos, "");

  g_d.info = lv_label_create(g_d.card);
  lv_obj_set_style_text_font(g_d.info, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_d.info, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_pos(g_d.info, 18, SCR_SMALL ? 200 : 214);
  lv_obj_set_width(g_d.info, cw - 32);
  lv_label_set_long_mode(g_d.info, LV_LABEL_LONG_DOT);
  lv_label_set_text(g_d.info, "");

  /* Right: power state + power button, then the three big buttons */

  g_bat = lv_label_create(g_home);
  lv_obj_set_style_text_font(g_bat, SCR_SMALL ? &UI_FONT_14 :
                             &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_bat, lv_color_hex(0xa0a8b0), 0);
  lv_obj_set_pos(g_bat, SCR_SMALL ? rx : rx + 4, 15);
  lv_label_set_text(g_bat, "");

  lv_obj_t *pwr = lv_button_create(g_home);
  lv_obj_set_size(pwr, SCR_SMALL ? 36 : 48, 34);
  lv_obj_set_pos(pwr, SCR_W - 8 - (SCR_SMALL ? 36 : 48), 8);
  lv_obj_set_style_bg_color(pwr, lv_color_hex(0x7a2a2a), 0);
  lv_obj_set_style_shadow_width(pwr, 0, 0);
  lv_obj_set_style_radius(pwr, 10, 0);
  lv_obj_set_ext_click_area(pwr, 6);
  lv_obj_add_event_cb(pwr, power_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *pl = lv_label_create(pwr);
  lv_label_set_text(pl, LV_SYMBOL_POWER);
  lv_obj_center(pl);

  const int nt = sizeof(g_home_tiles) / sizeof(g_home_tiles[0]);
  const int ty = 50;
  const int gap = 8;
  const int th = (SCR_H - 8 - ty - (nt - 1) * gap) / nt;

  for (int i = 0; i < nt; i++)
    {
      tile_button(g_home, &g_home_tiles[i], rx, ty + i * (th + gap), rw, th,
                  SCR_SMALL && th > 70);
    }

  home_tick(lv_timer_create(home_tick, 1000, NULL));
  lv_timer_create(powerkey_tick, 100, NULL);

  /* "Coming soon" toast */

  g_toast = lv_label_create(lv_layer_top());
  lv_label_set_text(g_toast, "Coming soon");
  lv_obj_set_style_bg_opa(g_toast, LV_OPA_80, 0);
  lv_obj_set_style_bg_color(g_toast, lv_color_black(), 0);
  lv_obj_set_style_text_color(g_toast, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_toast, &UI_FONT_20, 0);
  lv_obj_set_style_pad_all(g_toast, 12, 0);
  lv_obj_set_style_radius(g_toast, 8, 0);
  lv_obj_center(g_toast);
  lv_obj_add_flag(g_toast, LV_OBJ_FLAG_HIDDEN);

  /* Home button on the top layer, shown only inside apps */

  g_homebtn = lv_button_create(lv_layer_top());
  lv_obj_set_size(g_homebtn, 64, 40);
  lv_obj_align(g_homebtn, LV_ALIGN_TOP_RIGHT, -4, 0);
  lv_obj_set_style_bg_opa(g_homebtn, LV_OPA_70, 0);
  lv_obj_set_style_bg_color(g_homebtn, lv_color_hex(0x303840), 0);
  lv_obj_set_ext_click_area(g_homebtn, 8);
  lv_obj_add_event_cb(g_homebtn, go_home_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *hl = lv_label_create(g_homebtn);
  lv_obj_set_style_text_font(hl, &UI_FONT_24, 0);
  lv_label_set_text(hl, LV_SYMBOL_HOME);
  lv_obj_center(hl);
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);
}
