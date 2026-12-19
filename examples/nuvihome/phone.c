/****************************************************************************
 * apps/examples/nuvihome/phone.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "Phone" screen (nuvi 1390, CONFIG_EXAMPLES_NUVIBT): keypad,
 * Call / Answer / Reject / End, Bluetooth + call status.  All protocol work
 * is in apps/examples/nuvibt/bt_vm.c (RoadTunes VM messages); this file
 * is UI only.  The answer/reject/end op numbers follow the stock
 * navigator's use and were confirmed live (docs/nuvi1390_bluetooth.md).
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_EXAMPLES_NUVIBT

#include <stdio.h>
#include <string.h>

#include <lvgl/lvgl.h>

#include "bt_vm.h"
#include "phone.h"

static struct
{
  lv_obj_t *num;                       /* number being typed / caller */
  lv_obj_t *status;
  lv_obj_t *call;                      /* big status line */
  lv_obj_t *answer;
  lv_obj_t *reject;
  lv_obj_t *callbtn;
  lv_obj_t *end;
  lv_obj_t *mute;
  lv_obj_t *mute_l;
  int       last_mute;
  char      digits[BT_NUM_MAX];
  int       last_call;
} g_ph;

static void set_num_label(void)
{
  lv_label_set_text(g_ph.num, g_ph.digits[0] ? g_ph.digits : "-");
}

static void key_cb(lv_event_t *e)
{
  const char *k = lv_event_get_user_data(e);
  size_t n = strlen(g_ph.digits);

  if (strcmp(k, "<") == 0)
    {
      if (n > 0)
        {
          g_ph.digits[n - 1] = 0;
        }
    }
  else if (n < sizeof(g_ph.digits) - 1)
    {
      g_ph.digits[n] = k[0];
      g_ph.digits[n + 1] = 0;
    }

  set_num_label();
}

static void call_cb(lv_event_t *e)
{
  int ret;

  (void)e;
  if (g_ph.digits[0] == 0)
    {
      return;
    }

  ret = bt_dial(g_ph.digits);
  if (ret == 0)
    {
      lv_label_set_text_fmt(g_ph.call, "Calling %s...", g_ph.digits);
    }
  else
    {
      lv_label_set_text_fmt(g_ph.call, "Dial failed (%d)", ret);
    }
}

static void answer_cb(lv_event_t *e)
{
  (void)e;
  bt_answer();
}

static void reject_cb(lv_event_t *e)
{
  (void)e;
  bt_reject();
}

static void end_cb(lv_event_t *e)
{
  (void)e;
  bt_end();
}

static void mute_cb(lv_event_t *e)
{
  struct bt_state_s st;

  (void)e;
  bt_get_state(&st);
  bt_mute(!st.mic_muted);
}

static void show(lv_obj_t *o, bool on)
{
  if (on)
    {
      lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
  else
    {
      lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, uint32_t color,
                        int x, int y, int w, int h, lv_event_cb_t cb,
                        void *user)
{
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_t *l = lv_label_create(b);

  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
  return b;
}

static void refresh_cb(lv_timer_t *t)
{
  struct bt_state_s st;
  static const char *const calls[] =
  {
    "", "Incoming call", "Calling", "In call"
  };

  (void)t;
  bt_get_state(&st);
  if (!bt_connected(&st))
    {
      /* RoadTunes name + PIN come from the app PS keys (USR22) */

      lv_label_set_text_fmt(g_ph.status,
                            "Bluetooth: %s, not connected\n"
                            "pair: find \"RoadTunes\", PIN 1234\n"
                            "messages %lu, last %03x",
                            !st.link ? "starting" :
                            st.powered == 1 ? "on" :
                            st.powered == 0 ? "off" : "?",
                            (unsigned long)st.rx, st.last_id);
    }
  else
    {
      lv_label_set_text_fmt(g_ph.status,
                            "Bluetooth: %s, connected\n"
                            "phone: connected (profiles %04x)\n"
                            "messages %lu, last %03x",
                            st.powered == 1 ? "on" :
                            st.powered == 0 ? "off" : "?",
                            st.conn_profiles, (unsigned long)st.rx,
                            st.last_id);
    }

  if (st.call != g_ph.last_call)
    {
      g_ph.last_call = st.call;
      if (st.call == 1)
        {
          lv_label_set_text_fmt(g_ph.call, "Incoming: %s",
                                st.number[0] ? st.number : "unknown");
        }
      else
        {
          lv_label_set_text(g_ph.call, st.call >= 0 && st.call <= 3 ?
                            calls[st.call] : "?");
        }

      /* idle: Call; ringing: Answer/Reject; dialing/in call: End + Mute */

      show(g_ph.callbtn, st.call == 0);
      show(g_ph.answer, st.call == 1);
      show(g_ph.reject, st.call == 1);
      show(g_ph.end, st.call >= 2);
      show(g_ph.mute, st.call >= 2);
    }

  if (st.mic_muted != g_ph.last_mute)
    {
      g_ph.last_mute = st.mic_muted;
      lv_label_set_text(g_ph.mute_l, st.mic_muted ? "Unmute" : "Mute");
    }
  else if (st.call == 1 && st.number[0])
    {
      lv_label_set_text_fmt(g_ph.call, "Incoming: %s", st.number);
    }
}

static void delete_cb(lv_event_t *e)
{
  lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e));
}

void phone_build(lv_obj_t *scr)
{
  static const char *const keys[12] =
  {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "*", "0", "<"
  };

  const int kw = 64;
  const int kh = 46;
  const int gap = 6;
  const int rx = 8 + 3 * (kw + gap) + 6;
  lv_obj_t *title;
  lv_timer_t *t;

  memset(&g_ph, 0, sizeof(g_ph));
  g_ph.last_call = -1;
  g_ph.last_mute = -1;
  bt_service_start();

  for (int i = 0; i < 12; i++)
    {
      button(scr, keys[i], 0x2a3440, 8 + (i % 3) * (kw + gap),
             60 + (i / 3) * (kh + gap), kw, kh, key_cb, (void *)keys[i]);
    }

  title = lv_label_create(scr);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
  lv_label_set_text(title, LV_SYMBOL_CALL " Phone");
  lv_obj_set_pos(title, 12, 12);

  g_ph.num = lv_label_create(scr);
  lv_obj_set_style_text_color(g_ph.num, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_ph.num, &lv_font_montserrat_24, 0);
  lv_obj_set_pos(g_ph.num, rx, 60);
  lv_obj_set_width(g_ph.num, 480 - rx - 8);
  lv_label_set_long_mode(g_ph.num, LV_LABEL_LONG_CLIP);
  set_num_label();

  g_ph.call = lv_label_create(scr);
  lv_obj_set_style_text_color(g_ph.call, lv_color_hex(0xffd060), 0);
  lv_obj_set_style_text_font(g_ph.call, &lv_font_montserrat_20, 0);
  lv_obj_set_pos(g_ph.call, rx, 94);
  lv_label_set_text(g_ph.call, "");

  g_ph.callbtn = button(scr, LV_SYMBOL_CALL " Call", 0x2a9a5e, rx, 124,
                        120, 44, call_cb, NULL);
  g_ph.end = button(scr, "End", 0xc0392b, rx + 128, 124, 112, 44, end_cb,
                    NULL);
  g_ph.mute = button(scr, "Mute", 0x55606a, rx, 174, 120, 40, mute_cb, NULL);
  g_ph.mute_l = lv_obj_get_child(g_ph.mute, 0);
  lv_obj_add_flag(g_ph.end, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(g_ph.mute, LV_OBJ_FLAG_HIDDEN);
  g_ph.answer = button(scr, "Answer", 0x2a9a5e, rx, 174, 120, 40,
                       answer_cb, NULL);
  g_ph.reject = button(scr, "Reject", 0xc0392b, rx + 128, 174, 112, 40,
                       reject_cb, NULL);
  lv_obj_add_flag(g_ph.answer, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(g_ph.reject, LV_OBJ_FLAG_HIDDEN);

  g_ph.status = lv_label_create(scr);
  lv_obj_set_style_text_color(g_ph.status, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_style_text_font(g_ph.status, &lv_font_montserrat_14, 0);
  lv_obj_set_pos(g_ph.status, rx, 218);
  lv_label_set_text(g_ph.status, "Bluetooth: starting");

  t = lv_timer_create(refresh_cb, 500, NULL);
  lv_obj_add_event_cb(scr, delete_cb, LV_EVENT_DELETE, t);
  refresh_cb(t);
}

#endif /* CONFIG_EXAMPLES_NUVIBT */
