/****************************************************************************
 * apps/examples/nuvihome/nuvihome_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi52 home screen: a status bar plus big tiles that open "apps" which
 * live inside this one LVGL program (Paint, Widgets demo, Touch test,
 * System info).  A Home button on LVGL's top layer returns from any app;
 * the app's screen is deleted on the way back (and with it any timers that
 * were tied to it).
 ****************************************************************************/

#include <nuttx/config.h>

#include <malloc.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <dirent.h>
#include <nuttx/input/touchscreen.h>
#include <sys/ioctl.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/boardctl.h>
#include <pthread.h>
#include <nuttx/audio/nuvi_pcm.h>
#include <nuttx/fs/ioctl.h>

#include <lvgl/lvgl.h>
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#  include "globe.h"
#endif
#include <lvgl/demos/lv_demos.h>
#include <lvgl/src/libs/tjpgd/tjpgd.h>
#include <lvgl/src/draw/lv_image_decoder_private.h>

#include "nuvi_paths.h"
#include "fwu.h"
#ifdef CONFIG_OMAP16XX_FWUPDATE
#  include "fwu200.h"
#endif
#include "powertest.h"
#include "ui_font.h"
#ifdef CONFIG_AUDIOUTILS_LIBMAD
#  include "mp3play.h"
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
#  include "bt_vm.h"
#  include "phone.h"
#  include "solar.h"
#endif
#include "tides.h"
#ifdef CONFIG_NET_SLIP
#  include "netapp.h"
#  include "weather.h"
#  include "webcams.h"
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
#  include <spawn.h>
#  include <sys/wait.h>
#  include "myapps.h"
#endif

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
#  define SCR_W   320
#  define SCR_H   240
#else
#  define SCR_W   480
#  define SCR_H   272
#endif
#define SCR_SMALL (SCR_W < 480)          /* 320x240 layout */
#define BAR_H     32
#define PAINT_TB  40                    /* paint toolbar height */
#define CANVAS_H  (SCR_H - PAINT_TB)

static lv_obj_t *g_home;                /* home screen (kept alive) */
static lv_obj_t *g_homebtn;             /* top-layer "back to home" button */


static void snd_click(void);
static bool power_read(int *pct, int *ext, unsigned long *presses,
                       unsigned long *longs, int *mv);
static void snd_melody(void);
static void snd_setvol(int v);
static int g_volume_init = 50;          /* from the settings file */
static volatile bool g_home_running;      /* one launcher instance */
static char g_home_req[128];               /* tile requested by a 2nd "home X" */
static volatile bool g_playing;          /* WAV player owns the audio */
static int g_volume = 50;

/* Settings (nuvi52.cfg) besides brightness, volume and calibration */

static bool g_indoor;                   /* GPS receiver kept off */
static bool g_gpssim;                   /* indoors: simulated satellites */
static int g_screenoff_min;             /* 0 = never */
static char g_autostart[32];            /* "" = Home screen */
static int g_bat_cap;                   /* learned battery mAh, 0 = unknown */
static bool g_imperial;                 /* feet instead of metres */
#ifndef CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN
#  define CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN 0
#endif

static int g_utcoff_min = CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN;
                                        /* local standard time = UTC + this */
static bool g_clock_from_gps;           /* clock set from GPS this boot */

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

static void gps_apply(void)
{
  bool want_run = !g_indoor || g_gpssim;
  bool want_sim = g_indoor && g_gpssim;

  if (!gps_stopped() && want_run && (gps_simulating() != 0) == want_sim &&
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
static void gps_apply(void)
{
}
#endif

/****************************************************************************
 * Helpers
 ****************************************************************************/

static uint32_t uptime_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)ts.tv_sec;
}

static void delete_timer_cb(lv_event_t *e)
{
  lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e));
}

/* Create a timer whose lifetime is bound to obj. */

static lv_timer_t *owned_timer(lv_obj_t *obj, lv_timer_cb_t cb,
                               uint32_t period, void *user)
{
  lv_timer_t *t = lv_timer_create(cb, period, user);

  lv_obj_add_event_cb(obj, delete_timer_cb, LV_EVENT_DELETE, t);
  return t;
}

/* New, empty, non-scrolling app screen; shows the Home button. */

static lv_obj_t *app_screen(lv_color_t bg)
{
  lv_obj_t *scr;

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  myapps_unload_plugin(g_home);
#endif
  scr = lv_obj_create(NULL);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(scr, bg, 0);
  lv_screen_load(scr);
  lv_obj_remove_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_homebtn);
  return scr;
}

static void go_home_cb(lv_event_t *e)
{
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  myapps_unload_plugin(g_home);
#endif
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);
  if (lv_screen_active() != g_home)
    {
      lv_screen_load_anim(g_home, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
    }
}

/****************************************************************************
 * Paint
 ****************************************************************************/

static uint16_t g_canvas_buf[SCR_W * CANVAS_H] __attribute__((aligned(4)));
static lv_obj_t *g_canvas;
static uint16_t g_pen = 0x0000;
static bool g_paint_loaded;             /* g_canvas_buf holds the drawing */
static volatile bool g_paint_dirty;              /* not on the drive yet */
static uint32_t g_paint_last;           /* time of the last stroke */
static lv_timer_t *g_paint_timer;

/* The drawing stays until "Clear": it is kept as a normal picture (16-bit
 * BMP, also for the Files app and a PC), saved on the way out and after a
 * pause.
 */

#define PAINT_DIR  NUVI_DRIVE
#define PAINT_FILE    PAINT_DIR "/paint.bmp"
#define PAINT_NEW     PAINT_DIR "/paint.new"
#define PAINT_HDR     66
#define PAINT_SAVE_MS 5000
static int g_lastx = -1;
static int g_lasty = -1;

static void paint_put32(uint8_t *p, uint32_t v)
{
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}

static void paint_header(uint8_t *h)
{
  memset(h, 0, PAINT_HDR);
  h[0] = 'B';
  h[1] = 'M';
  paint_put32(h + 2, PAINT_HDR + sizeof(g_canvas_buf));
  paint_put32(h + 10, PAINT_HDR);
  paint_put32(h + 14, 40);
  paint_put32(h + 18, SCR_W);
  paint_put32(h + 22, CANVAS_H);
  h[26] = 1;                                     /* planes */
  h[28] = 16;                                    /* bits per pixel */
  h[30] = 3;                                     /* colour masks follow */
  paint_put32(h + 34, sizeof(g_canvas_buf));
  paint_put32(h + 54, 0xf800);
  paint_put32(h + 58, 0x07e0);
  paint_put32(h + 62, 0x001f);
}

static bool paint_io(int fd, bool wr, void *buf, size_t n)
{
  uint8_t *p = buf;

  while (n > 0)
    {
      ssize_t r = wr ? write(fd, p, n) : read(fd, p, n);

      if (r <= 0)
        {
          return false;
        }

      p += r;
      n -= r;
    }

  return true;
}

/* BMP rows go from the bottom to the top.  All rows in one go: turned over
 * in memory.
 */

static void paint_flip(uint16_t *px)
{
  uint16_t row[32];

  for (int y = 0; y < CANVAS_H / 2; y++)
    {
      uint16_t *a = &px[y * SCR_W];
      uint16_t *b = &px[(CANVAS_H - 1 - y) * SCR_W];

      for (int x = 0; x < SCR_W; x += 32)
        {
          size_t n = (SCR_W - x < 32 ? SCR_W - x : 32) * 2;

          memcpy(row, a + x, n);
          memcpy(a + x, b + x, n);
          memcpy(b + x, row, n);
        }
    }
}

/* Saving takes up to 2.5 s (slow flash on the 1390).  A thread writes a copy,
 * so the launcher goes on drawing.
 */

static volatile bool g_paint_busy;

static void paint_write(uint16_t *px)
{
  uint8_t hdr[PAINT_HDR];
  bool ok = false;
  int fd = open(PAINT_NEW, O_WRONLY | O_CREAT | O_TRUNC, 0666);

  if (fd >= 0)
    {
      paint_header(hdr);
      paint_flip(px);
      ok = paint_io(fd, true, hdr, sizeof(hdr)) &&
           paint_io(fd, true, px, sizeof(g_canvas_buf));
      ok = close(fd) == 0 && ok;
    }

  if (ok)
    {
      unlink(PAINT_FILE);
      ok = rename(PAINT_NEW, PAINT_FILE) == 0;
    }

  if (!ok)
    {
      g_paint_dirty = true;                      /* try again */
    }

  printf("home: paint: drawing %s\n", ok ? "saved" : "NOT saved");
}

static void *paint_thread(void *arg)
{
  paint_write(arg);
  free(arg);
  g_paint_busy = false;
  return NULL;
}

static void paint_save(void)
{
  struct sched_param sp;
  pthread_attr_t attr;
  pthread_t th;
  uint16_t *px;

  if (!g_paint_dirty || g_paint_busy)            /* busy: the timer retries */
    {
      return;
    }

  px = malloc(sizeof(g_canvas_buf));
  if (px == NULL)
    {
      return;
    }

  memcpy(px, g_canvas_buf, sizeof(g_canvas_buf));
  g_paint_dirty = false;
  g_paint_busy = true;

  sp.sched_priority = 60;                        /* below the launcher */
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 6144);
  pthread_attr_setschedpolicy(&attr, SCHED_RR);
  pthread_attr_setschedparam(&attr, &sp);
  pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
  if (pthread_create(&th, &attr, paint_thread, px) == 0)
    {
      pthread_detach(th);
    }
  else
    {
      paint_thread(px);
    }
}

/* Before a restart or power-off: everything must be on the drive. */

static void paint_sync(void)
{
  for (int k = 0; k < 2; k++)
    {
      for (int i = 0; g_paint_busy && i < 500; i++)
        {
          usleep(10000);
        }

      paint_save();
    }

  for (int i = 0; g_paint_busy && i < 500; i++)
    {
      usleep(10000);
    }
}

static void paint_load(void)
{
  uint8_t want[PAINT_HDR];
  uint8_t hdr[PAINT_HDR];
  bool ok = false;
  int fd;

  if (g_paint_loaded)
    {
      return;
    }

  fd = open(PAINT_FILE, O_RDONLY);
  if (fd < 0)
    {
      fd = open(PAINT_NEW, O_RDONLY);            /* power lost in between */
    }

  if (fd >= 0)
    {
      paint_header(want);
      ok = paint_io(fd, false, hdr, sizeof(hdr)) &&
           memcmp(hdr, want, sizeof(hdr)) == 0 &&
           paint_io(fd, false, g_canvas_buf, sizeof(g_canvas_buf));
      close(fd);
    }

  if (ok)
    {
      paint_flip(g_canvas_buf);
    }
  else
    {
      memset(g_canvas_buf, 0xff, sizeof(g_canvas_buf));
    }

  g_paint_loaded = true;
}

static void paint_timer_cb(lv_timer_t *t)
{
  if (g_paint_dirty && g_lastx < 0 &&
      lv_tick_elaps(g_paint_last) >= PAINT_SAVE_MS)
    {
      g_paint_last = lv_tick_get();              /* next try, if it fails */
      paint_save();
    }
}

static void paint_delete_cb(lv_event_t *e)
{
  lv_timer_delete(g_paint_timer);
  g_paint_timer = NULL;
  g_lastx = -1;
  if (g_paint_busy && g_paint_dirty)             /* an older copy is on its way */
    {
      paint_sync();
    }

  paint_save();
}

/* Brush: radius in pixels, chosen with the two circles on the right */

static const uint8_t g_brushes[] =
{
  1, 2, 3, 5, 8, 12, 17
};

#define PAINT_BAR   48                           /* width of that column */
#define NBRUSHES    ((int)sizeof(g_brushes))

static int g_brush = 2;
static bool g_erase;
static lv_obj_t *g_brush_dot;
static lv_obj_t *g_erase_btn;
static int g_rawx;
static int g_rawy;
static int g_smx;                                /* smoothed, 1/16 pixel */
static int g_smy;

static void stamp(int cx, int cy)
{
  int r = g_brushes[g_brush];
  int r2 = r * r + r / 2;
  uint16_t pen = g_erase ? 0xffff : g_pen;

  for (int y = cy - r; y <= cy + r; y++)
    {
      if (y < 0 || y >= CANVAS_H)
        {
          continue;
        }

      for (int x = cx - r; x <= cx + r; x++)
        {
          if (x >= 0 && x < SCR_W && (x - cx) * (x - cx) +
              (y - cy) * (y - cy) <= r2)
            {
              g_canvas_buf[y * SCR_W + x] = pen;
            }
        }
    }
}

static void paint_line(int x0, int y0, int x1, int y1)
{
  int dx = x1 > x0 ? x1 - x0 : x0 - x1;
  int dy = y1 > y0 ? y1 - y0 : y0 - y1;
  int n = dx > dy ? dx : dy;
  int r = g_brushes[g_brush];
  lv_area_t a;

  if (n == 0)
    {
      stamp(x0, y0);
    }

  for (int i = 0; n > 0 && i <= n; i++)
    {
      stamp(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n);
    }

  /* Only redraw what changed: quicker, so the line follows the pen */

  a.x1 = LV_MIN(x0, x1) - r;
  a.x2 = LV_MAX(x0, x1) + r;
  a.y1 = LV_MIN(y0, y1) - r + PAINT_TB;
  a.y2 = LV_MAX(y0, y1) + r + PAINT_TB;
  lv_obj_invalidate_area(g_canvas, &a);
}

/* The panel's readings tremble by a pixel or two.  Follow small movements
 * slowly and large ones at once: straight lines get straight, and quick
 * strokes do not lag.
 */

static void paint_follow(int x, int y)
{
  int dx = x * 16 - g_smx;
  int dy = y * 16 - g_smy;
  int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
  int w = d / 16 + 3;                            /* of 16 */

  if (w > 14)
    {
      w = 14;
    }

  g_smx += dx * w / 16;
  g_smy += dy * w / 16;
}

static void canvas_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);
  lv_point_t p;
  int x;
  int y;

  if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST)
    {
      if (g_lastx >= 0)
        {
          paint_line(g_lastx, g_lasty, g_rawx, g_rawy);
        }

      g_lastx = -1;
      return;
    }

  lv_indev_get_point(lv_indev_active(), &p);
  g_rawx = p.x;
  g_rawy = p.y - PAINT_TB;

  if (g_lastx < 0)
    {
      g_smx = g_rawx * 16;
      g_smy = g_rawy * 16;
      g_lastx = g_rawx;
      g_lasty = g_rawy;
    }
  else
    {
      paint_follow(g_rawx, g_rawy);
    }

  x = (g_smx + 8) / 16;
  y = (g_smy + 8) / 16;
  paint_line(g_lastx, g_lasty, x, y);
  g_lastx = x > 0 ? x : 0;                       /* below 0 = pen is up */
  g_lasty = y;
  g_paint_dirty = true;
  g_paint_last = lv_tick_get();
}

/* The dot between the circles shows the brush: size and colour */

static void brush_show(void)
{
  int d = g_brushes[g_brush] * 2 + 1;
  uint16_t c = g_erase ? 0xffff : g_pen;

  lv_obj_set_size(g_brush_dot, d, d);
  lv_obj_set_style_bg_color(g_brush_dot, lv_color_make((c >> 11) << 3,
                            ((c >> 5) & 0x3f) << 2, (c & 0x1f) << 3), 0);
  lv_obj_center(g_brush_dot);
  lv_obj_set_style_bg_color(g_erase_btn,
                            lv_color_hex(g_erase ? 0x2a8fe0 : 0x505860), 0);
}

static void brush_cb(lv_event_t *e)
{
  int n = g_brush + (int)(intptr_t)lv_event_get_user_data(e);

  g_brush = n < 0 ? 0 : n >= NBRUSHES ? NBRUSHES - 1 : n;
  brush_show();
}

static void erase_cb(lv_event_t *e)
{
  g_erase = !g_erase;
  brush_show();
}

static void swatch_cb(lv_event_t *e)
{
  g_pen = (uint16_t)(uintptr_t)lv_event_get_user_data(e);
  g_erase = false;
  brush_show();
}

static void clear_cb(lv_event_t *e)
{
  memset(g_canvas_buf, 0xff, sizeof(g_canvas_buf));
  g_paint_dirty = true;
  g_paint_last = lv_tick_get();
  lv_obj_invalidate(g_canvas);
}

static lv_obj_t *bar_button(lv_obj_t *bar, int y, int h, lv_event_cb_t cb,
                            intptr_t arg)
{
  lv_obj_t *b = lv_button_create(bar);

  lv_obj_set_size(b, PAINT_BAR - 6, h);
  lv_obj_set_pos(b, 3, y);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x505860), 0);
  lv_obj_set_style_radius(b, 6, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 0, 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)arg);
  return b;
}

static lv_obj_t *bar_shape(lv_obj_t *parent, int w, int h, int radius,
                           uint32_t color)
{
  lv_obj_t *o = lv_obj_create(parent);

  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_center(o);
  return o;
}

static void paint_bar(lv_obj_t *scr)
{
  int h = CANVAS_H;
  int bh = (h - 44 - 5 * 4) / 3;
  lv_obj_t *bar = lv_obj_create(scr);
  lv_obj_t *o;

  lv_obj_remove_style_all(bar);
  lv_obj_set_size(bar, PAINT_BAR, h);
  lv_obj_set_pos(bar, SCR_W - PAINT_BAR, PAINT_TB);
  lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(bar, lv_color_hex(0x303840), 0);
  lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);   /* no drawing under it */
  lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

  o = bar_button(bar, 4, bh, brush_cb, 1);
  bar_shape(o, 30, 30, LV_RADIUS_CIRCLE, 0xffffff);

  o = bar_shape(bar, 42, 44, 6, 0xc0c8d0);       /* the brush itself */
  lv_obj_align(o, LV_ALIGN_TOP_MID, 0, bh + 8);
  g_brush_dot = bar_shape(o, 7, 7, LV_RADIUS_CIRCLE, 0);

  o = bar_button(bar, bh + 56, bh, brush_cb, -1);
  bar_shape(o, 12, 12, LV_RADIUS_CIRCLE, 0xffffff);

  /* An eraser: pink rubber in a blue sleeve, tilted */

  g_erase_btn = bar_button(bar, 2 * bh + 60, bh, erase_cb, 0);
  for (int i = 0; i < 2; i++)
    {
      static const lv_point_precise_t pts[2][2] =
      {
        { { 12, 32 }, { 20, 22 } }, { { 20, 22 }, { 30, 10 } }
      };

      lv_obj_t *l = lv_line_create(g_erase_btn);

      lv_line_set_points(l, pts[i], 2);
      lv_obj_set_style_line_width(l, 14, 0);
      lv_obj_set_style_line_color(l, lv_color_hex(i == 0 ? 0xf48fb1 :
                                                  0x3f6fd0), 0);
      lv_obj_set_pos(l, 0, (bh - 42) / 2);
    }
}

static void open_paint(void)
{
  static const uint16_t colors[] =
  {
    0x0000, 0x8a22, 0xf800, 0xfd20, 0xffe0, 0x07e0, 0x07ff, 0x001f, 0xf81f,
    0xffff
  };

  lv_obj_t *scr = app_screen(lv_color_hex(0x303840));

  paint_load();
  g_erase = false;
  g_canvas = lv_canvas_create(scr);
  lv_canvas_set_buffer(g_canvas, g_canvas_buf, SCR_W, CANVAS_H,
                       LV_COLOR_FORMAT_RGB565);
  lv_obj_set_pos(g_canvas, 0, PAINT_TB);
  lv_obj_add_flag(g_canvas, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_canvas, canvas_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(g_canvas, canvas_cb, LV_EVENT_PRESSING, NULL);
  lv_obj_add_event_cb(g_canvas, canvas_cb, LV_EVENT_RELEASED, NULL);
  lv_obj_add_event_cb(g_canvas, canvas_cb, LV_EVENT_PRESS_LOST, NULL);
  lv_obj_add_event_cb(g_canvas, paint_delete_cb, LV_EVENT_DELETE, NULL);
  g_paint_timer = lv_timer_create(paint_timer_cb, 1000, NULL);

  for (int i = 0; i < 10; i++)
    {
      lv_obj_t *sw = lv_button_create(scr);

      lv_obj_set_size(sw, SCR_SMALL ? 18 : 29, 32);
      lv_obj_set_pos(sw, 4 + i * (SCR_SMALL ? 21 : 32), 4);
      lv_obj_set_style_border_width(sw, 1, 0);
      lv_obj_set_style_border_color(sw, lv_color_hex(0xa0a8b0), 0);
      lv_obj_set_style_bg_color(sw, lv_color_make((colors[i] >> 11) << 3,
                                ((colors[i] >> 5) & 0x3f) << 2,
                                (colors[i] & 0x1f) << 3), 0);
      lv_obj_set_style_radius(sw, 4, 0);
      lv_obj_add_event_cb(sw, swatch_cb, LV_EVENT_CLICKED,
                          (void *)(uintptr_t)colors[i]);
    }

  lv_obj_t *clr = lv_button_create(scr);
  lv_obj_set_size(clr, SCR_SMALL ? 32 : 70, 32);
  lv_obj_set_pos(clr, SCR_SMALL ? 214 : 330, 4);
  lv_obj_add_event_cb(clr, clear_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *l = lv_label_create(clr);
  lv_label_set_text(l, SCR_SMALL ? LV_SYMBOL_TRASH :
                    LV_SYMBOL_TRASH " Clear");
  lv_obj_center(l);

  paint_bar(scr);
  brush_show();
}

/****************************************************************************
 * Touch test
 ****************************************************************************/

struct touchtest_s
{
  lv_obj_t *hline;
  lv_obj_t *vline;
  lv_obj_t *label;
  uint32_t  events;
  uint32_t  presses;
};

static struct touchtest_s g_tt;

static void touch_area_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);
  lv_point_t p;

  lv_indev_get_point(lv_indev_active(), &p);

  if (code == LV_EVENT_PRESSED)
    {
      g_tt.presses++;
    }

  g_tt.events++;
  lv_obj_set_pos(g_tt.hline, 0, p.y);
  lv_obj_set_pos(g_tt.vline, p.x, 0);
  lv_label_set_text_fmt(g_tt.label, "x %3d  y %3d   %s\npresses %lu  samples %lu",
                        (int)p.x, (int)p.y,
                        code == LV_EVENT_RELEASED ? "up" : "DOWN",
                        (unsigned long)g_tt.presses,
                        (unsigned long)g_tt.events);
}

static void open_touchtest(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x102030));

  memset(&g_tt, 0, sizeof(g_tt));
  lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(scr, touch_area_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(scr, touch_area_cb, LV_EVENT_PRESSING, NULL);
  lv_obj_add_event_cb(scr, touch_area_cb, LV_EVENT_RELEASED, NULL);

  g_tt.hline = lv_obj_create(scr);
  lv_obj_set_size(g_tt.hline, SCR_W, 1);
  g_tt.vline = lv_obj_create(scr);
  lv_obj_set_size(g_tt.vline, 1, SCR_H);

  lv_obj_t *lines[2] = { g_tt.hline, g_tt.vline };
  for (int i = 0; i < 2; i++)
    {
      lv_obj_set_style_border_width(lines[i], 0, 0);
      lv_obj_set_style_radius(lines[i], 0, 0);
      lv_obj_set_style_bg_color(lines[i], lv_palette_main(LV_PALETTE_RED), 0);
      lv_obj_remove_flag(lines[i], LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_pos(lines[i], -10, -10);
    }

  g_tt.label = lv_label_create(scr);
  lv_obj_set_style_text_color(g_tt.label, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_tt.label, &UI_FONT_20, 0);
  lv_label_set_text(g_tt.label, "Touch anywhere\n(finger or stylus)");
  lv_obj_align(g_tt.label, LV_ALIGN_BOTTOM_LEFT, 10, -10);
}

/****************************************************************************
 * Settings, plain text:
 *   brightness N
 *   volume N
 *   calib a b c d e f
 *   indoor 0|1, gpssim 0|1 (indoors: simulator), screenoff MIN (0 = never), units 0|1 (1 = feet),
 *   utcoff MIN (local time - UTC)
 * Kept in the built-in memory (GARMIN volume on the eMMC, writable with
 * CONFIG_MT3351_EMMC_WRITE); the microSD card is the fallback and the old
 * location (read when the eMMC has no file yet).  Saved as NAME.new, then
 * renamed, so a power cut during a save keeps the previous file.
 ****************************************************************************/

#ifdef CONFIG_OMAP16XX_NAND
#  define SETTINGS_EMMC     "/mnt/cfg/nuvi200.cfg"
#  define SETTINGS_EMMC_NEW "/mnt/cfg/nuvi200.new"
#else
#  define SETTINGS_EMMC     "/mnt/garmin/nuvi52.cfg"
#  define SETTINGS_EMMC_NEW "/mnt/garmin/nuvi52.new"
#endif
#ifdef CONFIG_ARCH_BOARD_NUVI200                    /* may share a card with a 350 */
#  define SETTINGS_SD "/mnt/sd/nuvi200.cfg"
#else
#  define SETTINGS_SD "/mnt/sd/nuvi52.cfg"
#endif

enum settings_where_e
{
  SAVED_NOWHERE = 0,
  SAVED_EMMC,
  SAVED_SD
};

static bool settings_write(FAR const char *path)
{
  int32_t cal[6];
  char tmp[48];
  char buf[8] = { 0 };
  FILE *f;
  int fd;

  fd = open("/dev/backlight", O_RDONLY);
  if (fd >= 0)
    {
      read(fd, buf, sizeof(buf) - 1);
      close(fd);
    }

  snprintf(tmp, sizeof(tmp), "%.*s.new", (int)(strlen(path) - 4), path);
  f = fopen(tmp, "w");
  if (f == NULL)
    {
      return false;
    }

  fprintf(f, "brightness %d\n", atoi(buf));
  fprintf(f, "volume %d\n", g_volume_init);
  fprintf(f, "indoor %d\ngpssim %d\nscreenoff %d\nunits %d\nutcoff %d\n",
          g_indoor, g_gpssim, g_screenoff_min, g_imperial, g_utcoff_min);
  if (g_autostart[0] != '\0')
    {
      fprintf(f, "autostart %s\n", g_autostart);
    }

  if (g_bat_cap > 0)
    {
      fprintf(f, "batcap %d\n", g_bat_cap);
    }

  fd = open("/dev/input0", O_RDONLY);
  if (fd >= 0)
    {
      if (ioctl(fd, TSIOC_GETCALIB, (unsigned long)cal) >= 0)
        {
          fprintf(f, "calib %ld %ld %ld %ld %ld %ld\n", (long)cal[0],
                  (long)cal[1], (long)cal[2], (long)cal[3], (long)cal[4],
                  (long)cal[5]);
        }

      close(fd);
    }

  bool ok = !ferror(f);

  if (fclose(f) != 0 || !ok)
    {
      unlink(tmp);
      return false;
    }

  unlink(path);                              /* FAT rename won't replace */
  if (rename(tmp, path) < 0)
    {
      return false;
    }

  sync();
  return true;
}

/* Returns where the settings went. */

static enum settings_where_e settings_save(void)
{
  if (settings_write(SETTINGS_EMMC))
    {
      return SAVED_EMMC;
    }

  if (settings_write(SETTINGS_SD))
    {
      return SAVED_SD;
    }

  return SAVED_NOWHERE;
}

static void settings_load(void)
{
  static FAR const char * const paths[] =
  {
    SETTINGS_EMMC, SETTINGS_EMMC_NEW, SETTINGS_SD
  };

  FAR const char *path = NULL;
  char line[128];
  FILE *f = NULL;

  for (int i = 0; i < 3 && f == NULL; i++)
    {
      path = paths[i];
      f = fopen(path, "r");
    }

  if (f == NULL)
    {
      return;
    }

  while (fgets(line, sizeof(line), f) != NULL)
    {
      long c[6];
      char auto_buf[32];
      int v;

      if (sscanf(line, "volume %d", &v) == 1)
        {
          g_volume_init = v;
        }
      else if (sscanf(line, "indoor %d", &v) == 1)
        {
          g_indoor = v != 0;
        }
      else if (sscanf(line, "gpssim %d", &v) == 1)
        {
          g_gpssim = v != 0;
        }
      else if (sscanf(line, "screenoff %d", &v) == 1)
        {
          g_screenoff_min = v;
        }
      else if (sscanf(line, "autostart %31s", auto_buf) == 1)
        {
          strlcpy(g_autostart, auto_buf, sizeof(g_autostart));
        }
      else if (sscanf(line, "units %d", &v) == 1)
        {
          g_imperial = v != 0;
        }
      else if (sscanf(line, "utcoff %d", &v) == 1)
        {
          g_utcoff_min = v;
        }
      else if (sscanf(line, "batcap %d", &v) == 1 && v >= 300 && v <= 900)
        {
          int pfd = open("/dev/power", O_WRONLY);

          g_bat_cap = v;
          if (pfd >= 0)
            {
              dprintf(pfd, "cap %d\n", v);    /* the gauge's learned value */
              close(pfd);
            }
        }
      else if (sscanf(line, "brightness %d", &v) == 1)
        {
          int fd = open("/dev/backlight", O_WRONLY);

          if (fd >= 0)
            {
              char b[8];

              write(fd, b, snprintf(b, sizeof(b), "%d", v));
              close(fd);
            }
        }
      else if (sscanf(line, "calib %ld %ld %ld %ld %ld %ld", &c[0], &c[1],
                      &c[2], &c[3], &c[4], &c[5]) == 6)
        {
          int32_t cal[6];
          int fd = open("/dev/input0", O_RDONLY);

          for (int i = 0; i < 6; i++)
            {
              cal[i] = (int32_t)c[i];
            }

          if (fd >= 0)
            {
              ioctl(fd, TSIOC_SETCALIB, (unsigned long)cal);
              close(fd);
            }
        }
    }

  fclose(f);
  printf("home: settings loaded from %s\n", path);
}

/****************************************************************************
 * Touch calibration
 *
 * Five targets.  The driver's current (screen-space) output for each tap is
 * averaged, a least-squares affine correction screen -> screen is fitted and
 * composed with the driver's matrix (raw ADC -> screen, >> 16), and the
 * result is installed with TSIOC_SETCALIB.  It is also printed to the
 * console so it can be made the built-in default.
 ****************************************************************************/

#define CAL_N 5

static const int16_t g_cal_tx[CAL_N] = { 40, 440, 440,  40, 240 };
static const int16_t g_cal_ty[CAL_N] = { 40,  40, 232, 232, 136 };

struct calib_s
{
  lv_obj_t *scr;
  lv_obj_t *target;
  lv_obj_t *label;
  int       step;
  int       nsamp;
  int32_t   sx;
  int32_t   sy;
  double    mx[CAL_N];
  double    my[CAL_N];
};

static struct calib_s g_cb;

static void calib_show_target(void)
{
  lv_obj_set_pos(g_cb.target, g_cal_tx[g_cb.step] - 20,
                 g_cal_ty[g_cb.step] - 20);
  lv_label_set_text_fmt(g_cb.label,
                        "Tap and hold the centre of the target\n"
                        "with the stylus, then lift.   (%d of %d)",
                        g_cb.step + 1, CAL_N);
}

/* Solve the 3x3 normal equations for v = A*x + B*y + C. */

static bool fit3(const double *x, const double *y, const int16_t *v,
                 double out[3])
{
  double m[3][3] = { { 0 } };
  double r[3] = { 0 };

  for (int i = 0; i < CAL_N; i++)
    {
      double row[3] = { x[i], y[i], 1.0 };

      for (int j = 0; j < 3; j++)
        {
          for (int k = 0; k < 3; k++)
            {
              m[j][k] += row[j] * row[k];
            }

          r[j] += row[j] * v[i];
        }
    }

  double d = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
             m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
             m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);

  if (d > -1e-9 && d < 1e-9)
    {
      return false;
    }

  for (int c = 0; c < 3; c++)
    {
      double t[3][3];

      memcpy(t, m, sizeof(t));
      for (int j = 0; j < 3; j++)
        {
          t[j][c] = r[j];
        }

      out[c] = (t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) -
                t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0]) +
                t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0])) / d;
    }

  return true;
}

static void calib_finish(void)
{
  double cx[3];
  double cy[3];
  int32_t old[6];
  int32_t nw[6];
  enum settings_where_e saved;
  double err = 0;
  int fd;

  lv_obj_add_flag(g_cb.target, LV_OBJ_FLAG_HIDDEN);
  lv_obj_remove_flag(g_cb.scr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);

  if (!fit3(g_cb.mx, g_cb.my, g_cal_tx, cx) ||
      !fit3(g_cb.mx, g_cb.my, g_cal_ty, cy) ||
      cx[0] < 0.5 || cx[0] > 2.0 || cy[1] < 0.5 || cy[1] > 2.0)
    {
      lv_label_set_text(g_cb.label, "Calibration failed (taps too far off).\n"
                                    "Press Home and try again.");
      return;
    }

  for (int i = 0; i < CAL_N; i++)
    {
      double ex = cx[0] * g_cb.mx[i] + cx[1] * g_cb.my[i] + cx[2] - g_cal_tx[i];
      double ey = cy[0] * g_cb.mx[i] + cy[1] * g_cb.my[i] + cy[2] - g_cal_ty[i];

      err += ex * ex + ey * ey;
    }

  err = sqrt(err / CAL_N);

  fd = open("/dev/input0", O_RDONLY | O_NONBLOCK);
  if (fd < 0 || ioctl(fd, TSIOC_GETCALIB, (unsigned long)old) < 0)
    {
      lv_label_set_text(g_cb.label, "Cannot read the driver calibration.");
      if (fd >= 0)
        {
          close(fd);
        }

      return;
    }

  nw[0] = (int32_t)lround(cx[0] * old[0] + cx[1] * old[3]);
  nw[1] = (int32_t)lround(cx[0] * old[1] + cx[1] * old[4]);
  nw[2] = (int32_t)lround(cx[0] * old[2] + cx[1] * old[5] + cx[2] * 65536.0);
  nw[3] = (int32_t)lround(cy[0] * old[0] + cy[1] * old[3]);
  nw[4] = (int32_t)lround(cy[0] * old[1] + cy[1] * old[4]);
  nw[5] = (int32_t)lround(cy[0] * old[2] + cy[1] * old[5] + cy[2] * 65536.0);

  ioctl(fd, TSIOC_SETCALIB, (unsigned long)nw);
  close(fd);
  saved = settings_save();

  printf("home: calib %ld, %ld, %ld, %ld, %ld, %ld  (fit error %d px)\n",
         (long)nw[0], (long)nw[1], (long)nw[2], (long)nw[3], (long)nw[4],
         (long)nw[5], (int)(err + 0.5));

  lv_label_set_text_fmt(g_cb.label,
                        LV_SYMBOL_OK " Calibrated (fit error %d.%d px).\n"
                        "%s",
                        (int)err, (int)(err * 10) % 10,
                        saved == SAVED_EMMC ?
                        "Saved to the built-in memory; press Home, then "
                        "try Touch test." :
                        saved == SAVED_SD ?
                        "Saved to the SD card; press Home, then try "
                        "Touch test." :
                        "NOT saved: active until the next restart.");
}

static void calib_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);
  lv_point_t p;

  if (g_cb.step >= CAL_N)
    {
      return;
    }

  if (code == LV_EVENT_PRESSED)
    {
      g_cb.nsamp = 0;
      g_cb.sx = g_cb.sy = 0;
      lv_obj_set_style_border_color(g_cb.target,
                                    lv_palette_main(LV_PALETTE_YELLOW), 0);
      return;
    }

  if (code == LV_EVENT_PRESSING)
    {
      lv_indev_get_point(lv_indev_active(), &p);
      g_cb.nsamp++;
      if (g_cb.nsamp > 3)                       /* skip landing samples */
        {
          g_cb.sx += p.x;
          g_cb.sy += p.y;
        }

      return;
    }

  /* RELEASED */

  lv_obj_set_style_border_color(g_cb.target, lv_color_white(), 0);
  if (g_cb.nsamp < 6)
    {
      lv_label_set_text(g_cb.label, "Hold a little longer, then lift.");
      return;
    }

  g_cb.mx[g_cb.step] = (double)g_cb.sx / (g_cb.nsamp - 3);
  g_cb.my[g_cb.step] = (double)g_cb.sy / (g_cb.nsamp - 3);
  g_cb.step++;

  if (g_cb.step < CAL_N)
    {
      calib_show_target();
    }
  else
    {
      calib_finish();
    }
}

static void open_calibrate(void)
{
  memset(&g_cb, 0, sizeof(g_cb));
  g_cb.scr = app_screen(lv_color_black());
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);   /* no stray taps */

  lv_obj_add_flag(g_cb.scr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_cb.scr, calib_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(g_cb.scr, calib_cb, LV_EVENT_PRESSING, NULL);
  lv_obj_add_event_cb(g_cb.scr, calib_cb, LV_EVENT_RELEASED, NULL);

  /* Target: ring with a cross */

  g_cb.target = lv_obj_create(g_cb.scr);
  lv_obj_set_size(g_cb.target, 41, 41);
  lv_obj_set_style_radius(g_cb.target, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(g_cb.target, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_color(g_cb.target, lv_color_white(), 0);
  lv_obj_set_style_border_width(g_cb.target, 2, 0);
  lv_obj_set_style_pad_all(g_cb.target, 0, 0);
  lv_obj_remove_flag(g_cb.target, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(g_cb.target, LV_OBJ_FLAG_SCROLLABLE);

  for (int i = 0; i < 2; i++)
    {
      lv_obj_t *l = lv_obj_create(g_cb.target);

      lv_obj_set_size(l, i ? 1 : 41, i ? 41 : 1);
      lv_obj_set_style_border_width(l, 0, 0);
      lv_obj_set_style_radius(l, 0, 0);
      lv_obj_set_style_bg_color(l, lv_palette_main(LV_PALETTE_RED), 0);
      lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_center(l);
    }

  g_cb.label = lv_label_create(g_cb.scr);
  lv_obj_set_style_text_color(g_cb.label, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_cb.label, &UI_FONT_16, 0);
  lv_obj_set_style_text_align(g_cb.label, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(g_cb.label, LV_ALIGN_CENTER, 0, 50);

  calib_show_target();
}

/****************************************************************************
 * Files: read-only browser for the GARMIN volume (/mnt/garmin)
 ****************************************************************************/

#define FILES_ROOT   "/mnt"
#define FILES_MAX    200
#define FILES_NAMELEN 64
#define VIEW_MAX     6144

struct fentry_s
{
  char     name[FILES_NAMELEN];
  bool     dir;
  uint32_t size;
};

struct files_s
{
  lv_obj_t *scr;
  lv_obj_t *title;
  lv_obj_t *list;
  lv_obj_t *viewer;
  lv_obj_t *pic;                     /* picture viewer (full screen) */
  lv_obj_t *pic_img;
  lv_obj_t *pic_lbl;
  int       pic_idx;
  bool      pic_swiped;
  char      path[256];
  int       n;
  struct fentry_s e[FILES_MAX];
};

static struct files_s *g_fl;

static int fentry_cmp(const void *a, const void *b)
{
  const struct fentry_s *x = a;
  const struct fentry_s *y = b;

  if (x->dir != y->dir)
    {
      return x->dir ? -1 : 1;
    }

  return strcasecmp(x->name, y->name);
}

static void files_fill(void);

static void files_size_str(char *buf, size_t len, uint32_t size)
{
  if (size >= 1024 * 1024)
    {
      snprintf(buf, len, "%lu.%lu MB", (unsigned long)(size >> 20),
               (unsigned long)((size >> 10) % 1024 * 10 / 1024));
    }
  else if (size >= 1024)
    {
      snprintf(buf, len, "%lu KB", (unsigned long)(size >> 10));
    }
  else
    {
      snprintf(buf, len, "%lu B", (unsigned long)size);
    }
}

static bool files_is_text(const char *name)
{
  static const char *ext[] =
  {
    ".txt", ".xml", ".inf", ".ver", ".ini", ".gpx", ".csv", ".htm", ".html",
    ".log", ".cfg", ".json", ".md"
  };

  const char *dot = strrchr(name, '.');

  for (int i = 0; dot && i < (int)(sizeof(ext) / sizeof(ext[0])); i++)
    {
      if (strcasecmp(dot, ext[i]) == 0)
        {
          return true;
        }
    }

  return false;
}

static bool files_is_image(const char *name)
{
  static const char *ext[] =
  {
    ".png", ".bmp", ".jpg", ".jpeg"
  };

  const char *dot = strrchr(name, '.');

  for (int i = 0; dot && i < (int)(sizeof(ext) / sizeof(ext[0])); i++)
    {
      if (strcasecmp(dot, ext[i]) == 0)
        {
          return true;
        }
    }

  return false;
}

/* Never delete an object while it is still dispatching its own event. */

static void viewer_close_cb(lv_event_t *e)
{
  if (g_fl->viewer)
    {
      lv_obj_delete_async(g_fl->viewer);
      g_fl->viewer = NULL;
    }
}

/* ---- picture viewer ----------------------------------------------------- */

#define PIC_MAX_PIXELS  (1024 * 1024)        /* decoded ARGB8888 = 4 MB max */

static char g_pic_src[340];

/* JPEGs (camera photos are many megapixels) are decoded here with TJpgDec's
 * 1/2..1/8 descaling straight to RGB565, so a 12 MP photo needs < 1 MB.
 */

static lv_image_dsc_t g_jpg_dsc;
static uint16_t *g_jpg_buf;

struct jpg_dev_s
{
  int       fd;
  uint16_t *dst;
  uint32_t  w;
  uint32_t  h;
};

static size_t jpg_in(JDEC *jd, uint8_t *buf, size_t n)
{
  struct jpg_dev_s *d = jd->device;

  if (buf != NULL)
    {
      ssize_t r = read(d->fd, buf, n);
      return r > 0 ? (size_t)r : 0;
    }

  return lseek(d->fd, n, SEEK_CUR) >= 0 ? n : 0;
}

static int jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
  struct jpg_dev_s *d = jd->device;
  const uint8_t *p = bitmap;

  for (uint32_t y = r->top; y <= r->bottom; y++)
    {
      for (uint32_t x = r->left; x <= r->right; x++, p += 3)
        {
          if (x < d->w && y < d->h)
            {
              d->dst[y * d->w + x] = ((p[0] & 0xf8) << 8) |
                                     ((p[1] & 0xfc) << 3) | (p[2] >> 3);
            }
        }
    }

  return 1;
}

static void jpg_free(void)
{
  if (g_jpg_buf != NULL)
    {
      lv_image_cache_drop(&g_jpg_dsc);
      free(g_jpg_buf);
      g_jpg_buf = NULL;
    }
}

/* Returns 0 and fills g_jpg_dsc, or a negative value; ow, oh = original size. */

static int jpg_load(const char *path, uint32_t *ow, uint32_t *oh)
{
  struct jpg_dev_s dev;
  JDEC jd;
  void *work;
  uint8_t sc = 0;
  int ret = -1;

  dev.fd = open(path, O_RDONLY);
  if (dev.fd < 0)
    {
      return -1;
    }

  JRESULT rc = JDR_MEM1;

  work = malloc(16384);
  if (work != NULL)
    {
      rc = jd_prepare(&jd, jpg_in, work, 16384, &dev);
    }

  if (rc != JDR_OK)
    {
      printf("home: jpeg prepare %s: error %d\n", path, (int)rc);
    }
  else
    {
      *ow = jd.width;
      *oh = jd.height;
      while (sc < 3 && ((jd.width >> sc) > 2 * SCR_W ||
                        (jd.height >> sc) > 2 * SCR_H))
        {
          sc++;
        }

      dev.w = (jd.width + (1u << sc) - 1) >> sc;
      dev.h = (jd.height + (1u << sc) - 1) >> sc;
      g_jpg_buf = calloc(dev.w * dev.h, 2);
      dev.dst = g_jpg_buf;
      rc = g_jpg_buf != NULL ? jd_decomp(&jd, jpg_out, sc) : JDR_MEM1;
      printf("home: jpeg %ux%u scale 1/%d -> %lux%lu: %d\n", jd.width,
             jd.height, 1 << sc, (unsigned long)dev.w, (unsigned long)dev.h,
             (int)rc);
      if (rc == JDR_OK)
        {
          memset(&g_jpg_dsc, 0, sizeof(g_jpg_dsc));
          g_jpg_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
          g_jpg_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
          g_jpg_dsc.header.w      = dev.w;
          g_jpg_dsc.header.h      = dev.h;
          g_jpg_dsc.header.stride = dev.w * 2;
          g_jpg_dsc.data_size     = dev.w * dev.h * 2;
          g_jpg_dsc.data          = (const uint8_t *)g_jpg_buf;
          ret = 0;
        }
      else
        {
          jpg_free();
        }
    }

  free(work);
  close(dev.fd);
  return ret;
}

static bool files_is_jpeg(const char *name)
{
  const char *dot = strrchr(name, '.');

  return dot != NULL && (strcasecmp(dot, ".jpg") == 0 ||
                         strcasecmp(dot, ".jpeg") == 0);
}

static void pic_show(int idx)
{
  lv_image_header_t hdr;
  const void *src = g_pic_src;
  uint32_t ow = 0;
  uint32_t oh = 0;
  int count = 0;
  int pos = 0;

  for (int i = 0; i < g_fl->n; i++)
    {
      if (!g_fl->e[i].dir && files_is_image(g_fl->e[i].name))
        {
          count++;
          if (i == idx)
            {
              pos = count;
            }
        }
    }

  g_fl->pic_idx = idx;
  lv_image_set_src(g_fl->pic_img, NULL);
  jpg_free();

  if (files_is_jpeg(g_fl->e[idx].name))
    {
      snprintf(g_pic_src, sizeof(g_pic_src), "%s/%s", g_fl->path,
               g_fl->e[idx].name);
      if (jpg_load(g_pic_src, &ow, &oh) < 0)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl,
                                "%s   %d/%d   cannot decode (progressive?)",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      hdr = g_jpg_dsc.header;
      src = &g_jpg_dsc;
    }
  else
    {
      snprintf(g_pic_src, sizeof(g_pic_src), "A:%s/%s", g_fl->path,
               g_fl->e[idx].name);
      uint32_t t0 = lv_tick_get();
      lv_result_t info_ok = lv_image_decoder_get_info(g_pic_src, &hdr);
      printf("home: info %s: %lu ms\n", g_pic_src,
             (unsigned long)lv_tick_elaps(t0));
      if (info_ok != LV_RESULT_OK ||
          hdr.w == 0 || hdr.h == 0)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   cannot decode",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      if ((uint32_t)hdr.w * hdr.h > PIC_MAX_PIXELS)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl,
                                "%s   %d/%d   %dx%d too large",
                                g_fl->e[idx].name, pos, count, hdr.w, hdr.h);
          return;
        }

      /* Decode once into our own RAM copy: displaying the file path made
       * LVGL re-read and re-decode it from the card on redraws (slow and
       * laggy from the microSD).
       */

      lv_image_decoder_dsc_t dd;

      t0 = lv_tick_get();
      lv_result_t open_ok = lv_image_decoder_open(&dd, g_pic_src, NULL);
      printf("home: decode %lu ms\n", (unsigned long)lv_tick_elaps(t0));
      if (open_ok != LV_RESULT_OK || dd.decoded == NULL)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   cannot decode",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      g_jpg_buf = malloc(dd.decoded->data_size);
      if (g_jpg_buf != NULL)
        {
          memcpy(g_jpg_buf, dd.decoded->data, dd.decoded->data_size);
          memset(&g_jpg_dsc, 0, sizeof(g_jpg_dsc));
          g_jpg_dsc.header    = dd.decoded->header;
          g_jpg_dsc.data_size = dd.decoded->data_size;
          g_jpg_dsc.data      = (const uint8_t *)g_jpg_buf;
        }

      lv_image_decoder_close(&dd);
      lv_image_cache_drop(g_pic_src);
      if (g_jpg_buf == NULL)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   out of memory",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      ow = hdr.w;
      oh = hdr.h;
      hdr = g_jpg_dsc.header;
      src = &g_jpg_dsc;
    }

  /* Fit to the screen; small pictures are enlarged by a whole factor
   * (max 4x) so icons stay crisp.
   */

  uint32_t sx = (uint32_t)SCR_W * 256 / hdr.w;
  uint32_t sy = (uint32_t)SCR_H * 256 / hdr.h;
  uint32_t scale = sx < sy ? sx : sy;

  if (scale > 256)
    {
      scale = (scale / 256) * 256;
      if (scale > 4 * 256)
        {
          scale = 4 * 256;
        }
    }

  lv_image_set_src(g_fl->pic_img, src);
  lv_image_set_pivot(g_fl->pic_img, 0, 0);
  lv_image_set_scale(g_fl->pic_img, scale);
  lv_obj_set_pos(g_fl->pic_img,
                 ((int32_t)SCR_W - (int32_t)(hdr.w * scale / 256)) / 2,
                 ((int32_t)SCR_H - (int32_t)(hdr.h * scale / 256)) / 2);

  lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   %lux%lu",
                        g_fl->e[idx].name, pos, count, (unsigned long)ow,
                        (unsigned long)oh);
}

static void pic_step(int dir)
{
  for (int k = 1; k <= g_fl->n; k++)
    {
      int i = ((g_fl->pic_idx + dir * k) % g_fl->n + g_fl->n) % g_fl->n;

      if (!g_fl->e[i].dir && files_is_image(g_fl->e[i].name))
        {
          pic_show(i);
          return;
        }
    }
}

static void pic_close(void)
{
  if (g_fl->pic != NULL)
    {
      lv_image_set_src(g_fl->pic_img, NULL);
      jpg_free();
      lv_obj_delete_async(g_fl->pic);
      g_fl->pic = NULL;
    }
}

static void pic_event_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);

  if (code == LV_EVENT_PRESSED)
    {
      g_fl->pic_swiped = false;
    }
  else if (code == LV_EVENT_GESTURE)
    {
      lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());

      if (d == LV_DIR_LEFT || d == LV_DIR_RIGHT)
        {
          g_fl->pic_swiped = true;
          lv_indev_wait_release(lv_indev_active());
          pic_step(d == LV_DIR_LEFT ? 1 : -1);
        }
    }
  else if (code == LV_EVENT_CLICKED && !g_fl->pic_swiped)
    {
      lv_point_t p;

      lv_indev_get_point(lv_indev_active(), &p);
      if (p.x < SCR_W / 4)
        {
          pic_step(-1);
        }
      else if (p.x >= SCR_W * 3 / 4)
        {
          pic_step(1);
        }
      else
        {
          pic_close();
        }
    }
}

static void pic_open(int idx)
{
  uint32_t t0 = lv_tick_get();

  g_fl->pic = lv_obj_create(g_fl->scr);
  lv_obj_remove_style_all(g_fl->pic);
  lv_obj_set_size(g_fl->pic, SCR_W, SCR_H);
  lv_obj_set_pos(g_fl->pic, 0, 0);
  lv_obj_set_style_bg_color(g_fl->pic, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_fl->pic, LV_OPA_COVER, 0);
  lv_obj_remove_flag(g_fl->pic, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_add_flag(g_fl->pic, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_fl->pic, pic_event_cb, LV_EVENT_ALL, NULL);

  g_fl->pic_img = lv_image_create(g_fl->pic);

  g_fl->pic_lbl = lv_label_create(g_fl->pic);
  lv_obj_set_width(g_fl->pic_lbl, SCR_W - 70);
  lv_label_set_long_mode(g_fl->pic_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_color(g_fl->pic_lbl, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fl->pic_lbl, &UI_FONT_14, 0);
  lv_obj_set_style_bg_color(g_fl->pic_lbl, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_fl->pic_lbl, LV_OPA_60, 0);
  lv_obj_set_style_pad_all(g_fl->pic_lbl, 4, 0);
  lv_obj_align(g_fl->pic_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);

  pic_show(idx);
  printf("home: [%lu] pic_open total %lu ms\n", (unsigned long)lv_tick_get(), (unsigned long)lv_tick_elaps(t0));
}

static void files_view(const struct fentry_s *fe)
{
  char path[320];
  char sz[24];
  char *buf;
  int fd;
  ssize_t n = 0;

  snprintf(path, sizeof(path), "%s/%s", g_fl->path, fe->name);
  files_size_str(sz, sizeof(sz), fe->size);

  g_fl->viewer = lv_obj_create(g_fl->scr);
  lv_obj_set_size(g_fl->viewer, SCR_W, SCR_H - 44);
  lv_obj_set_pos(g_fl->viewer, 0, 44);
  lv_obj_set_style_radius(g_fl->viewer, 0, 0);
  lv_obj_set_style_bg_color(g_fl->viewer, lv_color_hex(0x0d1013), 0);
  lv_obj_set_style_border_width(g_fl->viewer, 0, 0);

  lv_obj_t *closebtn = lv_button_create(g_fl->viewer);
  lv_obj_set_size(closebtn, 90, 34);
  lv_obj_align(closebtn, LV_ALIGN_TOP_RIGHT, 0, 0);
  lv_obj_add_event_cb(closebtn, viewer_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = lv_label_create(closebtn);
  lv_label_set_text(cl, LV_SYMBOL_CLOSE " Close");
  lv_obj_center(cl);

  lv_obj_t *hdr = lv_label_create(g_fl->viewer);
  lv_obj_set_width(hdr, SCR_W - 140);
  lv_obj_set_style_text_color(hdr, lv_color_hex(0xffd060), 0);
  lv_label_set_long_mode(hdr, LV_LABEL_LONG_DOT);
  lv_label_set_text_fmt(hdr, "%s  (%s)", fe->name, sz);
  lv_obj_set_pos(hdr, 0, 8);

  lv_obj_t *body = lv_label_create(g_fl->viewer);
  lv_obj_set_width(body, SCR_W - 40);
  lv_obj_set_pos(body, 0, 44);
  lv_obj_set_style_text_color(body, lv_color_hex(0xd0d8e0), 0);
  lv_obj_set_style_text_font(body, &UI_FONT_14, 0);

  if (!files_is_text(fe->name))
    {
      lv_label_set_text_fmt(body, "%s\n\nSize: %lu bytes\n"
                            "(no viewer for this file type)", path,
                            (unsigned long)fe->size);
      return;
    }

  buf = malloc(VIEW_MAX + 64);
  fd = open(path, O_RDONLY);
  if (buf != NULL && fd >= 0)
    {
      n = read(fd, buf, VIEW_MAX);
    }

  if (fd >= 0)
    {
      close(fd);
    }

  if (buf == NULL || n < 0)
    {
      lv_label_set_text(body, "Could not read the file.");
      free(buf);
      return;
    }

  for (ssize_t i = 0; i < n; i++)
    {
      unsigned char c = buf[i];

      if (c == '\r')
        {
          buf[i] = ' ';
        }
      else if ((c < 0x20 && c != '\n' && c != '\t') || c >= 0x80)
        {
          buf[i] = '.';
        }
    }

  if ((uint32_t)n < fe->size)
    {
      n += snprintf(buf + n, 64, "\n\n[... first %d bytes shown]", (int)n);
    }

  buf[n] = '\0';
  lv_label_set_text(body, buf);
  free(buf);
}

/* ---- WAV player ------------------------------------------------------- */

static bool files_is_wav(const char *name)
{
  const char *dot = strrchr(name, '.');

  return dot != NULL && strcasecmp(dot, ".wav") == 0;
}

struct wav_s
{
  char          path[340];
  volatile bool stop;
  volatile int  state;                   /* 0 playing, 1 done, <0 error */
  volatile uint32_t played_ms;
  uint32_t      total_ms;
  char          info[96];
  lv_obj_t     *box;
  lv_obj_t     *lbl;
  lv_obj_t     *btnlbl;
  lv_timer_t   *timer;
};

static struct wav_s g_wav;

static uint32_t rd32(const uint8_t *p)
{
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void *wav_thread(void *arg)
{
  struct wav_s *w = arg;
  uint8_t hdr[12];
  uint8_t ck[8];
  uint8_t fmt[16];
  uint32_t datalen = 0;
  int ch = 0;
  int bits = 0;
  uint32_t rate = 0;
  bool havefmt = false;
  static int16_t out[2048];
  static uint8_t in[8192];
  int fd = open(w->path, O_RDONLY);
  int au = open("/dev/audio0", O_WRONLY);

#ifdef CONFIG_AUDIOUTILS_LIBMAD
  mp3_pause(true);
#endif
  if (fd < 0 || au < 0 || read(fd, hdr, 12) != 12 ||
      memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0)
    {
      w->state = -1;
      goto out;
    }

  while (read(fd, ck, 8) == 8)
    {
      uint32_t len = rd32(ck + 4);

      if (memcmp(ck, "fmt ", 4) == 0 && len >= 16)
        {
          read(fd, fmt, 16);
          lseek(fd, len - 16 + (len & 1), SEEK_CUR);
          ch   = fmt[2] | (fmt[3] << 8);
          rate = rd32(fmt + 4);
          bits = fmt[14] | (fmt[15] << 8);
          havefmt = (fmt[0] | (fmt[1] << 8)) == 1;   /* PCM */
        }
      else if (memcmp(ck, "data", 4) == 0)
        {
          datalen = len;
          break;
        }
      else
        {
          lseek(fd, len + (len & 1), SEEK_CUR);
        }
    }

  if (!havefmt || datalen == 0 || (ch != 1 && ch != 2) ||
      (bits != 8 && bits != 16) ||
      ioctl(au, PCMIOC_SETRATE, (unsigned long)rate) < 0)
    {
      snprintf(w->info, sizeof(w->info), "Unsupported: %s%d ch, %d bit, "
               "%lu Hz", havefmt ? "" : "not PCM, ", ch, bits,
               (unsigned long)rate);
      w->state = -2;
      goto out;
    }

  {
    int fsz = ch * bits / 8;              /* bytes per frame */
    uint32_t frames = datalen / fsz;
    uint32_t done = 0;

    w->total_ms = (uint32_t)((uint64_t)frames * 1000 / rate);
    snprintf(w->info, sizeof(w->info), "%lu Hz, %s, %d bit",
             (unsigned long)rate, ch == 2 ? "stereo -> mono" : "mono",
             bits);
    ioctl(au, PCMIOC_SETVOL, (unsigned long)g_volume);

    while (!w->stop && done < frames)
      {
        uint32_t want = frames - done;
        ssize_t n;

        if (want > sizeof(out) / 2)
          {
            want = sizeof(out) / 2;
          }

        n = read(fd, in, want * fsz);
        if (n <= 0)
          {
            break;
          }

        n /= fsz;
        for (ssize_t i = 0; i < n; i++)
          {
            int32_t a;
            int32_t b;

            if (bits == 16)
              {
                a = (int16_t)(in[i * fsz] | (in[i * fsz + 1] << 8));
                b = ch == 2 ? (int16_t)(in[i * fsz + 2] |
                                        (in[i * fsz + 3] << 8)) : a;
              }
            else
              {
                a = ((int32_t)in[i * fsz] - 128) << 8;
                b = ch == 2 ? ((int32_t)in[i * fsz + 1] - 128) << 8 : a;
              }

            out[i] = (int16_t)((a + b) / 2);
          }

        write(au, out, n * 2);
        done += n;
        w->played_ms = (uint32_t)((uint64_t)done * 1000 / rate);
      }

    if (!w->stop)
      {
        ioctl(au, PCMIOC_DRAIN, 0);
      }
  }

  w->state = 1;

out:
  if (fd >= 0)
    {
      close(fd);
    }

  if (au >= 0)
    {
      close(au);
    }

  g_playing = false;
  return NULL;
}

static void wav_ui_tick(lv_timer_t *t)
{
  struct wav_s *w = &g_wav;

  if (w->box == NULL)
    {
      return;
    }

  if (w->state == 0)
    {
      lv_label_set_text_fmt(w->lbl, LV_SYMBOL_PLAY " Playing\n%s\n\n"
                            "%lu:%02lu / %lu:%02lu", w->info,
                            (unsigned long)(w->played_ms / 60000),
                            (unsigned long)(w->played_ms / 1000 % 60),
                            (unsigned long)(w->total_ms / 60000),
                            (unsigned long)(w->total_ms / 1000 % 60));
    }
  else
    {
      lv_label_set_text_fmt(w->lbl, "%s\n%s",
                            w->state == 1 ? LV_SYMBOL_OK " Finished" :
                            LV_SYMBOL_WARNING " Cannot play this file",
                            w->info);
      lv_label_set_text(w->btnlbl, LV_SYMBOL_CLOSE " Close");
    }
}

static void wav_close_cb(lv_event_t *e)
{
  g_wav.stop = true;
  if (g_wav.timer != NULL)
    {
      lv_timer_delete(g_wav.timer);
      g_wav.timer = NULL;
    }

  if (g_wav.box != NULL)
    {
      lv_obj_delete_async(g_wav.box);
      g_wav.box = NULL;
    }
}

static void wav_open(const struct fentry_s *fe)
{
  pthread_attr_t attr;
  pthread_t th;

  if (g_playing)
    {
      return;                            /* previous one still stopping */
    }

  memset(&g_wav, 0, sizeof(g_wav));
  snprintf(g_wav.path, sizeof(g_wav.path), "%s/%s", g_fl->path, fe->name);
  strlcpy(g_wav.info, "", sizeof(g_wav.info));

  g_wav.box = lv_obj_create(g_fl->scr);
  lv_obj_set_size(g_wav.box, LV_MIN(360, SCR_W - 16), 170);
  lv_obj_center(g_wav.box);
  lv_obj_remove_flag(g_wav.box, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *t = lv_label_create(g_wav.box);
  lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
  lv_obj_set_width(t, LV_MIN(320, SCR_W - 56));
  lv_obj_set_style_text_font(t, &UI_FONT_16, 0);
  lv_label_set_text_fmt(t, LV_SYMBOL_AUDIO " %s", fe->name);
  lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 0);

  g_wav.lbl = lv_label_create(g_wav.box);
  lv_obj_align(g_wav.lbl, LV_ALIGN_TOP_LEFT, 0, 28);
  lv_label_set_text(g_wav.lbl, "Starting...");

  lv_obj_t *b = lv_button_create(g_wav.box);
  lv_obj_set_size(b, 110, 36);
  lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_add_event_cb(b, wav_close_cb, LV_EVENT_CLICKED, NULL);
  g_wav.btnlbl = lv_label_create(b);
  lv_label_set_text(g_wav.btnlbl, LV_SYMBOL_STOP " Stop");
  lv_obj_center(g_wav.btnlbl);

  g_wav.timer = lv_timer_create(wav_ui_tick, 250, NULL);

  g_playing = true;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 4096);
  if (pthread_create(&th, &attr, wav_thread, &g_wav) == 0)
    {
      pthread_detach(th);
    }
  else
    {
      g_playing = false;
      g_wav.state = -1;
    }
}

static void files_fill_async(void *arg)
{
  if (g_fl != NULL)
    {
      files_fill();
    }
}

/* The list is rebuilt after the click event has finished: deleting the
 * button that is still dispatching its own event is not safe.
 */

static void files_click_cb(lv_event_t *e)
{
  printf("home: [%lu] tap\n", (unsigned long)lv_tick_get());
  int idx = (int)(intptr_t)lv_event_get_user_data(e);

  if (idx < 0)                                   /* ".." */
    {
      char *slash = strrchr(g_fl->path, '/');

      if (slash != NULL && strcmp(g_fl->path, FILES_ROOT) != 0)
        {
          *slash = '\0';
        }

      lv_async_call(files_fill_async, NULL);
      return;
    }

  struct fentry_s *fe = &g_fl->e[idx];

  if (fe->dir)
    {
      size_t len = strlen(g_fl->path);

      if (len + 1 + strlen(fe->name) < sizeof(g_fl->path))
        {
          snprintf(g_fl->path + len, sizeof(g_fl->path) - len, "/%s",
                   fe->name);
          lv_async_call(files_fill_async, NULL);
        }
    }
  else if (files_is_image(fe->name))
    {
      pic_open(idx);
    }
  else if (files_is_wav(fe->name))
    {
      wav_open(fe);
    }
  else
    {
      files_view(fe);
    }
}

static void files_fill(void)
{
  printf("home: files_fill %s\n", g_fl->path);
  DIR *d;
  struct dirent *de;
  bool root = strcmp(g_fl->path, FILES_ROOT) == 0;

  lv_obj_clean(g_fl->list);
  lv_label_set_text_fmt(g_fl->title, LV_SYMBOL_DRIVE " %s", g_fl->path);

  if (!root)
    {
      lv_obj_t *b = lv_list_add_button(g_fl->list, LV_SYMBOL_UP, "..");
      lv_obj_add_event_cb(b, files_click_cb, LV_EVENT_CLICKED,
                          (void *)(intptr_t)-1);
    }

  g_fl->n = 0;
  d = opendir(g_fl->path);
  if (d == NULL)
    {
      lv_list_add_text(g_fl->list, root ?
                       "No drives mounted." : "Cannot open folder.");
      return;
    }

  while ((de = readdir(d)) != NULL && g_fl->n < FILES_MAX)
    {
      struct fentry_s *fe = &g_fl->e[g_fl->n];
      char full[640];
      struct stat st;

      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
        {
          continue;
        }

      strlcpy(fe->name, de->d_name, sizeof(fe->name));
      snprintf(full, sizeof(full), "%s/%s", g_fl->path, de->d_name);
      if (stat(full, &st) == 0)
        {
          fe->dir  = S_ISDIR(st.st_mode);
          fe->size = (uint32_t)st.st_size;
        }
      else
        {
          fe->dir  = de->d_type == DTYPE_DIRECTORY;
          fe->size = 0;
        }

      g_fl->n++;
    }

  closedir(d);
  qsort(g_fl->e, g_fl->n, sizeof(g_fl->e[0]), fentry_cmp);

  for (int i = 0; i < g_fl->n; i++)
    {
      struct fentry_s *fe = &g_fl->e[i];
      char txt[FILES_NAMELEN + 24];
      char sz[24];
      lv_obj_t *b;

      if (fe->dir)
        {
          b = lv_list_add_button(g_fl->list, LV_SYMBOL_DIRECTORY, fe->name);
        }
      else
        {
          files_size_str(sz, sizeof(sz), fe->size);
          snprintf(txt, sizeof(txt), "%s   (%s)", fe->name, sz);
          b = lv_list_add_button(g_fl->list,
                                 files_is_image(fe->name) ? LV_SYMBOL_IMAGE :
                                 files_is_wav(fe->name) ? LV_SYMBOL_AUDIO :
                                 files_is_text(fe->name) ? LV_SYMBOL_FILE :
                                 LV_SYMBOL_LIST, txt);
        }

      lv_obj_add_event_cb(b, files_click_cb, LV_EVENT_CLICKED,
                          (void *)(intptr_t)i);
    }
}

static void files_delete_cb(lv_event_t *e)
{
  jpg_free();
  g_wav.stop = true;
  if (g_wav.timer != NULL)
    {
      lv_timer_delete(g_wav.timer);
      g_wav.timer = NULL;
    }

  g_wav.box = NULL;
  free(g_fl);
  g_fl = NULL;
}

static void open_files(void)
{
  g_fl = calloc(1, sizeof(*g_fl));
  if (g_fl == NULL)
    {
      return;
    }

  strlcpy(g_fl->path, FILES_ROOT, sizeof(g_fl->path));
  g_fl->scr = app_screen(lv_color_hex(0x15191d));
  lv_obj_add_event_cb(g_fl->scr, files_delete_cb, LV_EVENT_DELETE, NULL);

  g_fl->title = lv_label_create(g_fl->scr);
  lv_obj_set_width(g_fl->title, SCR_W - 90);
  lv_label_set_long_mode(g_fl->title, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_color(g_fl->title, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fl->title, &UI_FONT_20, 0);
  lv_obj_set_pos(g_fl->title, 10, 10);

  g_fl->list = lv_list_create(g_fl->scr);
  lv_obj_set_size(g_fl->list, SCR_W, SCR_H - 44);
  lv_obj_set_pos(g_fl->list, 0, 44);
  lv_obj_set_style_radius(g_fl->list, 0, 0);
  lv_obj_set_style_text_font(g_fl->list, &UI_FONT_16, 0);

  files_fill();
}

/****************************************************************************
 * System info
 ****************************************************************************/

static const char *bat_text(int mv, int pct, int ext)
{
  static char buf[80];

  if (mv < 2000)
    {
      return ext ? "USB, no battery" : "no battery";
    }

  if (pct < 0)
    {
      snprintf(buf, sizeof(buf), "%s, %d.%02d V", ext ? "USB" : "battery",
               mv / 1000, mv % 1000 / 10);
      return buf;
    }

  snprintf(buf, sizeof(buf), "battery %d.%02d V (%d%%), %s", mv / 1000,
           mv % 1000 / 10, pct, ext ? "charging from USB" : "not charging");
  return buf;
}

static void sysinfo_tick(lv_timer_t *t)
{
  lv_obj_t *label = lv_timer_get_user_data(t);
  struct mallinfo mi = mallinfo();
  struct utsname u;
  uint32_t s = uptime_s();
  int pct = 0;
  int ext = 0;
  int mv = 0;
  unsigned long kp;
  unsigned long kl;

  power_read(&pct, &ext, &kp, &kl, &mv);
  uname(&u);
  lv_label_set_text_fmt(label,
    "%s %s  (%s)\n"
#if defined(CONFIG_ARCH_BOARD_NUVI200)
    "Arch: %s  -  nuvi 200, TI OMAP1, ARM926EJ-S\n"
#elif defined(CONFIG_ARCH_CHIP_OMAP16XX)
    "Arch: %s  -  nuvi 350, TI OMAP1, ARM926EJ-S\n"
#else
    "Arch: %s  -  nuvi 52, MediaTek MT3351, ARM1136 @ 468 MHz\n"
#endif
    "Uptime: %luh %02lum %02lus\n"
    "Heap: %lu KB used, %lu KB free of %lu KB\n"
    "LVGL %d.%d.%d  -  display %dx%d RGB565\n"
    "Power: %s",
    u.sysname, u.release, u.version, u.machine,
    (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60),
    (unsigned long)(s % 60),
    (unsigned long)(mi.uordblks / 1024), (unsigned long)(mi.fordblks / 1024),
    (unsigned long)(mi.arena / 1024),
    LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH,
    SCR_W, SCR_H,
    bat_text(mv, pct, ext));
}

static int backlight_get(void)
{
  char buf[8] = { 0 };
  int fd = open("/dev/backlight", O_RDONLY);

  if (fd < 0)
    {
      return 30;
    }

  read(fd, buf, sizeof(buf) - 1);
  close(fd);
  return atoi(buf);
}

static void brightness_cb(lv_event_t *e)
{
  lv_obj_t *sl = lv_event_get_target(e);
  lv_obj_t *val = lv_event_get_user_data(e);
  int v = lv_slider_get_value(sl);
  char buf[8];
  int fd = open("/dev/backlight", O_WRONLY);

  if (fd >= 0)
    {
      write(fd, buf, snprintf(buf, sizeof(buf), "%d", v));
      close(fd);
    }

  lv_label_set_text_fmt(val, "%d%%", v);
}

static void volume_cb(lv_event_t *e)
{
  int v = lv_slider_get_value(lv_event_get_target(e)) * 10;

  g_volume_init = v;
  snd_setvol(v);
  lv_label_set_text_fmt(lv_event_get_user_data(e), "%d", v / 10);
}

static void volume_done_cb(lv_event_t *e)
{
  snd_click();
  settings_save();
}

static void testsound_cb(lv_event_t *e)
{
  snd_melody();
}

static void brightness_save_cb(lv_event_t *e)
{
  settings_save();
}

/****************************************************************************
 * USB drive mode: while this screen is open the GARMIN drive (writable,
 * with CONFIG_MT3351_EMMC_WRITE) and the microSD card (if inserted) belong
 * to the PC; NuttX unmounts them first and mounts them again afterwards.
 * Outside this mode the PC sees the GARMIN drive read-only.
 ****************************************************************************/

static bool usbdrive_sd(void)
{
  char buf[8] = { 0 };
  int fd = open("/dev/usbdrive", O_RDONLY);

  if (fd >= 0)
    {
      read(fd, buf, sizeof(buf) - 1);
      close(fd);
    }

  return buf[0] == '1' && buf[2] == '1';
}

static int usbdrive_set(int on)
{
  int fd = open("/dev/usbdrive", O_WRONLY);
  int ret;

  if (fd < 0)
    {
      return -ENOSYS;                        /* no /dev/usbdrive */
    }

  ret = write(fd, on ? "1" : "0", 1) == 1 ? 0 : -errno;
  close(fd);
  return ret;
}

#ifdef CONFIG_EXAMPLES_NUVIGPS
static bool g_usbdrive_gps_paused;               /* GPS stopped for the mode */
#endif

static void usbdrive_del_cb(lv_event_t *e)
{
  usbdrive_set(0);                               /* card back to NuttX */
#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (g_usbdrive_gps_paused)
    {
      g_usbdrive_gps_paused = false;
      gps_apply();                               /* log file reopens */
    }
#endif
}

/* -EBUSY = a file on the drive is open; the GPS service may hold its log
 * (nuvi 1390: gpslog.txt on the GARMIN drive).  Stop it and try again.
 */

static int usbdrive_on(void)
{
  int ret = usbdrive_set(1);

#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (ret == -EBUSY && !gps_stopped())
    {
      int i;

      gps_stop();
      for (i = 0; i < 40 && !gps_stopped(); i++)
        {
          usleep(100000);
        }

      g_usbdrive_gps_paused = true;
      ret = usbdrive_set(1);
      if (ret < 0)
        {
          g_usbdrive_gps_paused = false;
          gps_apply();
        }
    }
#endif

  return ret;
}

/* The board gives the drive back by itself when the computer ejects it:
 * then leave the screen as if Home had been tapped (usbdrive_del_cb).
 */

static void usbdrive_poll_cb(lv_timer_t *t)
{
  char buf[8] = { 0 };
  int fd = open("/dev/usbdrive", O_RDONLY);

  if (fd < 0)
    {
      return;
    }

  read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (buf[0] == '0')
    {
      lv_timer_pause(t);
      go_home_cb(NULL);
    }
}

static void open_usbdrive(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x182430));
  lv_obj_t *icon = lv_label_create(scr);
  lv_obj_t *msg = lv_label_create(scr);
  int ret = usbdrive_on();

  lv_obj_set_style_text_color(icon, lv_color_hex(0x60c0ff), 0);
  lv_obj_set_style_text_font(icon, &UI_FONT_24, 0);
  lv_label_set_text(icon, LV_SYMBOL_USB);
  lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 30);

  lv_obj_set_width(msg, SCR_W - 40);
  lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_color(msg, lv_color_white(), 0);
  lv_obj_set_style_text_font(msg, &UI_FONT_20, 0);
  lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 100);

  if (ret == 0)
    {
      lv_label_set_text(msg, usbdrive_sd() ?
                        "USB drive mode\n"
                        "The GARMIN drive and the microSD card are now "
                        "drives on your computer.\nEject them there; "
                        "the unit takes them back by itself." :
                        "USB drive mode\n"
                        "The GARMIN drive is now a drive on your computer "
                        "(no microSD card).\nEject it there; the unit "
                        "takes it back by itself (or tap " LV_SYMBOL_HOME
                        ").");
      lv_obj_add_event_cb(scr, usbdrive_del_cb, LV_EVENT_DELETE, NULL);
      owned_timer(scr, usbdrive_poll_cb, 500, NULL);
    }
  else if (ret == -ENOENT)
    {
      lv_label_set_text(msg, "No microSD card inserted.\n"
                        "Insert one, restart, then try again.");
    }
  else if (ret == -ENOSYS)
    {
      lv_label_set_text(msg, "This NuttX build has no USB drive support.");
    }
  else
    {
      lv_label_set_text_fmt(msg, "Could not hand the card over (%d).\n"
                            "Is a file on it still open?", ret);
    }
}

static void __attribute__((unused)) usbdrive_btn_cb(lv_event_t *e)
{
  snd_click();
  open_usbdrive();
}

/****************************************************************************
 * Software update: a staged nuvi52_update.nvu (GARMIN drive or microSD
 * card, made with tools/mkupdate.py) is installed by /dev/fwupdate (see
 * fwu.c).  The unit must be on external power; the Home button and the
 * power menu's Restart are unavailable while it runs.
 ****************************************************************************/

static bool power_read(int *pct, int *ext, unsigned long *presses,
                       unsigned long *longs, int *mv);
static void restart_cb(lv_event_t *e);

static struct fwu_progress_s g_fwup;
static char g_fwu_path[64];
static struct nvu_header_s g_fwu_hdr;
static volatile bool g_fwu_busy;

static struct
{
  lv_obj_t *scr;
  lv_obj_t *bar;
  lv_obj_t *label;
  lv_obj_t *btn;
  lv_obj_t *btnlabel;
  uint32_t t_done;
  bool shown;
} g_fwui;

static void *fwu_thread(void *arg)
{
  fwu_run(g_fwu_path, FWU_REAL, &g_fwup);
  if (g_fwup.phase == FWU_DONE)
    {
      char done[72];

      snprintf(done, sizeof(done), "%s.done", g_fwu_path);
      unlink(done);
      rename(g_fwu_path, done);              /* don't offer it again */
      sync();
    }

  printf("home: update %s: %s", g_fwup.phase == FWU_DONE ? "installed" :
         "FAILED", g_fwup.status);
  g_fwu_busy = false;
  return NULL;
}

static unsigned long fwu_field(const char *st, const char *key)
{
  const char *p = strstr(st, key);

  return p != NULL ? strtoul(p + strlen(key), NULL, 10) : 0;
}

static void fwu_close_cb(lv_event_t *e)
{
  go_home_cb(e);
}

static void fwu_start(void);

static void fwu_retry_cb(lv_event_t *e)
{
  fwu_start();
}

static void fwu_tick(lv_timer_t *t)
{
  char st[200];
  char state[48] = "";
  int pct = 0;

  switch (g_fwup.phase)
    {
      case FWU_LOADING:
        pct = g_fwup.total ? (int)(20ull * g_fwup.loaded / g_fwup.total) : 0;
        lv_label_set_text(g_fwui.label, "Loading the update...");
        break;

      case FWU_CHECKING:
        pct = 20;
        lv_label_set_text(g_fwui.label, "Checking the update...");
        break;

      case FWU_WRITING:
        if (fwu_status(st, sizeof(st)) == 0)
          {
            unsigned long done = fwu_field(st, " done=");
            unsigned long total = fwu_field(st, " total=");

            pct = 20 + (total ? (int)(80ull * done / total) : 0);
            lv_label_set_text(g_fwui.label,
                              strstr(st, "state=verifying") ?
                              "Checking what was written...\n"
                              "Do not unplug the unit." :
                              "Installing...\nDo not unplug the unit.");
          }
        break;

      case FWU_DONE:
        if (g_fwu_busy)
          {
            return;                          /* thread still finishing */
          }

        pct = 100;
        if (g_fwui.t_done == 0)
          {
            g_fwui.t_done = lv_tick_get();
            lv_label_set_text(g_fwui.btnlabel, LV_SYMBOL_REFRESH " Restart");
            lv_obj_add_event_cb(g_fwui.btn, restart_cb, LV_EVENT_CLICKED,
                                NULL);
            lv_obj_remove_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
          }

        {
          uint32_t left = 5 - lv_tick_elaps(g_fwui.t_done) / 1000;

          lv_label_set_text_fmt(g_fwui.label,
                                LV_SYMBOL_OK " Update installed (%s).\n"
                                "Restarting in %lu s...",
                                g_fwu_hdr.version, (unsigned long)left);
          if (lv_tick_elaps(g_fwui.t_done) >= 5000)
            {
              lv_timer_delete(t);
              restart_cb(NULL);
            }
        }
        break;

      case FWU_FAILED:
        if (g_fwu_busy || !lv_obj_has_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN))
          {
            return;
          }

        {
          const char *a = strstr(g_fwup.status, "state=");
          const char *b = a != NULL ? strstr(a, " len=") : NULL;

          if (a != NULL && b != NULL && b - a - 6 < (int)sizeof(state))
            {
              memcpy(state, a + 6, b - a - 6);
              state[b - a - 6] = '\0';
            }
        }

        if (fwu_field(g_fwup.status, " bootable=") == 1 ||
            strstr(g_fwup.status, "state=bad") != NULL)
          {
            lv_label_set_text_fmt(g_fwui.label,
                                  LV_SYMBOL_WARNING " Update not installed "
                                  "(%s, %d).\nNothing was changed; this "
                                  "version keeps running.",
                                  state, g_fwup.err);
            lv_label_set_text(g_fwui.btnlabel, "Close");
            lv_obj_add_event_cb(g_fwui.btn, fwu_close_cb, LV_EVENT_CLICKED,
                                NULL);
          }
        else
          {
            lv_label_set_text_fmt(g_fwui.label,
                                  LV_SYMBOL_WARNING " Installing FAILED "
                                  "(%s, %d).\nDo NOT restart: tap Retry "
                                  "(keep it plugged in).\nIf it keeps "
                                  "failing, re-flash it from the PC.",
                                  state, g_fwup.err);
            lv_label_set_text(g_fwui.btnlabel, LV_SYMBOL_REFRESH " Retry");
            lv_obj_add_event_cb(g_fwui.btn, fwu_retry_cb, LV_EVENT_CLICKED,
                                NULL);
          }

        lv_obj_remove_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
        lv_timer_delete(t);
        return;

      default:
        break;
    }

  lv_bar_set_value(g_fwui.bar, pct, LV_ANIM_OFF);
}

static void fwu_start(void)
{
  pthread_attr_t attr;
  pthread_t th;
  unsigned long a;
  unsigned long b;
  int pct;
  int ext = 0;
  int mv;

  if (g_fwu_busy)
    {
      return;
    }

  if (!power_read(&pct, &ext, &a, &b, &mv) || !ext)
    {
      lv_obj_t *mb = lv_msgbox_create(NULL);

      lv_msgbox_add_title(mb, LV_SYMBOL_WARNING " Software update");
      lv_msgbox_add_text(mb, "Plug the unit into USB power first, "
                             "then try again.");
      lv_msgbox_add_close_button(mb);
      lv_obj_set_width(mb, LV_MIN(380, SCR_W - 16));
      lv_obj_center(mb);
      return;
    }

  g_fwui.scr = app_screen(lv_color_hex(0x182430));
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);   /* no way out */

  lv_obj_t *title = lv_label_create(g_fwui.scr);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &UI_FONT_24, 0);
  lv_label_set_text_fmt(title, LV_SYMBOL_DOWNLOAD " Update to %s",
                        g_fwu_hdr.version);
  lv_obj_set_pos(title, 16, 14);

  g_fwui.bar = lv_bar_create(g_fwui.scr);
  lv_obj_set_size(g_fwui.bar, SCR_W - 40, 22);
  lv_obj_set_pos(g_fwui.bar, 20, 70);
  lv_bar_set_range(g_fwui.bar, 0, 100);

  g_fwui.label = lv_label_create(g_fwui.scr);
  lv_obj_set_width(g_fwui.label, SCR_W - 40);
  lv_obj_set_style_text_color(g_fwui.label, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fwui.label, &UI_FONT_20, 0);
  lv_obj_set_pos(g_fwui.label, 20, 110);
  lv_label_set_text(g_fwui.label, "Starting...");

  g_fwui.btn = lv_button_create(g_fwui.scr);
  lv_obj_set_size(g_fwui.btn, 160, 44);
  lv_obj_align(g_fwui.btn, LV_ALIGN_BOTTOM_MID, 0, -14);
  g_fwui.btnlabel = lv_label_create(g_fwui.btn);
  lv_obj_center(g_fwui.btnlabel);
  lv_obj_add_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
  g_fwui.t_done = 0;

  memset(&g_fwup, 0, sizeof(g_fwup));
  g_fwup.phase = FWU_LOADING;
  g_fwu_busy = true;
  printf("home: installing update %s from %s\n", g_fwu_hdr.version,
         g_fwu_path);

  /* Below the launcher (90): the install is pure CPU (polled eMMC) and a
   * default-priority (100) thread starved the UI until it was done.
   */

  struct sched_param sp;

  sp.sched_priority = 60;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 4096);
  pthread_attr_setschedpolicy(&attr, SCHED_RR);
  pthread_attr_setschedparam(&attr, &sp);
  pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
  if (pthread_create(&th, &attr, fwu_thread, NULL) != 0)
    {
      g_fwu_busy = false;
      g_fwup.phase = FWU_FAILED;
      g_fwup.err = -ENOMEM;
    }
  else
    {
      pthread_detach(th);
    }

  owned_timer(g_fwui.scr, fwu_tick, 200, NULL);
}

static void fwu_install_cb(lv_event_t *e)
{
  lv_obj_add_state(lv_event_get_target(e), LV_STATE_DISABLED); /* once */
  lv_msgbox_close_async(lv_event_get_user_data(e));
  fwu_start();
}

static void fwu_cancel_cb(lv_event_t *e)
{
  lv_msgbox_close(lv_event_get_user_data(e));
}

static void fwu_btn_cb(lv_event_t *e)
{
  lv_obj_t *mb = lv_msgbox_create(NULL);
  lv_obj_t *b;
  char text[200];

  snd_click();
  snprintf(text, sizeof(text),
           "Install version %s from the %s?\n\n"
           "Keep the unit plugged in. It takes about a minute, then the "
           "unit restarts.",
           g_fwu_hdr.version,
           strncmp(g_fwu_path, "/mnt/sd", 7) == 0 ? "microSD card" :
           "built-in memory");
  lv_msgbox_add_title(mb, LV_SYMBOL_DOWNLOAD " Software update");
  lv_msgbox_add_text(mb, text);
  b = lv_msgbox_add_footer_button(mb, "Cancel");
  lv_obj_add_event_cb(b, fwu_cancel_cb, LV_EVENT_CLICKED, mb);
  b = lv_msgbox_add_footer_button(mb, "Install");
  lv_obj_set_style_bg_color(b, lv_palette_main(LV_PALETTE_GREEN), 0);
  lv_obj_add_event_cb(b, fwu_install_cb, LV_EVENT_CLICKED, mb);
  lv_obj_set_width(mb, LV_MIN(420, SCR_W - 16));
  lv_obj_center(mb);
}

/****************************************************************************
 * Settings: categories on the left, the selected page on the right
 ****************************************************************************/

#define SET_NAV_W   (SCR_SMALL ? 44 : 124)  /* small: icons only */
#define SET_NAV_H   ((SCR_H - 46) / SET_NPAGES < 32 ? \
                     (SCR_H - 46) / SET_NPAGES : 32)
#define SET_X       (SET_NAV_W + 12)
#define SET_W       (SCR_W - SET_X - 8)

enum set_page_e
{
  SET_DISPLAY = 0,
  SET_SOUND,
  SET_GPS,
#ifdef CONFIG_NET_SLIP
  SET_NETWORK,
#endif
  SET_TOUCH,
  SET_STORAGE,
  SET_BATTERY,
  SET_ABOUT,
  SET_NPAGES
};

static const char * const g_set_names[SET_NPAGES] =
{
  LV_SYMBOL_IMAGE " Display", LV_SYMBOL_AUDIO " Sound",
  LV_SYMBOL_GPS " GPS & time",
#ifdef CONFIG_NET_SLIP
  LV_SYMBOL_WIFI " Network",
#endif
  LV_SYMBOL_EDIT " Touch",
  LV_SYMBOL_DRIVE " Storage", LV_SYMBOL_BATTERY_2 " Battery",
  LV_SYMBOL_LIST " About"
};

static struct
{
  lv_obj_t *panel;
  lv_obj_t *title;
  lv_obj_t *nav[SET_NPAGES];
  lv_obj_t *tzlabel;
  lv_obj_t *gpsinfo;
} g_set;

static const uint8_t g_screenoff_opts[] = { 0, 1, 5, 15, 60 };

static lv_obj_t *set_label(lv_obj_t *parent, const lv_font_t *font,
                           uint32_t color, int x, int y, const char *text)
{
  lv_obj_t *l = lv_label_create(parent);

  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_obj_set_pos(l, x, y);
  lv_label_set_text(l, text);
  return l;
}

static lv_obj_t *set_button(lv_obj_t *parent, int x, int y, int w,
                            const char *text, lv_event_cb_t cb, void *user)
{
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_size(b, LV_MIN(w, SET_W - 4), 40);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_ext_click_area(b, 4);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  return b;
}

static void set_hint(lv_obj_t *parent, int y, const char *text)
{
  lv_obj_t *l = set_label(parent, &UI_FONT_14, 0x8a96a2, 0, y,
                          text);

  lv_obj_set_width(l, SET_W - 8);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
}

static void toast_show(const char *msg);

static void set_save(void)
{
  if (settings_save() == SAVED_NOWHERE)
    {
      printf("home: settings not saved\n");
#if defined(CONFIG_ARCH_CHIP_OMAP16XX) && !defined(CONFIG_OMAP16XX_NAND)
      toast_show("No SD card - not saved");
#else
      toast_show("Storage unavailable");
#endif
    }
}

/* Display */

static void screenoff_cb(lv_event_t *e)
{
  int i = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));

  if (i < 0 || i >= (int)sizeof(g_screenoff_opts))
    {
      return;
    }

  g_screenoff_min = g_screenoff_opts[i];
  set_save();
}

static const struct
{
  const char *id;
  const char *label;
} g_autostart_opts[] =
{
  { "",        "Off (Home)" },
  { "tides",   "Tides" },
#ifdef CONFIG_NET_SLIP
  { "weather", "Weather" },
  { "webcams", "Webcams" },
#endif
#ifdef CONFIG_EXAMPLES_NUVIGPS
  { "gps",     "GPS" },
#endif
#ifdef CONFIG_AUDIOUTILS_LIBMAD
  { "music",   "Music" },
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
  { "solar",   "Solar" },
#endif
  { "paint",   "Paint" },
};

static int autostart_index(void)
{
  const int n = (int)(sizeof(g_autostart_opts) / sizeof(g_autostart_opts[0]));

  for (int i = 0; i < n; i++)
    {
      if (strcmp(g_autostart, g_autostart_opts[i].id) == 0)
        {
          return i;
        }
    }

  return 0;
}

static void autostart_step_cb(lv_event_t *e)
{
  int dir = (int)(intptr_t)lv_event_get_user_data(e);
  lv_obj_t *lbl = lv_obj_get_user_data(lv_event_get_current_target(e));
  const int n = (int)(sizeof(g_autostart_opts) / sizeof(g_autostart_opts[0]));
  int idx = (autostart_index() + dir + n) % n;

  strlcpy(g_autostart, g_autostart_opts[idx].id, sizeof(g_autostart));
  if (lbl != NULL)
    {
      lv_label_set_text(lbl, g_autostart_opts[idx].label);
    }

  set_save();
}

static void set_page_display(lv_obj_t *p)
{
  set_label(p, &UI_FONT_16, 0xffd060, 0, SCR_SMALL ? 2 : 4, "Brightness");
  lv_obj_t *val = set_label(p, &UI_FONT_16, 0xd0d8e0, SET_W - 52,
                            SCR_SMALL ? 22 : 34, "");
  lv_obj_t *sl = lv_slider_create(p);
  lv_obj_set_size(sl, SET_W - 80, 16);
  lv_obj_set_pos(sl, 10, SCR_SMALL ? 26 : 38);
  lv_obj_set_ext_click_area(sl, 12);
  lv_slider_set_range(sl, 0, 100);
  lv_slider_set_value(sl, backlight_get(), LV_ANIM_OFF);
  lv_obj_add_event_cb(sl, brightness_cb, LV_EVENT_VALUE_CHANGED, val);
  lv_obj_add_event_cb(sl, brightness_save_cb, LV_EVENT_RELEASED, NULL);
  lv_label_set_text_fmt(val, "%d%%", (int)lv_slider_get_value(sl));

  static const char *offs[] =
  {
    "Never", "1 min", "5 min", "15 min", "1 h", ""
  };

  set_label(p, &UI_FONT_16, 0xd0d8e0, 0, SCR_SMALL ? 56 : 74,
            "Screen off after");
  lv_obj_t *bm = lv_buttonmatrix_create(p);
  lv_buttonmatrix_set_map(bm, offs);
  lv_buttonmatrix_set_button_ctrl_all(bm, LV_BUTTONMATRIX_CTRL_CHECKABLE);
  lv_buttonmatrix_set_one_checked(bm, true);
  for (int i = 0; i < (int)sizeof(g_screenoff_opts); i++)
    {
      if (g_screenoff_opts[i] == g_screenoff_min)
        {
          lv_buttonmatrix_set_button_ctrl(bm, i,
                                          LV_BUTTONMATRIX_CTRL_CHECKED);
        }
    }

  lv_obj_set_size(bm, SET_W - 4, SCR_SMALL ? 38 : 44);
  lv_obj_set_pos(bm, 0, SCR_SMALL ? 78 : 98);
  lv_obj_set_style_pad_all(bm, 3, 0);
  if (SCR_SMALL)
    {
      lv_obj_set_style_pad_column(bm, 3, 0);
    }

  lv_obj_set_style_text_font(bm, &UI_FONT_14, 0);
  lv_obj_add_event_cb(bm, screenoff_cb, LV_EVENT_VALUE_CHANGED, NULL);

  int ay = SCR_SMALL ? 124 : 152;
  int by = SCR_SMALL ? 146 : 176;
  int bh = SCR_SMALL ? 34 : 36;
  int bw = 44;
  int idx = autostart_index();

  set_label(p, &UI_FONT_16, 0x80e0ff, 0, ay, "Auto start at boot");
  lv_obj_t *albl = set_label(p, &UI_FONT_16, 0xffffff, bw + 6,
                             by + (bh - 18) / 2,
                             g_autostart_opts[idx].label);
  lv_obj_set_width(albl, SET_W - 4 - 2 * bw - 12);
  lv_obj_set_style_text_align(albl, LV_TEXT_ALIGN_CENTER, 0);

  lv_obj_t *bprev = set_button(p, 0, by, bw, LV_SYMBOL_LEFT,
                               autostart_step_cb, (void *)(intptr_t)-1);
  lv_obj_set_size(bprev, bw, bh);
  lv_obj_set_user_data(bprev, albl);

  lv_obj_t *bnext = set_button(p, SET_W - 4 - bw, by, bw, LV_SYMBOL_RIGHT,
                               autostart_step_cb, (void *)(intptr_t)1);
  lv_obj_set_size(bnext, bw, bh);
  lv_obj_set_user_data(bnext, albl);
}

/* Sound */

static void set_page_sound(lv_obj_t *p)
{
  set_label(p, &UI_FONT_16, 0x80d0ff, 0, 4, "Volume");
  lv_obj_t *vv = set_label(p, &UI_FONT_16, 0xd0d8e0, SET_W - 40,
                           34, "");
  lv_obj_t *vs = lv_slider_create(p);
  lv_obj_set_size(vs, SET_W - 80, 16);
  lv_obj_set_pos(vs, 10, 38);
  lv_obj_set_ext_click_area(vs, 12);
  lv_slider_set_range(vs, 0, 10);
  lv_slider_set_value(vs, g_volume_init / 10, LV_ANIM_OFF);
  lv_obj_add_event_cb(vs, volume_cb, LV_EVENT_VALUE_CHANGED, vv);
  lv_obj_add_event_cb(vs, volume_done_cb, LV_EVENT_RELEASED, NULL);
  lv_label_set_text_fmt(vv, "%d", (int)lv_slider_get_value(vs));

  set_button(p, 0, 82, 140, LV_SYMBOL_AUDIO " Test sound", testsound_cb,
             NULL);
  set_hint(p, 136, "0 = silent (no clicks).");
}

/* GPS & time */

/* Offset in effect at 'utc': the standard offset, plus one hour while US
 * daylight saving time applies (CONFIG_EXAMPLES_NUVIHOME_US_DST).
 */

#ifdef CONFIG_EXAMPLES_NUVIHOME_US_DST
static int dow(int y, int m, int d)              /* 0 = Sunday */
{
  static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };

  if (m < 3)
    {
      y--;
    }

  return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}
#endif

static int utcoff_at(time_t utc)
{
#ifdef CONFIG_EXAMPLES_NUVIHOME_US_DST
  struct tm tm;
  time_t std = utc + g_utcoff_min * 60;
  int y;
  int start;
  int end;
  int k;

  gmtime_r(&std, &tm);
  y = tm.tm_year + 1900;
  start = 8 + (7 - dow(y, 3, 8)) % 7;            /* 2nd Sunday in March */
  end = 1 + (7 - dow(y, 11, 1)) % 7;             /* 1st Sunday in November */

  /* month/day/hour key in local STANDARD time; DST ends at 02:00 daylight
   * = 01:00 standard.
   */

  k = (tm.tm_mon + 1) * 10000 + tm.tm_mday * 100 + tm.tm_hour;
  if (k >= 3 * 10000 + start * 100 + 2 && k < 11 * 10000 + end * 100 + 1)
    {
      return g_utcoff_min + 60;
    }
#endif

  return g_utcoff_min;
}

static void set_tz_text(void)
{
  int m = g_utcoff_min < 0 ? -g_utcoff_min : g_utcoff_min;

  lv_label_set_text_fmt(g_set.tzlabel, "UTC%c%d:%02d",
                        g_utcoff_min < 0 ? '-' : '+', m / 60, m % 60);
}

static void tz_cb(lv_event_t *e)
{
  int step = (int)(intptr_t)lv_event_get_user_data(e);

  g_utcoff_min += step;
  if (g_utcoff_min < -12 * 60)
    {
      g_utcoff_min = -12 * 60;
    }

  if (g_utcoff_min > 14 * 60)
    {
      g_utcoff_min = 14 * 60;
    }

  set_tz_text();
  set_save();
}

static lv_obj_t *g_simsw;

static void indoor_cb(lv_event_t *e)
{
  g_indoor = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  if (g_indoor)
    {
      lv_obj_remove_state(g_simsw, LV_STATE_DISABLED);
    }
  else
    {
      lv_obj_add_state(g_simsw, LV_STATE_DISABLED);
    }

  gps_apply();
  printf("home: indoor mode %s\n", g_indoor ? "on" : "off");
  set_save();
}

static void gpssim_cb(lv_event_t *e)
{
  g_gpssim = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  gps_apply();
  set_save();
}

static void units_cb(lv_event_t *e)
{
  g_imperial = lv_buttonmatrix_get_selected_button(lv_event_get_target(e))
               == 1;
  set_save();
}

static void set_gps_info(lv_timer_t *t)
{
  time_t now = time(NULL);

  if (now > 1700000000)
    {
      struct tm tm;
      time_t loc = now + utcoff_at(now) * 60;

      gmtime_r(&loc, &tm);
      lv_label_set_text_fmt(g_set.gpsinfo, "Clock %02d:%02d:%02d%s",
                            tm.tm_hour, tm.tm_min, tm.tm_sec,
                            g_clock_from_gps ? ", set from GPS" : "");
    }
  else
    {
      lv_label_set_text(g_set.gpsinfo, "Clock not set yet: the GPS "
                        "sets it when it sees satellites.");
    }
}

static void set_page_gps(lv_obj_t *p)
{
  static const char *units[] = { "Metric", "Imperial", "" };

  set_label(p, &UI_FONT_16, 0xd0d8e0, 0, 6, "Indoor mode");
  set_label(p, &UI_FONT_14, 0x8a96a2, 0, 26,
            "GPS receiver off");
  lv_obj_t *sw = lv_switch_create(p);
  lv_obj_set_size(sw, 64, 32);
  lv_obj_set_pos(sw, SET_W - 72, 6);
  lv_obj_set_ext_click_area(sw, 8);
  if (g_indoor)
    {
      lv_obj_add_state(sw, LV_STATE_CHECKED);
    }

  lv_obj_add_event_cb(sw, indoor_cb, LV_EVENT_VALUE_CHANGED, NULL);

  set_label(p, &UI_FONT_16, 0xd0d8e0, 0, 56,
            "  Simulated satellites");
  g_simsw = lv_switch_create(p);
  lv_obj_set_size(g_simsw, 64, 32);
  lv_obj_set_pos(g_simsw, SET_W - 72, 50);
  lv_obj_set_ext_click_area(g_simsw, 6);
  if (g_gpssim)
    {
      lv_obj_add_state(g_simsw, LV_STATE_CHECKED);
    }

  if (!g_indoor)
    {
      lv_obj_add_state(g_simsw, LV_STATE_DISABLED);
    }

  lv_obj_add_event_cb(g_simsw, gpssim_cb, LV_EVENT_VALUE_CHANGED, NULL);

  set_label(p, &UI_FONT_16, 0xd0d8e0, 0, 104,
            SCR_SMALL ? "Zone" : "Time zone");
  set_button(p, SET_W - 208, 94, 48, LV_SYMBOL_MINUS, tz_cb,
             (void *)(intptr_t)-30);
  g_set.tzlabel = set_label(p, &UI_FONT_16, 0xffffff,
                            SET_W - 158, 104, "");
  lv_obj_set_width(g_set.tzlabel, 108);
  lv_obj_set_style_text_align(g_set.tzlabel, LV_TEXT_ALIGN_CENTER, 0);
  set_tz_text();
  set_button(p, SET_W - 48, 94, 48, LV_SYMBOL_PLUS, tz_cb,
             (void *)(intptr_t)30);

  set_label(p, &UI_FONT_16, 0xd0d8e0, 0, 152, "Units");
  lv_obj_t *bm = lv_buttonmatrix_create(p);
  lv_buttonmatrix_set_map(bm, units);
  lv_buttonmatrix_set_button_ctrl_all(bm, LV_BUTTONMATRIX_CTRL_CHECKABLE);
  lv_buttonmatrix_set_one_checked(bm, true);
  lv_buttonmatrix_set_button_ctrl(bm, g_imperial ? 1 : 0,
                                  LV_BUTTONMATRIX_CTRL_CHECKED);
  lv_obj_set_size(bm, 200, 44);
  lv_obj_set_pos(bm, SET_W - 208, 140);
  lv_obj_set_style_pad_all(bm, 3, 0);
  lv_obj_add_event_cb(bm, units_cb, LV_EVENT_VALUE_CHANGED, NULL);

  g_set.gpsinfo = set_label(p, &UI_FONT_14, 0x8a96a2, 0, 190, "");
  lv_obj_set_width(g_set.gpsinfo, SET_W - 8);
  lv_label_set_long_mode(g_set.gpsinfo, LV_LABEL_LONG_WRAP);
  set_gps_info(owned_timer(g_set.gpsinfo, set_gps_info, 1000, NULL));
}

/* Touch */

static void calib_btn_cb(lv_event_t *e)
{
  snd_click();
  open_calibrate();
}

static void touchtest_btn_cb(lv_event_t *e)
{
  snd_click();
  open_touchtest();
}

static void set_page_touch(lv_obj_t *p)
{
  set_button(p, 0, 4, 210, LV_SYMBOL_PLUS " Calibrate", calib_btn_cb, NULL);
  set_hint(p, 52, "Tap five targets.  Do this if taps land next to "
                  "buttons or sliders move the wrong control.");
  set_button(p, 0, 112, 210, LV_SYMBOL_EDIT " Touch test", touchtest_btn_cb,
             NULL);
  set_hint(p, 160, "Draws where the screen sees your finger.");
}

/* Storage + software update */

static void set_page_storage(lv_obj_t *p)
{
  struct utsname u;

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
  struct statfs st;

  if (statfs("/mnt/sd", &st) == 0 && st.f_type == MSDOS_SUPER_MAGIC)
    {
      uint32_t mb = 1048576 / st.f_bsize;

      lv_label_set_text_fmt(set_label(p, &UI_FONT_20, 0xffffff, 0,
                                      4, ""),
                            LV_SYMBOL_SD_CARD " SD card\n%lu of %lu MB free",
                            (unsigned long)(st.f_bavail / mb),
                            (unsigned long)(st.f_blocks / mb));
      set_hint(p, 62, "Holds the settings, the clock and your files.");
    }
  else
    {
      set_label(p, &UI_FONT_20, 0xffffff, 0, 4,
                LV_SYMBOL_SD_CARD " No SD card");
      set_hint(p, 62, "Settings are not kept without a card.");
    }
#else
  set_button(p, 0, 4, 170, LV_SYMBOL_USB " USB drive", usbdrive_btn_cb,
             NULL);
  set_hint(p, 50, "Shows the built-in GARMIN drive (and a microSD card) "
                  "on a computer, e.g. to copy an update file.");
#endif

  uname(&u);
  lv_obj_t *v = set_label(p, &UI_FONT_14, 0xd0d8e0, 0, 114, "");
  lv_obj_set_width(v, SET_W - 4);
  lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
  lv_obj_set_height(v, 18);
  lv_label_set_text_fmt(v, "Software: %s", u.version);

  if (!g_fwu_busy &&
      fwu_find(g_fwu_path, sizeof(g_fwu_path), &g_fwu_hdr) == 0)
    {
      lv_obj_t *fb = set_button(p, 0, 142, 170,
                                LV_SYMBOL_DOWNLOAD " Update", fwu_btn_cb,
                                NULL);
      lv_obj_set_style_bg_color(fb, lv_palette_main(LV_PALETTE_ORANGE), 0);
      lv_obj_t *l = set_label(p, &UI_FONT_14, 0xffc060, 180, 144,
                              "");
      lv_obj_set_width(l, SET_W - 184);
      lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
      lv_label_set_text_fmt(l, "Ready to install:\n%.*s",
                            (int)sizeof(g_fwu_hdr.version),
                            g_fwu_hdr.version);
    }
  else
    {
#ifdef CONFIG_ARCH_CHIP_OMAP16XX
      set_hint(p, 142, "Runs from RAM only: nothing is installed on this "
                       "unit, a reset starts the card's loader again.");
#else
      set_hint(p, 142, "No update file found.  To update, copy "
                       FWU_FILE " to the GARMIN drive or a microSD "
                       "card, then come back here.");
#endif
    }
}

/* Battery: live charger state from /dev/power */

static int pwr_field(const char *line, const char *key, char *out,
                     size_t len)
{
  const char *f = strstr(line, key);

  if (f == NULL)
    {
      return -1;
    }

  f += strlen(key);
  size_t n = strcspn(f, " \n");
  if (n >= len)
    {
      n = len - 1;
    }

  memcpy(out, f, n);
  out[n] = '\0';
  return 0;
}

/* Battery temperature from the pack's sensor voltage.  Assumed (fits
 * the stock firmware's 484..1481 mV charge window = 0..45 C and ~830 mV measured at
 * room temperature): 10 kOhm NTC, B = 3435, ~20.7 kOhm pull-up to ~2.55 V.
 */

static int ntc_celsius(int mv)
{
  const double vref = 2549.0;
  const double rp = 20700.0;

  if (mv <= 0 || mv >= (int)vref)
    {
      return -100;
    }

  double r = rp * mv / (vref - mv);
  double t = 1.0 / (1.0 / 298.15 + log(r / 10000.0) / 3435.0) - 273.15;

  return (int)lround(t);
}

static void battery_tick(lv_timer_t *t)
{
  lv_obj_t **l = lv_timer_get_user_data(t);
  static const struct
  {
    const char *key;
    const char *text;
    uint32_t color;
  } states[] =
  {
    { "off",    "Not charging (no USB power)", 0xa0a8b0 },
    { "pause",  "Charging paused",             0xe0b020 },
    { "pre",    "Waking a flat battery (50 mA)", 0xe0b020 },
    { "charge", "Charging",                    0x30c060 },
    { "full",   "Full",                        0x30c060 },
    { "fault",  "Charger stopped (fault)",     0xff5050 },
  };

  char line[440] = { 0 };
  char v[24];
  int fd = open("/dev/power", O_RDONLY);

  if (fd < 0)
    {
      return;
    }

  read(fd, line, sizeof(line) - 1);
  close(fd);

  if (pwr_field(line, "chg=", v, sizeof(v)) < 0)
    {
      lv_label_set_text(l[0], "No charger driver in this build");
      return;
    }

  for (int i = 0; i < (int)(sizeof(states) / sizeof(states[0])); i++)
    {
      if (strcmp(v, states[i].key) == 0)
        {
          char why[24] = "-";
          char ma[16] = "";

          pwr_field(line, "why=", why, sizeof(why));
          pwr_field(line, "chg_set_ma=", ma, sizeof(ma));
          if (i == 3 && ma[0] != '\0')
            {
              lv_label_set_text_fmt(l[0], "%s (%s mA)", states[i].text, ma);
            }
          else if (i == 0 && strstr(line, "ext=1") != NULL &&
                   strstr(line, "chgen=0 gauge=0") != NULL)
            {
              /* nuvi 200: the charger works alone and cannot be read */

              lv_label_set_text(l[0], "On USB power");
            }
          else if (strcmp(why, "-") != 0)
            {
              lv_label_set_text_fmt(l[0], "%s: %s", states[i].text, why);
            }
          else
            {
              lv_label_set_text(l[0], states[i].text);
            }

          lv_obj_set_style_text_color(l[0], lv_color_hex(states[i].color), 0);
        }
    }

  char bat[12] = "", cur[12] = "", usb[12] = "", ntc[12] = "", secs[12] = "",
       pct[8] = "";

  pwr_field(line, "raw_mv=", bat, sizeof(bat));  /* live, also on battery */
  pwr_field(line, "chg_now_ma=", cur, sizeof(cur));
  pwr_field(line, "vbus=", usb, sizeof(usb));
  pwr_field(line, "ntc=", ntc, sizeof(ntc));
  pwr_field(line, "chg_s=", secs, sizeof(secs));
  pwr_field(line, "bat_pct=", pct, sizeof(pct));
  if (pct[0] == '-')                              /* not known on USB */
    {
      strlcpy(pct, "? ", sizeof(pct));
    }

  int b = atoi(bat);
  int u = atoi(usb);
  int s = atoi(secs);
  int c = atoi(cur);
  char curtxt[32];

  if (strcmp(v, "charge") == 0)
    {
      snprintf(curtxt, sizeof(curtxt), "%d mA", c > 0 ? c : 0);
    }
  else
    {
      strlcpy(curtxt, strcmp(v, "pre") == 0 ? "~50 mA (not measurable)" : "-",
              sizeof(curtxt));
    }

  int nmv = atoi(ntc);
  int tc = ntc_celsius(nmv);
  const char *tstate = nmv <= 483 ? "too hot to charge" :
                       nmv > 1481 ? "too cold to charge" : "OK";

  /* Boards without these measurements (nüvi 1390) leave the fields out. */

  char usbtxt[24];
  char ntctxt[48];

  if (usb[0] != '\0')
    {
      snprintf(usbtxt, sizeof(usbtxt), "%d.%02d V", u / 1000, u % 1000 / 10);
    }
  else
    {
      strlcpy(usbtxt, "not measured", sizeof(usbtxt));
    }

  if (ntc[0] != '\0')
    {
      snprintf(ntctxt, sizeof(ntctxt), "about %d \xc2\xb0""F, %s",
               tc * 9 / 5 + 32, tstate);
    }
  else
    {
      strlcpy(ntctxt, "not measured", sizeof(ntctxt));
    }

  if (pwr_field(line, "temp=", ntc, sizeof(ntc)) == 0 &&   /* in C already */
      atoi(ntc) > -99)
    {
      snprintf(ntctxt, sizeof(ntctxt), "about %d \xc2\xb0""F",
               atoi(ntc) * 9 / 5 + 32);
    }

  if (strcmp(v, "charge") == 0 && cur[0] == '\0')
    {
      strlcpy(curtxt, "not measured", sizeof(curtxt));
    }

  lv_label_set_text_fmt(l[1],
    "about %s%%\n"
    "%d.%02d V\n"
    "%s\n"
    "%s\n"
    "%s\n"
    "%d min %02d s",
    pct, b / 1000, b % 1000 / 10,
    curtxt, usbtxt, ntctxt, s / 60, s % 60);
}

static void set_page_battery(lv_obj_t *p)
{
  static lv_obj_t *l[2];

  l[0] = set_label(p, &UI_FONT_20, 0xffffff, 0, 2, "");
  lv_obj_t *names = set_label(p, &UI_FONT_16, 0x8a96a2, 0, 34,
                              "Charge\nBattery\nCurrent\nUSB\n"
                              "Temperature\nCharging for");

  lv_obj_set_style_text_line_space(names, 3, 0);
  l[1] = set_label(p, &UI_FONT_16, 0xe8eef4, 112, 34, "");
  lv_obj_set_style_text_line_space(l[1], 3, 0);
  set_hint(p, SCR_SMALL ? 156 : 182,
                   SCR_SMALL ? "Charges from USB power." :
                   "Charges from USB power. A flat battery is woken "
                   "with 50 mA first.");
  battery_tick(owned_timer(l[0], battery_tick, 1000, l));
}

/* About */

static void set_page_about(lv_obj_t *p)
{
  lv_obj_t *label = set_label(p, &UI_FONT_14, 0xd0d8e0, 0, 0, "");

  lv_obj_set_width(label, SET_W - 4);
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_line_space(label, 3, 0);
  sysinfo_tick(owned_timer(label, sysinfo_tick, 1000, label));
}

#ifdef CONFIG_NET_SLIP
/* Internet link, SSH, clock sync (netapp.c).  In a box of its own: its
 * timer ends when the box is deleted.
 */

static void set_page_network(lv_obj_t *p)
{
  lv_obj_t *box = lv_obj_create(p);

  lv_obj_remove_style_all(box);
  lv_obj_set_size(box, SET_W, SCR_H - 54);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  netapp_build(box, SET_W);
}
#endif

static void set_show(int page)
{
  static void (* const build[SET_NPAGES])(lv_obj_t *) =
  {
    set_page_display, set_page_sound, set_page_gps,
#ifdef CONFIG_NET_SLIP
    set_page_network,
#endif
    set_page_touch, set_page_storage, set_page_battery, set_page_about
  };

  for (int i = 0; i < SET_NPAGES; i++)
    {
      if (i == page)
        {
          lv_obj_add_state(g_set.nav[i], LV_STATE_CHECKED);
        }
      else
        {
          lv_obj_remove_state(g_set.nav[i], LV_STATE_CHECKED);
        }
    }

  lv_obj_clean(g_set.panel);
  if (SCR_SMALL)
    {
      lv_label_set_text(g_set.title, g_set_names[page]);
      lv_obj_scroll_to_y(g_set.panel, 0, LV_ANIM_OFF);
    }

  build[page](g_set.panel);
}

static void set_nav_cb(lv_event_t *e)
{
  snd_click();
  set_show((int)(intptr_t)lv_event_get_user_data(e));
}

static void open_settings_page(int page)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x1b1f24));
  lv_obj_t *title = set_label(scr, &UI_FONT_24, 0xffffff, 12, 8,
                              LV_SYMBOL_SETTINGS " Settings");

  g_set.title = title;
  for (int i = 0; i < SET_NPAGES; i++)
    {
      lv_obj_t *b = lv_button_create(scr);
      lv_obj_t *l = lv_label_create(b);

      lv_obj_set_size(b, SET_NAV_W, SET_NAV_H - 3);
      lv_obj_set_pos(b, 6, 46 + i * SET_NAV_H);
      lv_obj_set_style_radius(b, 8, 0);
      lv_obj_set_style_shadow_width(b, 0, 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x2a3038), 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x3a7be0), LV_STATE_CHECKED);
      lv_obj_set_style_pad_left(b, 8, 0);
      lv_obj_add_event_cb(b, set_nav_cb, LV_EVENT_CLICKED,
                          (void *)(intptr_t)i);
      if (SCR_SMALL)
        {
          lv_label_set_text_fmt(l, "%.3s", g_set_names[i]);  /* the icon */
        }
      else
        {
          lv_label_set_text(l, g_set_names[i]);
        }

      lv_obj_set_style_text_font(l, &UI_FONT_14, 0);
      lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
      g_set.nav[i] = b;
    }

  g_set.panel = lv_obj_create(scr);
  lv_obj_remove_style_all(g_set.panel);
  lv_obj_set_pos(g_set.panel, SET_X, 50);
  lv_obj_set_size(g_set.panel, SET_W, SCR_H - 54);
  if (SCR_SMALL)
    {
      lv_obj_set_scroll_dir(g_set.panel, LV_DIR_VER);
    }
  else
    {
      lv_obj_remove_flag(g_set.panel, LV_OBJ_FLAG_SCROLLABLE);
    }

  set_show(page);
}

static void open_settings(void)
{
  open_settings_page(SET_DISPLAY);
}

static void open_about(void)
{
  open_settings_page(SET_ABOUT);
}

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

static void open_gps(void)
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

/****************************************************************************
 * Widgets demo
 ****************************************************************************/

static void open_widgets(void)
{
#if LV_USE_DEMO_WIDGETS
  app_screen(lv_color_white());
  lv_demo_widgets();
  lv_obj_move_foreground(g_homebtn);
#endif
}

/****************************************************************************
 * Home screen
 ****************************************************************************/

static lv_obj_t *g_toast;

static void toast_hide(lv_timer_t *t)
{
  lv_obj_add_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
}

static void toast_show(const char *msg)
{
  if (g_toast == NULL || msg == NULL)
    {
      return;
    }

  lv_label_set_text(g_toast, msg);
  lv_obj_remove_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
  lv_timer_t *t = lv_timer_create(toast_hide, 2000, NULL);
  lv_timer_set_repeat_count(t, 1);
}

static void __attribute__((unused)) open_soon(void)
{
  toast_show("Coming soon");
}

struct tile_s
{
  const char *icon;
  const char *name;
  uint32_t    color;
  void      (*open)(void);
};

static void tile_cb(lv_event_t *e)
{
  const struct tile_s *t = lv_event_get_user_data(e);

  snd_click();
  t->open();
}

/* Big coloured button: icon + name, left aligned. */

static lv_obj_t *tile_button(lv_obj_t *parent, const struct tile_s *t,
                             int x, int y, int w, int h, bool stacked)
{
  lv_obj_t *b = lv_button_create(parent);

  lv_obj_set_size(b, w, h);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_style_bg_color(b, lv_color_hex(t->color), 0);
  lv_obj_set_style_radius(b, 12, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_add_event_cb(b, tile_cb, LV_EVENT_CLICKED, (void *)t);

  lv_obj_t *icon = lv_label_create(b);
  lv_obj_set_style_text_font(icon, &UI_FONT_24, 0);
  lv_label_set_text(icon, t->icon);

  lv_obj_t *name = lv_label_create(b);
  lv_obj_set_style_text_font(name, &UI_FONT_20, 0);
  lv_label_set_text(name, t->name);

  if (stacked)
    {
      lv_obj_align(icon, LV_ALIGN_CENTER, 0, -16);
      lv_obj_align(name, LV_ALIGN_CENTER, 0, 20);
    }
  else
    {
      if (SCR_SMALL)
        {
          lv_obj_set_style_text_font(name, &UI_FONT_16, 0);
        }

      lv_obj_align(icon, LV_ALIGN_LEFT_MID, SCR_SMALL ? -10 : 4, 0);
      lv_obj_align(name, LV_ALIGN_LEFT_MID, SCR_SMALL ? 22 : 40, 0);
    }

  return b;
}

/* Music (engine: mp3play.c) */

#ifdef CONFIG_AUDIOUTILS_LIBMAD
#define MU_ROWS   4
#define MU_ROWH   28

static struct
{
  lv_obj_t *row[MU_ROWS];
  lv_obj_t *page;
  lv_obj_t *title;
  lv_obj_t *artist;
  lv_obj_t *bar;
  lv_obj_t *time;
  lv_obj_t *play;
  lv_obj_t *vol;
  int       top;
  int       shown;                               /* index last marked */
  bool      drag;
} g_mu;

static void mu_list(void)
{
  struct mp3_status st;
  int n = mp3_count();

  mp3_get(&st);
  g_mu.shown = st.index;
  for (int i = 0; i < MU_ROWS; i++)
    {
      int k = g_mu.top + i;
      char name[96] = "";

      if (k < n)
        {
          mp3_name(k, name, sizeof(name));
          lv_obj_remove_flag(g_mu.row[i], LV_OBJ_FLAG_HIDDEN);
        }
      else
        {
          lv_obj_add_flag(g_mu.row[i], LV_OBJ_FLAG_HIDDEN);
        }

      lv_label_set_text(lv_obj_get_child(g_mu.row[i], 0), name);
      lv_obj_set_style_bg_color(g_mu.row[i], lv_color_hex(k == st.index ?
                                0x2a6fd0 : 0x232a30), 0);
    }

  if (n > 0)
    {
      lv_label_set_text_fmt(g_mu.page, "%d-%d of %d", g_mu.top + 1,
                            LV_MIN(g_mu.top + MU_ROWS, n), n);
    }
}

static void mu_tick(lv_timer_t *t)
{
  struct mp3_status st;
  uint32_t s;
  uint32_t l;

  mp3_get(&st);
  if (st.index != g_mu.shown)
    {
      if (st.index >= 0)
        {
          g_mu.top = st.index / MU_ROWS * MU_ROWS;
        }

      mu_list();
    }

  if (st.error[0] != '\0')
    {
      lv_label_set_text(g_mu.title, st.error);
      lv_label_set_text(g_mu.artist, "");
    }
  else if (st.index >= 0)
    {
      if (strcmp(lv_label_get_text(g_mu.title), st.title) != 0)
        {
          lv_label_set_text(g_mu.title, st.title);
        }

      if (strcmp(lv_label_get_text(g_mu.artist), st.artist) != 0)
        {
          lv_label_set_text(g_mu.artist, st.artist);
        }
    }

  lv_label_set_text(g_mu.play, st.active && !st.paused ? LV_SYMBOL_PAUSE :
                    LV_SYMBOL_PLAY);
  if (!g_mu.drag)
    {
      s = st.pos_ms / 1000;
      l = st.len_ms / 1000;
      lv_slider_set_value(g_mu.bar, st.len_ms > 0 ? (int)((uint64_t)
                          st.pos_ms * 1000 / st.len_ms) : 0, LV_ANIM_OFF);
      lv_label_set_text_fmt(g_mu.time, "%d:%02d / %d:%02d", (int)(s / 60),
                            (int)(s % 60), (int)(l / 60), (int)(l % 60));
    }
}

static void mu_row_cb(lv_event_t *e)
{
  mp3_start(g_mu.top + (int)(intptr_t)lv_event_get_user_data(e));
  mu_tick(NULL);
}

static void mu_page_cb(lv_event_t *e)
{
  int top = g_mu.top + (int)(intptr_t)lv_event_get_user_data(e) * MU_ROWS;

  if (top >= 0 && top < mp3_count())
    {
      g_mu.top = top;
      mu_list();
    }
}

static void mu_play_cb(lv_event_t *e)
{
  struct mp3_status st;

  mp3_get(&st);
  if (st.active)
    {
      mp3_pause(!st.paused);
    }
  else
    {
      mp3_start(st.index >= 0 ? st.index : g_mu.top);
    }

  mu_tick(NULL);
}

static void mu_step_cb(lv_event_t *e)
{
  mp3_step((int)(intptr_t)lv_event_get_user_data(e));
  mu_tick(NULL);
}

static void mu_vol_cb(lv_event_t *e)
{
  int v = g_volume_init + (int)(intptr_t)lv_event_get_user_data(e) * 10;

  v = v < 0 ? 0 : v > 100 ? 100 : v;
  g_volume_init = v;
  snd_setvol(v);
  lv_label_set_text_fmt(g_mu.vol, "%d", v / 10);
  settings_save();
}

static void mu_shuffle_cb(lv_event_t *e)
{
  mp3_shuffle(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void mu_seek_cb(lv_event_t *e)
{
  struct mp3_status st;

  if (lv_event_get_code(e) == LV_EVENT_PRESSED)
    {
      g_mu.drag = true;
    }
  else                                           /* released or lost */
    {
      g_mu.drag = false;
      mp3_get(&st);
      mp3_seek((uint64_t)st.len_ms * lv_slider_get_value(g_mu.bar) / 1000);
    }
}

static lv_obj_t *mu_btn(lv_obj_t *scr, int x, int y, int w, int h,
                        const char *text, lv_event_cb_t cb, int arg)
{
  lv_obj_t *b = lv_button_create(scr);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 2, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x38424c), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a6fd0), LV_STATE_CHECKED);
  lv_obj_set_style_text_font(l, &UI_FONT_20, 0);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)arg);
  return b;
}

static lv_obj_t *mu_label(lv_obj_t *scr, int x, int y, int w,
                          const lv_font_t *font, uint32_t color)
{
  lv_obj_t *l = lv_label_create(scr);

  lv_obj_set_pos(l, x, y);
  lv_obj_set_width(l, w);
  lv_obj_set_height(l, lv_font_get_line_height(font));
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_label_set_text(l, "");
  return l;
}

static void open_music(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x15191d));
  const int cx = (SCR_W - 320) / 2;              /* 320 wide, centred */
  lv_obj_t *b;
  struct mp3_status st;
  int n = mp3_scan();

  mp3_get(&st);
  b = mu_label(scr, 12, 10, 90, &UI_FONT_24, 0xffffff);
  lv_label_set_text(b, LV_SYMBOL_AUDIO " Music");
  g_mu.page = mu_label(scr, 106, 14, 100, &UI_FONT_14, 0x9aa4ae);
  g_mu.drag = false;
  g_mu.top = st.index > 0 ? st.index / MU_ROWS * MU_ROWS : 0;

  b = mu_btn(scr, 212, 6, 38, 32, LV_SYMBOL_SHUFFLE, mu_shuffle_cb, 0);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CHECKABLE);
  if (st.shuffle)
    {
      lv_obj_add_state(b, LV_STATE_CHECKED);
    }

  for (int i = 0; i < MU_ROWS; i++)
    {
      b = mu_btn(scr, 8, 46 + i * MU_ROWH, SCR_W - 60, MU_ROWH - 2, "",
                 mu_row_cb, i);
      lv_obj_t *l = lv_obj_get_child(b, 0);

      lv_obj_set_style_radius(b, 4, 0);
      lv_obj_set_style_text_font(l, &UI_FONT_16, 0);
      lv_obj_set_size(l, SCR_W - 76, lv_font_get_line_height(&UI_FONT_16));
      lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
      g_mu.row[i] = b;
    }

  mu_btn(scr, SCR_W - 46, 46, 40, 2 * MU_ROWH - 2, LV_SYMBOL_UP,
         mu_page_cb, -1);
  mu_btn(scr, SCR_W - 46, 46 + 2 * MU_ROWH, 40, 2 * MU_ROWH - 2,
         LV_SYMBOL_DOWN, mu_page_cb, 1);

  g_mu.title = mu_label(scr, 10, 160, SCR_W - 120, &UI_FONT_16, 0xffffff);
  g_mu.artist = mu_label(scr, 10, 177, SCR_W - 20, &UI_FONT_14, 0x9aa4ae);
  g_mu.time = mu_label(scr, SCR_W - 104, 161, 98, &UI_FONT_14, 0xd0d8e0);
  lv_obj_set_style_text_align(g_mu.time, LV_TEXT_ALIGN_RIGHT, 0);
  g_mu.bar = lv_slider_create(scr);
  lv_obj_set_pos(g_mu.bar, 16, 195);
  lv_obj_set_size(g_mu.bar, SCR_W - 32, 5);
  lv_slider_set_range(g_mu.bar, 0, 1000);
  lv_obj_set_style_pad_all(g_mu.bar, 3, LV_PART_KNOB);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_RELEASED, NULL);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_PRESS_LOST, NULL);

  mu_btn(scr, cx + 8, 206, 52, 32, LV_SYMBOL_PREV, mu_step_cb, -1);
  b = mu_btn(scr, cx + 64, 206, 64, 32, LV_SYMBOL_PLAY, mu_play_cb, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a9a58), 0);
  g_mu.play = lv_obj_get_child(b, 0);
  mu_btn(scr, cx + 132, 206, 52, 32, LV_SYMBOL_NEXT, mu_step_cb, 1);
  mu_btn(scr, cx + 196, 206, 42, 32, LV_SYMBOL_MINUS, mu_vol_cb, -1);
  g_mu.vol = mu_label(scr, cx + 240, 213, 28, &UI_FONT_20, 0xffffff);
  lv_obj_set_style_text_align(g_mu.vol, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text_fmt(g_mu.vol, "%d", g_volume_init / 10);
  mu_btn(scr, cx + 270, 206, 42, 32, LV_SYMBOL_PLUS, mu_vol_cb, 1);

  if (n == 0)
    {
      lv_label_set_text(g_mu.title, "No songs yet");
      lv_label_set_text(g_mu.artist,
                        "Copy .mp3 files to the SD card, any folder.");
    }

  mu_list();
  mu_tick(owned_timer(scr, mu_tick, 500, NULL));
}
#endif

/* Apps */

static void open_powertest(void) __attribute__((unused));
#ifdef CONFIG_EXAMPLES_NUVIBT
static void open_solar(void);
#endif
static void open_tides(void);
#ifdef CONFIG_NET_SLIP
static void open_net(void);
static void open_weather(void);
static void open_webcams(void);
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
static void open_myapps(void);
#endif

static const struct tile_s g_apps[] =
{
  { LV_SYMBOL_EDIT,      "Paint",       0xd9623b, open_paint },
  { LV_SYMBOL_DRIVE,     "Files",       0x2a8fa0, open_files },
#ifdef CONFIG_AUDIOUTILS_LIBMAD
  { LV_SYMBOL_AUDIO,     "Music",       0xb0407a, open_music },
#else
  { LV_SYMBOL_IMAGE,     "LVGL demo",   0x6a5ad0, open_widgets },
#endif
#ifndef CONFIG_ARCH_CHIP_OMAP16XX                /* no /dev/power yet */
  { LV_SYMBOL_CHARGE,    "Power test",  0x8a7a20, open_powertest },
#else
  { LV_SYMBOL_PLUS,      "Touch test",  0x8a7a20, open_touchtest },
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
  { LV_SYMBOL_CHARGE,    "Solar",       0x278a52, open_solar },
#endif
  { LV_SYMBOL_TINT,      "Tides",       0x0d7a8a, open_tides },
#ifdef CONFIG_NET_SLIP
  { LV_SYMBOL_TINT,      "Weather",     0x1a82c4, open_weather },
  { LV_SYMBOL_IMAGE,     "Webcams",     0x7a55b8, open_webcams },
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  { LV_SYMBOL_SD_CARD,   "My Apps",     0x2d8a68, open_myapps },
#endif
};

/* Power test (powertest.c): GPS control without the Indoor setting. */

static void pt_gps_on(void)
{
#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (gps_stopped())
    {
      gps_start(NULL);
    }
#endif
}

static void pt_gps_off(void)
{
#ifdef CONFIG_EXAMPLES_NUVIGPS
  gps_stop();
#endif
}

static void pt_gps_restore(void)
{
  gps_apply();
}

static const struct powertest_ops_s g_pt_ops =
{
  pt_gps_on, pt_gps_off, pt_gps_restore
};

static void powertest_open(int autostart_min)
{
  powertest_build(app_screen(lv_color_hex(0x15191d)), &g_pt_ops,
                  autostart_min);
}

static void open_powertest(void)
{
  powertest_open(0);
}

#ifdef CONFIG_EXAMPLES_NUVIBT
static void open_phone(void)
{
  phone_build(app_screen(lv_color_hex(0x15191d)));
}

static void open_solar(void)
{
  solar_build(app_screen(lv_color_hex(0x15191d)));
}
#endif
static void open_tides(void)
{
  tides_build(app_screen(lv_color_hex(0x04101f)), g_homebtn, g_imperial,
              utcoff_at(time(NULL)));
}

#ifdef CONFIG_NET_SLIP
static void open_net(void)
{
  open_settings_page(SET_NETWORK);
}

static void open_weather(void)
{
  weather_build(app_screen(lv_color_hex(0x102840)), g_imperial,
                utcoff_at(time(NULL)));
}

static void open_webcams(void)
{
  webcams_build(app_screen(lv_color_black()), SCR_W, SCR_H);
}
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
static int plugin_get_utcoff(void)
{
  return utcoff_at(time(NULL));
}

static void plugin_toast(const char *msg)
{
  toast_show(msg);
}

static void plugin_go_home(void)
{
  go_home_cb(NULL);
}

static lv_obj_t *plugin_app_screen(uint32_t bg_hex)
{
  return app_screen(lv_color_hex(bg_hex));
}

static struct nuvi_host_api_s g_plugin_host =
{
  NUVI_PLUGIN_ABI_VER,
  false,
  plugin_get_utcoff,
  plugin_toast,
  plugin_go_home,
  plugin_app_screen,
};

static void open_myapps(void)
{
  g_plugin_host.imperial = g_imperial;
  myapps_build(app_screen(lv_color_hex(0x15191d)), &g_plugin_host);
}
#endif

static void open_apps(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x15191d));
  lv_obj_t *title = lv_label_create(scr);
  const int n = sizeof(g_apps) / sizeof(g_apps[0]);
  const int gap = 10;
  const int rows = n > 4 || SCR_SMALL ? 2 : 1;
  const int cols = (n + rows - 1) / rows;
  const int tw = (SCR_W - (cols + 1) * gap) / cols;
  const int th = (SCR_H - 56 - (rows + 1) * gap) / rows;

  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &UI_FONT_24, 0);
  lv_label_set_text(title, LV_SYMBOL_LIST " Apps");
  lv_obj_set_pos(title, 12, 10);

  for (int i = 0; i < n; i++)
    {
      int r = i / cols;
      int c = i % cols;

      tile_button(scr, &g_apps[i], gap + c * (tw + gap),
                  56 + r * (th + gap), tw, th, true);
    }
}

/* Names for "home NAME" (console, screenshots) */

static const struct tile_s g_named[] =
{
#ifdef CONFIG_EXAMPLES_NUVIGPS
  { NULL, "gps",       0, open_gps },
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
  { NULL, "phone",     0, open_phone },
  { NULL, "solar",     0, open_solar },
#endif
  { NULL, "tides",     0, open_tides },
#ifdef CONFIG_NET_SLIP
  { NULL, "net",       0, open_net },
  { NULL, "network",   0, open_net },
  { NULL, "weather",   0, open_weather },
  { NULL, "webcams",   0, open_webcams },
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  { NULL, "myapps",    0, open_myapps },
#endif
  { NULL, "apps",      0, open_apps },
  { NULL, "settings",  0, open_settings },
  { NULL, "system",    0, open_about },
  { NULL, "about",     0, open_about },
#ifdef CONFIG_AUDIOUTILS_LIBMAD
  { NULL, "music",     0, open_music },
#endif
  { NULL, "paint",     0, open_paint },
  { NULL, "files",     0, open_files },
  { NULL, "calibrate", 0, open_calibrate },
  { NULL, "touch",     0, open_touchtest },
  { NULL, "demo",      0, open_widgets },
  { NULL, "widgets",   0, open_widgets },
};

static bool open_named(const char *name)
{
  /* "home" returns to the home screen (unloads any active plugin). */

  if (strcasecmp(name, "home") == 0)
    {
      go_home_cb(NULL);
      return true;
    }

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  if (strncasecmp(name, "plugin ", 7) == 0)
    {
      g_plugin_host.imperial = g_imperial;
      myapps_launch_plugin(name + 7, &g_plugin_host);
      return true;
    }

  if (strncasecmp(name, "run ", 4) == 0)
    {
      myapps_request_exec(name + 4);
      return true;
    }
#endif

  /* "powertest" = the screen; "powertest:N" = start at once, N min/phase;
   * "powertest:stop" = stop (console; the power key does the same).
   */

  if (strcasecmp(name, "powertest:stop") == 0)
    {
      if (powertest_active())
        {
          powertest_key();
        }

      return true;
    }

  if (strncasecmp(name, "powertest", 9) == 0)
    {
      powertest_open(name[9] == ':' ? atoi(name + 10) : 0);
      return true;
    }

  for (int i = 0; i < (int)(sizeof(g_named) / sizeof(g_named[0])); i++)
    {
      if (strncasecmp(name, g_named[i].name, strlen(name)) == 0)
        {
          g_named[i].open();
          return true;
        }
    }

  return false;
}

/****************************************************************************
 * Sound (/dev/audio0), status (/dev/power, RTC), power key
 ****************************************************************************/

static int g_audio = -1;
static lv_obj_t *g_bat;

static void snd_open(void)
{
  if (g_audio < 0)
    {
      g_audio = open("/dev/audio0", O_WRONLY);
    }
}

static void snd_setvol(int v)
{
  g_volume = v;
  snd_open();
  if (g_audio >= 0)
    {
      ioctl(g_audio, PCMIOC_SETVOL, (unsigned long)v);
    }
}

/* Synthesize n samples of a decaying sine (fixed point, no libm). */

static void snd_tone(int16_t *buf, int n, int hz, int amp)
{
  /* phase step in 1/65536 turns at 16 kHz; quarter-wave via parabola */

  uint32_t ph = 0;
  uint32_t step = (uint32_t)((uint64_t)hz * 65536 / 16000);

  for (int i = 0; i < n; i++)
    {
      int32_t x = (int32_t)(ph & 0xffff) - 32768;    /* -32768..32767 */
      int32_t y = (x * (32768 - (x < 0 ? -x : x))) >> 13;   /* ~sin */
      int32_t env = amp * (n - i) / n;

      buf[i] = (int16_t)(-(y * env) >> 15);
      ph += step;
    }
}

static void snd_play(const int16_t *buf, int n)
{
  if (g_playing || g_volume == 0)
    {
      return;
    }

#ifdef CONFIG_AUDIOUTILS_LIBMAD
  if (mp3_active())                      /* no clicks into the music */
    {
      return;
    }
#endif

  snd_open();
  if (g_audio >= 0)
    {
      ioctl(g_audio, PCMIOC_SETRATE, 16000);
      write(g_audio, buf, n * 2);
    }
}

static void snd_click(void)
{
  static int16_t click[240];               /* 15 ms */
  static bool made;

  if (!made)
    {
      snd_tone(click, 240, 1800, 9000);
      made = true;
    }

  snd_play(click, 240);
}

static void snd_melody(void)
{
  static const int notes[4] = { 523, 659, 784, 1047 };   /* C E G C */
  static int16_t mel[4 * 2400];                           /* 4 x 150 ms */

  for (int k = 0; k < 4; k++)
    {
      snd_tone(mel + k * 2400, 2400, notes[k], 12000);
    }

  snd_play(mel, 4 * 2400);
}

static int g_lowbat;                     /* /dev/power low=: s until off */

static bool power_read(int *pct, int *ext, unsigned long *presses,
                       unsigned long *longs, int *mv)
{
  char buf[160] = { 0 };
  int fd = open("/dev/power", O_RDONLY);
  bool ok = false;

  if (fd >= 0)
    {
      if (read(fd, buf, sizeof(buf) - 1) > 0)
        {
          int key;
          int chg;

          char *lo = strstr(buf, " low=");

          ok = sscanf(buf, "bat_mv=%d bat_pct=%d ext=%d chg_ma=%d key=%d "
                      "presses=%lu longs=%lu", mv, pct, ext, &chg, &key,
                      presses, longs) == 7;
          g_lowbat = lo != NULL ? atoi(lo + 5) : 0;
        }

      close(fd);
    }

  return ok;
}

/* A time zone written by the PC (tools/nuvi52/nuvi.py settime) to utcoff on the
 * GARMIN drive or the microSD card is taken over into the settings.
 */

static void utcoff_load(void)
{
  static const char * const paths[] =
  {
    "/mnt/garmin/utcoff", "/mnt/sd/utcoff"
  };

  for (int i = 0; i < 2; i++)
    {
      char buf[16] = { 0 };
      int fd = open(paths[i], O_RDONLY);

      if (fd < 0)
        {
          continue;
        }

      int n = read(fd, buf, sizeof(buf) - 1);

      close(fd);
      if (n > 0)
        {
          g_utcoff_min = atoi(buf);
          if (settings_save() != SAVED_NOWHERE)
            {
              unlink(paths[i]);
            }

          printf("home: time zone UTC%+d min from %s\n", g_utcoff_min,
                 paths[i]);
        }
    }
}

/* Screen off/on with the power key; a tap on the dark screen wakes it. */

static lv_obj_t *g_blank;

/* Power saving while dark: no rendering (the blank overlay is transparent,
 * so nothing needs drawing; the whole screen is redrawn on wake), and with
 * EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0 the receiver stops after that
 * long dark and restarts (gps_apply) when the screen comes back.
 */

static uint32_t g_blank_ms;
#if defined(CONFIG_EXAMPLES_NUVIGPS) && CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0
static bool g_gps_idle_off;
#endif

static void screen_on(void)
{
  int fd = open("/dev/backlight", O_WRONLY);

  if (fd >= 0)
    {
      write(fd, "on", 2);
      close(fd);
    }

  if (!lv_display_is_invalidation_enabled(NULL))
    {
      lv_display_enable_invalidation(NULL, true);
      lv_obj_invalidate(lv_screen_active());
    }

  if (g_blank != NULL)
    {
      lv_obj_delete_async(g_blank);
      g_blank = NULL;
    }

#if defined(CONFIG_EXAMPLES_NUVIGPS) && CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0
  if (g_gps_idle_off)
    {
      g_gps_idle_off = false;
      printf("home: screen on, GPS back on\n");
      gps_apply();
    }
#endif
}

static void blank_cb(lv_event_t *e)
{
  screen_on();
}

static bool g_power_init;    /* false: ignore the key presses so far */

static void screen_off(void)
{
  int fd = open("/dev/backlight", O_WRONLY);

  if (fd >= 0)
    {
      write(fd, "off", 3);
      close(fd);
    }

  if (g_blank == NULL)
    {
      g_blank = lv_obj_create(lv_layer_top());
      lv_obj_remove_style_all(g_blank);
      lv_obj_set_size(g_blank, SCR_W, SCR_H);
      lv_obj_add_flag(g_blank, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_add_event_cb(g_blank, blank_cb, LV_EVENT_CLICKED, NULL);
      g_blank_ms = lv_tick_get();
    }

  lv_display_enable_invalidation(NULL, false);
}

static void power_cb(lv_event_t *e);

/* Power off.  On battery /dev/power "off" switches the unit off (watchdog
 * reset with the power unlatched).  On USB power that would only restart
 * it, so the unit goes "off" like a phone on a charger instead: screen
 * dark, GPS stopped; unplugging then switches it off for real (without a
 * battery that happens anyway) and the power button turns it back on.
 */

static lv_obj_t *g_offscr;
static uint32_t g_off_t0;

static void power_off_now(void)
{
  int fd;

  paint_sync();
  fd = open("/dev/power", O_WRONLY);
  printf("home: power off\n");
  if (fd >= 0)
    {
      write(fd, "off\n", 4);
      close(fd);
    }
}

static void power_off(void)
{
  int pct;
  int ext = 0;
  int mv;
  unsigned long p;
  unsigned long lp;

  if (g_fwu_busy)
    {
      return;
    }

  power_read(&pct, &ext, &p, &lp, &mv);
  if (!ext)
    {
      power_off_now();                       /* does not return */
      return;
    }

#ifdef CONFIG_EXAMPLES_NUVIGPS
  gps_stop();
#endif

  g_offscr = lv_obj_create(lv_layer_top());
  lv_obj_set_size(g_offscr, SCR_W, SCR_H);
  lv_obj_set_style_radius(g_offscr, 0, 0);
  lv_obj_set_style_border_width(g_offscr, 0, 0);
  lv_obj_set_style_bg_color(g_offscr, lv_color_black(), 0);
  lv_obj_remove_flag(g_offscr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(g_offscr, LV_OBJ_FLAG_CLICKABLE);     /* swallow taps */
  lv_obj_t *l = lv_label_create(g_offscr);
  lv_obj_set_style_text_color(l, lv_color_hex(0xc0c8d0), 0);
  lv_obj_set_style_text_font(l, &UI_FONT_20, 0);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(l, LV_SYMBOL_POWER "  Off\n\n"
                    "Unplug USB to switch off completely.\n"
                    "Press the power button to turn on.");
  lv_obj_center(l);
  g_off_t0 = lv_tick_get();
  printf("home: off (on USB power)\n");
}

/* Called every 100 ms by powerkey_tick while "off" on USB power. */

static void power_off_tick(int ext, bool key)
{
  if (!ext)
    {
      power_off_now();                       /* unplugged: off for real */
      return;
    }

  if (key)                                   /* power button: back on */
    {
      lv_obj_delete(g_offscr);
      g_offscr = NULL;
      screen_on();
      gps_apply();
      printf("home: on\n");
      return;
    }

  if (g_off_t0 != 0 && lv_tick_elaps(g_off_t0) > 4000)
    {
      int fd = open("/dev/backlight", O_WRONLY);

      if (fd >= 0)
        {
          write(fd, "off", 3);
          close(fd);
        }

      g_off_t0 = 0;
    }
}

/* Low-battery warning: the kernel switches the unit off when low= reaches
 * 0; this only tells the user (and disappears if it is cancelled).
 */

static void lowbat_show(int secs)
{
  static lv_obj_t *box;
  static lv_obj_t *label;

  if (secs <= 0)
    {
      if (box != NULL)
        {
          lv_obj_delete(box);
          box = NULL;
        }

      return;
    }

  if (box == NULL)
    {
      screen_on();
      box = lv_obj_create(lv_layer_top());
      lv_obj_set_size(box, SCR_W, SCR_H);
      lv_obj_set_style_radius(box, 0, 0);
      lv_obj_set_style_border_width(box, 0, 0);
      lv_obj_set_style_bg_color(box, lv_color_hex(0x200808), 0);
      lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
      label = lv_label_create(box);
      lv_obj_set_style_text_color(label, lv_color_white(), 0);
      lv_obj_set_style_text_font(label, &UI_FONT_20, 0);
      lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_center(label);
      printf("home: battery low, off in %d s\n", secs);
    }

  lv_label_set_text_fmt(label, LV_SYMBOL_BATTERY_EMPTY "  Battery low\n\n"
                        "Switching off in %d s\n"
                        "Connect USB power to keep it on", secs);
}

static void powerkey_tick(lv_timer_t *t)
{
  static unsigned long last_p;
  static unsigned long last_l;
  unsigned long p;
  unsigned long l;
  int pct;
  int ext;
  int mv;

  if (!power_read(&pct, &ext, &p, &l, &mv))
    {
      return;
    }

  lowbat_show(g_lowbat);

  if (!g_power_init)
    {
      last_p = p;
      last_l = l;
      g_power_init = true;
      return;
    }

  if (powertest_active())                /* power key stops the test */
    {
      if (p != last_p || l != last_l)
        {
          powertest_key();
        }

      last_p = p;
      last_l = l;
      return;
    }

  if (g_offscr != NULL)
    {
      power_off_tick(ext, p != last_p || l != last_l);
      last_p = p;
      last_l = l;
      return;
    }

  if (l != last_l)                       /* long press: menu */
    {
      last_l = l;
      screen_on();
      power_cb(NULL);
    }
  else if (p != last_p)                  /* short press: screen off/on */
    {
      if (g_blank != NULL)
        {
          screen_on();
        }
      else
        {
          screen_off();
        }
    }

  last_p = p;
}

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

static void restart_cb(lv_event_t *e)
{
  paint_sync();
#ifdef CONFIG_STA206X_FWUPDATE
  /* 1390: a plain reset is a warm restart that stays in the m5 monitor;
   * status 9 boots the installed region 0x0e image from flash (so a
   * just-installed update actually runs).
   */

  printf("home: restarting (boot installed image)\n");
  usleep(100000);
  boardctl(BOARDIOC_RESET, 9);
#else
  printf("home: restarting (watchdog reset)\n");
  usleep(100000);
  boardctl(BOARDIOC_RESET, 0);
#endif
}

/* Power menu: a 2 x 2 grid of big buttons; Power off and Restart sit on
 * opposite corners so a slightly-off tap cannot hit the wrong one.  A tap
 * outside the panel cancels.
 */

static lv_obj_t *g_pmenu;

static void pmenu_close(void)
{
  if (g_pmenu != NULL)
    {
      lv_obj_delete_async(g_pmenu);
      g_pmenu = NULL;
    }
}

static void pmenu_cancel_cb(lv_event_t *e)
{
  if (lv_event_get_target(e) == lv_event_get_current_target(e))
    {
      pmenu_close();                         /* backdrop or Cancel */
    }
}

static void screen_off_cb(lv_event_t *e)
{
  pmenu_close();
  screen_off();
}

static void power_off_cb(lv_event_t *e)
{
  pmenu_close();
  power_off();
}

#define PMENU_W   LV_MIN(440, SCR_W - 12)
#define PMENU_BW  ((PMENU_W - 48) / 2)
#define PMENU_X2  (PMENU_W - 16 - PMENU_BW)

static lv_obj_t *pmenu_button(lv_obj_t *panel, int x, int y,
                              const char *text, uint32_t color,
                              lv_event_cb_t cb)
{
  lv_obj_t *b = lv_button_create(panel);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_size(b, PMENU_BW, 76);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_style_radius(b, 12, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
  lv_obj_set_style_text_font(l, SCR_SMALL ? &UI_FONT_16 :
                             &UI_FONT_20, 0);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  return b;
}

static void power_cb(lv_event_t *e)
{
  if (g_fwu_busy)
    {
      lv_obj_t *mb = lv_msgbox_create(NULL);

      lv_msgbox_add_title(mb, LV_SYMBOL_POWER " Power");
      lv_msgbox_add_text(mb, "A software update is being installed.\n"
                             "Please wait until it is done.");
      lv_msgbox_add_close_button(mb);
      lv_obj_set_width(mb, LV_MIN(400, SCR_W - 16));
      lv_obj_center(mb);
      return;
    }

  if (g_pmenu != NULL || g_offscr != NULL)
    {
      return;
    }

  g_pmenu = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(g_pmenu);
  lv_obj_set_size(g_pmenu, SCR_W, SCR_H);
  lv_obj_set_style_bg_color(g_pmenu, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_pmenu, LV_OPA_70, 0);
  lv_obj_add_flag(g_pmenu, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(g_pmenu, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(g_pmenu, pmenu_cancel_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_t *panel = lv_obj_create(g_pmenu);
  lv_obj_set_size(panel, PMENU_W, 222);
  lv_obj_center(panel);
  lv_obj_set_style_radius(panel, 14, 0);
  lv_obj_set_style_border_width(panel, 0, 0);
  lv_obj_set_style_pad_all(panel, 0, 0);
  lv_obj_set_style_bg_color(panel, lv_color_hex(0x1f252c), 0);
  lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);       /* not "outside" */

  lv_obj_t *t = lv_label_create(panel);
  lv_obj_set_style_text_font(t, &UI_FONT_20, 0);
  lv_obj_set_style_text_color(t, lv_color_white(), 0);
  lv_label_set_text(t, LV_SYMBOL_POWER "  Power");
  lv_obj_set_pos(t, 16, 10);

  lv_obj_t *off = pmenu_button(panel, 16, 44, LV_SYMBOL_POWER " Power off",
                               0xc0392b, power_off_cb);
  if (access("/dev/power", F_OK) != 0)
    {
      lv_obj_add_state(off, LV_STATE_DISABLED);        /* cannot, yet */
    }

  pmenu_button(panel, PMENU_X2, 44, LV_SYMBOL_EYE_CLOSE " Screen off", 0x3a72d0,
               screen_off_cb);
  lv_obj_t *c = pmenu_button(panel, 16, 132, "Cancel", 0x4a525c,
                             pmenu_cancel_cb);
  (void)c;
  pmenu_button(panel, PMENU_X2, 132, LV_SYMBOL_REFRESH " Restart", 0x4a525c,
               restart_cb);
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

static void build_home(void)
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

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/* ---- lag diagnostics ---------------------------------------------------- */

static uint32_t g_refr_start;
static uint32_t g_last_beat;

static void diag_disp_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);

  if (code == LV_EVENT_REFR_START)
    {
      g_refr_start = lv_tick_get();
    }
  else if (code == LV_EVENT_REFR_READY)
    {
      uint32_t d = lv_tick_elaps(g_refr_start);

      if (d > 100)
        {
          printf("home: [%lu] redraw took %lu ms\n",
                 (unsigned long)lv_tick_get(), (unsigned long)d);
        }
    }
}

static void diag_beat_cb(lv_timer_t *t)
{
  uint32_t now = lv_tick_get();

  if (g_last_beat != 0 && now - g_last_beat > 500)
    {
      printf("home: [%lu] main loop stalled %lu ms\n", (unsigned long)now,
             (unsigned long)(now - g_last_beat));
    }

  g_last_beat = now;
}

/* Tell the kernel that the launcher is not stuck: if this stops for
 * ALIVE_S seconds, the unit writes a crash record and restarts.
 */

#define ALIVE_S  120

static void alive(void)
{
  static int fd = -2;
  static uint32_t last;

  if (fd == -2)
    {
      fd = open("/dev/crash", O_WRONLY | O_CLOEXEC);
    }
  else if (lv_tick_elaps(last) < 5000)
    {
      return;
    }

  last = lv_tick_get();
  if (fd >= 0)
    {
      char s[16];
      int n = snprintf(s, sizeof(s), "alive %d", ALIVE_S);

      write(fd, s, n);
    }
}

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
/* Threads in the group of a task; 0 = the task is gone. */

static int app_threads(pid_t pid)
{
  char path[40];
  char line[48];
  FILE *f;
  int n = 0;

  snprintf(path, sizeof(path), "/proc/%d/group/status", (int)pid);
  f = fopen(path, "r");
  if (f == NULL)
    {
      return kill(pid, 0) == 0 ? 1 : 0;
    }

  while (fgets(line, sizeof(line), f) != NULL)
    {
      if (sscanf(line, "Members: %d", &n) == 1)
        {
          break;
        }
    }

  fclose(f);
  return n;
}

/* Wait for a program from the drive.  The launcher is paused meanwhile, so
 * the power key closes the program: SIGTERM first (it may clean up), then
 * by force.  Not by force while it has more threads: they would go on
 * running in memory that is freed.
 */

static void app_wait(pid_t pid, FAR int *status)
{
  unsigned long p0 = 0;
  unsigned long l0 = 0;
  unsigned long p;
  unsigned long l;
  uint32_t asked = 0;
  uint32_t looked = lv_tick_get();
  bool stop = false;
  int pct;
  int ext;
  int mv;
  bool have = power_read(&pct, &ext, &p0, &l0, &mv);

  while (waitpid(pid, status, WNOHANG) == 0)
    {
      alive();
      usleep(30000);
      if (!have || lv_tick_elaps(looked) < 100)
        {
          continue;
        }

      looked = lv_tick_get();
      if (!stop)
        {
          if (power_read(&pct, &ext, &p, &l, &mv) && (p != p0 || l != l0))
            {
              printf("home: power key, closing the program\n");
              kill(pid, SIGTERM);
              stop = true;
              asked = looked;
            }
        }
      else if (lv_tick_elaps(asked) > 700)
        {
          if (app_threads(pid) == 1)
            {
              task_delete(pid);
            }

          asked = looked;
        }
    }
}

/* Forget the touches and key presses that were meant for the program. */

static void app_input_flush(void)
{
  lv_indev_t *in = NULL;

  while ((in = lv_indev_get_next(in)) != NULL)
    {
      lv_indev_read_cb_t rd = lv_indev_get_read_cb(in);
      lv_indev_data_t d;
      int n = 0;

      if (rd == NULL)
        {
          continue;
        }

      do
        {
          memset(&d, 0, sizeof(d));
          rd(in, &d);
        }
      while (d.continue_reading && ++n < 256);

      lv_indev_reset(in, NULL);
      if (d.state == LV_INDEV_STATE_PRESSED)
        {
          lv_indev_wait_release(in);
        }
    }

  g_power_init = false;
}
#endif

int main(int argc, FAR char *argv[])
{
  if (argc > 1 && strcmp(argv[1], "fwu") == 0)
    {
#ifdef CONFIG_OMAP16XX_FWUPDATE
      return fwu200_cli(argc, argv);           /* console: Slot A NAND update */
#else
      return fwu_cli(argc, argv);              /* console: update tests */
#endif
    }
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  if (argc > 1 && strcmp(argv[1], "b64dec") == 0)
    {
      return myapps_b64dec_cli(argc, argv);    /* console: binary push helper */
    }
#endif

  /* one launcher only: a second "home X" hands X to the running one */

  if (g_home_running)
    {
      if (argc > 2)
        {
          snprintf(g_home_req, sizeof(g_home_req), "%s %s", argv[1], argv[2]);
        }
      else if (argc > 1)
        {
          strlcpy(g_home_req, argv[1], sizeof(g_home_req));
        }

      printf("home: already running%s%s\n", argc > 1 ? ", opening " : "",
             argc > 1 ? g_home_req : "");
      return 0;
    }

  g_home_running = true;

  lv_nuttx_dsc_t info;
  lv_nuttx_result_t result;

  if (lv_is_initialized())
    {
      return 1;
    }

  lv_init();
  lv_nuttx_dsc_init(&info);
  info.input_path = "/dev/input0";
  lv_nuttx_init(&info, &result);

  if (result.disp == NULL)
    {
      printf("home: display init failed\n");
      return 1;
    }

#if LV_USE_PERF_MONITOR
  lv_sysmon_hide_performance(result.disp);     /* built for the benchmark */
#endif

  lv_display_add_event_cb(result.disp, diag_disp_cb, LV_EVENT_REFR_START,
                          NULL);
  lv_display_add_event_cb(result.disp, diag_disp_cb, LV_EVENT_REFR_READY,
                          NULL);
  lv_timer_create(diag_beat_cb, 100, NULL);
  settings_load();
  snd_setvol(g_volume_init);
  build_home();
  gps_apply();                                 /* fix ready when needed */
#ifdef CONFIG_EXAMPLES_NUVIBT
  bt_service_start();                          /* accept pairing/calls/SPP */
#endif
  printf("home: running\n");

  /* "home <tile>" opens a tile directly (for unattended screenshots). */

  /* "home /mnt/garmin/dir/pic.png" opens Files in that folder and shows
   * the picture.
   */

  if (argc > 1 && argv[1][0] == '/')
    {
      char *slash = strrchr(argv[1], '/');

      open_files();
      if (g_fl != NULL && slash != NULL && slash > argv[1])
        {
          *slash = '\0';
          strlcpy(g_fl->path, argv[1], sizeof(g_fl->path));
          files_fill();
          for (int i = 0; i < g_fl->n; i++)
            {
              if (strcmp(g_fl->e[i].name, slash + 1) == 0)
                {
                  pic_open(i);
                  break;
                }
            }
        }

      argc = 1;
    }

  if (argc > 2)
    {
      char req[128];
      snprintf(req, sizeof(req), "%s %s", argv[1], argv[2]);
      open_named(req);
    }
  else if (argc > 1)
    {
      open_named(argv[1]);
    }
  else if (g_autostart[0] != '\0')
    {
      printf("home: autostart %s\n", g_autostart);
      open_named(g_autostart);
    }

  for (; ; )
    {
      if (g_home_req[0])                     /* from a second "home X" */
        {
          open_named(g_home_req);
          g_home_req[0] = '\0';
        }

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
      {
        char exec_path[128];
        if (myapps_take_pending_exec(exec_path, sizeof(exec_path)))
          {
            char *eargv[] = { exec_path, NULL };
            pid_t pid = -1;
            int status = 0;

            printf("home: exec %s\n", exec_path);
            if (posix_spawn(&pid, exec_path, NULL, NULL, eargv, NULL) == 0 &&
                pid > 0)
              {
                app_wait(pid, &status);
                printf("home: %s exited (%d)\n", exec_path, status);
              }
            else
              {
                printf("home: posix_spawn(%s) failed: %d\n", exec_path, errno);
                plugin_toast("ELF launch failed");
              }

            app_input_flush();
            lv_obj_invalidate(lv_screen_active());
            g_last_beat = lv_tick_get();
          }
      }
#endif

      uint32_t idle = lv_timer_handler();

      alive();
      usleep((idle ? idle : 1) * 1000);
    }

  return 0;
}
