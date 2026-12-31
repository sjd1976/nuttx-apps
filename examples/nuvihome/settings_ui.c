/****************************************************************************
 * apps/examples/nuvihome/settings_ui.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Settings: categories on the left, the selected page on the right
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/statfs.h>
#include <sys/utsname.h>

#include <lvgl/lvgl.h>

#include "fwu.h"
#include "launcher.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif
#ifdef CONFIG_NET_SLIP
#  include "netapp.h"
#endif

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

#define SET_NAV_W   (SCR_SMALL ? 44 : 124)  /* small: icons only */
#define SET_NAV_H   ((SCR_H - 46) / SET_NPAGES < 32 ? \
                     (SCR_H - 46) / SET_NPAGES : 32)
#define SET_X       (SET_NAV_W + 12)
#define SET_W       (SCR_W - SET_X - 8)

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
  bool gpsonly;
  int fd = open("/dev/power", O_RDONLY);

  if (fd < 0)
    {
      return;
    }

  read(fd, line, sizeof(line) - 1);
  close(fd);

  /* nuvi 200: the charger works alone and cannot be read */

  gpsonly = strstr(line, "chgen=0 gauge=0") != NULL;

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
          else if (i == 0 && gpsonly)
            {
              lv_label_set_text(l[0], strstr(line, "ext=1") != NULL ?
                                "On USB power" : "On battery");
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

  char pcttxt[24];
  char battxt[24];
  char sectxt[24];

  if (pct[0] == '-')                              /* not known on USB */
    {
      strlcpy(pcttxt, "not known", sizeof(pcttxt));
    }
  else
    {
      snprintf(pcttxt, sizeof(pcttxt), "about %s%%", pct);
    }

  if (gpsonly && b == 0)
    {
#ifdef BATTERY_BY_GPS
      strlcpy(battxt, gps_stopped() ? "not known" : "measuring...",
              sizeof(battxt));
#else
      strlcpy(battxt, "not known", sizeof(battxt));
#endif
    }
  else
    {
      snprintf(battxt, sizeof(battxt), "%d.%02d V", b / 1000, b % 1000 / 10);
    }

  if (gpsonly)
    {
      strlcpy(curtxt, "not measured", sizeof(curtxt));
      strlcpy(sectxt, "not measured", sizeof(sectxt));
    }
  else
    {
      snprintf(sectxt, sizeof(sectxt), "%d min %02d s", s / 60, s % 60);
    }

  lv_label_set_text_fmt(l[1], "%s\n%s\n%s\n%s\n%s\n%s", pcttxt, battxt,
                        curtxt, usbtxt, ntctxt, sectxt);
}

static void rundown_cb(lv_event_t *e)
{
  snd_click();
  rundown_open();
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
  lv_obj_set_height(set_button(p, 0, SCR_SMALL ? 156 : 176, 200,
                               "Run-down test...", rundown_cb, NULL),
                    SCR_SMALL ? 30 : 38);
#ifdef BATTERY_BY_GPS
  battery_measure();
#endif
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

void open_settings_page(int page)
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

void open_settings(void)
{
  open_settings_page(SET_DISPLAY);
}

void open_about(void)
{
  open_settings_page(SET_ABOUT);
}
