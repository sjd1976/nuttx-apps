/****************************************************************************
 * apps/examples/nuvihome/webcams.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "Webcams" app (CONFIG_NET_SLIP): public webcams around the world
 * in random order, each for a minute.  A tap goes to the next one.
 *
 *   - The next picture is loaded ahead, so that a tap shows it at once.
 *   - Two kinds of cameras take turns.  Live ones ("mjpeg:http://..." video;
 *     "live:https://..." a new picture every few seconds, fetched by the
 *     ESP32 because of the TLS) and ones with a new picture now and then.
 *   - NuttX has no TLS here and the pictures come in all sizes, so the free
 *     image service wsrv.nl fetches them and returns a baseline JPEG in the
 *     size of the screen over plain HTTP.
 *   - Pictures that are dark or show only a sign are skipped.
 *   - Own list: webcams.cfg on the drive or SD card, "Name|address" lines.
 *     It replaces the built-in list.  "live:" and "mjpeg:" work there too.
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_NET_SLIP

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <lvgl/lvgl.h>
#include <lvgl/src/libs/tjpgd/tjpgd.h>
#include <netutils/webclient.h>

#include "nuvi_paths.h"
#include "netapp.h"
#include "ui_font.h"
#include "webcams.h"

#define CAMS_CFG  NUVI_DRIVE "/webcams.cfg"

#define MAXCAMS      64
#define SHOW_SEC     60
#define RETRY_SEC    3
#define STILL_SEC    20                /* look for a new picture */
#define RELAY        "http://10.0.1.1/get?"
#define JPG_MAX      (80 * 1024)
#define WORK_SIZE    16384
#define UNUSABLE     1                 /* loaded, but dark or a sign */

struct cam_s
{
  const char *name;
  const char *url;
};

static const struct cam_s g_builtin[] =
{
#include "webcams_list.h"
};

/* One loaded picture */

struct pic_s
{
  uint16_t *px;
  int       cam;
};

/* g_pic: 0 on the screen, 1 the next camera, 2 a newer picture of the camera
 * on the screen.  The worker only writes 1 while !g_ready, 2 while !g_fresh;
 * the UI thread only swaps them with 0 while these are set.
 */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_running;                           /* the worker exists */
static bool g_stop;                              /* the app was closed */
static bool g_ready;
static bool g_fresh;
static volatile int g_shown = -1;                /* camera on the screen */
static int  g_fails;                             /* in a row */

static struct pic_s g_pic[3];
static uint8_t *g_jpg;
static int g_w;
static int g_h;

static struct cam_s g_cams[MAXCAMS];
static int g_ncams;
static char *g_cfg;                              /* text of webcams.cfg */

struct deck_s
{
  uint8_t cam[MAXCAMS];
  int     n;
  int     next;
};

static struct deck_s g_deck[2];                  /* others, live */

static lv_image_dsc_t g_dsc;
static uint32_t g_shown_at;                      /* lv_tick, 0 = nothing yet */
static volatile bool g_want_next;

static struct
{
  lv_obj_t *scr;
  lv_obj_t *img;
  lv_obj_t *lbl;
  lv_timer_t *timer;
} g_ui;

/* ---- list ---- */

static void load_list(void)
{
  long n = 0;
  FILE *f;

  free(g_cfg);
  g_cfg = NULL;
  g_ncams = 0;
  f = fopen(CAMS_CFG, "r");
  if (f != NULL)
    {
      g_cfg = malloc(8192);
      if (g_cfg != NULL)
        {
          n = fread(g_cfg, 1, 8191, f);
          g_cfg[n > 0 ? n : 0] = '\0';
        }

      fclose(f);
    }

  for (char *p = g_cfg; p != NULL && *p != '\0' && g_ncams < MAXCAMS; )
    {
      char *end = p + strcspn(p, "\r\n");
      char *bar = strchr(p, '|');
      char *following = *end != '\0' ? end + 1 : end;

      *end = '\0';
      if (*p != '#' && bar != NULL && bar < end && bar[1] != '\0')
        {
          *bar = '\0';
          g_cams[g_ncams].name = p;
          g_cams[g_ncams++].url = bar + 1;
        }

      p = following;
    }

  if (g_ncams == 0)
    {
      for (size_t i = 0; i < sizeof(g_builtin) / sizeof(g_builtin[0]) &&
           g_ncams < MAXCAMS; i++)
        {
          g_cams[g_ncams++] = g_builtin[i];
        }
    }
}

static bool is_live(int cam)
{
  return strncmp(g_cams[cam].url, "live:", 5) == 0 ||
         strncmp(g_cams[cam].url, "mjpeg:", 6) == 0;
}

static void make_decks(void)
{
  memset(g_deck, 0, sizeof(g_deck));
  for (int i = 0; i < g_ncams; i++)
    {
      struct deck_s *d = &g_deck[is_live(i)];

      d->cam[d->n++] = i;
    }

  g_deck[0].next = g_deck[0].n;                  /* shuffle first */
  g_deck[1].next = g_deck[1].n;
}

/* Live and other cameras in turn, each kind in random order */

static int next_cam(void)
{
  static int kind;
  struct deck_s *d;

  kind = !kind;
  d = &g_deck[g_deck[kind].n > 0 ? kind : !kind];
  if (d->next >= d->n)
    {
      int last = d->cam[d->n - 1];

      for (int i = d->n - 1; i > 0; i--)
        {
          int j = rand() % (i + 1);
          uint8_t t = d->cam[i];

          d->cam[i] = d->cam[j];
          d->cam[j] = t;
        }

      if (d->n > 1 && d->cam[0] == last)
        {
          d->cam[0] = d->cam[d->n - 1];
          d->cam[d->n - 1] = last;
        }

      d->next = 0;
    }

  return d->cam[d->next++];
}

/* ---- loading (own thread) ---- */

struct sink_s
{
  struct webclient_context ctx;
  size_t   len;
  bool     over;
  bool     video;                                /* many JPEGs in a row */
  bool     first;                                /* stop after one picture */
  int      cam;
  int      pics;
};

static bool cancelled(int cam, bool first)
{
  return g_stop || (!first && (g_shown != cam || (g_want_next && g_ready)));
}

static int decode(size_t len, uint16_t *dst);

/* A newer picture of the camera on the screen: hand it to the UI thread */

static void give(int cam)
{
  pthread_mutex_lock(&g_lock);
  g_pic[2].cam = cam;
  g_fresh = true;
  pthread_mutex_unlock(&g_lock);
}

static bool wait_taken(int cam)
{
  while (g_fresh && !cancelled(cam, false))
    {
      usleep(10000);
    }

  return !g_fresh;
}

/* Video: cut the stream into its JPEGs (ff d8 ... ff d9) */

static int video_data(struct sink_s *s, const uint8_t *p, int n)
{
  for (int i = 0; i < n; i++)
    {
      if (s->len >= JPG_MAX)
        {
          s->len = 0;
        }

      if (s->len == 1 && p[i] != 0xd8)
        {
          s->len = 0;
        }

      if (s->len > 0 || p[i] == 0xff)
        {
          g_jpg[s->len++] = p[i];
        }

      if (s->len > 100 && p[i] == 0xd9 && g_jpg[s->len - 2] == 0xff)
        {
          size_t len = s->len;

          s->len = 0;
          if (s->first)
            {
              s->pics = decode(len, g_pic[1].px) == 0 ? 1 : 0;
              return -ECANCELED;
            }

          if (!wait_taken(s->cam))
            {
              return -ECANCELED;
            }

          if (decode(len, g_pic[2].px) == 0)
            {
              s->pics++;
              give(s->cam);
            }
        }
    }

  return 0;
}

static int sink(FAR char **buffer, int offset, int datend, FAR int *buflen,
                FAR void *arg)
{
  struct sink_s *s = arg;
  int n = datend - offset;

  (void)buflen;
  if (cancelled(s->cam, s->first))
    {
      return -ECANCELED;
    }

  if (n > 0 && s->video)
    {
      return video_data(s, (const uint8_t *)*buffer + offset, n);
    }

  if (n > 0 && s->len + n <= JPG_MAX)
    {
      memcpy(g_jpg + s->len, *buffer + offset, n);
      s->len += n;
    }
  else if (n > 0)
    {
      s->over = true;
    }

  return 0;
}

struct jpg_s
{
  size_t    pos;
  size_t    len;
  uint16_t *dst;
  int       w;
  int       h;
};

static size_t jpg_in(JDEC *jd, uint8_t *buf, size_t n)
{
  struct jpg_s *d = jd->device;

  n = n < d->len - d->pos ? n : d->len - d->pos;
  if (buf != NULL)
    {
      memcpy(buf, g_jpg + d->pos, n);
    }

  d->pos += n;
  return n;
}

static int jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
  struct jpg_s *d = jd->device;
  const uint8_t *p = bitmap;

  for (int y = r->top; y <= r->bottom; y++)
    {
      for (int x = r->left; x <= r->right; x++, p += 3)
        {
          if (x < d->w && y < d->h)
            {
              d->dst[y * d->w + x] = ((p[0] & 0xf8) << 8) |
                                    ((p[1] & 0xfc) << 3) | (p[2] >> 3);
            }
        }
    }

  return 1;
}

/* Fill the screen from a picture of another size (smooth, edges cut off) */

static void scale(const uint16_t *src, int sw, int sh, uint16_t *dst)
{
  uint32_t step = LV_MIN(((uint32_t)sw << 16) / g_w,
                         ((uint32_t)sh << 16) / g_h);
  uint32_t x0 = (((uint32_t)sw << 16) - step * g_w) / 2;
  uint32_t fy = (((uint32_t)sh << 16) - step * g_h) / 2;

  for (int y = 0; y < g_h; y++, fy += step)
    {
      const uint16_t *a = src + (fy >> 16) * sw;
      const uint16_t *b = (int)(fy >> 16) + 1 < sh ? a + sw : a;
      uint32_t wy = (fy >> 11) & 31;
      uint32_t fx = x0;

      for (int x = 0; x < g_w; x++, fx += step)
        {
          int i = fx >> 16;
          int j = i + 1 < sw ? i + 1 : i;
          uint32_t wx = (fx >> 11) & 31;

#define SPREAD(c)     (((c) | ((uint32_t)(c) << 16)) & 0x07e0f81f)
#define MIX(p, q, w)  ((((p) * (32 - (w)) + (q) * (w)) >> 5) & 0x07e0f81f)

          uint32_t t = MIX(SPREAD(a[i]), SPREAD(a[j]), wx);
          uint32_t u = MIX(SPREAD(b[i]), SPREAD(b[j]), wx);

          t = MIX(t, u, wy);
          *dst++ = t | (t >> 16);
        }
    }
}

static int decode(size_t len, uint16_t *dst)
{
  struct jpg_s d =
  {
    0, len, dst, 0, 0
  };

  void *work = malloc(WORK_SIZE);
  uint16_t *tmp = NULL;
  JDEC jd;
  int ret = -1;

  if (work != NULL && jd_prepare(&jd, jpg_in, work, WORK_SIZE, &d) == JDR_OK)
    {
      d.w = jd.width;
      d.h = jd.height;
      if (d.w != g_w || d.h != g_h)
        {
          tmp = d.w >= 16 && d.h >= 16 && d.w * d.h <= 1024 * 768 ?
                malloc(d.w * d.h * 2) : NULL;
          d.dst = tmp;
        }

      if (d.dst != NULL && jd_decomp(&jd, jpg_out, 0) == JDR_OK)
        {
          ret = 0;
          if (tmp != NULL)
            {
              scale(tmp, d.w, d.h, dst);
            }
        }
    }

  free(tmp);
  free(work);
  return ret;
}

/* Night, or a plain "camera offline" sign: not worth a minute */

static bool worth_showing(const uint16_t *px)
{
  uint16_t ref = px[(g_h / 8) * g_w + g_w / 8];
  int n = 0;
  int bright = 0;
  int same = 0;

  for (int i = 0; i < g_w * g_h; i += 7)
    {
      n++;
      bright += ((px[i] >> 5) & 0x3f) > 12;
      same += px[i] == ref;
    }

  return bright * 25 > n && same * 10 < n * 6;
}

/* The address, percent-encoded, with the time added: the service keeps
 * pictures for long, and the cameras' names never change.
 */

static void make_url(char *out, size_t size, const char *cam)
{
  static const char hex[] = "0123456789ABCDEF";
  char src[220];
  size_t n;

  snprintf(src, sizeof(src), "%s%ct=%lu", cam,
           strchr(cam, '?') != NULL ? '&' : '?',
           (unsigned long)(time(NULL) / STILL_SEC));
  n = strlcpy(out, "http://wsrv.nl/?url=", size);
  for (const char *p = src; *p != '\0' && n + 4 < size; p++)
    {
      if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || strchr("-._~", *p) != NULL)
        {
          out[n++] = *p;
        }
      else
        {
          out[n++] = '%';
          out[n++] = hex[(uint8_t)*p >> 4];
          out[n++] = hex[*p & 15];
        }
    }

  snprintf(out + n, size - n, "&w=%d&h=%d&fit=cover&output=jpg&q=70",
           g_w, g_h);
}

/* Get a picture into g_jpg, or run a video.  0 or an error. */

static int fetch(struct sink_s *s, int cam, bool first)
{
  static char url[CONFIG_WEBCLIENT_MAXFILENAME];
  static char io[2048];
  const char *u = g_cams[cam].url;
  int ret;

  memset(s, 0, sizeof(*s));
  s->cam = cam;
  s->first = first;
  if (strncmp(u, "mjpeg:", 6) == 0)
    {
      s->video = true;
      strlcpy(url, u + 6, sizeof(url));
    }
  else if (strncmp(u, "live:", 5) == 0)
    {
      snprintf(url, sizeof(url), "%s%s",
               strncmp(u + 5, "https:", 6) == 0 ? RELAY : "", u + 5);
    }
  else
    {
      make_url(url, sizeof(url), u);
    }

  webclient_set_defaults(&s->ctx);
  s->ctx.method = "GET";
  s->ctx.url = url;
  s->ctx.buffer = io;
  s->ctx.buflen = sizeof(io);
  s->ctx.sink_callback = sink;
  s->ctx.sink_callback_arg = s;
  s->ctx.timeout_sec = 15;
  ret = webclient_perform(&s->ctx);
  if (s->video)
    {
      return s->pics > 0 ? 0 : ret < 0 ? ret : -1;
    }

  return ret < 0 ? ret : s->ctx.http_status != 200 ? -s->ctx.http_status :
         s->over || s->len < 100 ? -1 : 0;
}

static void load_next(struct sink_s *s)
{
  int cam = next_cam();
  int ret = fetch(s, cam, true);

  if (ret == 0 && !s->video)
    {
      ret = decode(s->len, g_pic[1].px);
    }

  if (ret == 0 && !worth_showing(g_pic[1].px))
    {
      ret = UNUSABLE;
    }

  printf("webcams: %s: %d\n", g_cams[cam].name, ret);
  pthread_mutex_lock(&g_lock);
  g_pic[1].cam = cam;
  g_ready = ret == 0;
  g_fails = ret == 0 || ret == UNUSABLE ? 0 : g_fails + 1;
  pthread_mutex_unlock(&g_lock);
}

static uint32_t sum_of(const uint8_t *p, size_t n)
{
  uint32_t h = 2166136261u;

  while (n-- > 0)
    {
      h = (h ^ *p++) * 16777619u;
    }

  return h;
}

static FAR void *worker(FAR void *arg)
{
  struct sink_s *s = malloc(sizeof(*s));
  uint32_t last = 0;                             /* checksum shown */
  uint32_t t = lv_tick_get();
  int cam = -1;

  (void)arg;
  for (; ; )
    {
      pthread_mutex_lock(&g_lock);
      if (g_stop || s == NULL)
        {
          for (int i = 0; i < 3; i++)
            {
              free(g_pic[i].px);
              g_pic[i].px = NULL;
            }

          free(g_jpg);
          g_jpg = NULL;
          g_running = false;
          pthread_mutex_unlock(&g_lock);
          break;
        }

      pthread_mutex_unlock(&g_lock);
      if (!netapp_online() || netapp_ensure_up() < 0)
        {
          usleep(300000);
        }
      else if (!g_ready)
        {
          for (int i = 0; g_fails >= 4 && i < RETRY_SEC * 10 && !g_stop; i++)
            {
              usleep(100000);
            }

          load_next(s);
        }
      else if (g_shown < 0 || g_fresh)
        {
          usleep(20000);
        }
      else
        {
          bool live = is_live(g_shown);

          if (cam != g_shown)
            {
              cam = g_shown;
              last = 0;
              t = lv_tick_get() - (live ? 1000 : 0);
            }

          if (lv_tick_elaps(t) < (live ? 1000 : STILL_SEC * 1000))
            {
              usleep(50000);
              continue;
            }

          t = lv_tick_get();
          if (fetch(s, cam, false) == 0 && !s->video)
            {
              uint32_t sum = sum_of(g_jpg, s->len);

              if (sum != last && decode(s->len, g_pic[2].px) == 0)
                {
                  last = sum;
                  give(cam);
                }
            }
        }
    }

  free(s);
  return NULL;
}

/* ---- screen ---- */

static void show(int n)                          /* lock held */
{
  struct pic_s t = g_pic[0];

  g_pic[0] = g_pic[n];
  g_pic[n] = t;

  lv_image_cache_drop(&g_dsc);
  memset(&g_dsc, 0, sizeof(g_dsc));
  g_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
  g_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
  g_dsc.header.w      = g_w;
  g_dsc.header.h      = g_h;
  g_dsc.header.stride = g_w * 2;
  g_dsc.data_size     = g_w * g_h * 2;
  g_dsc.data          = (const uint8_t *)g_pic[0].px;
  lv_image_set_src(g_ui.img, &g_dsc);
  lv_obj_invalidate(g_ui.img);
}

static void set_label(const char *text)
{
  if (strcmp(lv_label_get_text(g_ui.lbl), text) != 0)
    {
      lv_label_set_text(g_ui.lbl, text);
    }
}

static void timer_cb(lv_timer_t *t)
{
  char name[72];

  (void)t;
  lv_display_trigger_activity(NULL);             /* keep the screen on */
  if (g_shown_at != 0 && lv_tick_elaps(g_shown_at) >= SHOW_SEC * 1000)
    {
      g_want_next = true;
    }

  pthread_mutex_lock(&g_lock);
  if (g_ready && g_want_next)
    {
      show(1);
      g_shown = g_pic[0].cam;
      g_shown_at = lv_tick_get() | 1;
      g_want_next = false;
      g_ready = false;
    }

  if (g_fresh)
    {
      if (g_pic[2].cam == g_shown)
        {
          show(2);
        }

      g_fresh = false;
    }

  if (!netapp_online())
    {
      set_label("No internet link");
    }
  else if (g_want_next)
    {
      set_label(g_fails >= 4 ? "No picture, trying others..." :
                "Loading...");
    }
  else if (g_shown >= 0)
    {
      snprintf(name, sizeof(name), "%s%s", g_cams[g_shown].name,
               is_live(g_shown) ? "  -  LIVE" : "");
      set_label(name);
    }

  pthread_mutex_unlock(&g_lock);
}

static void tap_cb(lv_event_t *e)
{
  (void)e;
  g_want_next = true;
  timer_cb(NULL);
}

static void delete_cb(lv_event_t *e)
{
  if (lv_event_get_target(e) != g_ui.scr)
    {
      return;
    }

  lv_timer_delete(g_ui.timer);
  lv_image_cache_drop(&g_dsc);
  pthread_mutex_lock(&g_lock);
  memset(&g_ui, 0, sizeof(g_ui));
  g_stop = true;                                 /* the worker cleans up */
  pthread_mutex_unlock(&g_lock);
}

void webcams_build(lv_obj_t *scr, int w, int h)
{
  static bool seeded;
  pthread_attr_t attr;
  pthread_t th;
  bool ok = true;

  if (!seeded)
    {
      struct timespec ts;

      clock_gettime(CLOCK_REALTIME, &ts);
      srand(ts.tv_sec ^ ts.tv_nsec ^ lv_tick_get());
      seeded = true;
    }

  if (g_ui.scr != NULL && g_ui.timer != NULL)    /* opened twice */
    {
      lv_timer_delete(g_ui.timer);
    }

  memset(&g_ui, 0, sizeof(g_ui));
  g_ui.img = lv_image_create(scr);
  lv_obj_set_size(g_ui.img, w, h);
  lv_obj_set_pos(g_ui.img, 0, 0);

  g_ui.lbl = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.lbl, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(g_ui.lbl, lv_color_white(), 0);
  lv_obj_set_style_bg_color(g_ui.lbl, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_ui.lbl, LV_OPA_60, 0);
  lv_obj_set_style_pad_hor(g_ui.lbl, 10, 0);
  lv_obj_set_style_pad_ver(g_ui.lbl, 4, 0);
  lv_obj_set_style_radius(g_ui.lbl, 8, 0);
  lv_obj_align(g_ui.lbl, LV_ALIGN_BOTTOM_LEFT, 8, -8);
  lv_label_set_text(g_ui.lbl, "Loading...");

  pthread_mutex_lock(&g_lock);
  g_ui.scr = scr;
  g_shown_at = 0;
  g_shown = -1;
  g_fails = 0;
  g_want_next = true;
  g_stop = false;
  if (!g_running)
    {
      /* The worker uses the list and the memory: only set up without one */

      g_w = w;
      g_h = h;
      g_ready = false;
      g_fresh = false;
      load_list();
      make_decks();
      g_jpg = malloc(JPG_MAX);
      ok = g_jpg != NULL;
      for (int i = 0; i < 3; i++)
        {
          g_pic[i].px = malloc(w * h * 2);
          ok = ok && g_pic[i].px != NULL;
        }

      if (ok)
        {
          pthread_attr_init(&attr);
          pthread_attr_setstacksize(&attr, 8192);
          pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
          g_running = true;
          ok = pthread_create(&th, &attr, worker, NULL) == 0;
          pthread_attr_destroy(&attr);
        }

      if (!ok)
        {
          g_running = false;
          free(g_jpg);
          g_jpg = NULL;
          for (int i = 0; i < 3; i++)
            {
              free(g_pic[i].px);
              g_pic[i].px = NULL;
            }
        }
    }

  pthread_mutex_unlock(&g_lock);
  g_ui.timer = NULL;
  if (!ok)
    {
      g_ui.scr = NULL;
      lv_label_set_text(g_ui.lbl, "Out of memory");
      return;
    }

  g_ui.timer = lv_timer_create(timer_cb, 50, NULL);
  lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(scr, tap_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_add_event_cb(scr, delete_cb, LV_EVENT_DELETE, NULL);
}

#endif /* CONFIG_NET_SLIP */
