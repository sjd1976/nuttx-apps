/****************************************************************************
 * apps/examples/nuvihome/wavplay.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: WAV player (opened from Files)
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <nuttx/audio/nuvi_pcm.h>
#include <nuttx/fs/ioctl.h>

#include <lvgl/lvgl.h>

#include "files.h"
#include "launcher.h"
#include "ui_font.h"
#ifdef CONFIG_AUDIOUTILS_LIBMAD
#  include "mp3play.h"
#endif

bool files_is_wav(const char *name)
{
  const char *dot = strrchr(name, '.');

  return dot != NULL && strcasecmp(dot, ".wav") == 0;
}

struct wav_s g_wav;

static uint32_t rd32(const uint8_t *p)
{
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void *wav_thread(void *arg)
{
  struct wav_s *w = arg;
  uint8_t hdr[12];
  uint8_t ck[8];
  uint8_t fmt[16];
  uint32_t datalen = 0;
  int ch = 0;
  int bits = 0;
  uint32_t rate = 0;
  bool havefmt = false;
  static int16_t out[2048];
  static uint8_t in[8192];
  int fd = open(w->path, O_RDONLY);
  int au = open("/dev/audio0", O_WRONLY);

#ifdef CONFIG_AUDIOUTILS_LIBMAD
  mp3_pause(true);
#endif
  if (fd < 0 || au < 0 || read(fd, hdr, 12) != 12 ||
      memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0)
    {
      w->state = -1;
      goto out;
    }

  while (read(fd, ck, 8) == 8)
    {
      uint32_t len = rd32(ck + 4);

      if (memcmp(ck, "fmt ", 4) == 0 && len >= 16)
        {
          read(fd, fmt, 16);
          lseek(fd, len - 16 + (len & 1), SEEK_CUR);
          ch   = fmt[2] | (fmt[3] << 8);
          rate = rd32(fmt + 4);
          bits = fmt[14] | (fmt[15] << 8);
          havefmt = (fmt[0] | (fmt[1] << 8)) == 1;   /* PCM */
        }
      else if (memcmp(ck, "data", 4) == 0)
        {
          datalen = len;
          break;
        }
      else
        {
          lseek(fd, len + (len & 1), SEEK_CUR);
        }
    }

  if (!havefmt || datalen == 0 || (ch != 1 && ch != 2) ||
      (bits != 8 && bits != 16) ||
      ioctl(au, PCMIOC_SETRATE, (unsigned long)rate) < 0)
    {
      snprintf(w->info, sizeof(w->info), "Unsupported: %s%d ch, %d bit, "
               "%lu Hz", havefmt ? "" : "not PCM, ", ch, bits,
               (unsigned long)rate);
      w->state = -2;
      goto out;
    }

  {
    int fsz = ch * bits / 8;              /* bytes per frame */
    uint32_t frames = datalen / fsz;
    uint32_t done = 0;

    w->total_ms = (uint32_t)((uint64_t)frames * 1000 / rate);
    snprintf(w->info, sizeof(w->info), "%lu Hz, %s, %d bit",
             (unsigned long)rate, ch == 2 ? "stereo -> mono" : "mono",
             bits);
    ioctl(au, PCMIOC_SETVOL, (unsigned long)g_volume);

    while (!w->stop && done < frames)
      {
        uint32_t want = frames - done;
        ssize_t n;

        if (want > sizeof(out) / 2)
          {
            want = sizeof(out) / 2;
          }

        n = read(fd, in, want * fsz);
        if (n <= 0)
          {
            break;
          }

        n /= fsz;
        for (ssize_t i = 0; i < n; i++)
          {
            int32_t a;
            int32_t b;

            if (bits == 16)
              {
                a = (int16_t)(in[i * fsz] | (in[i * fsz + 1] << 8));
                b = ch == 2 ? (int16_t)(in[i * fsz + 2] |
                                        (in[i * fsz + 3] << 8)) : a;
              }
            else
              {
                a = ((int32_t)in[i * fsz] - 128) << 8;
                b = ch == 2 ? ((int32_t)in[i * fsz + 1] - 128) << 8 : a;
              }

            out[i] = (int16_t)((a + b) / 2);
          }

        write(au, out, n * 2);
        done += n;
        w->played_ms = (uint32_t)((uint64_t)done * 1000 / rate);
      }

    if (!w->stop)
      {
        ioctl(au, PCMIOC_DRAIN, 0);
      }
  }

  w->state = 1;

out:
  if (fd >= 0)
    {
      close(fd);
    }

  if (au >= 0)
    {
      close(au);
    }

  g_playing = false;
  return NULL;
}

static void wav_ui_tick(lv_timer_t *t)
{
  struct wav_s *w = &g_wav;

  if (w->box == NULL)
    {
      return;
    }

  if (w->state == 0)
    {
      lv_label_set_text_fmt(w->lbl, LV_SYMBOL_PLAY " Playing\n%s\n\n"
                            "%lu:%02lu / %lu:%02lu", w->info,
                            (unsigned long)(w->played_ms / 60000),
                            (unsigned long)(w->played_ms / 1000 % 60),
                            (unsigned long)(w->total_ms / 60000),
                            (unsigned long)(w->total_ms / 1000 % 60));
    }
  else
    {
      lv_label_set_text_fmt(w->lbl, "%s\n%s",
                            w->state == 1 ? LV_SYMBOL_OK " Finished" :
                            LV_SYMBOL_WARNING " Cannot play this file",
                            w->info);
      lv_label_set_text(w->btnlbl, LV_SYMBOL_CLOSE " Close");
    }
}

static void wav_close_cb(lv_event_t *e)
{
  g_wav.stop = true;
  if (g_wav.timer != NULL)
    {
      lv_timer_delete(g_wav.timer);
      g_wav.timer = NULL;
    }

  if (g_wav.box != NULL)
    {
      lv_obj_delete_async(g_wav.box);
      g_wav.box = NULL;
    }
}

void wav_open(const struct fentry_s *fe)
{
  pthread_attr_t attr;
  pthread_t th;

  if (g_playing)
    {
      return;                            /* previous one still stopping */
    }

  memset(&g_wav, 0, sizeof(g_wav));
  snprintf(g_wav.path, sizeof(g_wav.path), "%s/%s", g_fl->path, fe->name);
  strlcpy(g_wav.info, "", sizeof(g_wav.info));

  g_wav.box = lv_obj_create(g_fl->scr);
  lv_obj_set_size(g_wav.box, LV_MIN(360, SCR_W - 16), 170);
  lv_obj_center(g_wav.box);
  lv_obj_remove_flag(g_wav.box, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *t = lv_label_create(g_wav.box);
  lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
  lv_obj_set_width(t, LV_MIN(320, SCR_W - 56));
  lv_obj_set_style_text_font(t, &UI_FONT_16, 0);
  lv_label_set_text_fmt(t, LV_SYMBOL_AUDIO " %s", fe->name);
  lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 0);

  g_wav.lbl = lv_label_create(g_wav.box);
  lv_obj_align(g_wav.lbl, LV_ALIGN_TOP_LEFT, 0, 28);
  lv_label_set_text(g_wav.lbl, "Starting...");

  lv_obj_t *b = lv_button_create(g_wav.box);
  lv_obj_set_size(b, 110, 36);
  lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_add_event_cb(b, wav_close_cb, LV_EVENT_CLICKED, NULL);
  g_wav.btnlbl = lv_label_create(b);
  lv_label_set_text(g_wav.btnlbl, LV_SYMBOL_STOP " Stop");
  lv_obj_center(g_wav.btnlbl);

  g_wav.timer = lv_timer_create(wav_ui_tick, 250, NULL);

  g_playing = true;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 4096);
  if (pthread_create(&th, &attr, wav_thread, &g_wav) == 0)
    {
      pthread_detach(th);
    }
  else
    {
      g_playing = false;
      g_wav.state = -1;
    }
}
