/****************************************************************************
 * apps/examples/nuvihome/solar.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "Solar" monitor screen (nuvi 1390, CONFIG_EXAMPLES_NUVIBT):
 * reads newline-delimited key=value telemetry from /dev/btspp (Bluetooth
 * Classic SPP) and renders live battery & solar gauges.
 *
 * Accepted keys (space or comma separated, case-insensitive):
 *   v / bat_v         battery voltage (V)
 *   a / i / bat_a     net battery current (A, + charging / - discharging)
 *   soc / pct         state of charge (0..100 %)
 *   pv / pv_w / solar solar input power (W)
 *   load / load_w     load power (W)
 *   state / chg       charge stage text (e.g. bulk, absorb, float, idle)
 *   temp / t          battery temperature (C)
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_EXAMPLES_NUVIBT

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "bt_vm.h"
#include "solar.h"

/* Persistent telemetry state (survives leaving and returning to the screen). */

static struct
{
  bool     has_v;
  bool     has_a;
  bool     has_soc;
  bool     has_pv;
  bool     has_load;
  bool     has_temp;
  float    v;
  float    a;
  int      soc;
  float    pv;
  float    load;
  float    temp;
  char     state[16];
  char     last_line[96];
  uint32_t rx_lines;
  time_t   last_rx;
} g_dat;

/* Active screen widgets (valid only while Solar screen is open). */

static struct
{
  int       fd;
  char      lbuf[256];
  size_t    llen;
  lv_obj_t *badge;
  lv_obj_t *arc;
  lv_obj_t *soc_l;
  lv_obj_t *state_l;
  lv_obj_t *val_v;
  lv_obj_t *val_a;
  lv_obj_t *val_pv;
  lv_obj_t *val_load;
  lv_obj_t *raw_l;
} g_ui;

static time_t now_s(void)
{
  struct timespec t;

  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec;
}

static void parse_line(char *line)
{
  char *p = line;
  bool matched = false;

  /* Trim leading/trailing whitespace */

  while (*p && isspace((unsigned char)*p))
    {
      p++;
    }

  size_t len = strlen(p);
  while (len > 0 && isspace((unsigned char)p[len - 1]))
    {
      p[--len] = '\0';
    }

  if (len == 0)
    {
      return;
    }

  strlcpy(g_dat.last_line, p, sizeof(g_dat.last_line));

  while (*p)
    {
      while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';'))
        {
          p++;
        }

      if (!*p)
        {
          break;
        }

      char *tok = p;
      while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ';')
        {
          p++;
        }

      if (*p)
        {
          *p++ = '\0';
        }

      char *eq = strchr(tok, '=');
      if (eq == NULL || eq == tok || eq[1] == '\0')
        {
          continue;
        }

      *eq = '\0';
      const char *k = tok;
      const char *v = eq + 1;

      if (strcasecmp(k, "v") == 0 || strcasecmp(k, "bat_v") == 0)
        {
          g_dat.v = strtof(v, NULL);
          g_dat.has_v = true;
          matched = true;
        }
      else if (strcasecmp(k, "a") == 0 || strcasecmp(k, "i") == 0 ||
               strcasecmp(k, "bat_a") == 0)
        {
          g_dat.a = strtof(v, NULL);
          g_dat.has_a = true;
          matched = true;
        }
      else if (strcasecmp(k, "soc") == 0 || strcasecmp(k, "pct") == 0)
        {
          int pct = atoi(v);
          g_dat.soc = pct < 0 ? 0 : pct > 100 ? 100 : pct;
          g_dat.has_soc = true;
          matched = true;
        }
      else if (strcasecmp(k, "pv") == 0 || strcasecmp(k, "pv_w") == 0 ||
               strcasecmp(k, "solar") == 0)
        {
          g_dat.pv = strtof(v, NULL);
          g_dat.has_pv = true;
          matched = true;
        }
      else if (strcasecmp(k, "load") == 0 || strcasecmp(k, "load_w") == 0)
        {
          g_dat.load = strtof(v, NULL);
          g_dat.has_load = true;
          matched = true;
        }
      else if (strcasecmp(k, "temp") == 0 || strcasecmp(k, "t") == 0)
        {
          g_dat.temp = strtof(v, NULL);
          g_dat.has_temp = true;
          matched = true;
        }
      else if (strcasecmp(k, "state") == 0 || strcasecmp(k, "chg") == 0)
        {
          strlcpy(g_dat.state, v, sizeof(g_dat.state));
          matched = true;
        }
    }

  if (matched)
    {
      g_dat.rx_lines++;
      g_dat.last_rx = now_s();
    }
}

static void drain_spp(void)
{
  uint8_t buf[128];

  if (g_ui.fd < 0)
    {
      g_ui.fd = open("/dev/btspp", O_RDONLY | O_NONBLOCK);
      if (g_ui.fd < 0)
        {
          return;
        }
    }

  for (int iter = 0; iter < 8; iter++)
    {
      ssize_t n = read(g_ui.fd, buf, sizeof(buf));
      if (n <= 0)
        {
          break;
        }

      for (ssize_t i = 0; i < n; i++)
        {
          char c = (char)buf[i];
          if (c == '\r' || c == '\n')
            {
              if (g_ui.llen > 0)
                {
                  g_ui.lbuf[g_ui.llen] = '\0';
                  parse_line(g_ui.lbuf);
                  g_ui.llen = 0;
                }
            }
          else if (g_ui.llen < sizeof(g_ui.lbuf) - 1)
            {
              g_ui.lbuf[g_ui.llen++] = (c >= 0x20 && c < 0x7f) ? c : ' ';
            }
        }
    }
}

static void refresh_ui(void)
{
  struct bt_state_s st;
  char buf[64];

  bt_get_state(&st);
  bool spp_up = (st.conn_profiles & BTPROF_SPP) != 0;

  if (g_dat.rx_lines > 0)
    {
      long age = (long)(now_s() - g_dat.last_rx);
      if (age < 0)
        {
          age = 0;
        }

      snprintf(buf, sizeof(buf), "%s  %lds ago",
               spp_up ? "SPP connected" : "SPP idle", age);
      lv_obj_set_style_text_color(g_ui.badge,
                                  lv_color_hex(age > 30 ? 0xe09030
                                               : spp_up ? 0x4cd97b
                                                        : 0x9aa4ae),
                                  0);
    }
  else
    {
      snprintf(buf, sizeof(buf), "%s",
               spp_up ? "SPP connected (waiting)" : "Waiting for BT SPP...");
      lv_obj_set_style_text_color(g_ui.badge,
                                  lv_color_hex(spp_up ? 0x4cd97b : 0x9aa4ae),
                                  0);
    }

  lv_label_set_text(g_ui.badge, buf);

  if (g_dat.has_soc)
    {
      uint32_t col = g_dat.soc >= 50 ? 0x3ad070
                   : g_dat.soc >= 20 ? 0xf0a830 : 0xe04848;
      lv_arc_set_value(g_ui.arc, g_dat.soc);
      lv_obj_set_style_arc_color(g_ui.arc, lv_color_hex(col),
                                 LV_PART_INDICATOR);
      lv_label_set_text_fmt(g_ui.soc_l, "%d%%", g_dat.soc);
    }
  else
    {
      lv_arc_set_value(g_ui.arc, 0);
      lv_label_set_text(g_ui.soc_l, "--%");
    }

  if (g_dat.state[0])
    {
      if (g_dat.has_temp)
        {
          snprintf(buf, sizeof(buf), "%s  %.0fC", g_dat.state,
                   (double)g_dat.temp);
          lv_label_set_text(g_ui.state_l, buf);
        }
      else
        {
          lv_label_set_text(g_ui.state_l, g_dat.state);
        }
    }
  else if (g_dat.has_temp)
    {
      snprintf(buf, sizeof(buf), "%.0f C", (double)g_dat.temp);
      lv_label_set_text(g_ui.state_l, buf);
    }
  else
    {
      lv_label_set_text(g_ui.state_l, g_dat.rx_lines ? "LIVE" : "NO DATA");
    }

  if (g_dat.has_v)
    {
      snprintf(buf, sizeof(buf), "%.2f V", (double)g_dat.v);
      lv_label_set_text(g_ui.val_v, buf);
    }
  else
    {
      lv_label_set_text(g_ui.val_v, "-- V");
    }

  if (g_dat.has_a)
    {
      snprintf(buf, sizeof(buf), "%+.1f A", (double)g_dat.a);
      lv_label_set_text(g_ui.val_a, buf);
      lv_obj_set_style_text_color(g_ui.val_a,
                                  lv_color_hex(g_dat.a >= 0.0f ? 0x4cd97b
                                                               : 0xf08840),
                                  0);
    }
  else
    {
      lv_label_set_text(g_ui.val_a, "-- A");
      lv_obj_set_style_text_color(g_ui.val_a, lv_color_white(), 0);
    }

  if (g_dat.has_pv)
    {
      snprintf(buf, sizeof(buf), "%.0f W", (double)g_dat.pv);
      lv_label_set_text(g_ui.val_pv, buf);
    }
  else
    {
      lv_label_set_text(g_ui.val_pv, "-- W");
    }

  if (g_dat.has_load)
    {
      snprintf(buf, sizeof(buf), "%.0f W", (double)g_dat.load);
      lv_label_set_text(g_ui.val_load, buf);
    }
  else
    {
      lv_label_set_text(g_ui.val_load, "-- W");
    }

  if (g_dat.last_line[0])
    {
      lv_label_set_text_fmt(g_ui.raw_l, "RX: %s", g_dat.last_line);
    }
  else
    {
      lv_label_set_text(g_ui.raw_l,
                        "Send: v=13.5 a=14.2 soc=84 pv=260 load=68 state=bulk");
    }
}

static void poll_cb(lv_timer_t *t)
{
  (void)t;
  drain_spp();
  refresh_ui();
}

static void ping_cb(lv_event_t *e)
{
  int fd;

  (void)e;
  fd = open("/dev/btspp", O_WRONLY);
  if (fd >= 0)
    {
      const char msg[] = "ping from nuvi 1390\r\n";
      ssize_t w = write(fd, msg, sizeof(msg) - 1);
      close(fd);
      if (w > 0)
        {
          lv_label_set_text(g_ui.raw_l, "TX: ping from nuvi 1390");
          return;
        }
    }

  lv_label_set_text(g_ui.raw_l, "TX failed (BT not ready)");
}

static void delete_cb(lv_event_t *e)
{
  lv_timer_t *t = lv_event_get_user_data(e);

  if (t != NULL)
    {
      lv_timer_delete(t);
    }

  if (g_ui.fd >= 0)
    {
      close(g_ui.fd);
      g_ui.fd = -1;
    }
}

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h,
                           const char *heading, uint32_t val_color,
                           lv_obj_t **val_out)
{
  lv_obj_t *c = lv_obj_create(parent);
  lv_obj_t *hl;
  lv_obj_t *vl;

  lv_obj_set_pos(c, x, y);
  lv_obj_set_size(c, w, h);
  lv_obj_set_style_bg_color(c, lv_color_hex(0x1e252d), 0);
  lv_obj_set_style_border_width(c, 0, 0);
  lv_obj_set_style_radius(c, 10, 0);
  lv_obj_set_style_pad_all(c, 0, 0);
  lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);

  hl = lv_label_create(c);
  lv_obj_set_style_text_font(hl, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(hl, lv_color_hex(0x8a96a3), 0);
  lv_obj_set_pos(hl, 12, 8);
  lv_label_set_text(hl, heading);

  vl = lv_label_create(c);
  lv_obj_set_style_text_font(vl, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(vl, lv_color_hex(val_color), 0);
  lv_obj_set_pos(vl, 12, 36);
  lv_label_set_text(vl, "--");

  *val_out = vl;
  return c;
}

void solar_build(lv_obj_t *scr)
{
  lv_obj_t *title;
  lv_obj_t *left;
  lv_obj_t *ping;
  lv_obj_t *pl;
  lv_timer_t *t;

  memset(&g_ui, 0, sizeof(g_ui));
  g_ui.fd = -1;
  bt_service_start();

  title = lv_label_create(scr);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
  lv_label_set_text(title, LV_SYMBOL_CHARGE " Solar");
  lv_obj_set_pos(title, 12, 12);

  g_ui.badge = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.badge, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(g_ui.badge, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_pos(g_ui.badge, 140, 17);
  lv_obj_set_width(g_ui.badge, 265);
  lv_label_set_long_mode(g_ui.badge, LV_LABEL_LONG_CLIP);

  /* Left SOC gauge card */

  left = lv_obj_create(scr);
  lv_obj_set_pos(left, 10, 54);
  lv_obj_set_size(left, 166, 172);
  lv_obj_set_style_bg_color(left, lv_color_hex(0x1e252d), 0);
  lv_obj_set_style_border_width(left, 0, 0);
  lv_obj_set_style_radius(left, 10, 0);
  lv_obj_set_style_pad_all(left, 0, 0);
  lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);

  g_ui.arc = lv_arc_create(left);
  lv_obj_set_size(g_ui.arc, 126, 126);
  lv_obj_align(g_ui.arc, LV_ALIGN_TOP_MID, 0, 10);
  lv_arc_set_rotation(g_ui.arc, 135);
  lv_arc_set_bg_angles(g_ui.arc, 0, 270);
  lv_arc_set_range(g_ui.arc, 0, 100);
  lv_arc_set_value(g_ui.arc, 0);
  lv_obj_remove_style(g_ui.arc, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(g_ui.arc, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(g_ui.arc, 12, LV_PART_MAIN);
  lv_obj_set_style_arc_width(g_ui.arc, 12, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(g_ui.arc, lv_color_hex(0x2e3844), LV_PART_MAIN);
  lv_obj_set_style_arc_color(g_ui.arc, lv_color_hex(0x3ad070),
                             LV_PART_INDICATOR);

  g_ui.soc_l = lv_label_create(left);
  lv_obj_set_style_text_font(g_ui.soc_l, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(g_ui.soc_l, lv_color_white(), 0);
  lv_obj_align(g_ui.soc_l, LV_ALIGN_TOP_MID, 0, 58);
  lv_label_set_text(g_ui.soc_l, "--%");

  g_ui.state_l = lv_label_create(left);
  lv_obj_set_style_text_font(g_ui.state_l, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(g_ui.state_l, lv_color_hex(0xa8b4c0), 0);
  lv_obj_align(g_ui.state_l, LV_ALIGN_BOTTOM_MID, 0, -14);
  lv_label_set_text(g_ui.state_l, "NO DATA");

  /* Right 2x2 metric cards */

  make_card(scr, 184, 54, 138, 81, "BATTERY", 0xffffff, &g_ui.val_v);
  make_card(scr, 332, 54, 138, 81, "CURRENT", 0xffffff, &g_ui.val_a);
  make_card(scr, 184, 145, 138, 81, "SOLAR", 0xffd060, &g_ui.val_pv);
  make_card(scr, 332, 145, 138, 81, "LOAD", 0x58c8f0, &g_ui.val_load);

  /* Bottom status line + Ping button */

  g_ui.raw_l = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.raw_l, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(g_ui.raw_l, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_pos(g_ui.raw_l, 12, 241);
  lv_obj_set_width(g_ui.raw_l, 384);
  lv_label_set_long_mode(g_ui.raw_l, LV_LABEL_LONG_DOT);

  ping = lv_button_create(scr);
  lv_obj_set_pos(ping, 404, 232);
  lv_obj_set_size(ping, 66, 32);
  lv_obj_set_style_bg_color(ping, lv_color_hex(0x2a6f97), 0);
  lv_obj_set_style_radius(ping, 8, 0);
  lv_obj_set_style_shadow_width(ping, 0, 0);
  lv_obj_add_event_cb(ping, ping_cb, LV_EVENT_CLICKED, NULL);
  pl = lv_label_create(ping);
  lv_obj_set_style_text_font(pl, &lv_font_montserrat_14, 0);
  lv_label_set_text(pl, "Ping");
  lv_obj_center(pl);

  t = lv_timer_create(poll_cb, 200, NULL);
  lv_obj_add_event_cb(scr, delete_cb, LV_EVENT_DELETE, t);
  poll_cb(t);
}

#endif /* CONFIG_EXAMPLES_NUVIBT */
