/****************************************************************************
 * apps/examples/nuvihome/launcher.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal to the launcher ("home"): what its screens and services share.
 * Each variable belongs to the file named above it.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_LAUNCHER_H
#define __APPS_EXAMPLES_NUVIHOME_LAUNCHER_H

#include <nuttx/config.h>

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include <lvgl/lvgl.h>

#include "fwu.h"

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
#  define SCR_W   320
#  define SCR_H   240
#else
#  define SCR_W   480
#  define SCR_H   272
#endif
#define SCR_SMALL (SCR_W < 480)          /* 320x240 layout */

/* ui.c: shared by all screens */

struct tile_s
{
  const char *icon;
  const char *name;
  uint32_t    color;
  void      (*open)(void);
};

extern lv_obj_t *g_home;                /* home screen (kept alive) */
extern lv_obj_t *g_homebtn;             /* top-layer "back to home" button */
extern lv_obj_t *g_toast;

lv_timer_t *owned_timer(lv_obj_t *obj, lv_timer_cb_t cb,
                        uint32_t period, void *user);
lv_obj_t *app_screen(lv_color_t bg);
void go_home_cb(lv_event_t *e);
void toast_show(const char *msg);
lv_obj_t *tile_button(lv_obj_t *parent, const struct tile_s *t,
                      int x, int y, int w, int h, bool stacked);

/* settings.c: the settings.  Change the values, then settings_save() */

enum settings_where_e
{
  SAVED_NOWHERE = 0,
  SAVED_EMMC,
  SAVED_SD
};

extern int g_volume_init;               /* from the settings file */
extern bool g_indoor;                   /* GPS receiver kept off */
extern bool g_gpssim;                   /* indoors: simulated satellites */
extern int g_screenoff_min;             /* 0 = never */
extern char g_autostart[32];            /* "" = Home screen */
extern int g_bat_cap;                   /* learned battery mAh, 0 = unknown */
extern bool g_imperial;                 /* feet instead of metres */
extern int g_utcoff_min;                /* local standard time = UTC + this */

enum settings_where_e settings_save(void);
void settings_load(void);
int utcoff_at(time_t utc);
void utcoff_load(void);

/* sound.c */

extern volatile bool g_playing;         /* WAV player owns the audio */
extern int g_volume;

void snd_setvol(int v);
void snd_click(void);
void snd_melody(void);

/* power.c: power state, power key, screen on/off */

extern lv_obj_t *g_blank;
extern uint32_t g_blank_ms;
extern bool g_gps_idle_off;
extern bool g_power_init;               /* false: ignore the key presses so far */
extern lv_obj_t *g_offscr;

bool power_read(int *pct, int *ext, unsigned long *presses,
                unsigned long *longs, int *mv);
void screen_off(void);
void powerkey_tick(lv_timer_t *t);
void restart_cb(lv_event_t *e);
void power_cb(lv_event_t *e);

/* rundown.c: battery run-down test; powertest_active() covers it */

void rundown_open(void);
void rundown_start(void);
void rundown_stop(void);
bool rundown_active(void);

/* gps_screen.c */

void gps_apply(void);

/* nuvi 200: the GPS receiver measures the battery, also with GPS off */

#if defined(CONFIG_EXAMPLES_NUVIGPS) && defined(CONFIG_ARCH_BOARD_NUVI200)
#  define BATTERY_BY_GPS 1
void battery_measure(void);
#endif
void open_gps(void);

/* home.c: Home screen */

extern bool g_clock_from_gps;           /* clock set from GPS this boot */

void build_home(void);

/* apps.c: Apps screen, screens by name */

void open_phone(void);
void plugin_toast(const char *msg);
void open_apps(void);
bool open_named(const char *name);

/* settings_ui.c: Settings screen */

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

void open_settings_page(int page);
void open_settings(void);
void open_about(void);

/* files.c */

void open_files(void);

/* paint.c */

void paint_sync(void);
void open_paint(void);

/* touch.c */

void open_touchtest(void);
void open_calibrate(void);

/* music.c */

void open_music(void);

/* sysinfo.c */

void sysinfo_tick(lv_timer_t *t);

/* usbdrive.c: USB drive mode (not on the 350 and 200) */

void usbdrive_btn_cb(lv_event_t *e);

/* update.c: software update screen (fwu.c does the work; no screen on the 350 and 200) */

extern char g_fwu_path[64];
extern struct nvu_header_s g_fwu_hdr;
extern volatile bool g_fwu_busy;

void fwu_btn_cb(lv_event_t *e);

/* widgets.c */

void open_widgets(void);

/* diag.c */

extern uint32_t g_last_beat;

void diag_disp_cb(lv_event_t *e);
void diag_beat_cb(lv_timer_t *t);
void alive(void);

#endif
