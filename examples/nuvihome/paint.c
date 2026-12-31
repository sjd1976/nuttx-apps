/****************************************************************************
 * apps/examples/nuvihome/paint.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Paint
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "launcher.h"

#define PAINT_TB  40                    /* paint toolbar height */
#define CANVAS_H  (SCR_H - PAINT_TB)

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

#define PAINT_FILE    "/mnt/media/paint.bmp"
#define PAINT_NEW     "/mnt/media/paint.new"
#define PAINT_OWN     "/mnt/cfg/paint.bmp"      /* no card: see paint_own() */
#define PAINT_OWN_NEW "/mnt/cfg/paint.new"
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

/* The 200 has a small settings store of its own: a drawing goes there while no
 * card is in.  Elsewhere /mnt/cfg is only another name for the same volume.
 */

static bool paint_own(void)
{
  char to[2];

  return readlink("/mnt/cfg", to, sizeof(to)) < 0 &&
         access("/mnt/cfg", F_OK) == 0;
}

/* Room for a second copy, and a block to spare for the settings */

static bool paint_own_room(void)
{
  struct statfs st;

  return paint_own() && statfs("/mnt/cfg", &st) == 0 &&
         (uint64_t)st.f_bavail * st.f_bsize >=
         PAINT_HDR + sizeof(g_canvas_buf) + st.f_bsize;
}

static void paint_write(uint16_t *px)
{
  FAR const char *file = PAINT_FILE;
  uint8_t hdr[PAINT_HDR];
  bool ok = false;
  FAR const char *tmp = PAINT_NEW;
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);

  if (fd < 0 && paint_own_room())
    {
      file = PAINT_OWN;
      tmp  = PAINT_OWN_NEW;
      fd   = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }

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
      unlink(file);
      ok = rename(tmp, file) == 0;
    }

  if (ok && strcmp(file, PAINT_FILE) == 0 && paint_own())
    {
      unlink(PAINT_OWN);                         /* the card has the newer one */
      unlink(PAINT_OWN_NEW);
    }

  if (!ok && strcmp(tmp, PAINT_OWN_NEW) == 0)
    {
      unlink(tmp);                               /* give the space back */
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

void paint_sync(void)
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

  /* A copy on the unit itself is newer than one on the card */

  fd = paint_own() ? open(PAINT_OWN, O_RDONLY) : -1;
  if (fd < 0 && paint_own())
    {
      fd = open(PAINT_OWN_NEW, O_RDONLY);
    }

  if (fd < 0)
    {
      fd = open(PAINT_FILE, O_RDONLY);
    }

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

void open_paint(void)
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
