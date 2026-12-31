/****************************************************************************
 * apps/examples/nuvihome/touch.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Touch test and touch calibration
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <nuttx/input/touchscreen.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "ui_font.h"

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

void open_touchtest(void)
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

void open_calibrate(void)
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
