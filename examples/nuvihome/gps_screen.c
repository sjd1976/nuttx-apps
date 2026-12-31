/****************************************************************************
 * apps/examples/nuvihome/gps_screen.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: GPS: receiver on/off/simulated as the settings say, and the GPS
 * screen (signal bars, sky plot, globe, position).
 ****************************************************************************/

#include <nuttx/config.h>

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "globe.h"
#  include "nuvigps.h"
#endif

/****************************************************************************
 * GPS mode from the settings: receiver (default), simulator (Indoor mode +
 * simulated satellites) or off (Indoor mode).  A running task is stopped
 * first; the new one starts once the old one is gone.
 ****************************************************************************/

#ifdef CONFIG_EXAMPLES_NUVIGPS
static lv_timer_t *g_gps_pending;

static void gps_start_wanted(void)
{
  if (!g_indoor)
    {
      gps_start(NULL);
    }
  else if (g_gpssim)
    {
      gps_sim(51.4769, -0.0005, 46.0);         /* Greenwich observatory */
    }
}

static void gps_pending_cb(lv_timer_t *t)
{
  if (!gps_stopped())
    {
      return;                                  /* still shutting down */
    }

  lv_timer_delete(t);
  g_gps_pending = NULL;
  gps_start_wanted();
}

void gps_apply(void)
{
  bool want_run = !g_indoor || g_gpssim;
  bool want_sim = g_indoor && g_gpssim;

  if (!gps_stopped() && want_run && (gps_simulating() != 0) == want_sim &&
#ifdef BATTERY_BY_GPS
      !gps_measuring() &&
#endif
      gps_phase() != GPS_PHASE_ERROR)
    {
      return;                                  /* already as wanted */
    }

  gps_stop();
  if (want_run && g_gps_pending == NULL)
    {
      g_gps_pending = lv_timer_create(gps_pending_cb, 100, NULL);
    }
}
#else
void gps_apply(void)
{
}
#endif

/****************************************************************************
 * GPS (apps/examples/nuvigps service): signal bars, sky plot, position
 ****************************************************************************/

#ifdef CONFIG_EXAMPLES_NUVIGPS

#define GPS_TOP     (SCR_SMALL ? 60 : 66)                   /* content starts below the status */
#define GPS_NBAR    12
#define SKY_CX      (SCR_SMALL ? 88 : 116)
#define SKY_CY      (SCR_SMALL ? 149 : 168)
#define SKY_R       (SCR_SMALL ? 72 : 84)
#define SKY_TX      (SCR_SMALL ? 178 : 252)  /* legend */
#define SIG_X(i)    (SCR_SMALL ? 9 + 26 * (i) : 14 + 38 * (i))
#define SIG_W       (SCR_SMALL ? 22 : 30)
#define SIG_Y       (SCR_SMALL ? 214 : 246)  /* bottom of the bars */
#define SIG_H       (SCR_SMALL ? 120 : 150)  /* 50 dB-Hz */

static struct gnav g_gsnap;

static struct
{
  lv_obj_t *status;
  lv_obj_t *tab[5];
  lv_obj_t *view[5];
  lv_obj_t *zcanvas, *zcard, *zline1, *zline2, *zwait;
  struct globe_view zv;
  struct globe_out zo;
  uint32_t zt0;
  float zlon0, ztilt0;
  bool zstarted;
  bool tour;
  int tour_i;
  uint32_t tour_t0, tour_grace;
  lv_obj_t *tourbadge;
  lv_obj_t *canvas;
  lv_obj_t *globelbl[GNAV_NSAT];
  lv_obj_t *globeinfo;
  struct globe_view gv;
  struct globe_out go;
  bool spin;
  bool dragged;
  int lastx, lasty;
  uint32_t frames, render_us;
  struct globe_view drawn;                /* what the canvas shows now */
  double drawn_tow;
  uint32_t drawn_epochs;
  lv_obj_t *bar[GPS_NBAR], *barprn[GPS_NBAR], *barval[GPS_NBAR];
  lv_obj_t *bar_hint;
  lv_obj_t *info;                         /* backend status (nuvi 1390) */
  lv_obj_t *dot[GNAV_NSAT], *dotlbl[GNAV_NSAT];
  lv_obj_t *skyinfo;
  lv_obj_t *posbig, *posinfo;
  int cur;
} g_gu;

static const char *gps_phase_text(int ph)
{
  switch (ph)
    {
      case GPS_PHASE_BOOT:  return "Starting the GPS receiver...";
      case GPS_PHASE_DSP:   return "Loading the GPS receiver firmware...";
      case GPS_PHASE_SETUP: return "Setting up the GPS receiver...";
      case GPS_PHASE_ERROR: return "GPS receiver did not start (see console)";
      default:              return g_indoor ?
                                   "Indoor mode: GPS off (Settings, GPS & time)" :
                                   "GPS off";
    }
}

static lv_obj_t *gps_box(lv_obj_t *parent, int x, int y, int w, int h,
                         uint32_t color)
{
  lv_obj_t *o = lv_obj_create(parent);

  lv_obj_remove_style_all(o);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
  return o;
}

static lv_obj_t *gps_label(lv_obj_t *parent, const lv_font_t *font,
                           uint32_t color)
{
  lv_obj_t *l = lv_label_create(parent);

  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  return l;
}

static uint32_t gps_satcolor(const struct gnav_sat *s)
{
  if (s->used)
    {
      return 0x30c060;                   /* in the fix */
    }

  if (s->tracked)
    {
      return 0xe0b020;                   /* locked, no orbit yet */
    }

  return 0x4a5868;                       /* searching */
}

static void zoom_start(void);

static void gps_update_view(const struct gnav *n);

static void gps_show(int v)
{
  if (v == 1)
    {
      zoom_start();
    }

  for (int i = 0; i < 5; i++)
    {
      if (i == v)
        {
          lv_obj_remove_flag(g_gu.view[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_add_state(g_gu.tab[i], LV_STATE_CHECKED);
        }
      else
        {
          lv_obj_add_flag(g_gu.view[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_remove_state(g_gu.tab[i], LV_STATE_CHECKED);
        }
    }

  g_gu.cur = v;
  g_gu.drawn.r = 0;                      /* the globe and zoom share a buffer */
  gps_update_view(&g_gsnap);
}

static void tour_stop(void);

static void gps_tab_cb(lv_event_t *e)
{
  snd_click();
  tour_stop();
  gps_show((int)(intptr_t)lv_event_get_user_data(e));
}

static void gps_update_bars(const struct gnav *n)
{
  int idx[GNAV_NSAT], m = 0;

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];
      if (s->ch != 0 && s->seen_epoch + 3 >= n->epochs)
        {
          idx[m++] = p;
        }
    }

  for (int i = 1; i < m; i++)            /* strongest first */
    {
      for (int j = i; j > 0 && n->sat[idx[j]].cn0 > n->sat[idx[j - 1]].cn0; j--)
        {
          int t = idx[j];
          idx[j] = idx[j - 1];
          idx[j - 1] = t;
        }
    }

  for (int i = 0; i < GPS_NBAR; i++)
    {
      if (i < m)
        {
          const struct gnav_sat *s = &n->sat[idx[i]];
          int h = s->cn0 * SIG_H / 50;

          if (h > SIG_H)
            {
              h = SIG_H;
            }

          if (h < 3)
            {
              h = 3;
            }

          lv_obj_set_pos(g_gu.bar[i], SIG_X(i), SIG_Y - h);
          lv_obj_set_height(g_gu.bar[i], h);
          lv_obj_set_style_bg_color(g_gu.bar[i],
                                    lv_color_hex(gps_satcolor(s)), 0);
          lv_label_set_text_fmt(g_gu.barprn[i], "%d", idx[i]);
          lv_label_set_text_fmt(g_gu.barval[i], "%d", s->cn0);
          lv_obj_align_to(g_gu.barval[i], g_gu.bar[i], LV_ALIGN_OUT_TOP_MID,
                          0, -2);
          lv_obj_remove_flag(g_gu.bar[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_remove_flag(g_gu.barprn[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_remove_flag(g_gu.barval[i], LV_OBJ_FLAG_HIDDEN);
        }
      else
        {
          lv_obj_add_flag(g_gu.bar[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_add_flag(g_gu.barprn[i], LV_OBJ_FLAG_HIDDEN);
          lv_obj_add_flag(g_gu.barval[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void gps_update_sky(const struct gnav *n)
{
  int shown = 0, used = 0;

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];

      if (!s->el_valid || s->el < -2)
        {
          lv_obj_add_flag(g_gu.dot[p], LV_OBJ_FLAG_HIDDEN);
          continue;
        }

      float el = s->el < 0 ? 0 : s->el;
      float r = SKY_R * (90.0f - el) / 90.0f;
      float a = s->az * (float)M_PI / 180.0f;
      int x = SKY_CX + (int)(r * sinf(a)) - 12;
      int y = SKY_CY - (int)(r * cosf(a)) - 12;

      lv_obj_set_pos(g_gu.dot[p], x, y);
      lv_obj_set_style_bg_color(g_gu.dot[p], lv_color_hex(gps_satcolor(s)),
                                0);
      lv_obj_remove_flag(g_gu.dot[p], LV_OBJ_FLAG_HIDDEN);
      shown++;
      used += s->used;
    }

  if (shown == 0)
    {
      lv_label_set_text(g_gu.skyinfo,
                        "Satellites appear\n"
                        "here after the\n"
                        "first fix.");
    }
  else
    {
      lv_label_set_text_fmt(g_gu.skyinfo,
                            SCR_SMALL ? "%d in view\n%d used in the fix" :
                            "%d satellites with orbits\n%d used in the fix",
                            shown, used);
    }
}

static void gps_utc(const struct gnav *n, double tow, char *buf, size_t len)
{
  time_t t;
  struct tm tm;

  if (n->week < 0)
    {
      strlcpy(buf, "--", len);
      return;
    }

  t = (time_t)(315964800.0 + n->week * 604800.0 + tow - 18.0);  /* leap 18 s */
  t += utcoff_at(t) * 60;
  gmtime_r(&t, &tm);
  snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d%s", tm.tm_year + 1900,
           tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
           g_utcoff_min ? " local" : " UTC");
}

static void gps_update_pos(const struct gnav *n)
{
  const struct gnav_fix *f = &n->last_good;
  char tbuf[48];

  gps_utc(n, f->valid ? f->tow : n->tow, tbuf, sizeof(tbuf));
  if (!f->valid)
    {
      lv_label_set_text(g_gu.posbig, "No position yet");
      lv_label_set_text_fmt(g_gu.posinfo,
                            "Needs 4 satellites with orbit data.\n"
                            "Outdoors with a clear view of the sky the\n"
                            "first fix takes about a minute.\n\n"
                            "Satellite time: %s", tbuf);
      return;
    }

  lv_label_set_text_fmt(g_gu.posbig, "%.5f%s %c\n%.5f%s %c",
                        fabs(f->lat), "\xc2\xb0", f->lat >= 0 ? 'N' : 'S',
                        fabs(f->lon), "\xc2\xb0", f->lon >= 0 ? 'E' : 'W');
  lv_label_set_text_fmt(g_gu.posinfo,
                        "Altitude %.0f m   %s\n"
                        "Satellites %d   accuracy ~%.0f m (HDOP %.1f)\n"
                        "Time %s\n"
                        "First fix after %lu s   fixes %lu\n"
                        "Residuals %.1f m rms   PDOP %.1f VDOP %.1f",
                        f->alt, n->fix.valid ? "3D fix" : "(last fix)",
                        f->nsv, f->hdop * 6.0f, f->hdop, tbuf,
                        (unsigned long)n->first_fix_epoch,
                        (unsigned long)n->fixes, f->rms, f->pdop, f->vdop);
}

/* Text and layout only for the page on screen (soft-float printf + trig) */

static void gps_update_view(const struct gnav *n)
{
  switch (g_gu.cur)
    {
      case 2: gps_update_bars(n); break;
      case 3: gps_update_sky(n);  break;
      case 4: gps_update_pos(n);  break;
      default: break;
    }
}

/* ---- Auto-tour (seat-back screen style) -------------------------------- */

static const struct
{
  uint8_t view;
  uint16_t secs;
} g_tour[] =
{
  { 0, 14 }, { 1, 10 }, { 3, 8 }, { 2, 8 }, { 4, 7 },
};

#define TOUR_IDLE_MS   (CONFIG_EXAMPLES_NUVIHOME_TOUR_IDLE * 1000u)
#define NTOUR          (int)(sizeof(g_tour) / sizeof(g_tour[0]))

static uint32_t now_ms(void);

static void tour_start(void)
{
  g_gu.tour = true;
  g_gu.tour_i = 0;
  g_gu.tour_t0 = now_ms();
  g_gu.tour_grace = g_gu.tour_t0 + 1500;     /* the tap that started it */
  g_gu.spin = true;
  gps_show(g_tour[0].view);
  lv_obj_remove_flag(g_gu.tourbadge, LV_OBJ_FLAG_HIDDEN);
}

static void tour_stop(void)
{
  if (g_gu.tour)
    {
      g_gu.tour = false;
      lv_obj_add_flag(g_gu.tourbadge, LV_OBJ_FLAG_HIDDEN);
    }
}

static void tour_chip_cb(lv_event_t *e)
{
  snd_click();
  tour_start();
}

static void tour_badge_cb(lv_event_t *e)
{
  tour_stop();
}

static void tour_tick(void)
{
  uint32_t idle = lv_display_get_inactive_time(NULL);
  uint32_t now = now_ms();

  if (!g_gu.tour)
    {
      if (TOUR_IDLE_MS > 0 && idle > TOUR_IDLE_MS)
        {
          tour_start();
          g_gu.tour_grace = now;                 /* started by idling */
        }

      return;
    }

  if (idle < 1000 && (int32_t)(now - g_gu.tour_grace) > 0)
    {
      tour_stop();                               /* somebody touched it */
      return;
    }

  if (now - g_gu.tour_t0 > g_tour[g_gu.tour_i].secs * 1000u)
    {
      g_gu.tour_i = (g_gu.tour_i + 1) % NTOUR;
      g_gu.tour_t0 = now;
      if (g_tour[g_gu.tour_i].view == 1)
        {
          g_gu.gv.lon0 += 70.0f;                 /* dive from further away */
        }

      gps_show(g_tour[g_gu.tour_i].view);
    }
}

static void gps_sun(const struct gnav *n)
{
  double t;

  if (n->week >= 0 && n->tow > 0)
    {
      t = 315964800.0 + n->week * 604800.0 + n->tow - 18.0;
    }
  else
    {
      t = (double)time(NULL);
    }

  globe_sun(t, g_gu.gv.sun);
  memcpy(g_gu.zv.sun, g_gu.gv.sun, sizeof(g_gu.gv.sun));
  g_gu.gv.daynight = 1;
  g_gu.zv.daynight = 1;
}

static void gps_tick(lv_timer_t *t)
{
  struct gnav *n = &g_gsnap;
  int ph = gps_phase();
  int trk = 0, srch = 0;

  gps_snapshot(n);
  gps_sun(n);
  tour_tick();
  for (int p = 1; p < GNAV_NSAT; p++)
    {
      if (n->sat[p].seen_epoch + 3 >= n->epochs && n->sat[p].ch)
        {
          trk += n->sat[p].tracked;
          srch++;
        }
    }

  uint32_t col = 0xd0d8e0;

  if (ph != GPS_PHASE_RUN)
    {
      lv_label_set_text(g_gu.status, gps_phase_text(ph));
      col = ph == GPS_PHASE_ERROR ? 0xff6060 : col;
    }
  else if (n->fix.valid)
    {
      lv_label_set_text_fmt(g_gu.status, SCR_SMALL ?
                            LV_SYMBOL_OK " 3D fix: %d sats, ~%.0f m" :
                            LV_SYMBOL_OK " 3D fix: %d satellites, ~%.0f m", n->fix.nsv, n->fix.hdop * 6.0f);
      col = 0x30c060;
    }
  else if (trk > 0)
    {
      lv_label_set_text_fmt(g_gu.status, SCR_SMALL ? "Tracking %d, a fix needs 4" :
                            "Tracking %d - a fix needs 4 with orbit data",
                            trk);
      col = 0xe0b020;
    }
  else
    {
      lv_label_set_text_fmt(g_gu.status, "Searching the sky (%d channels)...",
                            srch);
    }

  lv_obj_set_style_text_color(g_gu.status, lv_color_hex(col), 0);
  if (strcmp(lv_label_get_text(g_gu.info), n->info) != 0)
    {
      lv_label_set_text(g_gu.info, n->info);
    }

  gps_update_view(n);
  if (n->epochs > 0 && srch > 0)
    {
      lv_obj_add_flag(g_gu.bar_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---- Globe view ------------------------------------------------------- */

#define GLOBE_W   SCR_W
#define GLOBE_H   (SCR_SMALL ? 148 : 206)

static uint16_t g_globe_buf[GLOBE_W * GLOBE_H] __attribute__((aligned(4)));

/* Leave CPU time for touch, the other widgets and the GPS
 * task (lower priority): the next frame starts no sooner than twice the
 * time this one took to render.
 */

static void gps_pace(lv_timer_t *t, uint32_t us)
{
  uint32_t ms = us / 500;

  lv_timer_set_period(t, ms < 50 ? 50 : ms > 400 ? 400 : ms);
}

static void globe_frame(lv_timer_t *t)
{
  uint32_t us;
  struct timespec a, b;

  if (lv_obj_has_flag(g_gu.view[0], LV_OBJ_FLAG_HIDDEN))
    {
      return;
    }

  if (g_gu.spin)
    {
      g_gu.gv.lon0 -= 0.4f;                  /* the Earth turns eastward */
      if (g_gu.gv.lon0 < -180.0f)
        {
          g_gu.gv.lon0 += 360.0f;
        }
    }

  /* Skip the frame if nothing changed.  The sun alone (it moves on every
   * tick) is no reason to redraw.
   */

  memcpy(g_gu.drawn.sun, g_gu.gv.sun, sizeof(g_gu.gv.sun));
  if (memcmp(&g_gu.drawn, &g_gu.gv, sizeof(g_gu.gv)) == 0 &&
      g_gu.drawn_epochs == g_gsnap.epochs && g_gu.drawn_tow == g_gsnap.tow &&
      !g_gu.go.pending)
    {
      return;                                /* paused, nothing new */
    }

  g_gu.drawn = g_gu.gv;
  g_gu.drawn_epochs = g_gsnap.epochs;
  g_gu.drawn_tow = g_gsnap.tow;

  clock_gettime(CLOCK_MONOTONIC, &a);
  globe_render(g_globe_buf, &g_gu.gv, &g_gsnap, &g_gu.go);
  clock_gettime(CLOCK_MONOTONIC, &b);
  us = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000;
  gps_pace(t, us);
  g_gu.render_us += us;
  if (++g_gu.frames == 100)
    {
      printf("home: globe render %lu us/frame\n",
             (unsigned long)(g_gu.render_us / 100));
      g_gu.frames = 0;
      g_gu.render_us = 0;
    }

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      if (g_gu.go.sat[p].vis)
        {
          lv_obj_set_pos(g_gu.globelbl[p], g_gu.go.sat[p].x + 6,
                         GPS_TOP + g_gu.go.sat[p].y - 16);
          lv_obj_remove_flag(g_gu.globelbl[p], LV_OBJ_FLAG_HIDDEN);
        }
      else
        {
          lv_obj_add_flag(g_gu.globelbl[p], LV_OBJ_FLAG_HIDDEN);
        }
    }

  lv_obj_invalidate(g_gu.canvas);
}

static void globe_touch_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);
  lv_point_t p;

  lv_indev_get_point(lv_indev_active(), &p);
  if (code == LV_EVENT_PRESSED)
    {
      g_gu.lastx = p.x;
      g_gu.lasty = p.y;
      g_gu.dragged = false;
    }
  else if (code == LV_EVENT_PRESSING)
    {
      int dx = p.x - g_gu.lastx;

      if (dx > 3 || dx < -3)
        {
          g_gu.gv.lon0 -= dx * 0.6f;         /* drag the surface along */
          g_gu.lastx = p.x;
          g_gu.dragged = true;
          g_gu.spin = false;
        }
    }
  else if (code == LV_EVENT_RELEASED && !g_gu.dragged)
    {
      g_gu.spin = !g_gu.spin;                /* tap: spin on/off */
    }
}

/* ---- Zoom view: turn to the receiver, dive in, show a card ------------- */

#define ZOOM_TURN_MS   1600
#define ZOOM_DIVE_MS   2200
#define ZOOM_R0        (SCR_SMALL ? 50.0f : 64.0f)
#define ZOOM_R1        (SCR_SMALL ? 500.0f : 640.0f)

static uint32_t now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static float ease(float t)                  /* smooth in-out, 0..1 */
{
  t = t < 0 ? 0 : t > 1 ? 1 : t;
  return t * t * (3 - 2 * t);
}

static void zoom_start(void)
{
  g_gu.zt0 = now_ms();
  g_gu.zlon0 = g_gu.gv.lon0;                /* continue from the globe */
  g_gu.ztilt0 = g_gu.gv.tilt;
  g_gu.zstarted = false;
  if (g_gu.zcard != NULL)
    {
      lv_obj_add_flag(g_gu.zcard, LV_OBJ_FLAG_HIDDEN);
    }
}

static void zoom_replay_cb(lv_event_t *e)
{
  snd_click();
  g_gu.gv.lon0 = g_gu.zv.lon0 + 100.0f;     /* start from somewhere else */
  g_gu.gv.tilt = 25.0f;
  zoom_start();
}

static void zoom_frame(lv_timer_t *tm)
{
  const struct gnav_fix *f = &g_gsnap.last_good;
  struct globe_view *v = &g_gu.zv;
  uint32_t t;

  if (lv_obj_has_flag(g_gu.view[1], LV_OBJ_FLAG_HIDDEN))
    {
      return;
    }

  if (!f->valid)                            /* no fix yet: idle spin */
    {
      v->r = (int)ZOOM_R0;
      v->tilt = 25.0f;
      v->lon0 -= 0.4f;
      v->pulse = 0;
      lv_obj_remove_flag(g_gu.zwait, LV_OBJ_FLAG_HIDDEN);
      g_gu.zt0 = now_ms();
      g_gu.zlon0 = v->lon0;
      g_gu.ztilt0 = v->tilt;
    }
  else
    {
      float lt = (float)f->lon, la = (float)f->lat, dl;

      lv_obj_add_flag(g_gu.zwait, LV_OBJ_FLAG_HIDDEN);
      la = la > 80 ? 80 : la < -80 ? -80 : la;
      dl = lt - g_gu.zlon0;                 /* shortest way round */
      while (dl > 180)
        {
          dl -= 360;
        }

      while (dl < -180)
        {
          dl += 360;
        }

      t = now_ms() - g_gu.zt0;
      if (t < ZOOM_TURN_MS)
        {
          float e = ease((float)t / ZOOM_TURN_MS);
          v->lon0 = g_gu.zlon0 + dl * e;
          v->tilt = g_gu.ztilt0 + (la - g_gu.ztilt0) * e;
          v->r = (int)ZOOM_R0;
          v->pulse = 0;
        }
      else if (t < ZOOM_TURN_MS + ZOOM_DIVE_MS)
        {
          float e = ease((float)(t - ZOOM_TURN_MS) / ZOOM_DIVE_MS);
          v->lon0 = lt;
          v->tilt = la;
          v->r = (int)(ZOOM_R0 * powf(ZOOM_R1 / ZOOM_R0, e));
          v->pulse = 0;
        }
      else
        {
          char tb[48];

          v->lon0 = lt;
          v->tilt = la;
          v->r = (int)ZOOM_R1;
          v->pulse = (uint8_t)((t / 8) & 0xff);
          if (!g_gu.zstarted || g_gu.drawn_epochs != g_gsnap.epochs)
            {
              gps_utc(&g_gsnap, f->tow, tb, sizeof(tb));
              lv_label_set_text_fmt(g_gu.zline1, "%.5f%s %c   %.5f%s %c",
                                    fabs(f->lat), "\xc2\xb0", f->lat >= 0 ? 'N' : 'S',
                                    fabs(f->lon), "\xc2\xb0", f->lon >= 0 ? 'E' : 'W');
              lv_label_set_text_fmt(g_gu.zline2, SCR_SMALL ? "%.0f m  %d sats  ~%.0f m  %s" :
                                    "%.0f m   %d satellites   ~%.0f m   %s",
                                    f->alt, f->nsv, f->hdop * 6.0f, tb + 11);
              g_gu.drawn_epochs = g_gsnap.epochs;
            }

          if (!g_gu.zstarted)
            {
              lv_obj_remove_flag(g_gu.zcard, LV_OBJ_FLAG_HIDDEN);
              g_gu.zstarted = true;
            }
        }
    }

  v->pixmode = 1;
  {
    static uint32_t us, nfr;
    struct timespec a, b;
    uint32_t d;

    clock_gettime(CLOCK_MONOTONIC, &a);
    globe_render(g_globe_buf, v, &g_gsnap, &g_gu.zo);
    clock_gettime(CLOCK_MONOTONIC, &b);
    d = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000;
    gps_pace(tm, d);
    us += d;
    if (++nfr == 50)
      {
        printf("home: zoom render %lu us/frame (r %d)\n",
               (unsigned long)(us / 50), v->r);
        us = 0;
        nfr = 0;
      }
  }

  lv_obj_invalidate(g_gu.zcanvas);
}

static void zoom_build(lv_obj_t *zv)
{
  g_gu.zv = g_gu.gv;
  g_gu.zv.pixmode = 1;
  g_gu.zv.show_rings = 0;
  g_gu.zv.show_untracked = 0;

  g_gu.zcanvas = lv_canvas_create(zv);
  lv_canvas_set_buffer(g_gu.zcanvas, g_globe_buf, GLOBE_W, GLOBE_H,
                       LV_COLOR_FORMAT_RGB565);
  lv_obj_set_pos(g_gu.zcanvas, 0, GPS_TOP);

  g_gu.zwait = gps_label(zv, &UI_FONT_16, 0xb0bcc8);
  lv_label_set_text(g_gu.zwait, "Waiting for a position fix...");
  lv_obj_set_pos(g_gu.zwait, 14, SCR_H - 30);

  g_gu.zcard = lv_obj_create(zv);
  lv_obj_remove_flag(g_gu.zcard, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_size(g_gu.zcard, SCR_W - 16, 58);
  lv_obj_set_pos(g_gu.zcard, 8, SCR_H - 64);
  lv_obj_set_style_bg_color(g_gu.zcard, lv_color_hex(0x0c1218), 0);
  lv_obj_set_style_bg_opa(g_gu.zcard, LV_OPA_80, 0);
  lv_obj_set_style_border_color(g_gu.zcard, lv_color_hex(0x2f7fd0), 0);
  lv_obj_set_style_border_width(g_gu.zcard, 1, 0);
  lv_obj_set_style_radius(g_gu.zcard, 8, 0);
  lv_obj_set_style_pad_all(g_gu.zcard, 6, 0);
  g_gu.zline1 = gps_label(g_gu.zcard, SCR_SMALL ? &UI_FONT_16 :
                          &UI_FONT_20, 0xffffff);
  lv_obj_set_pos(g_gu.zline1, 2, 0);
  g_gu.zline2 = gps_label(g_gu.zcard, &UI_FONT_14, 0xb0bcc8);
  lv_obj_set_pos(g_gu.zline2, 2, 26);

  lv_obj_t *rb = lv_button_create(g_gu.zcard);
  lv_obj_set_size(rb, 40, 40);
  lv_obj_align(rb, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_add_event_cb(rb, zoom_replay_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *rl = lv_label_create(rb);
  lv_label_set_text(rl, LV_SYMBOL_REFRESH);
  lv_obj_center(rl);
  lv_obj_add_flag(g_gu.zcard, LV_OBJ_FLAG_HIDDEN);
}

static void globe_chip_cb(lv_event_t *e)
{
  lv_obj_t *b = lv_event_get_target(e);
  uint8_t *flag = lv_event_get_user_data(e);

  snd_click();
  *flag = lv_obj_has_state(b, LV_STATE_CHECKED) ? 1 : 0;
}

static void globe_chip(lv_obj_t *parent, const char *text, int x,
                       uint8_t *flag)
{
  lv_obj_t *b = lv_button_create(parent);

  lv_obj_set_size(b, SCR_SMALL ? 74 : 92, 26);
  lv_obj_set_pos(b, x, SCR_H - 30);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CHECKABLE);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a3440), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2f7fd0), LV_STATE_CHECKED);
  lv_obj_set_style_pad_all(b, 0, 0);
  lv_obj_set_ext_click_area(b, 4);
  if (*flag)
    {
      lv_obj_add_state(b, LV_STATE_CHECKED);
    }

  lv_obj_add_event_cb(b, globe_chip_cb, LV_EVENT_VALUE_CHANGED, flag);
  lv_obj_t *l = lv_label_create(b);
  lv_obj_set_style_text_font(l, &UI_FONT_14, 0);
  lv_label_set_text(l, text);
  lv_obj_center(l);
}

static void globe_build(lv_obj_t *gv)
{
  g_gu.gv.w = GLOBE_W;
  g_gu.gv.h = GLOBE_H;
  g_gu.gv.cx = GLOBE_W / 2;
  g_gu.gv.cy = GLOBE_H / 2;
  g_gu.gv.r = (int)ZOOM_R0;
  g_gu.gv.lon0 = -100.0f;
  g_gu.gv.tilt = 25.0f;
  g_gu.gv.show_tracked = 1;
  g_gu.gv.show_untracked = 1;
  g_gu.gv.show_rings = 0;
  g_gu.spin = true;

  g_gu.canvas = lv_canvas_create(gv);
  lv_canvas_set_buffer(g_gu.canvas, g_globe_buf, GLOBE_W, GLOBE_H,
                       LV_COLOR_FORMAT_RGB565);
  lv_obj_set_pos(g_gu.canvas, 0, GPS_TOP);
  lv_obj_add_flag(g_gu.canvas, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_gu.canvas, globe_touch_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(g_gu.canvas, globe_touch_cb, LV_EVENT_PRESSING, NULL);
  lv_obj_add_event_cb(g_gu.canvas, globe_touch_cb, LV_EVENT_RELEASED, NULL);

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      g_gu.globelbl[p] = gps_label(gv, &UI_FONT_14, 0xc8d4e0);
      lv_label_set_text_fmt(g_gu.globelbl[p], "%d", p);
      lv_obj_add_flag(g_gu.globelbl[p], LV_OBJ_FLAG_HIDDEN);
    }

  g_gu.globeinfo = gps_label(gv, &UI_FONT_14, 0x708090);
  lv_label_set_text(g_gu.globeinfo, "drag to turn, tap to pause");
  lv_obj_set_pos(g_gu.globeinfo, 8, SCR_H - 50);

  lv_obj_t *tb = lv_button_create(gv);
  lv_obj_set_size(tb, SCR_SMALL ? 66 : 80, 26);
  lv_obj_set_pos(tb, SCR_SMALL ? 4 : 8, SCR_H - 30);
  lv_obj_set_style_bg_color(tb, lv_color_hex(0x2a3440), 0);
  lv_obj_set_style_pad_all(tb, 0, 0);
  lv_obj_add_event_cb(tb, tour_chip_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *tl = lv_label_create(tb);
  lv_obj_set_style_text_font(tl, &UI_FONT_14, 0);
  lv_label_set_text(tl, LV_SYMBOL_PLAY " Tour");
  lv_obj_center(tl);

  globe_chip(gv, "Tracked", SCR_SMALL ? 86 : 184, &g_gu.gv.show_tracked);
  globe_chip(gv, SCR_SMALL ? "Others" : "Untracked",
             SCR_SMALL ? 164 : 282, &g_gu.gv.show_untracked);
  globe_chip(gv, SCR_SMALL ? "Rings" : "Range rings",
             SCR_SMALL ? 242 : 380, &g_gu.gv.show_rings);
}

void open_gps(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x10161c));
  static const char *tabs[5] =
  {
    "Globe", "Zoom", "Signal", "Sky", "Fix"
  };

  memset(&g_gu, 0, sizeof(g_gu));
  gps_apply();                             /* keeps running in the background */

  lv_obj_t *title = gps_label(scr, &UI_FONT_24, 0xffffff);
  lv_label_set_text(title, SCR_SMALL ? "" : LV_SYMBOL_GPS " GPS");
  lv_obj_set_pos(title, 10, 8);

  if (gps_simulating())                    /* never mistake it for real data */
    {
      lv_obj_t *sim = gps_label(scr, &UI_FONT_14, 0x101010);
      lv_label_set_text(sim, "SIMULATED");
      lv_obj_set_style_bg_opa(sim, LV_OPA_COVER, 0);
      lv_obj_set_style_bg_color(sim, lv_color_hex(0xffb030), 0);
      lv_obj_set_style_pad_hor(sim, 4, 0);
      lv_obj_set_style_radius(sim, 3, 0);
      lv_obj_align(sim, LV_ALIGN_TOP_RIGHT, SCR_SMALL ? -3 : -8,
                   SCR_SMALL ? 43 : 46);
    }

  for (int i = 0; i < 5; i++)
    {
      lv_obj_t *b = lv_button_create(scr);
      lv_obj_set_size(b, SCR_SMALL ? 47 : 56, 34);
      lv_obj_set_pos(b, SCR_SMALL ? 3 + 49 * i : 106 + 60 * i, 3);
      lv_obj_set_style_text_font(b, SCR_SMALL ? &UI_FONT_14 :
                                 LV_FONT_DEFAULT, 0);
      lv_obj_set_style_pad_hor(b, 2, 0);
      lv_obj_add_flag(b, LV_OBJ_FLAG_CHECKABLE);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x2a3440), 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x2f7fd0), LV_STATE_CHECKED);
      lv_obj_add_event_cb(b, gps_tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
      lv_obj_t *l = lv_label_create(b);
      lv_label_set_text(l, tabs[i]);
      lv_obj_center(l);
      g_gu.tab[i] = b;

      lv_obj_t *v = lv_obj_create(scr);
      lv_obj_remove_style_all(v);
      lv_obj_remove_flag(v, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_size(v, SCR_W, SCR_H);
      lv_obj_set_pos(v, 0, 0);
      g_gu.view[i] = v;
    }

  g_gu.status = gps_label(scr, SCR_SMALL ? &UI_FONT_14 :
                          &UI_FONT_16, 0xd0d8e0);
  lv_obj_set_pos(g_gu.status, 12, SCR_SMALL ? 41 : 44);
  lv_label_set_text(g_gu.status, "");

  /* Signal view: bars (C/N0, 0-50 dB-Hz) */

  globe_build(g_gu.view[0]);
  zoom_build(g_gu.view[1]);

  lv_obj_t *sv = g_gu.view[2];
  gps_box(sv, 10, SIG_Y + 1, SCR_W - 20, 1, 0x3a4450);
  for (int i = 0; i < GPS_NBAR; i++)
    {
      g_gu.bar[i] = gps_box(sv, SIG_X(i), SIG_Y - 3, SIG_W, 3, 0x4a5868);
      lv_obj_set_style_radius(g_gu.bar[i], 3, 0);
      g_gu.barprn[i] = gps_label(sv, &UI_FONT_14, 0xd0d8e0);
      lv_obj_set_width(g_gu.barprn[i], SIG_W);
      lv_obj_set_style_text_align(g_gu.barprn[i], LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_set_pos(g_gu.barprn[i], SIG_X(i), SIG_Y + 5);
      g_gu.barval[i] = gps_label(sv, &UI_FONT_14, 0x90a0b0);
      lv_obj_add_flag(g_gu.bar[i], LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(g_gu.barprn[i], LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(g_gu.barval[i], LV_OBJ_FLAG_HIDDEN);
    }

  g_gu.bar_hint = gps_label(sv, &UI_FONT_16, 0x90a0b0);
  lv_label_set_text(g_gu.bar_hint, "Signal strength per satellite appears "
                    "here (dB-Hz).");
  lv_obj_set_width(g_gu.bar_hint, SCR_W - 24);
  lv_obj_set_pos(g_gu.bar_hint, 12, SCR_SMALL ? 110 : 140);
  g_gu.info = gps_label(sv, &UI_FONT_14, 0x90a0b0);
  lv_obj_set_width(g_gu.info, SCR_W - 24);
  lv_label_set_long_mode(g_gu.info, LV_LABEL_LONG_WRAP);
  lv_obj_set_pos(g_gu.info, 12, 66);
  lv_label_set_text(g_gu.info, "");

  /* Sky view: rings at 0, 30 and 60 degrees elevation */

  lv_obj_t *kv = g_gu.view[3];
  for (int k = 0; k < 3; k++)
    {
      int r = SKY_R * (3 - k) / 3;
      lv_obj_t *c = gps_box(kv, SKY_CX - r, SKY_CY - r, 2 * r, 2 * r,
                            0x10161c);
      lv_obj_set_style_bg_opa(c, k == 0 ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
      lv_obj_set_style_bg_color(c, lv_color_hex(0x16222c), 0);
      lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
      lv_obj_set_style_border_width(c, 1, 0);
      lv_obj_set_style_border_color(c, lv_color_hex(0x3a5060), 0);
    }

  gps_box(kv, SKY_CX - SKY_R, SKY_CY, 2 * SKY_R, 1, 0x2a3a48);
  gps_box(kv, SKY_CX, SKY_CY - SKY_R, 1, 2 * SKY_R, 0x2a3a48);
  {
    static const char *nesw = "NESW";
    static const int dx[4] = { 0, 1, 0, -1 }, dy[4] = { -1, 0, 1, 0 };
    for (int k = 0; k < 4; k++)
      {
        lv_obj_t *l = gps_label(kv, &UI_FONT_14, 0x90a0b0);
        lv_label_set_text_fmt(l, "%c", nesw[k]);
        lv_obj_set_pos(l, SKY_CX + dx[k] * (SKY_R + 10) - 4,
                       SKY_CY + dy[k] * (SKY_R + 10) - 8);
      }
  }

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      g_gu.dot[p] = gps_box(kv, 0, 0, 24, 24, 0x4a5868);
      lv_obj_set_style_radius(g_gu.dot[p], LV_RADIUS_CIRCLE, 0);
      g_gu.dotlbl[p] = gps_label(g_gu.dot[p], &UI_FONT_14,
                                 0xffffff);
      lv_label_set_text_fmt(g_gu.dotlbl[p], "%d", p);
      lv_obj_center(g_gu.dotlbl[p]);
      lv_obj_add_flag(g_gu.dot[p], LV_OBJ_FLAG_HIDDEN);
    }

  g_gu.skyinfo = gps_label(kv, &UI_FONT_14, 0xb0bcc8);
  lv_obj_set_pos(g_gu.skyinfo, SKY_TX, SCR_SMALL ? 66 : 84);
  {
    static const char *what[3] =
    {
      "used in the fix", "tracked", "not tracked"
    };

    static const uint32_t cols[3] =
    {
      0x30c060, 0xe0b020, 0x4a5868
    };

    for (int k = 0; k < 3; k++)
      {
        lv_obj_t *b = gps_box(kv, SKY_TX, (SCR_SMALL ? 124 : 148) + 22 * k, 14, 14, cols[k]);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_t *l = gps_label(kv, &UI_FONT_14, 0xb0bcc8);
        lv_label_set_text(l, what[k]);
        lv_obj_set_pos(l, SKY_TX + 20, (SCR_SMALL ? 122 : 146) + 22 * k);
      }

    lv_obj_t *l = gps_label(kv, &UI_FONT_14, 0x708090);
    lv_label_set_text(l, "centre = overhead\nedge = horizon");
    lv_obj_set_pos(l, SKY_TX, SCR_SMALL ? 196 : 222);
  }

  /* Position view */

  lv_obj_t *pv = g_gu.view[4];
  g_gu.posbig = gps_label(pv, &UI_FONT_24, 0xffffff);
  lv_obj_set_pos(g_gu.posbig, 14, SCR_SMALL ? 64 : 74);
  g_gu.posinfo = gps_label(pv, SCR_SMALL ? &UI_FONT_14 :
                           &UI_FONT_16, 0xb0bcc8);
  lv_obj_set_style_text_line_space(g_gu.posinfo, 3, 0);
  lv_obj_set_pos(g_gu.posinfo, 14, SCR_SMALL ? 128 : 140);

  g_gu.tourbadge = lv_button_create(scr);
  lv_obj_set_size(g_gu.tourbadge, 96, 22);
  lv_obj_align(g_gu.tourbadge, LV_ALIGN_TOP_RIGHT, SCR_SMALL ? -4 : -104, SCR_SMALL ? 62 : 44);
  lv_obj_set_style_bg_color(g_gu.tourbadge, lv_color_hex(0x2f7fd0), 0);
  lv_obj_set_style_pad_all(g_gu.tourbadge, 0, 0);
  lv_obj_set_style_radius(g_gu.tourbadge, 3, 0);
  lv_obj_add_event_cb(g_gu.tourbadge, tour_badge_cb, LV_EVENT_CLICKED, NULL);
  {
    lv_obj_t *l = lv_label_create(g_gu.tourbadge);
    lv_obj_set_style_text_font(l, &UI_FONT_14, 0);
    lv_label_set_text(l, "TOUR " LV_SYMBOL_STOP);
    lv_obj_center(l);
  }

  lv_obj_add_flag(g_gu.tourbadge, LV_OBJ_FLAG_HIDDEN);

  gps_show(0);
  lv_obj_move_foreground(g_homebtn);
  lv_timer_t *t = owned_timer(scr, gps_tick, 500, NULL);
  gps_tick(t);
  owned_timer(scr, globe_frame, 50, NULL);
  owned_timer(scr, zoom_frame, 50, NULL);
}

#endif /* CONFIG_EXAMPLES_NUVIGPS */
