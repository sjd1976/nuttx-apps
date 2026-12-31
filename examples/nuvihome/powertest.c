/****************************************************************************
 * apps/examples/nuvihome/powertest.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unattended battery power measurement for the nuvi 1390.
 *
 * The unit has no current sensor, so the load is measured from how fast
 * the battery voltage falls.  The test cycles through phases that switch
 * one feature at a time:
 *
 *   A  baseline: screen on (current brightness), GPS on, CPU idle (WFI) on
 *   B  CPU idle off (the core spins, as before WFI)
 *   C  GPS off
 *   D  backlight off (LCD controller on, no drawing)
 *   E  backlight + LCD controller off
 *   F  minimal: dark, LCD controller off, GPS off
 *
 * Every round is A x1 A x2 A x3 A x4 A x5 with x1..x5 = B..F in a new
 * random order: each feature phase sits between two baseline phases, so
 * tools/nuvi1390/powerlog1390.py compares its slope with the baseline right before
 * and after it (that cancels most of the battery curve's non-linearity),
 * and the shuffled order spreads every phase over the whole discharge.
 * A round takes 10 phases x phase_min (default 10 min = 100 min) and the
 * test repeats until the low-battery shutdown (the kernel's: below 3300 mV
 * for 30 s, then 15 s) switches the unit off.  The first phase W (2 min)
 * is the "unplug now" time and is not analysed.
 *
 * Log /mnt/media/powerlog.txt: one line per 30 s (mean of the six 5 s
 * readings of /dev/power mv10, 0.1 mV) with phase, flags and battery
 * state, appended and fsync'd per line (open/close each time, so the file
 * survives the power-off and never holds the drive).  "# step" lines give
 * the voltage just before and 10 s after each phase switch (the battery's
 * internal resistance turns a load step into a voltage step: a second,
 * independent estimate).  External power (ext=1) marks the phase invalid.
 *
 * Touches are swallowed by a full-screen overlay for the whole test (a tap
 * must not light a dark phase); the power key stops it.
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

#define LOG_PATH     "/mnt/media/powerlog.txt"
#define TICK_MS      5000
#define LOG_TICKS    6                          /* one log line per 30 s */
#define WARMUP_S     120
#define NSEQ         10

struct phase_s
{
  char        id;
  const char *name;
  uint8_t     wfi;
  uint8_t     gps;
  uint8_t     bl;
  uint8_t     lcd;
};

static const struct phase_s g_ph[] =
{
  { 'A', "baseline (screen on, GPS on)",        1, 1, 1, 1 },
  { 'B', "CPU idle (WFI) off",                  0, 1, 1, 1 },
  { 'C', "GPS off",                             1, 0, 1, 1 },
  { 'D', "backlight off",                       1, 1, 0, 1 },
  { 'E', "backlight + LCD controller off",      1, 1, 0, 0 },
  { 'F', "minimal (dark, LCD off, GPS off)",    1, 0, 0, 0 },
  { 'W', "warm-up: unplug USB now",             1, 1, 1, 1 },
};

#define PH_A  0
#define PH_W  6

static struct
{
  bool        active;
  const struct powertest_ops_s *ops;
  int         phase_min;
  int         cycle;
  int         pos;                             /* index into seq, -1 = W */
  uint8_t     seq[NSEQ];
  int         cur;                             /* index into g_ph */
  uint32_t    t0;                              /* test start, uptime s */
  uint32_t    ph_t0;
  int         ticks;
  int64_t     sum10;
  int         n;
  int         mv10;
  int         mv;
  int         pct;
  int         ext;
  int         low;
  int         wfi;
  bool        invalid;                         /* ext power seen */
  int         step_from;
  int         step_pre10;
  int         step_ticks;                      /* >0: step post pending */
  lv_timer_t *timer;
  lv_obj_t   *overlay;
  lv_obj_t   *status;
  lv_obj_t   *info;                            /* on the build screen */
} g_pt;

static uint32_t up_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)ts.tv_sec;
}

static void ptlog(const char *fmt, ...)
{
  char b[256];
  va_list ap;
  int fd;
  int n;

  va_start(ap, fmt);
  n = vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  if (n <= 0)
    {
      return;
    }

  n = n >= (int)sizeof(b) ? (int)sizeof(b) - 1 : n;
  fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (fd >= 0)
    {
      write(fd, b, n);
      fsync(fd);
      close(fd);
    }
}

static void dev_write(const char *dev, const char *s)
{
  int fd = open(dev, O_WRONLY);

  if (fd >= 0)
    {
      write(fd, s, strlen(s));
      close(fd);
    }
}

static bool power_sample(void)
{
  char buf[256] = { 0 };
  int fd = open("/dev/power", O_RDONLY);
  char *p;
  int chg;
  int n;

  if (fd < 0)
    {
      return false;
    }

  n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0 || sscanf(buf, "bat_mv=%d bat_pct=%d ext=%d chg_ma=%d",
                       &g_pt.mv, &g_pt.pct, &g_pt.ext, &chg) != 4)
    {
      return false;
    }

  p = strstr(buf, " mv10=");
  g_pt.mv10 = p != NULL ? atoi(p + 6) : g_pt.mv * 10;
  p = strstr(buf, " low=");
  g_pt.low = p != NULL ? atoi(p + 5) : 0;
  p = strstr(buf, " wfi=");
  g_pt.wfi = p != NULL ? atoi(p + 5) : -1;
  return true;
}

static void shuffle(void)
{
  uint8_t x[5] = { 1, 2, 3, 4, 5 };            /* B..F */

  for (int i = 4; i > 0; i--)
    {
      int j = rand() % (i + 1);
      uint8_t t = x[i];

      x[i] = x[j];
      x[j] = t;
    }

  for (int i = 0; i < 5; i++)
    {
      g_pt.seq[2 * i] = PH_A;
      g_pt.seq[2 * i + 1] = x[i];
    }
}

static void apply(int ph)
{
  const struct phase_s *p = &g_ph[ph];

  dev_write("/dev/power", p->wfi ? "wfi 1" : "wfi 0");

  if (p->gps)
    {
      g_pt.ops->gps_on();
    }
  else
    {
      g_pt.ops->gps_off();
    }

  if (p->bl)
    {
      dev_write("/dev/backlight", "lcdon");
      dev_write("/dev/backlight", "on");
      lv_display_enable_invalidation(NULL, true);
      lv_obj_invalidate(lv_layer_top());
    }
  else
    {
      lv_display_enable_invalidation(NULL, false);   /* no drawing dark */
      dev_write("/dev/backlight", "off");
      dev_write("/dev/backlight", p->lcd ? "lcdon" : "lcdoff");
    }
}

static uint32_t phase_secs(void)
{
  return g_pt.cur == PH_W ? WARMUP_S : (uint32_t)g_pt.phase_min * 60;
}

static void show_status(void)
{
  uint32_t now = up_s();
  uint32_t el = now - g_pt.ph_t0;
  uint32_t left = phase_secs() > el ? phase_secs() - el : 0;

  if (g_pt.status == NULL || !g_ph[g_pt.cur].bl)
    {
      return;                                   /* dark: nothing drawn */
    }

  lv_label_set_text_fmt(g_pt.status,
                        LV_SYMBOL_CHARGE "  POWER TEST running\n\n"
                        "Phase %c: %s\n"
                        "%lu:%02lu left in this phase, round %d\n"
                        "Battery %d.%d mV  %d%%%s\n\n"
                        "%s"
                        "Please don't touch it (touches are ignored).\n"
                        "The screen is dark in some phases.\n"
                        "Power key = stop the test.",
                        g_ph[g_pt.cur].id, g_ph[g_pt.cur].name,
                        (unsigned long)(left / 60),
                        (unsigned long)(left % 60), g_pt.cycle + 1,
                        g_pt.mv10 / 10, g_pt.mv10 % 10, g_pt.pct,
                        g_pt.ext ? "  (USB power)" : "",
                        g_pt.ext ? LV_SYMBOL_WARNING
                        " Unplug USB: data on USB power is not used.\n\n" :
                        "");
}

static void next_phase(void)
{
  int from = g_pt.cur;
  uint32_t now = up_s();

  ptlog("# phase end t=%lu ph=%c cyc=%d invalid=%d\n",
       (unsigned long)(now - g_pt.t0), g_ph[from].id, g_pt.cycle,
       g_pt.invalid ? 1 : 0);

  if (++g_pt.pos >= NSEQ)
    {
      g_pt.pos = 0;
      g_pt.cycle++;
      shuffle();
    }

  g_pt.cur = g_pt.seq[g_pt.pos];
  g_pt.ph_t0 = now;
  g_pt.invalid = false;
  g_pt.step_from = from;
  g_pt.step_pre10 = g_pt.mv10;                 /* last reading before */
  g_pt.step_ticks = 2;                         /* post: 10 s after */
  apply(g_pt.cur);
  ptlog("# phase start t=%lu ph=%c cyc=%d pos=%d wfi=%d gps=%d bl=%d "
       "lcd=%d (%s)\n", (unsigned long)(now - g_pt.t0), g_ph[g_pt.cur].id,
       g_pt.cycle, g_pt.pos, g_ph[g_pt.cur].wfi, g_ph[g_pt.cur].gps,
       g_ph[g_pt.cur].bl, g_ph[g_pt.cur].lcd, g_ph[g_pt.cur].name);
}

static void tick_cb(lv_timer_t *t)
{
  uint32_t now = up_s();

  if (!power_sample())
    {
      return;
    }

  if (g_pt.ext)
    {
      g_pt.invalid = true;
    }

  g_pt.sum10 += g_pt.mv10;
  g_pt.n++;

  if (g_pt.step_ticks > 0 && --g_pt.step_ticks == 0)
    {
      ptlog("# step t=%lu from=%c to=%c pre=%d.%d post=%d.%d ext=%d\n",
           (unsigned long)(now - g_pt.t0), g_ph[g_pt.step_from].id,
           g_ph[g_pt.cur].id, g_pt.step_pre10 / 10, g_pt.step_pre10 % 10,
           g_pt.mv10 / 10, g_pt.mv10 % 10, g_pt.ext);
    }

  if (++g_pt.ticks >= LOG_TICKS)
    {
      int avg10 = g_pt.n > 0 ? (int)(g_pt.sum10 / g_pt.n) : g_pt.mv10;

      ptlog("t=%lu ph=%c cyc=%d pt=%lu mv=%d.%d n=%d mvint=%d pct=%d ext=%d "
           "low=%d wfi=%d gps=%d bl=%d lcd=%d ok=%d\n",
           (unsigned long)(now - g_pt.t0), g_ph[g_pt.cur].id, g_pt.cycle,
           (unsigned long)(now - g_pt.ph_t0), avg10 / 10, avg10 % 10,
           g_pt.n, g_pt.mv, g_pt.pct, g_pt.ext, g_pt.low, g_pt.wfi,
           g_ph[g_pt.cur].gps, g_ph[g_pt.cur].bl, g_ph[g_pt.cur].lcd,
           (g_pt.invalid || g_pt.cur == PH_W) ? 0 : 1);
      g_pt.ticks = 0;
      g_pt.sum10 = 0;
      g_pt.n = 0;
    }

  if (now - g_pt.ph_t0 >= phase_secs())
    {
      next_phase();
    }

  show_status();
}

static void stop(const char *why)
{
  if (!g_pt.active)
    {
      return;
    }

  ptlog("# stop t=%lu reason=%s\n", (unsigned long)(up_s() - g_pt.t0), why);
  printf("powertest: stopped (%s)\n", why);
  g_pt.active = false;
  lv_timer_delete(g_pt.timer);
  g_pt.timer = NULL;

  dev_write("/dev/power", "wfi 1");
  dev_write("/dev/backlight", "lcdon");
  dev_write("/dev/backlight", "on");
  lv_display_enable_invalidation(NULL, true);
  if (g_pt.overlay != NULL)
    {
      lv_obj_delete(g_pt.overlay);
      g_pt.overlay = NULL;
      g_pt.status = NULL;
    }

  lv_obj_invalidate(lv_screen_active());
  g_pt.ops->gps_restore();

  if (g_pt.info != NULL)
    {
      lv_label_set_text_fmt(g_pt.info, "Stopped (%s) after %lu min.\n"
                            "The results are in powerlog.txt on the "
                            "GARMIN drive.", why,
                            (unsigned long)((up_s() - g_pt.t0) / 60));
    }
}

static void start(int phase_min)
{
  struct utsname u;
  time_t now = time(NULL);
  struct tm tm;
  char when[32] = "clock not set";

  if (powertest_active())
    {
      return;
    }

  memset(&u, 0, sizeof(u));
  uname(&u);
  if (now > 1577836800)                          /* 2020: clock set */
    {
      gmtime_r(&now, &tm);
      strftime(when, sizeof(when), "%Y-%m-%d %H:%M UTC", &tm);
    }

  g_pt.active = true;
  g_pt.phase_min = phase_min;
  g_pt.cycle = 0;
  g_pt.pos = -1;                               /* W first, then seq[0] */
  g_pt.t0 = up_s();
  g_pt.ph_t0 = g_pt.t0;
  g_pt.ticks = 0;
  g_pt.sum10 = 0;
  g_pt.n = 0;
  g_pt.invalid = false;
  g_pt.step_ticks = 0;
  srand((unsigned)(g_pt.t0 * 2654435761u) ^ (unsigned)now);
  shuffle();
  g_pt.cur = PH_W;
  power_sample();

  ptlog("# powertest start %s uptime=%lu phase_min=%d warmup_s=%d "
       "build=%s %s\n", when, (unsigned long)g_pt.t0, phase_min, WARMUP_S,
       u.release, u.version);
  ptlog("# columns: t (s since start) ph cyc pt (s in phase) mv (30 s mean, "
       "0.1 mV) n mvint pct ext low wfi gps bl lcd ok\n");
  ptlog("# phases: A base, B wfi off, C gps off, D backlight off, E bl+lcd "
       "off, F minimal, W warm-up\n");

  g_pt.overlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(g_pt.overlay, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_radius(g_pt.overlay, 0, 0);
  lv_obj_set_style_border_width(g_pt.overlay, 0, 0);
  lv_obj_set_style_bg_color(g_pt.overlay, lv_color_hex(0x101418), 0);
  lv_obj_remove_flag(g_pt.overlay, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(g_pt.overlay, LV_OBJ_FLAG_CLICKABLE);   /* swallow taps */
  g_pt.status = lv_label_create(g_pt.overlay);
  lv_obj_set_style_text_color(g_pt.status, lv_color_hex(0xd8e0e8), 0);
  lv_obj_set_style_text_font(g_pt.status, &UI_FONT_16, 0);
  lv_obj_set_width(g_pt.status, LV_PCT(95));
  lv_obj_center(g_pt.status);

  apply(PH_W);
  g_pt.timer = lv_timer_create(tick_cb, TICK_MS, NULL);
  show_status();
  printf("powertest: started, %d min per phase\n", phase_min);
}

bool powertest_active(void)
{
  return g_pt.active || rundown_active();
}

void powertest_key(void)
{
  stop("power key");
  rundown_stop();
}

static void start_cb(lv_event_t *e)
{
  start(10);
}

static void screen_del_cb(lv_event_t *e)
{
  g_pt.info = NULL;
}

void powertest_build(lv_obj_t *scr, const struct powertest_ops_s *ops,
                     int autostart_min)
{
  lv_obj_t *title = lv_label_create(scr);
  lv_obj_t *b;
  lv_obj_t *l;

  g_pt.ops = ops;
  lv_obj_add_event_cb(scr, screen_del_cb, LV_EVENT_DELETE, NULL);

  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &UI_FONT_24, 0);
  lv_label_set_text(title, LV_SYMBOL_CHARGE " Power test");
  lv_obj_set_pos(title, 12, 10);

  g_pt.info = lv_label_create(scr);
  lv_obj_set_style_text_color(g_pt.info, lv_color_hex(0xc0c8d0), 0);
  lv_obj_set_style_text_font(g_pt.info, &UI_FONT_14, 0);
  lv_obj_set_width(g_pt.info,
                   lv_display_get_horizontal_resolution(NULL) - 24);
  lv_obj_set_pos(g_pt.info, 12, 48);
  lv_label_set_text(g_pt.info,
                    "Measures how much power each feature uses, from how "
                    "fast the battery voltage falls.\n"
                    "1. Charge to full first.\n"
                    "2. Tap Start, then unplug USB within 2 minutes.\n"
                    "3. Leave it alone: one round takes 100 min; it repeats "
                    "until the battery is empty and the unit switches "
                    "itself off (about 3-6 hours).\n"
                    "The screen is dark in some phases; touches are "
                    "ignored. Power key = stop.\n"
                    "Results: powerlog.txt on the GARMIN drive.");

  b = lv_button_create(scr);
  lv_obj_set_size(b, 160, 44);
  lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, -12, -10);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a9a5e), 0);
  lv_obj_add_event_cb(b, start_cb, LV_EVENT_CLICKED, NULL);
  l = lv_label_create(b);
  lv_label_set_text(l, LV_SYMBOL_PLAY "  Start");
  lv_obj_center(l);

  if (autostart_min > 0)
    {
      start(autostart_min);
    }
}
