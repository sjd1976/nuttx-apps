/****************************************************************************
 * apps/examples/nuvihome/sysinfo.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: System info (Settings -> About)
 ****************************************************************************/

#include <nuttx/config.h>

#include <malloc.h>
#include <stdio.h>
#include <time.h>
#include <sys/utsname.h>

#include <lvgl/lvgl.h>

#include "launcher.h"

static uint32_t uptime_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)ts.tv_sec;
}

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

void sysinfo_tick(lv_timer_t *t)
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
