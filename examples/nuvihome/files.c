/****************************************************************************
 * apps/examples/nuvihome/files.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: Files: read-only browser for the mounted volumes (/mnt), with text
 * and picture viewer.
 ****************************************************************************/

#include <nuttx/config.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include <lvgl/lvgl.h>
#include <lvgl/src/libs/tjpgd/tjpgd.h>
#include <lvgl/src/draw/lv_image_decoder_private.h>

#include "files.h"
#include "launcher.h"
#include "ui_font.h"

#define FILES_ROOT   "/mnt"
#define VIEW_MAX     6144

struct files_s *g_fl;

static int fentry_cmp(const void *a, const void *b)
{
  const struct fentry_s *x = a;
  const struct fentry_s *y = b;

  if (x->dir != y->dir)
    {
      return x->dir ? -1 : 1;
    }

  return strcasecmp(x->name, y->name);
}

static void files_size_str(char *buf, size_t len, uint32_t size)
{
  if (size >= 1024 * 1024)
    {
      snprintf(buf, len, "%lu.%lu MB", (unsigned long)(size >> 20),
               (unsigned long)((size >> 10) % 1024 * 10 / 1024));
    }
  else if (size >= 1024)
    {
      snprintf(buf, len, "%lu KB", (unsigned long)(size >> 10));
    }
  else
    {
      snprintf(buf, len, "%lu B", (unsigned long)size);
    }
}

static bool files_is_text(const char *name)
{
  static const char *ext[] =
  {
    ".txt", ".xml", ".inf", ".ver", ".ini", ".gpx", ".csv", ".htm", ".html",
    ".log", ".cfg", ".json", ".md"
  };

  const char *dot = strrchr(name, '.');

  for (int i = 0; dot && i < (int)(sizeof(ext) / sizeof(ext[0])); i++)
    {
      if (strcasecmp(dot, ext[i]) == 0)
        {
          return true;
        }
    }

  return false;
}

static bool files_is_image(const char *name)
{
  static const char *ext[] =
  {
    ".png", ".bmp", ".jpg", ".jpeg"
  };

  const char *dot = strrchr(name, '.');

  for (int i = 0; dot && i < (int)(sizeof(ext) / sizeof(ext[0])); i++)
    {
      if (strcasecmp(dot, ext[i]) == 0)
        {
          return true;
        }
    }

  return false;
}

/* Never delete an object while it is still dispatching its own event. */

static void viewer_close_cb(lv_event_t *e)
{
  if (g_fl->viewer)
    {
      lv_obj_delete_async(g_fl->viewer);
      g_fl->viewer = NULL;
    }
}

/* ---- picture viewer ----------------------------------------------------- */

#define PIC_MAX_PIXELS  (1024 * 1024)        /* decoded ARGB8888 = 4 MB max */

static char g_pic_src[340];

/* JPEGs (camera photos are many megapixels) are decoded here with TJpgDec's
 * 1/2..1/8 descaling straight to RGB565, so a 12 MP photo needs < 1 MB.
 */

static lv_image_dsc_t g_jpg_dsc;
static uint16_t *g_jpg_buf;

struct jpg_dev_s
{
  int       fd;
  uint16_t *dst;
  uint32_t  w;
  uint32_t  h;
};

static size_t jpg_in(JDEC *jd, uint8_t *buf, size_t n)
{
  struct jpg_dev_s *d = jd->device;

  if (buf != NULL)
    {
      ssize_t r = read(d->fd, buf, n);
      return r > 0 ? (size_t)r : 0;
    }

  return lseek(d->fd, n, SEEK_CUR) >= 0 ? n : 0;
}

static int jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
  struct jpg_dev_s *d = jd->device;
  const uint8_t *p = bitmap;

  for (uint32_t y = r->top; y <= r->bottom; y++)
    {
      for (uint32_t x = r->left; x <= r->right; x++, p += 3)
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

static void jpg_free(void)
{
  if (g_jpg_buf != NULL)
    {
      lv_image_cache_drop(&g_jpg_dsc);
      free(g_jpg_buf);
      g_jpg_buf = NULL;
    }
}

/* Returns 0 and fills g_jpg_dsc, or a negative value; ow, oh = original size. */

static int jpg_load(const char *path, uint32_t *ow, uint32_t *oh)
{
  struct jpg_dev_s dev;
  JDEC jd;
  void *work;
  uint8_t sc = 0;
  int ret = -1;

  dev.fd = open(path, O_RDONLY);
  if (dev.fd < 0)
    {
      return -1;
    }

  JRESULT rc = JDR_MEM1;

  work = malloc(16384);
  if (work != NULL)
    {
      rc = jd_prepare(&jd, jpg_in, work, 16384, &dev);
    }

  if (rc != JDR_OK)
    {
      printf("home: jpeg prepare %s: error %d\n", path, (int)rc);
    }
  else
    {
      *ow = jd.width;
      *oh = jd.height;
      while (sc < 3 && ((jd.width >> sc) > 2 * SCR_W ||
                        (jd.height >> sc) > 2 * SCR_H))
        {
          sc++;
        }

      dev.w = (jd.width + (1u << sc) - 1) >> sc;
      dev.h = (jd.height + (1u << sc) - 1) >> sc;
      g_jpg_buf = calloc(dev.w * dev.h, 2);
      dev.dst = g_jpg_buf;
      rc = g_jpg_buf != NULL ? jd_decomp(&jd, jpg_out, sc) : JDR_MEM1;
      printf("home: jpeg %ux%u scale 1/%d -> %lux%lu: %d\n", jd.width,
             jd.height, 1 << sc, (unsigned long)dev.w, (unsigned long)dev.h,
             (int)rc);
      if (rc == JDR_OK)
        {
          memset(&g_jpg_dsc, 0, sizeof(g_jpg_dsc));
          g_jpg_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
          g_jpg_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
          g_jpg_dsc.header.w      = dev.w;
          g_jpg_dsc.header.h      = dev.h;
          g_jpg_dsc.header.stride = dev.w * 2;
          g_jpg_dsc.data_size     = dev.w * dev.h * 2;
          g_jpg_dsc.data          = (const uint8_t *)g_jpg_buf;
          ret = 0;
        }
      else
        {
          jpg_free();
        }
    }

  free(work);
  close(dev.fd);
  return ret;
}

static bool files_is_jpeg(const char *name)
{
  const char *dot = strrchr(name, '.');

  return dot != NULL && (strcasecmp(dot, ".jpg") == 0 ||
                         strcasecmp(dot, ".jpeg") == 0);
}

static void pic_show(int idx)
{
  lv_image_header_t hdr;
  const void *src = g_pic_src;
  uint32_t ow = 0;
  uint32_t oh = 0;
  int count = 0;
  int pos = 0;

  for (int i = 0; i < g_fl->n; i++)
    {
      if (!g_fl->e[i].dir && files_is_image(g_fl->e[i].name))
        {
          count++;
          if (i == idx)
            {
              pos = count;
            }
        }
    }

  g_fl->pic_idx = idx;
  lv_image_set_src(g_fl->pic_img, NULL);
  jpg_free();

  if (files_is_jpeg(g_fl->e[idx].name))
    {
      snprintf(g_pic_src, sizeof(g_pic_src), "%s/%s", g_fl->path,
               g_fl->e[idx].name);
      if (jpg_load(g_pic_src, &ow, &oh) < 0)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl,
                                "%s   %d/%d   cannot decode (progressive?)",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      hdr = g_jpg_dsc.header;
      src = &g_jpg_dsc;
    }
  else
    {
      snprintf(g_pic_src, sizeof(g_pic_src), "A:%s/%s", g_fl->path,
               g_fl->e[idx].name);
      uint32_t t0 = lv_tick_get();
      lv_result_t info_ok = lv_image_decoder_get_info(g_pic_src, &hdr);
      printf("home: info %s: %lu ms\n", g_pic_src,
             (unsigned long)lv_tick_elaps(t0));
      if (info_ok != LV_RESULT_OK ||
          hdr.w == 0 || hdr.h == 0)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   cannot decode",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      if ((uint32_t)hdr.w * hdr.h > PIC_MAX_PIXELS)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl,
                                "%s   %d/%d   %dx%d too large",
                                g_fl->e[idx].name, pos, count, hdr.w, hdr.h);
          return;
        }

      /* Decode once into our own RAM copy: displaying the file path made
       * LVGL re-read and re-decode it from the card on redraws (slow and
       * laggy from the microSD).
       */

      lv_image_decoder_dsc_t dd;

      t0 = lv_tick_get();
      lv_result_t open_ok = lv_image_decoder_open(&dd, g_pic_src, NULL);
      printf("home: decode %lu ms\n", (unsigned long)lv_tick_elaps(t0));
      if (open_ok != LV_RESULT_OK || dd.decoded == NULL)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   cannot decode",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      g_jpg_buf = malloc(dd.decoded->data_size);
      if (g_jpg_buf != NULL)
        {
          memcpy(g_jpg_buf, dd.decoded->data, dd.decoded->data_size);
          memset(&g_jpg_dsc, 0, sizeof(g_jpg_dsc));
          g_jpg_dsc.header    = dd.decoded->header;
          g_jpg_dsc.data_size = dd.decoded->data_size;
          g_jpg_dsc.data      = (const uint8_t *)g_jpg_buf;
        }

      lv_image_decoder_close(&dd);
      lv_image_cache_drop(g_pic_src);
      if (g_jpg_buf == NULL)
        {
          lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   out of memory",
                                g_fl->e[idx].name, pos, count);
          return;
        }

      ow = hdr.w;
      oh = hdr.h;
      hdr = g_jpg_dsc.header;
      src = &g_jpg_dsc;
    }

  /* Fit to the screen; small pictures are enlarged by a whole factor
   * (max 4x) so icons stay crisp.
   */

  uint32_t sx = (uint32_t)SCR_W * 256 / hdr.w;
  uint32_t sy = (uint32_t)SCR_H * 256 / hdr.h;
  uint32_t scale = sx < sy ? sx : sy;

  if (scale > 256)
    {
      scale = (scale / 256) * 256;
      if (scale > 4 * 256)
        {
          scale = 4 * 256;
        }
    }

  lv_image_set_src(g_fl->pic_img, src);
  lv_image_set_pivot(g_fl->pic_img, 0, 0);
  lv_image_set_scale(g_fl->pic_img, scale);
  lv_obj_set_pos(g_fl->pic_img,
                 ((int32_t)SCR_W - (int32_t)(hdr.w * scale / 256)) / 2,
                 ((int32_t)SCR_H - (int32_t)(hdr.h * scale / 256)) / 2);

  lv_label_set_text_fmt(g_fl->pic_lbl, "%s   %d/%d   %lux%lu",
                        g_fl->e[idx].name, pos, count, (unsigned long)ow,
                        (unsigned long)oh);
}

static void pic_step(int dir)
{
  for (int k = 1; k <= g_fl->n; k++)
    {
      int i = ((g_fl->pic_idx + dir * k) % g_fl->n + g_fl->n) % g_fl->n;

      if (!g_fl->e[i].dir && files_is_image(g_fl->e[i].name))
        {
          pic_show(i);
          return;
        }
    }
}

static void pic_close(void)
{
  if (g_fl->pic != NULL)
    {
      lv_image_set_src(g_fl->pic_img, NULL);
      jpg_free();
      lv_obj_delete_async(g_fl->pic);
      g_fl->pic = NULL;
    }
}

static void pic_event_cb(lv_event_t *e)
{
  lv_event_code_t code = lv_event_get_code(e);

  if (code == LV_EVENT_PRESSED)
    {
      g_fl->pic_swiped = false;
    }
  else if (code == LV_EVENT_GESTURE)
    {
      lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());

      if (d == LV_DIR_LEFT || d == LV_DIR_RIGHT)
        {
          g_fl->pic_swiped = true;
          lv_indev_wait_release(lv_indev_active());
          pic_step(d == LV_DIR_LEFT ? 1 : -1);
        }
    }
  else if (code == LV_EVENT_CLICKED && !g_fl->pic_swiped)
    {
      lv_point_t p;

      lv_indev_get_point(lv_indev_active(), &p);
      if (p.x < SCR_W / 4)
        {
          pic_step(-1);
        }
      else if (p.x >= SCR_W * 3 / 4)
        {
          pic_step(1);
        }
      else
        {
          pic_close();
        }
    }
}

void pic_open(int idx)
{
  uint32_t t0 = lv_tick_get();

  g_fl->pic = lv_obj_create(g_fl->scr);
  lv_obj_remove_style_all(g_fl->pic);
  lv_obj_set_size(g_fl->pic, SCR_W, SCR_H);
  lv_obj_set_pos(g_fl->pic, 0, 0);
  lv_obj_set_style_bg_color(g_fl->pic, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_fl->pic, LV_OPA_COVER, 0);
  lv_obj_remove_flag(g_fl->pic, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_add_flag(g_fl->pic, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_fl->pic, pic_event_cb, LV_EVENT_ALL, NULL);

  g_fl->pic_img = lv_image_create(g_fl->pic);

  g_fl->pic_lbl = lv_label_create(g_fl->pic);
  lv_obj_set_width(g_fl->pic_lbl, SCR_W - 70);
  lv_label_set_long_mode(g_fl->pic_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_color(g_fl->pic_lbl, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fl->pic_lbl, &UI_FONT_14, 0);
  lv_obj_set_style_bg_color(g_fl->pic_lbl, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_fl->pic_lbl, LV_OPA_60, 0);
  lv_obj_set_style_pad_all(g_fl->pic_lbl, 4, 0);
  lv_obj_align(g_fl->pic_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);

  pic_show(idx);
  printf("home: [%lu] pic_open total %lu ms\n", (unsigned long)lv_tick_get(), (unsigned long)lv_tick_elaps(t0));
}

static void files_view(const struct fentry_s *fe)
{
  char path[320];
  char sz[24];
  char *buf;
  int fd;
  ssize_t n = 0;

  snprintf(path, sizeof(path), "%s/%s", g_fl->path, fe->name);
  files_size_str(sz, sizeof(sz), fe->size);

  g_fl->viewer = lv_obj_create(g_fl->scr);
  lv_obj_set_size(g_fl->viewer, SCR_W, SCR_H - 44);
  lv_obj_set_pos(g_fl->viewer, 0, 44);
  lv_obj_set_style_radius(g_fl->viewer, 0, 0);
  lv_obj_set_style_bg_color(g_fl->viewer, lv_color_hex(0x0d1013), 0);
  lv_obj_set_style_border_width(g_fl->viewer, 0, 0);

  lv_obj_t *closebtn = lv_button_create(g_fl->viewer);
  lv_obj_set_size(closebtn, 90, 34);
  lv_obj_align(closebtn, LV_ALIGN_TOP_RIGHT, 0, 0);
  lv_obj_add_event_cb(closebtn, viewer_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = lv_label_create(closebtn);
  lv_label_set_text(cl, LV_SYMBOL_CLOSE " Close");
  lv_obj_center(cl);

  lv_obj_t *hdr = lv_label_create(g_fl->viewer);
  lv_obj_set_width(hdr, SCR_W - 140);
  lv_obj_set_style_text_color(hdr, lv_color_hex(0xffd060), 0);
  lv_label_set_long_mode(hdr, LV_LABEL_LONG_DOT);
  lv_label_set_text_fmt(hdr, "%s  (%s)", fe->name, sz);
  lv_obj_set_pos(hdr, 0, 8);

  lv_obj_t *body = lv_label_create(g_fl->viewer);
  lv_obj_set_width(body, SCR_W - 40);
  lv_obj_set_pos(body, 0, 44);
  lv_obj_set_style_text_color(body, lv_color_hex(0xd0d8e0), 0);
  lv_obj_set_style_text_font(body, &UI_FONT_14, 0);

  if (!files_is_text(fe->name))
    {
      lv_label_set_text_fmt(body, "%s\n\nSize: %lu bytes\n"
                            "(no viewer for this file type)", path,
                            (unsigned long)fe->size);
      return;
    }

  buf = malloc(VIEW_MAX + 64);
  fd = open(path, O_RDONLY);
  if (buf != NULL && fd >= 0)
    {
      n = read(fd, buf, VIEW_MAX);
    }

  if (fd >= 0)
    {
      close(fd);
    }

  if (buf == NULL || n < 0)
    {
      lv_label_set_text(body, "Could not read the file.");
      free(buf);
      return;
    }

  for (ssize_t i = 0; i < n; i++)
    {
      unsigned char c = buf[i];

      if (c == '\r')
        {
          buf[i] = ' ';
        }
      else if ((c < 0x20 && c != '\n' && c != '\t') || c >= 0x80)
        {
          buf[i] = '.';
        }
    }

  if ((uint32_t)n < fe->size)
    {
      n += snprintf(buf + n, 64, "\n\n[... first %d bytes shown]", (int)n);
    }

  buf[n] = '\0';
  lv_label_set_text(body, buf);
  free(buf);
}

static void files_fill_async(void *arg)
{
  if (g_fl != NULL)
    {
      files_fill();
    }
}

/* The list is rebuilt after the click event has finished: deleting the
 * button that is still dispatching its own event is not safe.
 */

static void files_click_cb(lv_event_t *e)
{
  printf("home: [%lu] tap\n", (unsigned long)lv_tick_get());
  int idx = (int)(intptr_t)lv_event_get_user_data(e);

  if (idx < 0)                                   /* ".." */
    {
      char *slash = strrchr(g_fl->path, '/');

      if (slash != NULL && strcmp(g_fl->path, FILES_ROOT) != 0)
        {
          *slash = '\0';
        }

      lv_async_call(files_fill_async, NULL);
      return;
    }

  struct fentry_s *fe = &g_fl->e[idx];

  if (fe->dir)
    {
      size_t len = strlen(g_fl->path);

      if (len + 1 + strlen(fe->name) < sizeof(g_fl->path))
        {
          snprintf(g_fl->path + len, sizeof(g_fl->path) - len, "/%s",
                   fe->name);
          lv_async_call(files_fill_async, NULL);
        }
    }
  else if (files_is_image(fe->name))
    {
      pic_open(idx);
    }
  else if (files_is_wav(fe->name))
    {
      wav_open(fe);
    }
  else
    {
      files_view(fe);
    }
}

void files_fill(void)
{
  printf("home: files_fill %s\n", g_fl->path);
  DIR *d;
  struct dirent *de;
  bool root = strcmp(g_fl->path, FILES_ROOT) == 0;

  lv_obj_clean(g_fl->list);
  lv_label_set_text_fmt(g_fl->title, LV_SYMBOL_DRIVE " %s", g_fl->path);

  if (!root)
    {
      lv_obj_t *b = lv_list_add_button(g_fl->list, LV_SYMBOL_UP, "..");
      lv_obj_add_event_cb(b, files_click_cb, LV_EVENT_CLICKED,
                          (void *)(intptr_t)-1);
    }

  g_fl->n = 0;
  d = opendir(g_fl->path);
  if (d == NULL)
    {
      lv_list_add_text(g_fl->list, root ?
                       "No drives mounted." : "Cannot open folder.");
      return;
    }

  while ((de = readdir(d)) != NULL && g_fl->n < FILES_MAX)
    {
      struct fentry_s *fe = &g_fl->e[g_fl->n];
      char full[640];
      struct stat st;

      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
          de->d_type == DTYPE_LINK)              /* /mnt/cfg, /mnt/media */
        {
          continue;
        }

      strlcpy(fe->name, de->d_name, sizeof(fe->name));
      snprintf(full, sizeof(full), "%s/%s", g_fl->path, de->d_name);
      if (stat(full, &st) == 0)
        {
          fe->dir  = S_ISDIR(st.st_mode);
          fe->size = (uint32_t)st.st_size;
        }
      else
        {
          fe->dir  = de->d_type == DTYPE_DIRECTORY;
          fe->size = 0;
        }

      g_fl->n++;
    }

  closedir(d);
  qsort(g_fl->e, g_fl->n, sizeof(g_fl->e[0]), fentry_cmp);

  for (int i = 0; i < g_fl->n; i++)
    {
      struct fentry_s *fe = &g_fl->e[i];
      char txt[FILES_NAMELEN + 24];
      char sz[24];
      lv_obj_t *b;

      if (fe->dir)
        {
          b = lv_list_add_button(g_fl->list, LV_SYMBOL_DIRECTORY, fe->name);
        }
      else
        {
          files_size_str(sz, sizeof(sz), fe->size);
          snprintf(txt, sizeof(txt), "%s   (%s)", fe->name, sz);
          b = lv_list_add_button(g_fl->list,
                                 files_is_image(fe->name) ? LV_SYMBOL_IMAGE :
                                 files_is_wav(fe->name) ? LV_SYMBOL_AUDIO :
                                 files_is_text(fe->name) ? LV_SYMBOL_FILE :
                                 LV_SYMBOL_LIST, txt);
        }

      lv_obj_add_event_cb(b, files_click_cb, LV_EVENT_CLICKED,
                          (void *)(intptr_t)i);
    }
}

static void files_delete_cb(lv_event_t *e)
{
  jpg_free();
  g_wav.stop = true;
  if (g_wav.timer != NULL)
    {
      lv_timer_delete(g_wav.timer);
      g_wav.timer = NULL;
    }

  g_wav.box = NULL;
  free(g_fl);
  g_fl = NULL;
}

void open_files(void)
{
  g_fl = calloc(1, sizeof(*g_fl));
  if (g_fl == NULL)
    {
      return;
    }

  strlcpy(g_fl->path, FILES_ROOT, sizeof(g_fl->path));
  g_fl->scr = app_screen(lv_color_hex(0x15191d));
  lv_obj_add_event_cb(g_fl->scr, files_delete_cb, LV_EVENT_DELETE, NULL);

  g_fl->title = lv_label_create(g_fl->scr);
  lv_obj_set_width(g_fl->title, SCR_W - 90);
  lv_label_set_long_mode(g_fl->title, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_color(g_fl->title, lv_color_white(), 0);
  lv_obj_set_style_text_font(g_fl->title, &UI_FONT_20, 0);
  lv_obj_set_pos(g_fl->title, 10, 10);

  g_fl->list = lv_list_create(g_fl->scr);
  lv_obj_set_size(g_fl->list, SCR_W, SCR_H - 44);
  lv_obj_set_pos(g_fl->list, 0, 44);
  lv_obj_set_style_radius(g_fl->list, 0, 0);
  lv_obj_set_style_text_font(g_fl->list, &UI_FONT_16, 0);

  files_fill();
}
