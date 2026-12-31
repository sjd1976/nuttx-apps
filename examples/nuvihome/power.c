/****************************************************************************
 * apps/examples/nuvihome/power.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: power state (/dev/power), power key, screen on/off, low-battery
 * warning, power menu, restart.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/boardctl.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "powertest.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif

static int g_lowbat;                     /* /dev/power low=: s until off */

bool power_read(int *pct, int *ext, unsigned long *presses,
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

/* Screen off/on with the power key; a tap on the dark screen wakes it. */

lv_obj_t *g_blank;

/* Power saving while dark: no rendering (the blank overlay is transparent,
 * so nothing needs drawing; the whole screen is redrawn on wake), and with
 * EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0 the receiver stops after that
 * long dark and restarts (gps_apply) when the screen comes back.
 */

uint32_t g_blank_ms;
#if defined(CONFIG_EXAMPLES_NUVIGPS) && CONFIG_EXAMPLES_NUVIHOME_GPS_IDLE_OFF_MIN > 0
bool g_gps_idle_off;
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

bool g_power_init;           /* false: ignore the key presses so far */

void screen_off(void)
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

/* Power off.  On battery /dev/power "off" switches the unit off (watchdog
 * reset with the power unlatched).  On USB power that would only restart
 * it, so the unit goes "off" like a phone on a charger instead: screen
 * dark, GPS stopped; unplugging then switches it off for real (without a
 * battery that happens anyway) and the power button turns it back on.
 */

lv_obj_t *g_offscr;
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

#ifdef BATTERY_BY_GPS
/* With GPS on its service keeps the reading fresh.  With GPS off, on
 * battery: a short measurement every BATTERY_EVERY_MS, or BATTERY_RETRY_MS
 * after one without a result.
 */

#define BATTERY_EVERY_MS (10 * 60000)
#define BATTERY_RETRY_MS 60000

static uint32_t g_measure_ms;
static bool g_measured;

void battery_measure(void)
{
  if (gps_stopped() && !powertest_active() && g_offscr == NULL)
    {
      g_measured = true;
      g_measure_ms = lv_tick_get();
      gps_measure();
    }
}

static void battery_tick(int ext, int mv)
{
  static int was_ext = 1;

  if (!ext && (was_ext || !g_measured ||
               lv_tick_elaps(g_measure_ms) >
               (mv > 0 ? BATTERY_EVERY_MS : BATTERY_RETRY_MS)))
    {
      battery_measure();
    }

  was_ext = ext;
}
#endif

void powerkey_tick(lv_timer_t *t)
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
#ifdef BATTERY_BY_GPS
  battery_tick(ext, mv);
#endif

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

void restart_cb(lv_event_t *e)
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

void power_cb(lv_event_t *e)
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
