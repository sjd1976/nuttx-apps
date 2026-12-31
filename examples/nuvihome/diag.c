/****************************************************************************
 * apps/examples/nuvihome/diag.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher diagnostics: slow redraws and a stalled main loop are printed; the
 * kernel hears that the launcher is not stuck.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "launcher.h"

static uint32_t g_refr_start;
uint32_t g_last_beat;

void diag_disp_cb(lv_event_t *e)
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

void diag_beat_cb(lv_timer_t *t)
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

void alive(void)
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
