/****************************************************************************
 * apps/examples/nuvihome/apps.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: the Apps screen, the screens of the other source files, and the
 * names for "home NAME".
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "powertest.h"
#include "tides.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif
#ifdef CONFIG_EXAMPLES_NUVIBT
#  include "phone.h"
#  include "solar.h"
#endif
#ifdef CONFIG_NET_SLIP
#  include "weather.h"
#  include "webcams.h"
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
#  include "myapps.h"
#endif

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
#ifdef BATTERY_BY_GPS
  if (gps_stopped() || gps_measuring())
#else
  if (gps_stopped())
#endif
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
void open_phone(void)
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

void plugin_toast(const char *msg)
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

void open_apps(void)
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

static void open_battery(void)
{
  open_settings_page(SET_BATTERY);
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
  { NULL, "battery",   0, open_battery },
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

bool open_named(const char *name)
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

  if (strcasecmp(name, "rundown:stop") == 0)
    {
      rundown_stop();
      return true;
    }

  if (strcasecmp(name, "rundown:start") == 0)
    {
      rundown_start();
      return true;
    }

  if (strcasecmp(name, "rundown") == 0)
    {
      rundown_open();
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
