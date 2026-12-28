/****************************************************************************
 * apps/examples/nuvihome/mp3play.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * MP3 player engine, see mp3play.h.  libmad (GPL) is downloaded by
 * apps/audioutils/libmad and not part of this repository.
 ****************************************************************************/

#include <nuttx/config.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <nuttx/audio/nuvi_pcm.h>
#include <nuttx/fs/ioctl.h>

#include "mad.h"

#include "mp3play.h"
#include "nuvi_paths.h"


#define ROOT           NUVI_DRIVE
#define MAXSONGS       4000
#define MAXDEPTH       5
#define INBUF          32768
#define PRIO           110                       /* above the launcher */

struct player_s
{
  struct mad_stream stream;
  struct mad_frame  frame;
  struct mad_synth  synth;
  uint8_t  in[INBUF + MAD_BUFFER_GUARD];
  int16_t  out[1152 * 2];
  int      fd;
  bool     eof;
  uint32_t start;                                /* first audio byte */
  uint32_t end;
  uint32_t samples;                              /* played, at hz */
  uint32_t base_ms;                              /* position after a seek */
  uint32_t frames;                               /* from the Xing header */
  uint8_t  toc[100];
  bool     has_toc;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static bool g_thread;
static char **g_songs;
static int g_nsongs;
static int g_want = -1;                          /* song to start */
static int g_gen;                                /* counts requests */
static int32_t g_seek = -1;
static struct mp3_status g_st =
{
  .index = -1
};

static uint32_t us(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Song list */

static void scan_dir(const char *path, int depth)
{
  DIR *d = opendir(path);
  struct dirent *e;

  if (d == NULL)
    {
      return;
    }

  while ((e = readdir(d)) != NULL && g_nsongs < MAXSONGS)
    {
      char full[PATH_MAX];
      size_t n = strlen(e->d_name);

      if (e->d_name[0] == '.' ||                 /* also macOS "._x.mp3" */
          snprintf(full, sizeof(full), "%s/%s", path, e->d_name) >=
          (int)sizeof(full))
        {
          continue;
        }

      if (e->d_type == DTYPE_DIRECTORY)
        {
          if (depth < MAXDEPTH && strcasecmp(e->d_name, "Garmin") != 0 &&
              strcasecmp(e->d_name, "System Volume Information") != 0)
            {
              scan_dir(full, depth + 1);
            }
        }
      else if (n > 4 && strcasecmp(e->d_name + n - 4, ".mp3") == 0)
        {
          g_songs[g_nsongs] = strdup(full);
          if (g_songs[g_nsongs] != NULL)
            {
              g_nsongs++;
            }
        }
    }

  closedir(d);
}

static int by_name(const void *a, const void *b)
{
  return strcasecmp(*(char * const *)a, *(char * const *)b);
}

int mp3_scan(void)
{
  pthread_mutex_lock(&g_lock);
  if (!g_st.active)                              /* keeps a list in use */
    {
      for (int i = 0; i < g_nsongs; i++)
        {
          free(g_songs[i]);
        }

      g_nsongs = 0;
      g_st.index = -1;
      if (g_songs == NULL)
        {
          g_songs = malloc(MAXSONGS * sizeof(char *));
        }

      if (g_songs != NULL)
        {
          scan_dir(ROOT, 0);
          qsort(g_songs, g_nsongs, sizeof(char *), by_name);
        }
    }

  pthread_mutex_unlock(&g_lock);
  return g_nsongs;
}

int mp3_count(void)
{
  return g_nsongs;
}

/* Only letters the fonts have: accents are dropped */

static int put_char(char *out, int o, int len, uint32_t c)
{
  static const char base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs"
                             "aaaaaaaceeeeiiiidnooooo/ouuuuyty";

  if (c == 0x2018 || c == 0x2019)
    {
      c = '\'';
    }
  else if (c == 0x201c || c == 0x201d)
    {
      c = '"';
    }
  else if (c == 0x2013 || c == 0x2014)
    {
      c = '-';
    }
  else if (c >= 0xc0 && c <= 0xff)
    {
      c = base[c - 0xc0];
    }
  else if (c < ' ')
    {
      return o;
    }
  else if (c > 126)
    {
      c = '?';
    }

  if (o < len - 1)
    {
      out[o++] = c;
    }

  return o;
}

static void from_utf8(char *out, int len, const uint8_t *s, int n)
{
  int o = 0;

  for (int i = 0; i < n && s[i] != 0; )
    {
      uint32_t c = s[i++];
      int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;

      if (more > 0)
        {
          c &= 0x3f >> more;
          while (more-- > 0 && i < n && (s[i] & 0xc0) == 0x80)
            {
              c = c << 6 | (s[i++] & 0x3f);
            }
        }

      o = put_char(out, o, len, c);
    }

  out[o] = '\0';
}

void mp3_name(int i, char *buf, int len)
{
  buf[0] = '\0';
  pthread_mutex_lock(&g_lock);
  if (i >= 0 && i < g_nsongs)
    {
      const char *s = strrchr(g_songs[i], '/') + 1;

      from_utf8(buf, len, (const uint8_t *)s, strlen(s) - 4);
    }

  pthread_mutex_unlock(&g_lock);
}

/* Tags */

static uint32_t be32(const uint8_t *p)
{
  return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint32_t syncsafe(const uint8_t *p)
{
  return (p[0] & 127) << 21 | (p[1] & 127) << 14 | (p[2] & 127) << 7 |
         (p[3] & 127);
}

static void latin1(char *out, int len, const uint8_t *p, int n)
{
  int o = 0;

  for (int i = 0; i < n && p[i] != 0; i++)
    {
      o = put_char(out, o, len, p[i]);
    }

  while (o > 0 && out[o - 1] == ' ')
    {
      o--;
    }

  out[o] = '\0';
}

static void tag_text(char *out, int len, const uint8_t *p, int n)
{
  int enc;
  int o = 0;

  if (n < 2)
    {
      return;
    }

  enc = *p++;
  n--;
  if (enc == 3)
    {
      from_utf8(out, len, p, n);
      return;
    }

  if (enc == 0)
    {
      latin1(out, len, p, n);
      return;
    }
  else
    {
      bool le = false;

      for (int i = 0; i + 1 < n; i += 2)
        {
          uint32_t c = le ? p[i] | p[i + 1] << 8 : p[i] << 8 | p[i + 1];

          if (i == 0 && (c == 0xfffe || c == 0xfeff))
            {
              le = c == 0xfffe;
              continue;
            }

          if (c == 0)
            {
              break;
            }

          o = put_char(out, o, len, c);
        }
    }

  out[o] = '\0';
}

/* ID3v2 in front: title, artist.  Returns where the audio begins. */

static uint32_t read_id3v2(struct player_s *p, char *title, char *artist)
{
  uint8_t *b = p->in;
  uint32_t size;
  int ver;
  int n;
  int i = 10;

  lseek(p->fd, 0, SEEK_SET);
  n = read(p->fd, b, INBUF);
  if (n < 10 || memcmp(b, "ID3", 3) != 0)
    {
      return 0;
    }

  ver = b[3];
  size = syncsafe(b + 6);
  if (n > (int)size + 10)
    {
      n = size + 10;
    }

  if ((b[5] & 0x40) != 0 && ver >= 3 && n >= 14)
    {
      uint32_t x = ver == 4 ? syncsafe(b + 10) : be32(b + 10) + 4;

      i = x < INBUF ? i + (int)x : n;
    }

  while (i + (ver == 2 ? 6 : 10) < n && b[i] != 0)
    {
      int h = ver == 2 ? 6 : 10;
      uint32_t l = ver == 2 ? (uint32_t)(b[i + 3] << 16 | b[i + 4] << 8 |
                                         b[i + 5]) :
                   ver == 4 ? syncsafe(b + i + 4) : be32(b + i + 4);

      if (l > (uint32_t)(n - i - h))
        {
          break;                                 /* picture before the text */
        }

      if (memcmp(b + i, ver == 2 ? "TT2" : "TIT2", ver == 2 ? 3 : 4) == 0)
        {
          tag_text(title, 96, b + i + h, l);
        }
      else if (memcmp(b + i, ver == 2 ? "TP1" : "TPE1",
                      ver == 2 ? 3 : 4) == 0)
        {
          tag_text(artist, 64, b + i + h, l);
        }

      i += h + l;
    }

  return size + 10 + ((b[5] & 0x10) != 0 ? 10 : 0);
}

/* First frame: a Xing or Info header has the number of frames */

static void read_xing(struct player_s *p, int len)
{
  int end = len < 400 ? len : 400;

  for (int i = 4; i + 120 <= end; i++)
    {
      const uint8_t *x = p->in + i;

      if (memcmp(x, "Xing", 4) == 0 || memcmp(x, "Info", 4) == 0)
        {
          uint32_t f = be32(x + 4);

          x += 8;
          if ((f & 1) != 0)
            {
              p->frames = be32(x);
              x += 4;
            }

          if ((f & 2) != 0)
            {
              x += 4;
            }

          if ((f & 4) != 0)
            {
              memcpy(p->toc, x, 100);
              p->has_toc = true;
            }

          return;
        }
    }
}

static void flush_input(struct player_s *p, uint32_t at)
{
  lseek(p->fd, at, SEEK_SET);
  p->eof = false;
  mad_stream_finish(&p->stream);
  mad_stream_init(&p->stream);
  mad_frame_mute(&p->frame);
  mad_synth_mute(&p->synth);
}

/* More bytes for the decoder.  False at the end of the song. */

static bool fill(struct player_s *p)
{
  int keep = 0;
  int n;
  int room;
  off_t pos;

  if (p->eof)
    {
      return false;
    }

  if (p->stream.next_frame != NULL)
    {
      keep = p->stream.bufend - p->stream.next_frame;
      memmove(p->in, p->stream.next_frame, keep);
    }

  /* Whole sectors at sector boundaries, so that FAT reads directly */

  pos = lseek(p->fd, 0, SEEK_CUR);
  room = (INBUF - keep) & ~511;
  room -= pos & 511;
  if (room <= 0)
    {
      return false;                              /* one endless frame */
    }

  if (pos + room > p->end)
    {
      room = pos < p->end ? p->end - pos : 0;
    }

  n = room > 0 ? read(p->fd, p->in + keep, room) : 0;
  if (n <= 0)
    {
      p->eof = true;
      memset(p->in + keep, 0, MAD_BUFFER_GUARD);
      n = MAD_BUFFER_GUARD;
    }

  mad_stream_buffer(&p->stream, p->in, keep + n);
  p->stream.error = 0;
  return true;
}

static int16_t to16(mad_fixed_t s)
{
  s += 1 << (MAD_F_FRACBITS - 16);
  if (s >= MAD_F_ONE)
    {
      s = MAD_F_ONE - 1;
    }
  else if (s < -MAD_F_ONE)
    {
      s = -MAD_F_ONE;
    }

  return s >> (MAD_F_FRACBITS + 1 - 16);
}

static int open_song(struct player_s *p, int idx)
{
  char title[96] = "";
  char artist[64] = "";
  char path[PATH_MAX];
  struct stat sb;
  uint8_t tag[128];

  pthread_mutex_lock(&g_lock);
  strlcpy(path, idx < g_nsongs ? g_songs[idx] : "", sizeof(path));
  pthread_mutex_unlock(&g_lock);

  p->fd = open(path, O_RDONLY);
  if (p->fd < 0 || fstat(p->fd, &sb) < 0)
    {
      if (p->fd >= 0)
        {
          close(p->fd);
        }

      return -1;
    }

  p->end = sb.st_size;
  p->frames = 0;
  p->has_toc = false;
  p->samples = 0;
  p->base_ms = 0;
  p->start = read_id3v2(p, title, artist);
  if (p->start >= p->end)
    {
      p->start = 0;
    }

  if (p->end > 128 && lseek(p->fd, p->end - 128, SEEK_SET) >= 0 &&
      read(p->fd, tag, 128) == 128 && memcmp(tag, "TAG", 3) == 0)
    {
      p->end -= 128;
      if (title[0] == '\0')
        {
          latin1(title, 31, tag + 3, 30);
        }

      if (artist[0] == '\0')
        {
          latin1(artist, 31, tag + 33, 30);
        }
    }

  if (title[0] == '\0')
    {
      mp3_name(idx, title, sizeof(title));
    }

  lseek(p->fd, p->start, SEEK_SET);
  read_xing(p, read(p->fd, p->in, 2048));
  flush_input(p, p->start);

  pthread_mutex_lock(&g_lock);
  g_st.index = idx;
  g_st.pos_ms = 0;
  g_st.len_ms = 0;
  g_st.kbps = 0;
  g_st.hz = 0;
  strlcpy(g_st.title, title, sizeof(g_st.title));
  strlcpy(g_st.artist, artist, sizeof(g_st.artist));
  g_st.error[0] = '\0';
  pthread_mutex_unlock(&g_lock);
  return 0;
}

static void seek_to(struct player_s *p, uint32_t ms, uint32_t len)
{
  uint32_t size = p->end - p->start;
  uint32_t at;

  if (len == 0)
    {
      return;
    }

  ms = ms < len ? ms : len - 1;
  if (p->has_toc)
    {
      uint32_t x = (uint64_t)ms * 25600 / len;   /* percent x 256 */
      uint32_t a = p->toc[x >> 8];
      uint32_t b = (x >> 8) < 99 ? p->toc[(x >> 8) + 1] : 256;

      b = b > a ? b - a : 0;
      at = (uint64_t)size * (a * 256 + b * (x & 255)) >> 16;
    }
  else
    {
      at = (uint64_t)size * ms / len;
    }

  flush_input(p, p->start + at);
  p->samples = 0;
  p->base_ms = ms;
}

/* Play one song.  Returns 0 at its end, 1 when something else is wanted,
 * -1 if it cannot be played.
 */

static int play_song(struct player_s *p, int idx, int au, int gen)
{
  int ch = 2;
  int hz = 0;
  int good = 0;
  int bad = 0;
  uint32_t t0 = us();
  uint32_t cpu = 0;

  if (open_song(p, idx) < 0)
    {
      return -1;
    }

  for (; ; )
    {
      uint32_t t;
      uint32_t len;
      int32_t seek;
      int n;
      int16_t *o = p->out;

      pthread_mutex_lock(&g_lock);
      while (g_st.paused && g_gen == gen && g_seek < 0)
        {
          pthread_cond_wait(&g_cond, &g_lock);
          t0 = us();
          cpu = 0;
          hz = 0;                                /* clicks changed the rate */
        }

      seek = g_seek;
      g_seek = -1;
      len = g_st.len_ms;
      if (g_gen != gen)
        {
          pthread_mutex_unlock(&g_lock);
          close(p->fd);
          return 1;
        }

      pthread_mutex_unlock(&g_lock);
      if (seek >= 0)
        {
          seek_to(p, seek, len);
        }

      t = us();
      if (mad_frame_decode(&p->frame, &p->stream) != 0)
        {
          if (p->stream.error == MAD_ERROR_BUFLEN ||
              p->stream.error == MAD_ERROR_BUFPTR)
            {
              uint32_t t1 = us();

              if (!fill(p))
                {
                  break;                         /* end of the song */
                }

              if (us() - t1 > 80000)
                {
                  printf("mp3: slow read, %lu ms\n",
                         (unsigned long)(us() - t1) / 1000);
                }
            }
          else if (!MAD_RECOVERABLE(p->stream.error) || ++bad > 20000)
            {
              break;
            }

          cpu += us() - t;
          continue;
        }

      mad_synth_frame(&p->synth, &p->frame);
      n = p->synth.pcm.length;
      if ((int)p->synth.pcm.samplerate != hz)
        {
          hz = p->synth.pcm.samplerate;
          if (ioctl(au, PCMIOC_SETRATE, (unsigned long)hz) < 0)
            {
              close(p->fd);
              return -1;
            }

          ch = ioctl(au, PCMIOC_SETCH, 2) < 0 ? 1 : 2;
          pthread_mutex_lock(&g_lock);
          g_st.hz = hz;
          if (good == 0)
            {
              g_st.kbps = p->frame.header.bitrate / 1000;
              g_st.len_ms = p->frames > 0 ? (uint64_t)p->frames * n * 1000 / hz :
                            p->frame.header.bitrate > 0 ?
                            (uint64_t)(p->end - p->start) * 8000 /
                            p->frame.header.bitrate : 0;
            }

          pthread_mutex_unlock(&g_lock);
        }

      good++;
      for (int i = 0; i < n; i++)
        {
          int l = to16(p->synth.pcm.samples[0][i]);
          int r = to16(p->synth.pcm.samples[p->synth.pcm.channels > 1][i]);

          if (ch == 1)                           /* only a speaker */
            {
              *o++ = (l + r) / 2;
            }
          else
            {
              *o++ = l;
              *o++ = r;
            }
        }

      if (us() - t > 80000)
        {
          printf("mp3: slow frame, %lu ms\n",
                 (unsigned long)(us() - t) / 1000);
        }

      cpu += us() - t;
      if (write(au, p->out, n * 2 * ch) < 0)
        {
          close(p->fd);
          return -1;
        }

      p->samples += n;
      pthread_mutex_lock(&g_lock);
      g_st.pos_ms = p->base_ms + (uint64_t)p->samples * 1000 / hz;
      if (us() - t0 > 2000000)
        {
          g_st.busy = (uint64_t)cpu * 1000 / (us() - t0);
          t0 = us();
          cpu = 0;
        }

      pthread_mutex_unlock(&g_lock);
    }

  close(p->fd);
  return good > 0 ? 0 : -1;
}

static int next_index(int idx, int d)            /* lock held */
{
  if (g_nsongs <= 0)
    {
      return -1;
    }

  if (g_st.shuffle && g_nsongs > 1 && d > 0)
    {
      int r = rand() % (g_nsongs - 1);

      return r >= idx ? r + 1 : r;
    }

  return ((idx + d) % g_nsongs + g_nsongs) % g_nsongs;
}

static void *player(void *arg)
{
  struct player_s *p = calloc(1, sizeof(*p));
  int au = -1;
  int fails = 0;

  srand(us());
  if (p != NULL)
    {
      mad_stream_init(&p->stream);
      mad_frame_init(&p->frame);
      mad_synth_init(&p->synth);
    }

  for (; ; )
    {
      int idx;
      int gen;
      int r;

      pthread_mutex_lock(&g_lock);
      while (g_want < 0)
        {
          g_st.active = false;
          if (au >= 0)
            {
              close(au);
              au = -1;
            }

          pthread_cond_wait(&g_cond, &g_lock);
        }

      idx = g_want;
      gen = g_gen;
      g_seek = -1;
      g_st.active = true;
      g_st.songs++;
      pthread_mutex_unlock(&g_lock);

      if (au < 0)
        {
          au = open("/dev/audio0", O_WRONLY);
        }

      r = p == NULL || au < 0 ? -1 : play_song(p, idx, au, gen);
      fails = r < 0 ? fails + 1 : 0;

      pthread_mutex_lock(&g_lock);
      if (r < 0)
        {
          strlcpy(g_st.error, au < 0 ? "Sound is in use" :
                  "Cannot play this file", sizeof(g_st.error));
        }

      if (g_gen == gen)                          /* nothing else wanted */
        {
          g_want = au < 0 || p == NULL || fails >= g_nsongs || fails > 20 ?
                   -1 : next_index(idx, 1);
          if (g_want < 0)
            {
              fails = 0;
            }
        }

      pthread_mutex_unlock(&g_lock);
    }

  return NULL;
}

/* Requests */

static void request(int idx)                     /* lock held */
{
  g_want = idx;
  g_gen++;
  g_st.paused = false;
  g_st.active = idx >= 0;
  g_st.error[0] = '\0';
  if (idx >= 0)
    {
      g_st.index = idx;
    }

  if (!g_thread && idx >= 0)
    {
      pthread_attr_t a;
      struct sched_param sp =
      {
        .sched_priority = PRIO
      };

      pthread_t t;

      pthread_attr_init(&a);
      pthread_attr_setstacksize(&a, 16384);
      pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
      pthread_attr_setschedparam(&a, &sp);
      g_thread = pthread_create(&t, &a, player, NULL) == 0;
      if (g_thread)
        {
          pthread_detach(t);
          pthread_setname_np(t, "mp3");
        }
    }

  pthread_cond_signal(&g_cond);
}

void mp3_start(int i)
{
  pthread_mutex_lock(&g_lock);
  if (i >= 0 && i < g_nsongs)
    {
      request(i);
    }

  pthread_mutex_unlock(&g_lock);
}

void mp3_pause(bool on)
{
  pthread_mutex_lock(&g_lock);
  g_st.paused = on && g_st.active;
  pthread_cond_signal(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void mp3_step(int d)
{
  pthread_mutex_lock(&g_lock);
  if (g_nsongs > 0)
    {
      if (d < 0 && g_st.active && g_st.pos_ms > 4000)
        {
          request(g_st.index);                   /* back to its start */
        }
      else
        {
          request(next_index(g_st.index < 0 && d > 0 ? -1 : g_st.index, d));
        }
    }

  pthread_mutex_unlock(&g_lock);
}

void mp3_seek(uint32_t ms)
{
  pthread_mutex_lock(&g_lock);
  if (g_st.active)
    {
      g_seek = ms;
      g_st.pos_ms = ms;
      pthread_cond_signal(&g_cond);
    }

  pthread_mutex_unlock(&g_lock);
}

void mp3_stop(void)
{
  pthread_mutex_lock(&g_lock);
  request(-1);
  pthread_mutex_unlock(&g_lock);
}

void mp3_shuffle(bool on)
{
  g_st.shuffle = on;
}

void mp3_get(struct mp3_status *st)
{
  pthread_mutex_lock(&g_lock);
  *st = g_st;
  pthread_mutex_unlock(&g_lock);
}

bool mp3_active(void)
{
  return g_st.active && !g_st.paused;
}
