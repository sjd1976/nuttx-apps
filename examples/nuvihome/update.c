/****************************************************************************
 * apps/examples/nuvihome/update.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: software update screen.
 *
 * A staged nuvi52_update.nvu (GARMIN drive or microSD
 * card, made with tools/mkupdate.py) is installed by /dev/fwupdate (see
 * fwu.c).  The unit must be on external power; the Home button and the
 * power menu's Restart are unavailable while it runs.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "fwu.h"
#include "launcher.h"
#include "ui_font.h"

char g_fwu_path[64];
struct nvu_header_s g_fwu_hdr;
volatile bool g_fwu_busy;

#ifndef CONFIG_ARCH_CHIP_OMAP16XX        /* no Update button on the 350 and 200 */
static struct fwu_progress_s g_fwup;

static struct
{
  lv_obj_t *scr;
  lv_obj_t *bar;
  lv_obj_t *label;
  lv_obj_t *btn;
  lv_obj_t *btnlabel;
  uint32_t t_done;
  bool shown;
} g_fwui;

static void *fwu_thread(void *arg)
{
  fwu_run(g_fwu_path, FWU_REAL, &g_fwup);
  if (g_fwup.phase == FWU_DONE)
    {
      char done[72];

      snprintf(done, sizeof(done), "%s.done", g_fwu_path);
      unlink(done);
      rename(g_fwu_path, done);              /* don't offer it again */
      sync();
    }

  printf("home: update %s: %s", g_fwup.phase == FWU_DONE ? "installed" :
         "FAILED", g_fwup.status);
  g_fwu_busy = false;
  return NULL;
}

static unsigned long fwu_field(const char *st, const char *key)
{
  const char *p = strstr(st, key);

  return p != NULL ? strtoul(p + strlen(key), NULL, 10) : 0;
}

static void fwu_close_cb(lv_event_t *e)
{
  go_home_cb(e);
}

static void fwu_start(void);

static void fwu_retry_cb(lv_event_t *e)
{
  fwu_start();
}

static void fwu_tick(lv_timer_t *t)
{
  char st[200];
  char state[48] = "";
  int pct = 0;

  switch (g_fwup.phase)
    {
      case FWU_LOADING:
        pct = g_fwup.total ? (int)(20ull * g_fwup.loaded / g_fwup.total) : 0;
        lv_label_set_text(g_fwui.label, "Loading the update...");
        break;

      case FWU_CHECKING:
        pct = 20;
        lv_label_set_text(g_fwui.label, "Checking the update...");
        break;

      case FWU_WRITING:
        if (fwu_status(st, sizeof(st)) == 0)
          {
            unsigned long done = fwu_field(st, " done=");
            unsigned long total = fwu_field(st, " total=");

            pct = 20 + (total ? (int)(80ull * done / total) : 0);
            lv_label_set_text(g_fwui.label,
                              strstr(st, "state=verifying") ?
                              "Checking what was written...\n"
                              "Do not unplug the unit." :
                              "Installing...\nDo not unplug the unit.");
          }
        break;

      case FWU_DONE:
        if (g_fwu_busy)
          {
            return;                          /* thread still finishing */
          }

        pct = 100;
        if (g_fwui.t_done == 0)
          {
            g_fwui.t_done = lv_tick_get();
            lv_label_set_text(g_fwui.btnlabel, LV_SYMBOL_REFRESH " Restart");
            lv_obj_add_event_cb(g_fwui.btn, restart_cb, LV_EVENT_CLICKED,
                                NULL);
            lv_obj_remove_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
          }

        {
          uint32_t left = 5 - lv_tick_elaps(g_fwui.t_done) / 1000;

          lv_label_set_text_fmt(g_fwui.label,
                                LV_SYMBOL_OK " Update installed (%s).\n"
                                "Restarting in %lu s...",
                                g_fwu_hdr.version, (unsigned long)left);
          if (lv_tick_elaps(g_fwui.t_done) >= 5000)
            {
              lv_timer_delete(t);
              restart_cb(NULL);
            }
        }
        break;

      case FWU_FAILED:
        if (g_fwu_busy || !lv_obj_has_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN))
          {
            return;
          }

        {
          const char *a = strstr(g_fwup.status, "state=");
          const char *b = a != NULL ? strstr(a, " len=") : NULL;

          if (a != NULL && b != NULL && b - a - 6 < (int)sizeof(state))
            {
              memcpy(state, a + 6, b - a - 6);
              state[b - a - 6] = '\0';
            }
        }

        if (fwu_field(g_fwup.status, " bootable=") == 1 ||
            strstr(g_fwup.status, "state=bad") != NULL)
          {
            lv_label_set_text_fmt(g_fwui.label,
                                  LV_SYMBOL_WARNING " Update not installed "
                                  "(%s, %d).\nNothing was changed; this "
                                  "version keeps running.",
                                  state, g_fwup.err);
            lv_label_set_text(g_fwui.btnlabel, "Close");
            lv_obj_add_event_cb(g_fwui.btn, fwu_close_cb, LV_EVENT_CLICKED,
                                NULL);
          }
        else
          {
            lv_label_set_text_fmt(g_fwui.label,
                                  LV_SYMBOL_WARNING " Installing FAILED "
                                  "(%s, %d).\nDo NOT restart: tap Retry "
                                  "(keep it plugged in).\nIf it keeps "
                                  "failing, re-flash it from the PC.",
                                  state, g_fwup.err);
            lv_label_set_text(g_fwui.btnlabel, LV_SYMBOL_REFRESH " Retry");
            lv_obj_add_event_cb(g_fwui.btn, fwu_retry_cb, LV_EVENT_CLICKED,
                                NULL);
          }

        lv_obj_remove_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
        lv_timer_delete(t);
        return;

      default:
        break;
    }

  lv_bar_set_value(g_fwui.bar, pct, LV_ANIM_OFF);
}

static void fwu_start(void)
{
  pthread_attr_t attr;
  pthread_t th;
  unsigned long a;
  unsigned long b;
  int pct;
  int ext = 0;
  int mv;

  if (g_fwu_busy)
    {
      return;
    }

  if (!power_read(&pct, &ext, &a, &b, &mv) || !ext)
    {
      lv_obj_t *mb = lv_msgbox_create(NULL);

      lv_msgbox_add_title(mb, LV_SYMBOL_WARNING " Software update");
      lv_msgbox_add_text(mb, "Plug the unit into USB power first, "
                             "then try again.");
      lv_msgbox_add_close_button(mb);
      lv_obj_set_width(mb, LV_MIN(380, SCR_W - 16));
      lv_obj_center(mb);
      return;
    }

  g_fwui.scr = app_screen(lv_color_hex(0x182430));
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);   /* no way out */

  lv_obj_t *title = lv_label_create(g_fwui.scr);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &UI_FONT_24, 0);
  lv_label_set_text_fmt(title, LV_SYMBOL_DOWNLOAD " Update to %s",
                        g_fwu_hdr.version);
  lv_obj_set_pos(title, 16, 14);

  g_fwui.bar = lv_bar_create(g_fwui.scr);
  lv_obj_set_size(g_fwui.bar, SCR_W - 40, 22);
  lv_obj_set_pos(g_fwui.bar, 20, 70);
  lv_bar_set_range(g_fwui.bar, 0, 100);

  g_fwui.label = lv_label_create(g_fwui.scr);
  lv_obj_set_width(g_fwui.label, SCR_W - 40);
  lv_obj_set_style_text_color(g_fwui.label, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fwui.label, &UI_FONT_20, 0);
  lv_obj_set_pos(g_fwui.label, 20, 110);
  lv_label_set_text(g_fwui.label, "Starting...");

  g_fwui.btn = lv_button_create(g_fwui.scr);
  lv_obj_set_size(g_fwui.btn, 160, 44);
  lv_obj_align(g_fwui.btn, LV_ALIGN_BOTTOM_MID, 0, -14);
  g_fwui.btnlabel = lv_label_create(g_fwui.btn);
  lv_obj_center(g_fwui.btnlabel);
  lv_obj_add_flag(g_fwui.btn, LV_OBJ_FLAG_HIDDEN);
  g_fwui.t_done = 0;

  memset(&g_fwup, 0, sizeof(g_fwup));
  g_fwup.phase = FWU_LOADING;
  g_fwu_busy = true;
  printf("home: installing update %s from %s\n", g_fwu_hdr.version,
         g_fwu_path);

  /* Below the launcher (90): the install is pure CPU (polled eMMC) and a
   * default-priority (100) thread starved the UI until it was done.
   */

  struct sched_param sp;

  sp.sched_priority = 60;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 4096);
  pthread_attr_setschedpolicy(&attr, SCHED_RR);
  pthread_attr_setschedparam(&attr, &sp);
  pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
  if (pthread_create(&th, &attr, fwu_thread, NULL) != 0)
    {
      g_fwu_busy = false;
      g_fwup.phase = FWU_FAILED;
      g_fwup.err = -ENOMEM;
    }
  else
    {
      pthread_detach(th);
    }

  owned_timer(g_fwui.scr, fwu_tick, 200, NULL);
}

static void fwu_install_cb(lv_event_t *e)
{
  lv_obj_add_state(lv_event_get_target(e), LV_STATE_DISABLED); /* once */
  lv_msgbox_close_async(lv_event_get_user_data(e));
  fwu_start();
}

static void fwu_cancel_cb(lv_event_t *e)
{
  lv_msgbox_close(lv_event_get_user_data(e));
}

void fwu_btn_cb(lv_event_t *e)
{
  lv_obj_t *mb = lv_msgbox_create(NULL);
  lv_obj_t *b;
  char text[200];

  snd_click();
  snprintf(text, sizeof(text),
           "Install version %s from the %s?\n\n"
           "Keep the unit plugged in. It takes about a minute, then the "
           "unit restarts.",
           g_fwu_hdr.version,
           strncmp(g_fwu_path, "/mnt/sd", 7) == 0 ? "microSD card" :
           "built-in memory");
  lv_msgbox_add_title(mb, LV_SYMBOL_DOWNLOAD " Software update");
  lv_msgbox_add_text(mb, text);
  b = lv_msgbox_add_footer_button(mb, "Cancel");
  lv_obj_add_event_cb(b, fwu_cancel_cb, LV_EVENT_CLICKED, mb);
  b = lv_msgbox_add_footer_button(mb, "Install");
  lv_obj_set_style_bg_color(b, lv_palette_main(LV_PALETTE_GREEN), 0);
  lv_obj_add_event_cb(b, fwu_install_cb, LV_EVENT_CLICKED, mb);
  lv_obj_set_width(mb, LV_MIN(420, SCR_W - 16));
  lv_obj_center(mb);
}
#endif /* !CONFIG_ARCH_CHIP_OMAP16XX */
