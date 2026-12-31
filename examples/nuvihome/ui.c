/****************************************************************************
 * apps/examples/nuvihome/ui.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: what every screen uses: new screen, back to Home, timers that end
 * with their screen, the message box at the centre (toast), tile buttons.
 ****************************************************************************/

#include <nuttx/config.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "ui_font.h"
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
#  include "myapps.h"
#endif

lv_obj_t *g_home;                       /* home screen (kept alive) */
lv_obj_t *g_homebtn;                    /* top-layer "back to home" button */

static void delete_timer_cb(lv_event_t *e)
{
  lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e));
}

/* Create a timer whose lifetime is bound to obj. */

lv_timer_t *owned_timer(lv_obj_t *obj, lv_timer_cb_t cb,
                        uint32_t period, void *user)
{
  lv_timer_t *t = lv_timer_create(cb, period, user);

  lv_obj_add_event_cb(obj, delete_timer_cb, LV_EVENT_DELETE, t);
  return t;
}

/* New, empty, non-scrolling app screen; shows the Home button. */

lv_obj_t *app_screen(lv_color_t bg)
{
  lv_obj_t *scr;

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  myapps_unload_plugin(g_home);
#endif
  scr = lv_obj_create(NULL);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(scr, bg, 0);
  lv_screen_load(scr);
  lv_obj_remove_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_homebtn);
  return scr;
}

void go_home_cb(lv_event_t *e)
{
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  myapps_unload_plugin(g_home);
#endif
  lv_obj_add_flag(g_homebtn, LV_OBJ_FLAG_HIDDEN);
  if (lv_screen_active() != g_home)
    {
      lv_screen_load_anim(g_home, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
    }
}

lv_obj_t *g_toast;

static void toast_hide(lv_timer_t *t)
{
  lv_obj_add_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
}

void toast_show(const char *msg)
{
  if (g_toast == NULL || msg == NULL)
    {
      return;
    }

  lv_label_set_text(g_toast, msg);
  lv_obj_remove_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
  lv_timer_t *t = lv_timer_create(toast_hide, 2000, NULL);
  lv_timer_set_repeat_count(t, 1);
}

static void __attribute__((unused)) open_soon(void)
{
  toast_show("Coming soon");
}

static void tile_cb(lv_event_t *e)
{
  const struct tile_s *t = lv_event_get_user_data(e);

  snd_click();
  t->open();
}

/* Big coloured button: icon + name, left aligned. */

lv_obj_t *tile_button(lv_obj_t *parent, const struct tile_s *t,
                      int x, int y, int w, int h, bool stacked)
{
  lv_obj_t *b = lv_button_create(parent);

  lv_obj_set_size(b, w, h);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_style_bg_color(b, lv_color_hex(t->color), 0);
  lv_obj_set_style_radius(b, 12, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_add_event_cb(b, tile_cb, LV_EVENT_CLICKED, (void *)t);

  lv_obj_t *icon = lv_label_create(b);
  lv_obj_set_style_text_font(icon, &UI_FONT_24, 0);
  lv_label_set_text(icon, t->icon);

  lv_obj_t *name = lv_label_create(b);
  lv_obj_set_style_text_font(name, &UI_FONT_20, 0);
  lv_label_set_text(name, t->name);

  if (stacked)
    {
      lv_obj_align(icon, LV_ALIGN_CENTER, 0, -16);
      lv_obj_align(name, LV_ALIGN_CENTER, 0, 20);
    }
  else
    {
      if (SCR_SMALL)
        {
          lv_obj_set_style_text_font(name, &UI_FONT_16, 0);
        }

      lv_obj_align(icon, LV_ALIGN_LEFT_MID, SCR_SMALL ? -10 : 4, 0);
      lv_obj_align(name, LV_ALIGN_LEFT_MID, SCR_SMALL ? 22 : 40, 0);
    }

  return b;
}
