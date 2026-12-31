/****************************************************************************
 * apps/examples/nuvihome/rundown.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Battery run-down test (Settings > Battery): screen and GPS stay on, the
 * battery readings go to rundown.txt every 30 s until the unit dies.  With
 * a steady load the time to the last line gives the real charge at every
 * voltage, which /dev/power can only guess from a generic curve.
 *
 * Time counts from unplugging.  The log is on the GARMIN drive or SD card,
 * else in the settings storage; the previous one is kept as rundown.old.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "powertest.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif

#define TICK_MS      5000
#define LOG_TICKS    6                          /* one log line per 30 s */

static const char * const g_dirs[] =
{
  "/mnt/media", "/mnt/cfg"
};

static struct
{
  bool        active;
  bool        unplugged;
  const char *dir;                             /* NULL: no place for a log */
  uint32_t    t0;                              /* unplugged, uptime s */
  int         ticks;
  int         sum;
  int         n;
  int         mv;
  int         pct;
  int         ext;
  lv_timer_t *timer;
  lv_obj_t   *overlay;
  lv_obj_t   *text;
  lv_obj_t   *start;
  lv_obj_t   *stop_label;
} g_rd;

static uint32_t up_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)ts.tv_sec;
}

static bool rdlog(int flags, const char *fmt, ...)
{
  char path[40];
  char b[200];
  va_list ap;
  bool ok = false;
  int fd;
  int n;

  if (g_rd.dir == NULL)
    {
      return false;
    }

  va_start(ap, fmt);
  n = vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  n = n >= (int)sizeof(b) ? (int)sizeof(b) - 1 : n;
  snprintf(path, sizeof(path), "%s/rundown.txt", g_rd.dir);
  fd = open(path, O_WRONLY | O_CREAT | flags, 0666);
  if (fd >= 0)
    {
      ok = write(fd, b, n) == n && fsync(fd) == 0;
      close(fd);
    }

  return ok;
}

/* Value of " KEY=" in the /dev/power line, "-" if this unit has none */

static const char *field(const char *line, const char *key, char *out,
                         size_t size)
{
  const char *p = strstr(line, key);
  size_t n = 0;

  if (p != NULL)
    {
      p += strlen(key);
      n = strcspn(p, " \n");
      n = n < size ? n : size - 1;
      memcpy(out, p, n);
    }

  out[n] = '\0';
  return n > 0 ? out : "-";
}

static bool sample(char *line, size_t size)
{
  int fd = open("/dev/power", O_RDONLY);
  int n;

  if (fd < 0)
    {
      return false;
    }

  n = read(fd, line, size - 1);
  close(fd);
  line[n > 0 ? n : 0] = '\0';
  if (sscanf(line, "bat_mv=%d bat_pct=%d ext=%d", &g_rd.mv, &g_rd.pct,
             &g_rd.ext) != 3)
    {
      return false;
    }

  char raw[12];

  g_rd.mv = atoi(field(line, " raw_mv=", raw, sizeof(raw)));
  return true;
}

static void keep_gps_on(void)
{
#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (gps_stopped())
    {
      gps_start(NULL);
    }
  else if (gps_simulating())
    {
      gps_stop();                              /* started at a later tick */
    }
#endif
}

static void show(void)
{
  uint32_t s = up_s() - g_rd.t0;

  if (!g_rd.unplugged)
    {
      lv_label_set_text(g_rd.text, LV_SYMBOL_USB "  Unplug USB to begin.\n\n"
                        "Charge to full first. The time counts from "
                        "unplugging.");
    }
  else
    {
      lv_label_set_text_fmt(g_rd.text, LV_SYMBOL_BATTERY_2
                            "  Run-down test\n\n"
                            "On battery for %lu:%02lu:%02lu\n"
                            "%d.%02d V%s\n\n%s",
                            (unsigned long)(s / 3600),
                            (unsigned long)(s / 60 % 60),
                            (unsigned long)(s % 60), g_rd.mv / 1000,
                            g_rd.mv % 1000 / 10,
                            g_rd.ext ? "   (USB power!)" : "",
                            g_rd.dir != NULL ?
                            "Runs until the battery is empty." :
                            "NOT SAVED: no place for the log.");
    }
}

static void tick_cb(lv_timer_t *t)
{
  char line[440];
  char ma[12];
  char load[12];
  char temp[12];
  int was_ext = g_rd.ext;

  keep_gps_on();
  if (!sample(line, sizeof(line)))
    {
      return;
    }

  if (!g_rd.unplugged && !g_rd.ext)
    {
      g_rd.unplugged = true;
      g_rd.t0 = up_s();
      g_rd.ticks = 0;
      g_rd.sum = 0;
      g_rd.n = 0;
      rdlog(O_APPEND, "# unplugged\n");
    }
  else if (g_rd.unplugged && was_ext != g_rd.ext)
    {
      rdlog(O_APPEND, "# t=%lu usb power %s\n",
            (unsigned long)(up_s() - g_rd.t0), g_rd.ext ? "on" : "off");
    }

  if (g_rd.unplugged && !g_rd.ext)
    {
      if (g_rd.mv > 0)
        {
          g_rd.sum += g_rd.mv;
          g_rd.n++;
        }

      if (++g_rd.ticks >= LOG_TICKS)
        {
          if (!rdlog(O_APPEND, "t=%lu mv=%d n=%d last=%d pct=%d ma=%s "
                     "load_ma=%s temp=%s\n",
                     (unsigned long)(up_s() - g_rd.t0),
                     g_rd.n > 0 ? g_rd.sum / g_rd.n : 0, g_rd.n, g_rd.mv,
                     g_rd.pct,
                     field(line, " chg_now_ma=", ma, sizeof(ma)),
                     field(line, " load_ma=", load, sizeof(load)),
                     field(line, " temp=", temp, sizeof(temp))))
            {
              g_rd.dir = NULL;
            }

          g_rd.ticks = 0;
          g_rd.sum = 0;
          g_rd.n = 0;
        }
    }

  show();
}

static void close_overlay(void)
{
  if (g_rd.overlay != NULL)
    {
      lv_obj_delete_async(g_rd.overlay);
      g_rd.overlay = NULL;
    }
}

bool rundown_active(void)
{
  return g_rd.active;
}

void rundown_stop(void)
{
  if (g_rd.active)
    {
      rdlog(O_APPEND, "# stopped by hand\n");
      g_rd.active = false;
      lv_timer_delete(g_rd.timer);
      gps_apply();
      printf("rundown: stopped\n");
    }

  close_overlay();
}

static void stop_cb(lv_event_t *e)
{
  rundown_stop();
}

void rundown_start(void)
{
  struct utsname u;
  char old[40];
  char path[40];
  char line[440];

  if (g_rd.overlay == NULL)
    {
      rundown_open();
    }

  if (powertest_active() || g_rd.overlay == NULL)
    {
      return;                                  /* also: already running */
    }

  memset(&u, 0, sizeof(u));
  uname(&u);
  g_rd.unplugged = false;
  g_rd.ext = 1;
  sample(line, sizeof(line));

  for (int i = 0; i < 2; i++)
    {
      g_rd.dir = g_dirs[i];
      snprintf(path, sizeof(path), "%s/rundown.txt", g_rd.dir);
      snprintf(old, sizeof(old), "%s/rundown.old", g_rd.dir);
      if (access(path, F_OK) == 0)
        {
          unlink(old);
          rename(path, old);
        }

      if (rdlog(O_TRUNC, "# rundown %s build=%s mv=%d ext=%d\n"
                "# t (s on battery) mv (30 s mean) n last pct ma (- = "
                "discharge) load_ma (estimate) temp (C)\n",
                CONFIG_ARCH_BOARD, u.version, g_rd.mv, g_rd.ext))
        {
          break;
        }

      g_rd.dir = NULL;
    }

  g_rd.active = true;
  g_rd.ext = 1;                                /* the tick sees the change */
  lv_obj_add_flag(g_rd.start, LV_OBJ_FLAG_HIDDEN);
  lv_label_set_text(g_rd.stop_label, LV_SYMBOL_STOP "  Stop");
  g_rd.timer = lv_timer_create(tick_cb, TICK_MS, NULL);
  tick_cb(g_rd.timer);
  show();
  printf("rundown: started, log in %s\n",
         g_rd.dir != NULL ? g_rd.dir : "(none)");
}

static void start_cb(lv_event_t *e)
{
  rundown_start();
}

static lv_obj_t *button(lv_obj_t *parent, lv_align_t align, uint32_t color,
                        const char *text, lv_event_cb_t cb, lv_obj_t **label)
{
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_size(b, 130, 44);
  lv_obj_align(b, align, 0, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  if (label != NULL)
    {
      *label = l;
    }

  return b;
}

/* A layer over everything: explanation, Start and Cancel, then the test */

void rundown_open(void)
{
  if (g_rd.overlay != NULL || powertest_active())
    {
      return;
    }

  g_rd.overlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(g_rd.overlay, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_radius(g_rd.overlay, 0, 0);
  lv_obj_set_style_border_width(g_rd.overlay, 0, 0);
  lv_obj_set_style_bg_color(g_rd.overlay, lv_color_hex(0x101418), 0);
  lv_obj_remove_flag(g_rd.overlay, LV_OBJ_FLAG_SCROLLABLE);

  g_rd.text = lv_label_create(g_rd.overlay);
  lv_obj_set_style_text_color(g_rd.text, lv_color_hex(0xd8e0e8), 0);
  lv_obj_set_style_text_font(g_rd.text, &UI_FONT_16, 0);
  lv_obj_set_width(g_rd.text, LV_PCT(100));
  lv_label_set_text(g_rd.text, "Battery run-down test\n\n"
                    "Charge to full, tap Start, then unplug USB. Screen "
                    "and GPS stay on until the battery is empty. "
                    "The voltage is saved every 30 s in rundown.txt.");

  button(g_rd.overlay, LV_ALIGN_BOTTOM_LEFT, 0x56606c, "Cancel", stop_cb,
         &g_rd.stop_label);
  g_rd.start = button(g_rd.overlay, LV_ALIGN_BOTTOM_RIGHT, 0x2a9a5e,
                      LV_SYMBOL_PLAY "  Start", start_cb, NULL);
}
