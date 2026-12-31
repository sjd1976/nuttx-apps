/****************************************************************************
 * apps/examples/nuvihome/music.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Music screen (engine: mp3play.c)
 ****************************************************************************/

#include <nuttx/config.h>

#include <string.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "mp3play.h"
#include "ui_font.h"

#define MU_ROWS   4
#define MU_ROWH   28

static struct
{
  lv_obj_t *row[MU_ROWS];
  lv_obj_t *page;
  lv_obj_t *title;
  lv_obj_t *artist;
  lv_obj_t *bar;
  lv_obj_t *time;
  lv_obj_t *play;
  lv_obj_t *vol;
  int       top;
  int       shown;                               /* index last marked */
  bool      drag;
} g_mu;

static void mu_list(void)
{
  struct mp3_status st;
  int n = mp3_count();

  mp3_get(&st);
  g_mu.shown = st.index;
  for (int i = 0; i < MU_ROWS; i++)
    {
      int k = g_mu.top + i;
      char name[96] = "";

      if (k < n)
        {
          mp3_name(k, name, sizeof(name));
          lv_obj_remove_flag(g_mu.row[i], LV_OBJ_FLAG_HIDDEN);
        }
      else
        {
          lv_obj_add_flag(g_mu.row[i], LV_OBJ_FLAG_HIDDEN);
        }

      lv_label_set_text(lv_obj_get_child(g_mu.row[i], 0), name);
      lv_obj_set_style_bg_color(g_mu.row[i], lv_color_hex(k == st.index ?
                                0x2a6fd0 : 0x232a30), 0);
    }

  if (n > 0)
    {
      lv_label_set_text_fmt(g_mu.page, "%d-%d of %d", g_mu.top + 1,
                            LV_MIN(g_mu.top + MU_ROWS, n), n);
    }
}

static void mu_tick(lv_timer_t *t)
{
  struct mp3_status st;
  uint32_t s;
  uint32_t l;

  mp3_get(&st);
  if (st.index != g_mu.shown)
    {
      if (st.index >= 0)
        {
          g_mu.top = st.index / MU_ROWS * MU_ROWS;
        }

      mu_list();
    }

  if (st.error[0] != '\0')
    {
      lv_label_set_text(g_mu.title, st.error);
      lv_label_set_text(g_mu.artist, "");
    }
  else if (st.index >= 0)
    {
      if (strcmp(lv_label_get_text(g_mu.title), st.title) != 0)
        {
          lv_label_set_text(g_mu.title, st.title);
        }

      if (strcmp(lv_label_get_text(g_mu.artist), st.artist) != 0)
        {
          lv_label_set_text(g_mu.artist, st.artist);
        }
    }

  lv_label_set_text(g_mu.play, st.active && !st.paused ? LV_SYMBOL_PAUSE :
                    LV_SYMBOL_PLAY);
  if (!g_mu.drag)
    {
      s = st.pos_ms / 1000;
      l = st.len_ms / 1000;
      lv_slider_set_value(g_mu.bar, st.len_ms > 0 ? (int)((uint64_t)
                          st.pos_ms * 1000 / st.len_ms) : 0, LV_ANIM_OFF);
      lv_label_set_text_fmt(g_mu.time, "%d:%02d / %d:%02d", (int)(s / 60),
                            (int)(s % 60), (int)(l / 60), (int)(l % 60));
    }
}

static void mu_row_cb(lv_event_t *e)
{
  mp3_start(g_mu.top + (int)(intptr_t)lv_event_get_user_data(e));
  mu_tick(NULL);
}

static void mu_page_cb(lv_event_t *e)
{
  int top = g_mu.top + (int)(intptr_t)lv_event_get_user_data(e) * MU_ROWS;

  if (top >= 0 && top < mp3_count())
    {
      g_mu.top = top;
      mu_list();
    }
}

static void mu_play_cb(lv_event_t *e)
{
  struct mp3_status st;

  mp3_get(&st);
  if (st.active)
    {
      mp3_pause(!st.paused);
    }
  else
    {
      mp3_start(st.index >= 0 ? st.index : g_mu.top);
    }

  mu_tick(NULL);
}

static void mu_step_cb(lv_event_t *e)
{
  mp3_step((int)(intptr_t)lv_event_get_user_data(e));
  mu_tick(NULL);
}

static void mu_vol_cb(lv_event_t *e)
{
  int v = g_volume_init + (int)(intptr_t)lv_event_get_user_data(e) * 10;

  v = v < 0 ? 0 : v > 100 ? 100 : v;
  g_volume_init = v;
  snd_setvol(v);
  lv_label_set_text_fmt(g_mu.vol, "%d", v / 10);
  settings_save();
}

static void mu_shuffle_cb(lv_event_t *e)
{
  mp3_shuffle(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void mu_seek_cb(lv_event_t *e)
{
  struct mp3_status st;

  if (lv_event_get_code(e) == LV_EVENT_PRESSED)
    {
      g_mu.drag = true;
    }
  else                                           /* released or lost */
    {
      g_mu.drag = false;
      mp3_get(&st);
      mp3_seek((uint64_t)st.len_ms * lv_slider_get_value(g_mu.bar) / 1000);
    }
}

static lv_obj_t *mu_btn(lv_obj_t *scr, int x, int y, int w, int h,
                        const char *text, lv_event_cb_t cb, int arg)
{
  lv_obj_t *b = lv_button_create(scr);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 2, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x38424c), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a6fd0), LV_STATE_CHECKED);
  lv_obj_set_style_text_font(l, &UI_FONT_20, 0);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)arg);
  return b;
}

static lv_obj_t *mu_label(lv_obj_t *scr, int x, int y, int w,
                          const lv_font_t *font, uint32_t color)
{
  lv_obj_t *l = lv_label_create(scr);

  lv_obj_set_pos(l, x, y);
  lv_obj_set_width(l, w);
  lv_obj_set_height(l, lv_font_get_line_height(font));
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_label_set_text(l, "");
  return l;
}

void open_music(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x15191d));
  const int cx = (SCR_W - 320) / 2;              /* 320 wide, centred */
  lv_obj_t *b;
  struct mp3_status st;
  int n = mp3_scan();

  mp3_get(&st);
  b = mu_label(scr, 12, 10, 90, &UI_FONT_24, 0xffffff);
  lv_label_set_text(b, LV_SYMBOL_AUDIO " Music");
  g_mu.page = mu_label(scr, 106, 14, 100, &UI_FONT_14, 0x9aa4ae);
  g_mu.drag = false;
  g_mu.top = st.index > 0 ? st.index / MU_ROWS * MU_ROWS : 0;

  b = mu_btn(scr, 212, 6, 38, 32, LV_SYMBOL_SHUFFLE, mu_shuffle_cb, 0);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CHECKABLE);
  if (st.shuffle)
    {
      lv_obj_add_state(b, LV_STATE_CHECKED);
    }

  for (int i = 0; i < MU_ROWS; i++)
    {
      b = mu_btn(scr, 8, 46 + i * MU_ROWH, SCR_W - 60, MU_ROWH - 2, "",
                 mu_row_cb, i);
      lv_obj_t *l = lv_obj_get_child(b, 0);

      lv_obj_set_style_radius(b, 4, 0);
      lv_obj_set_style_text_font(l, &UI_FONT_16, 0);
      lv_obj_set_size(l, SCR_W - 76, lv_font_get_line_height(&UI_FONT_16));
      lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
      g_mu.row[i] = b;
    }

  mu_btn(scr, SCR_W - 46, 46, 40, 2 * MU_ROWH - 2, LV_SYMBOL_UP,
         mu_page_cb, -1);
  mu_btn(scr, SCR_W - 46, 46 + 2 * MU_ROWH, 40, 2 * MU_ROWH - 2,
         LV_SYMBOL_DOWN, mu_page_cb, 1);

  g_mu.title = mu_label(scr, 10, 160, SCR_W - 120, &UI_FONT_16, 0xffffff);
  g_mu.artist = mu_label(scr, 10, 177, SCR_W - 20, &UI_FONT_14, 0x9aa4ae);
  g_mu.time = mu_label(scr, SCR_W - 104, 161, 98, &UI_FONT_14, 0xd0d8e0);
  lv_obj_set_style_text_align(g_mu.time, LV_TEXT_ALIGN_RIGHT, 0);
  g_mu.bar = lv_slider_create(scr);
  lv_obj_set_pos(g_mu.bar, 16, 195);
  lv_obj_set_size(g_mu.bar, SCR_W - 32, 5);
  lv_slider_set_range(g_mu.bar, 0, 1000);
  lv_obj_set_style_pad_all(g_mu.bar, 3, LV_PART_KNOB);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_RELEASED, NULL);
  lv_obj_add_event_cb(g_mu.bar, mu_seek_cb, LV_EVENT_PRESS_LOST, NULL);

  mu_btn(scr, cx + 8, 206, 52, 32, LV_SYMBOL_PREV, mu_step_cb, -1);
  b = mu_btn(scr, cx + 64, 206, 64, 32, LV_SYMBOL_PLAY, mu_play_cb, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x2a9a58), 0);
  g_mu.play = lv_obj_get_child(b, 0);
  mu_btn(scr, cx + 132, 206, 52, 32, LV_SYMBOL_NEXT, mu_step_cb, 1);
  mu_btn(scr, cx + 196, 206, 42, 32, LV_SYMBOL_MINUS, mu_vol_cb, -1);
  g_mu.vol = mu_label(scr, cx + 240, 213, 28, &UI_FONT_20, 0xffffff);
  lv_obj_set_style_text_align(g_mu.vol, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text_fmt(g_mu.vol, "%d", g_volume_init / 10);
  mu_btn(scr, cx + 270, 206, 42, 32, LV_SYMBOL_PLUS, mu_vol_cb, 1);

  if (n == 0)
    {
      lv_label_set_text(g_mu.title, "No songs yet");
      lv_label_set_text(g_mu.artist,
                        "Copy .mp3 files to the SD card, any folder.");
    }

  mu_list();
  mu_tick(owned_timer(scr, mu_tick, 500, NULL));
}
