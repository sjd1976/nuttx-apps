/****************************************************************************
 * apps/examples/nuvigps/gps_proto.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS service thread: boots the on-chip GPS core through /dev/gps0 exactly
 * like baremetal/nuvi52/ramprog/gpsboot.c (live-proven sequence, see
 * docs/nuvi52_gps.md), then answers every epoch and feeds the stream to
 * gps_nav.c.  gps_start()/gps_stop()/gps_snapshot() are the API for the
 * launcher and the NSH 'gps' command (flat build: shared address space).
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <stddef.h>
#include <time.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <math.h>
#include <sys/ioctl.h>
#include <nuttx/fs/ioctl.h>

#include "nuvigps.h"

#define GPSIOC_POWER  _BOARDIOC(0x60)
#define GPSIOC_BAUD   _BOARDIOC(0x61)

#define SRCH_WIN      7092          /* msg 1 Doppler half-width (MNL cold default) */

extern const uint8_t g_gps_dsp[];
extern const uint8_t g_gps_dsp_end[];

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_run;
static volatile int g_alive;                   /* gpsd task exists */
static volatile int g_phase;          /* enum gps_phase */
static struct gnav g_nav;             /* owned by the thread, copied under g_lock */
static int g_fd = -1;
static FILE *g_raw;                   /* optional raw RX log */
static char g_rawpath[64];
static char g_replay[64];            /* replay a raw log instead of the core */
static int g_speed = 1;
static volatile int g_simmode;        /* 1 = simulator instead of the core */
static double g_simlat = 51.4769, g_simlon = -0.0005, g_simalt = 46.0;

/* ---- link layer ------------------------------------------------------- */

static void send_pkt(uint8_t msg, const uint8_t *p, int n)
{
  uint8_t b[2016];
  int len = n + 9, k = 0, i;
  uint8_t ck = (uint8_t)len ^ (uint8_t)(len >> 8) ^ msg ^ 0xff;

  b[k++] = 0x04;
  b[k++] = 0x24;
  b[k++] = (uint8_t)len;
  b[k++] = (uint8_t)(len >> 8);
  b[k++] = msg;
  b[k++] = 0xff;
  for (i = 0; i < n; i++)
    {
      b[k++] = p[i];
      ck ^= p[i];
    }

  b[k++] = ck;
  b[k++] = 0x0d;
  b[k++] = 0x0a;
  write(g_fd, b, k);
}

/* Boot phase framer: payloads are plain until the clock handshake */

static uint8_t g_rb[4096];
static int g_rbn;

static void raw_log(const uint8_t *p, int n)
{
  if (g_raw != NULL && n > 0)
    {
      fwrite(p, 1, n, g_raw);
    }
}

static int next_plain(uint8_t *msg, uint8_t *pl, int *plen)
{
  int i = 0;

  for (;;)
    {
      int len;

      while (i + 1 < g_rbn && !(g_rb[i] == 0x04 && g_rb[i + 1] == 0x24))
        {
          i++;
        }

      if (i + 6 > g_rbn)
        {
          break;
        }

      len = (g_rb[i + 2] | g_rb[i + 3] << 8) & 0x3fff;
      if (len < 9 || len > 2100)
        {
          i++;
          continue;
        }

      if (i + len > g_rbn)
        {
          break;
        }

      *msg = g_rb[i + 4];
      *plen = len - 9 > 64 ? 64 : len - 9;
      memcpy(pl, g_rb + i + 6, *plen);
      i += len;
      memmove(g_rb, g_rb + i, g_rbn - i);
      g_rbn -= i;
      return 1;
    }

  if (i > 0)
    {
      memmove(g_rb, g_rb + i, g_rbn - i);
      g_rbn -= i;
    }

  if (g_rbn >= (int)sizeof(g_rb))
    {
      g_rbn = 0;
    }

  return 0;
}

static void fill(void)
{
  int n = read(g_fd, g_rb + g_rbn, sizeof(g_rb) - g_rbn);
  if (n > 0)
    {
      raw_log(g_rb + g_rbn, n);
      g_rbn += n;
    }
}

static unsigned int now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Wait for FF1D [code, status] (returns status) or FF2F [want2f] (returns
 * 0); -1 on timeout.
 */

static int wait_for(int code, int want2f, unsigned int ms)
{
  unsigned int t0 = now_ms();
  uint8_t msg, pl[64];
  int n;

  while (now_ms() - t0 < ms && g_run)
    {
      while (next_plain(&msg, pl, &n))
        {
          if (code >= 0 && msg == 0x1d && n >= 2 && pl[0] == code)
            {
              return pl[1];
            }

          if (want2f >= 0 && msg == 0x2f && n >= 1 && pl[0] == want2f)
            {
              return 0;
            }
        }

      fill();
    }

  return -1;
}

static int step(const char *name, uint8_t msg, const uint8_t *p, int n,
                int ack, unsigned int ms)
{
  int r;

  send_pkt(msg, p, n);
  r = wait_for(ack, -1, ms);
  if (r < 0)
    {
      syslog(LOG_WARNING, "gps: %s: no ack\n", name);
    }

  return r;
}

/* ---- boot (gpsboot.c steps 1-6) ---------------------------------------- */

static int gps_boot(void)
{
  /* Provenance: these are protocol messages, not tables copied out of any
   * firmware image.  tcxo = message 0x14 with 26 MHz / 57600 (0x1c3) and
   * 26 MHz / 38400 (0x2a5); baud / c16 / c05 = sub-ids of the boot state
   * machine; pad (msg 8 sub 2) and rf (msg 8 sub 1) = the init words the
   * MediaTek driver emits for this board's configuration; clk (msg 8 sub 0)
   * = the computed fractional-N clock setup for the 26 MHz TCXO.  Each was
   * confirmed by the GPS core's ack.  See docs/nuvi52_gps.md.
   */
  static const uint8_t tcxo[]  = { 0x14, 0x00, 0xc3, 0x01, 0xa5, 0x02 };
  static const uint8_t baud[]  = { 0x15, 0x00, 0x00, 0x00 };
  static const uint8_t c16[]   = { 0x16, 0x00, 0x00, 0x00 };
  static const uint8_t pad[]   = { 0x02, 0x00, 0x00, 0x0c, 0x22, 0x11, 0x14, 0x41,
                                   0x14, 0x11, 0x44, 0x11 };
  static const uint8_t rf[]    = { 0x01, 0x00, 0x13, 0x34, 0x78, 0x3e, 0xc3, 0x20,
                                   0x00, 0x00, 0xab, 0xaa, 0xcc, 0xcc, 0xf0, 0xf0,
                                   0xff, 0x00, 0x01, 0x00 };
  static const uint8_t clk[]   = { 0x00, 0x00, 0xef, 0x3f, 0x40, 0x00, 0x00, 0x00,
                                   0x40, 0x00, 0x00, 0x00, 0x6f, 0x3c, 0x88, 0x89,
                                   0x90, 0x00, 0xbc, 0x9a, 0xf0, 0xde };
  static const uint8_t c05[]   = { 0x05, 0x00 };
  static const uint8_t r10[]   = { 0x10, 0x00 };
  static const uint8_t r05[]   = { 0x05, 0x00 };
  static const uint8_t r08[]   = { 0x08, 0x00 };
  static const uint8_t query[] = { 0x19, 0x00 };
  const uint8_t *dsp = g_gps_dsp;
  int dsplen = (int)(g_gps_dsp_end - g_gps_dsp);
  int off, r;

  if (dsplen != 0x7ffc || dsp[0] != 0xfa || dsp[1] != 0x3f)
    {
      syslog(LOG_ERR, "gps: bad DSP image (%d bytes)\n", dsplen);
      return -EINVAL;
    }

  g_phase = GPS_PHASE_BOOT;
  g_rbn = 0;
  ioctl(g_fd, GPSIOC_POWER, 1);                /* reset pulse, 38400 */

  send_pkt(0x08, query, 2);
  wait_for(-1, -1, 100);
  r = step("tcxo", 0x08, tcxo, 6, 0x16, 2000);
  if (r < 0)
    {
      static const uint8_t rst[] = { 0x04, 0x00 };
      int i;

      ioctl(g_fd, GPSIOC_BAUD, 1);             /* core may still be at 115200 */
      for (i = 0; i < 3; i++)
        {
          send_pkt(0x05, rst, 2);
          usleep(20000);
        }

      usleep(1000000);
      ioctl(g_fd, GPSIOC_BAUD, 0);
      if (step("tcxo retry", 0x08, tcxo, 6, 0x16, 2000) < 0)
        {
          return -ETIMEDOUT;
        }
    }

  step("tcxo 2", 0x08, tcxo, 6, 0x16, 500);
  wait_for(-1, 0x10, 3000);                    /* chip id */
  send_pkt(0x1d, r10, 2);

  step("baud", 0x08, baud, 4, 0x17, 2000);
  usleep(50000);
  ioctl(g_fd, GPSIOC_BAUD, 1);
  g_rbn = 0;
  if (step("baud 2", 0x08, baud, 4, 0x17, 2000) < 0)
    {
      return -ETIMEDOUT;
    }

  g_phase = GPS_PHASE_DSP;
  if (step("dsp header", 0x0b, dsp, 8, 0x1a, 2000) < 0)
    {
      return -ETIMEDOUT;
    }

  for (off = 8; off < dsplen; )
    {
      int n = dsplen - off > 2000 ? 2000 : dsplen - off;
      int last = off + n >= dsplen, tries;

      for (tries = 0; ; tries++)
        {
          send_pkt(last ? 0x0d : 0x0c, dsp + off, n);
          if (wait_for(0x14, -1, 3000) >= 0)
            {
              break;
            }

          if (tries >= 2 || !g_run)
            {
              syslog(LOG_ERR, "gps: DSP chunk at %d failed\n", off);
              return -EIO;
            }
        }

      off += n;
    }

  g_phase = GPS_PHASE_SETUP;
  step("baud again", 0x08, baud, 4, 0x17, 2000);
  step("baud again 2", 0x08, baud, 4, 0x17, 2000);
  step("cmd 16", 0x08, c16, 4, 0x18, 2000);
  wait_for(-1, 0x05, 3000);
  send_pkt(0x1d, r05, 2);
  step("pad", 0x08, pad, sizeof(pad), 0x04, 2000);
  step("rf", 0x08, rf, sizeof(rf), 0x01, 2000);
  step("clock", 0x08, clk, sizeof(clk), 0x00, 2000);
  step("cmd 05", 0x08, c05, sizeof(c05), 0x03, 2000);

  r = wait_for(-1, 0x08, 3000);                /* "clock OK" */
  if (r < 0)
    {
      syslog(LOG_WARNING, "gps: FF2F/08 not parsed, answering anyway\n");
    }

  g_rbn = 0;                                   /* skip a damaged packet */
  send_pkt(0x1d, r08, 2);
  syslog(LOG_INFO, "gps: core booted\n");
  return OK;
}

/* ---- run phase ------------------------------------------------------------ */

static void on_pkt(void *arg, uint8_t msg, const uint8_t *pl, int len)
{
  if (msg == 0x2f && len >= 1)                 /* status: ack like MNL */
    {
      uint8_t rep[2] = { pl[0], 0 };
      send_pkt(0x1d, rep, 2);
    }
}

static void answer_epoch(uint32_t tick)
{
  static uint8_t l1[4 + 64];
  static const uint8_t l0[4] = { 0, 0, 0, 0 };
  uint8_t m1[16];
  uint32_t nx = tick + 1000;
  uint8_t next[4];
  int p;

  next[0] = (uint8_t)(nx >> 16);
  next[1] = (uint8_t)(nx >> 24);
  next[2] = (uint8_t)nx;
  next[3] = (uint8_t)(nx >> 8);

  memset(m1, 0, sizeof(m1));                   /* search header */
  m1[4] = SRCH_WIN & 0xff;
  m1[5] = SRCH_WIN >> 8;
  m1[14] = m1[15] = 0xff;

  l1[0] = 1; l1[1] = 0; l1[2] = 32; l1[3] = 0;  /* list 1 = blind search 1..32 */
  for (p = 1; p <= 32; p++)
    {
      l1[2 + 2 * p] = (uint8_t)p;
      l1[3 + 2 * p] = 0;
    }

  send_pkt(0x00, next, 4);
  send_pkt(0x01, m1, 16);
  send_pkt(0x03, l0, 4);
  send_pkt(0x03, l1, 4 + 64);
  send_pkt(0x1c, NULL, 0);
}

/* Replay a raw RX log (written by gps start <rawfile>) through the
 * same decoder, one epoch per second / g_speed.  No hardware is touched.
 */

/* Replay: publish the state at the end of each epoch (packet 0x2c), not
 * after each file chunk - a chunk that runs into the next epoch's header
 * would publish it with the tracked/used flags already cleared.
 */

static void replay_pkt(FAR void *arg, uint8_t msg, FAR const uint8_t *pl,
                       int len)
{
  FAR struct gnav *nav = arg;

  if (msg == 0x2c)
    {
      pthread_mutex_lock(&g_lock);
      memcpy(&g_nav, nav, offsetof(struct gnav, buf));
      pthread_mutex_unlock(&g_lock);
      usleep(1000000 / g_speed);
    }
}

static int gps_replay_task(void)
{
  static struct gnav nav;
  uint8_t buf[256];
  FILE *f = fopen(g_replay, "rb");

  if (f == NULL)
    {
      syslog(LOG_ERR, "gps: replay %s: %d\n", g_replay, errno);
      g_phase = GPS_PHASE_ERROR;
      g_run = 0;
      return 1;
    }

  gnav_init(&nav);
  g_phase = GPS_PHASE_RUN;
  while (g_run)
    {
      int n = fread(buf, 1, sizeof(buf), f);
      if (n <= 0)
        {
          break;
        }

      gnav_feed(&nav, buf, n, replay_pkt, &nav);
    }

  pthread_mutex_lock(&g_lock);
  memcpy(&g_nav, &nav, offsetof(struct gnav, buf));
  pthread_mutex_unlock(&g_lock);
  fclose(f);
  syslog(LOG_INFO, "gps: replay done\n");
  g_phase = GPS_PHASE_OFF;
  g_run = 0;
  return 0;
}

/* Simulator (gnav_sim): GPS time from the system clock, one epoch per
 * second, a short fake boot so the UI shows its start-up states too.
 */

static int gps_sim_task(void)
{
  static struct gnav nav;

  gnav_init(&nav);
  g_phase = GPS_PHASE_BOOT;
  usleep(800000);
  g_phase = GPS_PHASE_DSP;
  usleep(1500000);
  g_phase = GPS_PHASE_SETUP;
  usleep(700000);
  g_phase = GPS_PHASE_RUN;

  while (g_run)
    {
      struct timespec ts;
      double gps;

      clock_gettime(CLOCK_REALTIME, &ts);
      gps = ts.tv_sec - 315964800.0 + 18.0;    /* GPS = UTC + 18 s */
      gnav_sim(&nav, g_simlat, g_simlon, g_simalt, (int)(gps / 604800.0),
               fmod(gps, 604800.0));
      pthread_mutex_lock(&g_lock);
      memcpy(&g_nav, &nav, offsetof(struct gnav, buf));
      pthread_mutex_unlock(&g_lock);
      usleep(1000000);
    }

  g_phase = GPS_PHASE_OFF;
  return 0;
}

static int gps_task_body(void);

static int gps_task(int argc, char *argv[])
{
  int ret = gps_task_body();

  g_alive = 0;
  return ret;
}

static int gps_task_body(void)
{
  if (g_simmode)
    {
      return gps_sim_task();
    }

  if (g_replay[0])
    {
      return gps_replay_task();
    }

  static struct gnav nav;                      /* thread-private working copy */
  uint8_t buf[512];
  unsigned int t_last = 0;
  int restarts = 0;

  g_fd = open("/dev/gps0", O_RDWR);
  if (g_fd < 0)
    {
      syslog(LOG_ERR, "gps: open /dev/gps0: %d\n", errno);
      g_phase = GPS_PHASE_ERROR;
      g_run = 0;
      return 1;
    }

  if (g_rawpath[0])
    {
      g_raw = fopen(g_rawpath, "wb");
    }

  if (gps_boot() < 0)
    {
      g_phase = GPS_PHASE_ERROR;
      goto out;
    }

  gnav_init(&nav);
  g_phase = GPS_PHASE_RUN;
  t_last = now_ms();

  while (g_run)
    {
      int n = read(g_fd, buf, sizeof(buf));
      int ep;

      if (n <= 0)
        {
          /* no epoch for 5 s: restart sequence (gpsboot.c) */

          if (now_ms() - t_last > 5000 && restarts < 3)
            {
              static const uint8_t c0[] = { 0, 0 }, c2[] = { 2, 0 },
                                   c3[] = { 3, 0 }, c1[] = { 1, 0 };
              static const uint8_t z[100];
              int b;

              syslog(LOG_WARNING, "gps: no epoch, restart %d\n", restarts);
              send_pkt(0x05, restarts ? c1 : c0, 2);
              usleep(20000);
              send_pkt(0x05, c2, 2);
              for (b = 0; b < 3; b++)
                {
                  write(g_fd, z, sizeof(z));
                  usleep(1000);
                }

              send_pkt(0x05, c3, 2);
              restarts++;
              t_last = now_ms();
            }

          continue;
        }

      raw_log(buf, n);
      ep = gnav_feed(&nav, buf, n, on_pkt, NULL);
      if (ep > 0)
        {
          answer_epoch(gnav_epoch_tick(&nav));
          t_last = now_ms();
        }

      pthread_mutex_lock(&g_lock);
      memcpy(&g_nav, &nav, offsetof(struct gnav, buf));
      pthread_mutex_unlock(&g_lock);
    }

  g_phase = GPS_PHASE_OFF;

out:
  ioctl(g_fd, GPSIOC_POWER, 0);
  close(g_fd);
  g_fd = -1;
  if (g_raw != NULL)
    {
      fclose(g_raw);
      g_raw = NULL;
    }

  if (g_phase != GPS_PHASE_ERROR)
    {
      g_phase = GPS_PHASE_OFF;
    }

  g_run = 0;
  return 0;
}

/* ---- API -------------------------------------------------------------------- */

static int gps_start2(const char *rawlog, const char *replay);

int gps_replay(const char *path, int speed)
{
  if (g_run || g_alive)
    {
      return -EBUSY;
    }

  g_speed = speed > 0 ? speed : 1;
  return gps_start2(NULL, path);
}

int gps_sim(double lat, double lon, double alt)
{
  if (g_run || g_alive)
    {
      return -EBUSY;
    }

  g_simlat = lat;
  g_simlon = lon;
  g_simalt = alt;
  g_simmode = 1;
  return gps_start2(NULL, NULL);
}

int gps_stopped(void)
{
  return !g_run && !g_alive;
}

int gps_simulating(void)
{
  return g_simmode;
}

int gps_start(const char *rawlog)
{
  if (g_run)
    {
      return OK;                               /* already running (maybe simulated) */
    }

  if (g_alive)
    {
      return -EBUSY;                           /* still stopping */
    }

  g_simmode = 0;
  return gps_start2(rawlog, NULL);
}

static int gps_start2(const char *rawlog, const char *replay)
{
  int pid;

  if (g_run)
    {
      return OK;
    }

  g_rawpath[0] = 0;
  g_replay[0] = 0;
  if (replay != NULL)
    {
      strlcpy(g_replay, replay, sizeof(g_replay));
    }

  if (rawlog != NULL)
    {
      strlcpy(g_rawpath, rawlog, sizeof(g_rawpath));
    }

  memset(&g_nav, 0, sizeof(g_nav));
  g_nav.week = -1;
  g_run = 1;
  g_alive = 1;
  g_phase = GPS_PHASE_BOOT;

  /* A task, not a pthread: it must outlive the caller (the NSH 'gps start'
   * command exits at once, which would take its pthreads with it).
   */

  pid = task_create("gpsd", 80, 8192, gps_task, NULL);  /* below the launcher (90) */
  if (pid < 0)
    {
      g_run = 0;
      g_alive = 0;
      g_phase = GPS_PHASE_ERROR;
      return -errno;
    }

  return OK;
}

void gps_stop(void)
{
  g_run = 0;
}

int gps_phase(void)
{
  return g_phase;
}

void gps_snapshot(struct gnav *out)
{
  pthread_mutex_lock(&g_lock);
  memcpy(out, &g_nav, offsetof(struct gnav, buf));
  pthread_mutex_unlock(&g_lock);
}
