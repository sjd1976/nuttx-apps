/****************************************************************************
 * apps/examples/nuvihome/sound.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher sounds (/dev/audio0): key click, test melody, volume.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <nuttx/audio/nuvi_pcm.h>
#include <nuttx/fs/ioctl.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#ifdef CONFIG_AUDIOUTILS_LIBMAD
#  include "mp3play.h"
#endif

volatile bool g_playing;                 /* WAV player owns the audio */
int g_volume = 50;

static int g_audio = -1;

static void snd_open(void)
{
  if (g_audio < 0)
    {
      g_audio = open("/dev/audio0", O_WRONLY);
    }
}

void snd_setvol(int v)
{
  g_volume = v;
  snd_open();
  if (g_audio >= 0)
    {
      ioctl(g_audio, PCMIOC_SETVOL, (unsigned long)v);
    }
}

/* Synthesize n samples of a decaying sine (fixed point, no libm). */

static void snd_tone(int16_t *buf, int n, int hz, int amp)
{
  /* phase step in 1/65536 turns at 16 kHz; quarter-wave via parabola */

  uint32_t ph = 0;
  uint32_t step = (uint32_t)((uint64_t)hz * 65536 / 16000);

  for (int i = 0; i < n; i++)
    {
      int32_t x = (int32_t)(ph & 0xffff) - 32768;    /* -32768..32767 */
      int32_t y = (x * (32768 - (x < 0 ? -x : x))) >> 13;   /* ~sin */
      int32_t env = amp * (n - i) / n;

      buf[i] = (int16_t)(-(y * env) >> 15);
      ph += step;
    }
}

static void snd_play(const int16_t *buf, int n)
{
  if (g_playing || g_volume == 0)
    {
      return;
    }

#ifdef CONFIG_AUDIOUTILS_LIBMAD
  if (mp3_active())                      /* no clicks into the music */
    {
      return;
    }
#endif

  snd_open();
  if (g_audio >= 0)
    {
      ioctl(g_audio, PCMIOC_SETRATE, 16000);
      write(g_audio, buf, n * 2);
    }
}

void snd_click(void)
{
  static int16_t click[240];               /* 15 ms */
  static bool made;

  if (!made)
    {
      snd_tone(click, 240, 1800, 9000);
      made = true;
    }

  snd_play(click, 240);
}

void snd_melody(void)
{
  static const int notes[4] = { 523, 659, 784, 1047 };   /* C E G C */
  static int16_t mel[4 * 2400];                           /* 4 x 150 ms */

  for (int k = 0; k < 4; k++)
    {
      snd_tone(mel + k * 2400, 2400, notes[k], 12000);
    }

  snd_play(mel, 4 * 2400);
}
