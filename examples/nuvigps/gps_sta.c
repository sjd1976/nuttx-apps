/****************************************************************************
 * apps/examples/nuvigps/gps_sta.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi 1390 backend of the nuvigps API (gps_start/stop/phase/snapshot), for
 * the STA2062's on-chip GPS coprocessor behind /dev/gps (sta206x_gps.c).
 * The coprocessor pushes nothing: everything is polled by RCIF calls
 * (docs/nuvi1390_gps.md).  Cold start as the stock navigator does it:
 * 0x0d threshold, 0x11/0x12 NCO, 0x24 + 0x21 first epoch, 0x02
 * START.  Then every 50 ms the tracker log events (0x2c) and the
 * measurement block (0x22 -> 0x1b, re-armed with 0x21), every 250 ms the
 * subframes (0x16), every second state (0x05) + channel dump (0x1d).
 *
 * The UI gets per-satellite PRN / channel / C/N0 / tracking from the
 * channel dump; subframes go to gps_nav.c (ephemeris, almanac, week, TOW).
 * The measurement blocks go to gps_sta_meas.c (pseudoranges ->
 * gnav_solve() position fix).  Everything is appended to /mnt/garmin/gpslog.txt,
 * synced every 5 s.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <arch/board/board.h>

#include "nuvigps.h"
#include "gps_sta_meas.h"
#include "gps_state.h"

#define LOGPATH     "/mnt/garmin/gpslog.txt"
#define LOGOLD      "/mnt/garmin/gpslog.old"
#define LOGMAX      (4 * 1024 * 1024)
#define TICKS_S     1019577u          /* coprocessor ticks per second */
#ifndef GPS_SETTLE_MS
#  define GPS_SETTLE_MS 500
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_run;
static volatile int g_alive;
static volatile int g_phase;
static volatile int g_simmode;
static double g_simlat = 51.4769, g_simlon = -0.0005, g_simalt = 46.0;
static struct gnav g_nav;
static char g_logpath[64];

static int g_fd = -1;
static FILE *g_log;
static struct gps_rpc_s g_r;
static double g_t0;

/* counters for the status line + log */

static uint32_t g_acq_start, g_acq_pass, g_acq_fail, g_ev_other;
static uint32_t g_blocks, g_subframes, g_sfbad, g_rpcerr;

/* Subframes gnav_subframe() accepted during one 0x16 drain: handed to the
 * measurement adapter after the drain with their receive-tick tags.
 */

static int g_sfpend;
static int g_sfprn[16];
static uint32_t g_sfw[16][10];
static uint32_t g_sftag[16];           /* record +0x2c: receive tick */
static int g_state = -1;
static int g_sfmode;                   /* 1 = de-invert by D30*, 2 = as is */
static volatile int g_hung;            /* mailbox still busy: hung */
static uint32_t g_late_id;             /* call that timed out (0 = none) */
static double g_trk_t[33];             /* now_s() a PRN was last tracked */
static int g_noseed;                   /* 0x15 seeding failed once: off */

/* Warm start (gps_state.c): state from GST_PATH, narrowed NCO search */

static struct gst g_gst;
static int g_warm;                     /* this setup used the saved NCO */
static int g_warm_off;                 /* warm search found nothing: cold */
static double g_t_setup;               /* now_s() of the last gps_setup */
static double g_t_trk;                 /* now_s() a channel last reached 9 */

static double now_s(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logf_(const char *fmt, ...)
{
  va_list ap;

  if (g_log == NULL)
    {
      return;
    }

  fprintf(g_log, "%8.2f ", now_s() - g_t0);
  va_start(ap, fmt);
  vfprintf(g_log, fmt, ap);
  va_end(ap);
}

static void log_open(void)
{
  struct stat st;
  struct timespec ts;
  struct tm tm;
  const char *path = g_logpath[0] ? g_logpath : LOGPATH;

  if (strcmp(path, "-") == 0)
    {
      g_log = NULL;
      return;
    }

  if (strcmp(path, LOGPATH) == 0 && stat(path, &st) == 0 &&
      st.st_size > LOGMAX)
    {
      unlink(LOGOLD);
      rename(path, LOGOLD);
    }

  g_log = fopen(path, "a");
  if (g_log == NULL)
    {
      syslog(LOG_WARNING, "gps: cannot open %s: %d\n", path, errno);
      return;
    }

  clock_gettime(CLOCK_REALTIME, &ts);
  gmtime_r(&ts.tv_sec, &tm);
  fprintf(g_log, "=== gps start %04d-%02d-%02d %02d:%02d:%02d UTC (clock %s)"
          " ===\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
          tm.tm_hour, tm.tm_min, tm.tm_sec,
          ts.tv_sec > 1735689600 ? "set" : "not set");
}

static void log_sync(void)
{
  if (g_log != NULL)
    {
      fflush(g_log);
      fsync(fileno(g_log));
    }
}

/* ---- RCIF calls --------------------------------------------------------- */

static int rpc(uint32_t id, int np, const uint32_t *p, const void *in,
               int inlen, int outlen, uint32_t *res)
{
  int ret;

  memset(&g_r, 0, offsetof(struct gps_rpc_s, buf));
  g_r.id = id;
  for (int i = 0; i < np && i < 10; i++)
    {
      g_r.p[i] = p[i];
    }

  if (inlen > 0)
    {
      memcpy(g_r.buf, in, inlen);
    }

  g_r.inlen = inlen;
  g_r.outlen = outlen;
  ret = ioctl(g_fd, GPSIOC_RPC, (unsigned long)(uintptr_t)&g_r);
  if (ret < 0)
    {
      ret = -errno;
      g_rpcerr++;
      /* -ETIMEDOUT: no answer within 1 s - maybe only slow (the first
       * outdoor run rebooted the coprocessor after one 0x2c timeout while
       * 4 satellites were tracked).  The driver gives a late call another
       * 2 s before the next one; only if the mailbox is still busy then
       * (-EBUSY) is the coprocessor declared hung.
       */

      if (ret == -EBUSY)
        {
          g_hung = 1;
        }
      else if (ret == -ETIMEDOUT)
        {
          g_late_id = id;
        }

      logf_("rpc %02lx failed %d\n", (unsigned long)id, ret);
      return ret;
    }

  if (g_late_id != 0)
    {
      logf_("rpc %02lx had timed out, but the mailbox recovered\n",
            (unsigned long)g_late_id);
      g_late_id = 0;
    }

  if (res != NULL)
    {
      *res = g_r.result;
    }

  return OK;
}

static int rpc0(uint32_t id, uint32_t *res)
{
  return rpc(id, 0, NULL, NULL, 0, 0, res);
}

static int rpc1(uint32_t id, uint32_t a, uint32_t *res)
{
  return rpc(id, 1, &a, NULL, 0, 0, res);
}

static int rpc2(uint32_t id, uint32_t a, uint32_t b, uint32_t *res)
{
  uint32_t p[2] = { a, b };
  return rpc(id, 2, p, NULL, 0, 0, res);
}

static uint32_t u32(const uint8_t *b, int o)
{
  return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}

static uint16_t u16(const uint8_t *b, int o)
{
  return b[o] | b[o + 1] << 8;
}

static int cn0_of(int32_t pwr)
{
  return pwr > 1 ? (int)lround(10.0 * log10((double)pwr)) : 0;
}

/* ---- subframes ---------------------------------------------------------- */

static const uint32_t g_parmask[6] =
{
  0xec7cd2, 0x763e69, 0xbb1f34, 0x5d8f9a, 0xaec7cd, 0x2dea27
};

static int parity(uint32_t d, int p29, int p30)
{
  static const uint8_t lead[6] = { 0, 1, 0, 1, 1, 0 };
  int out = 0;

  for (int k = 0; k < 6; k++)
    {
      uint32_t x = d & g_parmask[k];
      x ^= x >> 16;
      x ^= x >> 8;
      x ^= x >> 4;
      x ^= x >> 2;
      x ^= x >> 1;
      out = out << 1 | (((lead[k] ? p30 : p29) ^ (int)x) & 1);
    }

  return out;
}

/* raw 30-bit words -> 24-bit upright data; mode 1: data still inverted by
 * the previous D30* (as transmitted), mode 2: already upright.  Returns the
 * parity-good mask (bit i = word i + 1).
 */

static int sf_decode(const uint32_t raw[10], int mode, uint32_t w[10])
{
  int good = 0, p29 = 0, p30 = 0;

  for (int i = 0; i < 10; i++)
    {
      uint32_t d = (raw[i] >> 6) & 0xffffff;
      int par = raw[i] & 63;

      if (i == 0)
        {
          if ((d >> 16) == 0x74)
            {
              d ^= 0xffffff;             /* TLM upside down */
            }
        }
      else if (mode == 1 && p30)
        {
          d ^= 0xffffff;
        }

      good |= (i > 0 && parity(d, p29, p30) == par) << i;
      w[i] = d;
      p29 = par >> 1 & 1;
      p30 = par & 1;
    }

  return good;
}

static void handle_subframe(FAR struct gnav *nav, const uint8_t *b)
{
  uint32_t raw[10];
  uint32_t w[10];
  int prn = u16(b, 0);
  int mode;
  int good = 0;

  for (int i = 0; i < 10; i++)
    {
      raw[i] = u32(b, 4 + 4 * i);
    }

  for (mode = g_sfmode ? g_sfmode : 1; mode <= 2; mode++)
    {
      good = sf_decode(raw, mode, w);
      if ((good & 0x3fe) == 0x3fe)
        {
          break;
        }

      if (g_sfmode)
        {
          mode = 3;                      /* known mode failed: no retry */
          break;
        }
    }

  g_subframes++;
  logf_("SF prn %d mode %d good %03x sid %lu tow %lu w", prn,
        mode <= 2 ? mode : 0, good, (unsigned long)((w[1] >> 2) & 7),
        (unsigned long)(w[1] >> 7) * 6);
  for (int i = 0; i < 10; i++)
    {
      if (g_log)
        {
          fprintf(g_log, " %08lx", (unsigned long)raw[i]);
        }
    }

  if (g_log)
    {
      fprintf(g_log, " t %08lx %08lx %08lx\n", (unsigned long)u32(b, 0x2c),
              (unsigned long)u32(b, 0x30), (unsigned long)u32(b, 0x34));
    }

  if (mode <= 2 && (good & 0x3fe) == 0x3fe)
    {
      if (!g_sfmode)
        {
          g_sfmode = mode;
          logf_("subframe word mode %d (%s)\n", mode,
                mode == 1 ? "as transmitted" : "already upright");
        }

      if (gnav_subframe(nav, prn, w))
        {
          int d = gst_age_check(nav);    /* live time: old saved orbits */

          if (d > 0)
            {
              logf_("warm start: %d saved ephemerides too old, dropped\n",
                    d);
            }

          if (g_sfpend < 16)
            {
              g_sfprn[g_sfpend] = prn;
              g_sftag[g_sfpend] = u32(b, 0x2c);
              memcpy(g_sfw[g_sfpend], w, sizeof(g_sfw[0]));
              g_sfpend++;
            }

          return;
        }
    }

  g_sfbad++;
}

/* ---- the receiver task -------------------------------------------------- */

static const char *g_evname[8] =
{
  "acquire start", "waas acquire start", "acquire passed", "acquire failed",
  "acquire debug", "statistic", "rejected", "remove sat"
};

static void drain_events(void)
{
  uint32_t res;

  for (int k = 0; k < 20; k++)
    {
      if (rpc(0x2c, 0, NULL, NULL, 0, 0x18, &res) < 0 || (res & 0xff) != 1)
        {
          return;
        }

      const uint8_t *b = g_r.buf;
      int id = b[0];

      if (id == 0)
        {
          g_acq_start++;
        }
      else if (id == 2)
        {
          g_acq_pass++;
        }
      else if (id == 3)
        {
          g_acq_fail++;
        }
      else
        {
          g_ev_other++;
        }

      logf_("EV %d %s: %ld %ld %ld %ld %ld\n", id,
            id < 8 ? g_evname[id] : "?", (long)u32(b, 4), (long)u32(b, 8),
            (long)u32(b, 12), (long)u32(b, 16), (long)u32(b, 20));
    }
}

static double g_t_blk;                 /* last block (or arm) time */
static double g_t_last;                /* last block */

static void read_block(FAR struct gnav *nav)
{
  struct gsm_stats st;
  uint32_t res;
  uint32_t mask;
  uint32_t tick;

  if (rpc(0x1b, 0, NULL, NULL, 0, 0x190, &res) < 0)
    {
      return;
    }

  const uint8_t *b = g_r.buf;
  tick = u32(b, 0x180);
  mask = u32(b, 0x18c);
  g_blocks++;
  g_t_blk = g_t_last = now_s();
  gsm_block(nav, b, &st);              /* before 0x21 reuses g_r.buf */
  rpc1(0x21, tick + TICKS_S, NULL);
  if (st.nrec > 0)
    {
      logf_("MEAS rec %d word %d anchor %d ref %d fix %d unres %d "
            "nmeas %d valid %d\n", st.nrec, st.nword, st.by_anchor,
            st.by_ref, st.by_fix, st.unresolved, st.nmeas, st.fix);
    }

  logf_("BLK %lu tick %lu ms %08lx mask %04lx", (unsigned long)g_blocks,
        (unsigned long)tick, (unsigned long)u32(b, 0x184),
        (unsigned long)mask);
  for (int ch = 0; ch < 16 && g_log; ch++)
    {
      if (mask & (1u << ch))
        {
          const uint8_t *m = b + 0x18 * ch;
          fprintf(g_log, " | ch%d prn %u ms %u code %lu dop %ld sync %u "
                  "lock %lu cn0 %d", ch, u16(m, 0), u16(m, 2),
                  (unsigned long)u32(m, 4), (long)(int32_t)u32(m, 8),
                  u16(m, 0xc), (unsigned long)u32(m, 0x10),
                  cn0_of((int32_t)u32(m, 0x14)));
        }
    }

  if (g_log)
    {
      fprintf(g_log, "\n");
    }
}

static void channels(FAR struct gnav *nav, int dolog)
{
  uint32_t res;
  int on = 0, trk = 0;

  if (rpc(0x1d, 0, NULL, NULL, 0, 0x200, &res) < 0)
    {
      return;
    }

  nav->epochs++;
  for (int p = 1; p < GNAV_NSAT; p++)
    {
      nav->sat[p].tracked = 0;
    }

  if (dolog)
    {
      logf_("CH state %d acq %lu/%lu/%lu blk %lu sf %lu:", g_state,
            (unsigned long)g_acq_start, (unsigned long)g_acq_pass,
            (unsigned long)g_acq_fail, (unsigned long)g_blocks,
            (unsigned long)g_subframes);
    }

  for (int ch = 0; ch < 16; ch++)
    {
      const uint8_t *c = g_r.buf + 0x20 * ch;
      int prn = u16(c, 0);
      int st = (int8_t)c[8];
      int32_t pwr = (int32_t)u32(c, 0x18);
      int cn0 = st >= 9 ? cn0_of(pwr) : 0;

      if (dolog && g_log && (prn != 0 || st != 0))
        {
          fprintf(g_log, " %d:%d/s%d/%ldms/f%ld/p%ld", ch, prn, st,
                  (long)u32(c, 4), (long)(int32_t)u32(c, 0xc), (long)pwr);
        }

      if (prn < 1 || prn > 32 || st <= 0)
        {
          continue;
        }

      FAR struct gnav_sat *s = &nav->sat[prn];
      if (st >= 9)
        {
          g_trk_t[prn] = now_s();
          g_t_trk = g_trk_t[prn];
        }

      s->ch = ch + 1;
      s->cn0 = cn0 > 99 ? 99 : cn0;
      s->seen_epoch = nav->epochs;
      s->tracked = st == 10;
      s->doppler = (int32_t)u32(c, 0xc) * 0.0009756088256835938;
      on++;
      trk += st == 10;
    }

  if (dolog && g_log)
    {
      fprintf(g_log, "\n");
    }

  snprintf(nav->info, sizeof(nav->info),
           "1390 GPS: %d channels, %d tracking | acquire %lu tried, "
           "%lu found | subframes %lu, blocks %lu",
           on, trk, (unsigned long)g_acq_start, (unsigned long)g_acq_pass,
           (unsigned long)g_subframes, (unsigned long)g_blocks);
}

/* Sky-search order for a restart (RPC 0x15, 32 PRN bytes): PRNs tracked
 * in the last 5 minutes first, most recent first, then the rest in PRN
 * order.  Returns 1 if anything was seeded.
 */

static int seed_order(uint8_t order[36])
{
  uint8_t used[33];
  double now = now_s();
  int n = 0;

  memset(order, 0, 36);
  memset(used, 0, sizeof(used));
  for (;;)
    {
      int best = 0;

      for (int p = 1; p <= 32; p++)
        {
          if (!used[p] && g_trk_t[p] > 0 && now - g_trk_t[p] < 300.0 &&
              (best == 0 || g_trk_t[p] > g_trk_t[best]))
            {
              best = p;
            }
        }

      if (best == 0)
        {
          break;
        }

      used[best] = 1;
      order[n++] = (uint8_t)best;
    }

  if (n == 0 && g_gst.valid)
    {
      uint8_t up[33];
      int nu = gst_order(&g_gst, up);     /* sky at the last save */

      for (int i = 0; i < nu; i++)
        {
          used[up[i]] = 1;
          order[n++] = up[i];
        }
    }

  if (n == 0)
    {
      return 0;
    }

  for (int p = 1; p <= 32; p++)
    {
      if (!used[p])
        {
          order[n++] = (uint8_t)p;
        }
    }

  return 1;
}

static int gps_setup(void)
{
  uint32_t t;
  uint32_t st = 0;
  uint8_t order[36];
  int seeded = 0;

  g_phase = GPS_PHASE_DSP;
  if (ioctl(g_fd, GPSIOC_BOOT, 0) < 0)
    {
      logf_("boot failed %d\n", errno);
      return -1;
    }

  logf_("coprocessor booted (images A + B)\n");

  /* Let image B finish its own start-up (DSP init) before the first call:
   * tracker START right after the alive bit hung the coprocessor in about
   * half of the cold starts (acquire passed p3 = 318, silence after 0.6 s;
   * indoor runs 2 and 6, 2026-12-18).
   */

  usleep(GPS_SETTLE_MS * 1000);
  g_phase = GPS_PHASE_SETUP;
  /* Receiver frequency offset known (gps_state.c): search nco +- range
   * (5 steps of 8000) instead of +-100000 (25 steps), nco tried first.
   * The tracker's range is absolute (min/max, not centre +- span).
   */

  g_warm = g_gst.nco_valid && !g_warm_off &&
           fabs(g_gst.nco) < 132000 - GST_NCO_RANGE;
  if (g_warm)
    {
      int32_t c = (int32_t)lround(g_gst.nco);

      if (rpc1(0x0d, 0x50, NULL) < 0 ||
          rpc2(0x11, (uint32_t)c, 1, NULL) < 0 ||
          rpc2(0x12, (uint32_t)(c + GST_NCO_RANGE),
               (uint32_t)(c - GST_NCO_RANGE), NULL) < 0)
        {
          return -1;
        }

      logf_("warm search: nco %ld +- %d\n", (long)c, GST_NCO_RANGE);
    }
  else if (rpc1(0x0d, 0x50, NULL) < 0 ||
           rpc2(0x11, 0, 0, NULL) < 0 ||
           rpc2(0x12, 100000, (uint32_t)-100000, NULL) < 0)
    {
      return -1;
    }

  g_t_setup = now_s();

  if (!g_noseed && seed_order(order))
    {
      if (rpc(0x15, 0, NULL, order, sizeof(order), 0, NULL) < 0)
        {
          g_noseed = 1;
          return -1;
        }

      seeded = 1;
      logf_("search order seeded: %d %d %d %d %d %d ...\n", order[0],
            order[1], order[2], order[3], order[4], order[5]);
    }

  if (rpc0(0x24, &t) < 0 ||
      rpc1(0x21, t + TICKS_S, NULL) < 0 ||
      rpc0(0x02, NULL) < 0)
    {
      return -1;
    }

  usleep(100000);
  rpc0(0x05, &st);
  g_state = st & 0xff;
  if (seeded && g_state != 2)
    {
      g_noseed = 1;                    /* untested RPC: never again */
    }

  logf_("started: tick %lu, tracker state %d (2 = running)\n",
        (unsigned long)t, g_state);
  return OK;
}

static void gps_shutdown(void)
{
  uint32_t r = 0;

  if (rpc0(0x03, NULL) == OK)
    {
      for (int i = 0; i < 20; i++)
        {
          if (rpc0(0x04, &r) < 0 || (r & 0xff) == 1)
            {
              break;
            }

          usleep(50000);
        }
    }

  ioctl(g_fd, GPSIOC_STOP, 0);
  logf_("stopped (stop poll %lu); acquire %lu tried, %lu passed, %lu "
        "failed; blocks %lu, subframes %lu (%lu bad), rpc errors %lu\n",
        (unsigned long)(r & 0xff), (unsigned long)g_acq_start,
        (unsigned long)g_acq_pass, (unsigned long)g_acq_fail,
        (unsigned long)g_blocks, (unsigned long)g_subframes,
        (unsigned long)g_sfbad, (unsigned long)g_rpcerr);
}

/* ---- warm-start state file (never logs the position) ----------------- */

static void gst_load(FAR struct gnav *nav)
{
  static uint8_t img[GST_FILE_MAX];
  int fd = open(GST_PATH, O_RDONLY);
  ssize_t n;
  int ne, na = 0;

  memset(&g_gst, 0, sizeof(g_gst));
  if (fd < 0)
    {
      logf_("warm start: no saved state\n");
      return;
    }

  n = read(fd, img, sizeof(img));
  close(fd);
  if (n <= 0 || gst_parse(&g_gst, img, (int)n) < 0)
    {
      memset(&g_gst, 0, sizeof(g_gst));
      logf_("warm start: saved state unusable (%d B), cold start\n",
            (int)n);
      return;
    }

  ne = gst_apply(&g_gst, nav);
  for (int p = 1; p < GNAV_NSAT; p++)
    {
      na += !!(g_gst.alm_mask & (1u << p));
    }

  logf_("warm start: %d ephemerides, %d almanac, position %s, "
        "frequency offset %s (saved at week %d tow %.0f)\n", ne, na,
        g_gst.pos_valid ? "yes" : "no",
        g_gst.nco_valid ? (g_gst.nco_n > 0 ? "from fixes" : "coarse") :
        "no", g_gst.week, g_gst.tow);
}

/* live = GPS time of this session known (a subframe decoded) */

static void gst_save(FAR struct gnav *nav, int live, const char *why)
{
  static uint8_t img[GST_FILE_MAX];
  int len, fd, ne = 0;

  if (live)
    {
      gst_capture(&g_gst, nav);
    }

  if (!g_gst.valid)
    {
      return;                          /* nothing learned yet */
    }

  len = gst_serialize(&g_gst, img, sizeof(img));
  fd = len > 0 ? open(GST_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC,
                      0666) : -1;
  if (fd < 0)
    {
      return;
    }

  if (write(fd, img, len) != len)
    {
      close(fd);
      unlink(GST_PATH ".tmp");
      return;
    }

  fsync(fd);
  close(fd);
  unlink(GST_PATH);
  if (rename(GST_PATH ".tmp", GST_PATH) < 0)
    {
      return;
    }

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      ne += !!(g_gst.eph_mask & (1u << p));
    }

  logf_("warm start: state saved (%s; %d ephemerides)\n", why, ne);
}

static int gps_sim_task(void)
{
  static struct gnav nav;

  gnav_init(&nav);
  g_phase = GPS_PHASE_RUN;
  while (g_run)
    {
      struct timespec ts;
      double gps;

      clock_gettime(CLOCK_REALTIME, &ts);
      gps = ts.tv_sec - 315964800.0 + 18.0;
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

static int gps_task_body(void)
{
  static struct gnav nav;
  double t_sf = 0, t_ch = 0, t_log = 0, t_sync = 0, t_tow = 0;
  double tow_sf = -1;
  double t_save = 0;
  int fix_saved = 0;
  uint32_t sfcount = 0;
  int restarts = 0;
  double t_rs = 0;

  if (g_simmode)
    {
      return gps_sim_task();
    }

  g_t0 = now_s();
  g_acq_start = g_acq_pass = g_acq_fail = g_ev_other = 0;
  g_blocks = g_subframes = g_sfbad = g_rpcerr = 0;
  g_state = -1;
  g_sfmode = 0;
  g_hung = 0;
  gnav_init(&nav);
  gsm_reset();
  log_open();
  g_warm_off = 0;
  g_t_trk = 0;
  gst_load(&nav);

  g_fd = open("/dev/gps", O_RDWR);
  if (g_fd < 0)
    {
      logf_("open /dev/gps: %d\n", errno);
      g_phase = GPS_PHASE_ERROR;
      goto out;
    }

  if (gps_setup() < 0)
    {
      g_phase = GPS_PHASE_ERROR;
      ioctl(g_fd, GPSIOC_STOP, 0);
      goto out;
    }

  g_phase = GPS_PHASE_RUN;
  g_t_blk = g_t_last = now_s();
  log_sync();
  while (g_run)
    {
      double t = now_s();
      uint32_t r = 0;

      drain_events();
      if (rpc0(0x22, &r) == OK && (r & 0xff) == 1)
        {
          read_block(&nav);
        }

      /* The DSP builds a block only when (target - now) <= 333 ticks: a
       * target already in the past (DSP loop started late) stalls it for
       * good (indoor run 2, 2026-12-18).  Re-arm from the current tick.
       */

      /* The coprocessor hangs in some cold starts (~1 in 4 indoors,
       * 2026-12-18): the tracker goes quiet ~1.6 s after START and the next
       * call that posts to the DSP queue (0x21) never returns.  Boot it
       * again; same if no block came for 10 s even after re-arming.
       */

      if (restarts > 0 && t - t_rs > 120.0)
        {
          restarts = 0;                    /* 2 min fine: fresh budget */
        }

      /* narrowed search but nothing tracked for 90 s (offset drifted, or
       * a bad estimate): forget it and search the full range
       */

      int warmfail = g_warm && t - g_t_setup > 90.0 && g_t_trk < g_t_setup;

      if (warmfail)
        {
          g_warm_off = 1;
          g_gst.nco_valid = 0;
        }

      if ((g_hung || t - g_t_last > 10.0 || warmfail) && restarts < 20)
        {
          restarts++;
          t_rs = t;
          logf_("%s: coprocessor restart %d\n",
                warmfail ? "warm search found nothing in 90 s, full range" :
                g_hung ? "RCIF call hung" : "no measurement block for 10 s",
                restarts);
          g_hung = 0;
          g_rpcerr = 0;
          g_late_id = 0;

          /* reboot it; a failed setup (e.g. a hang during setup, or the
           * 0x15 seed refused) gets two more tries, the seed then off
           */

          int ok = -1;
          for (int k = 0; k < 3 && ok < 0 && g_run; k++)
            {
              ioctl(g_fd, GPSIOC_STOP, 0);
              usleep(100000);
              g_hung = 0;
              ok = gps_setup();
            }

          if (ok < 0)
            {
              g_phase = GPS_PHASE_ERROR;
              break;
            }

          gsm_reset();
          g_phase = GPS_PHASE_RUN;
          g_t_blk = g_t_last = now_s();
          continue;
        }

      if (t - g_t_blk > 2.5)
        {
          uint32_t tk;

          g_t_blk = t;
          if (rpc0(0x24, &tk) == OK)
            {
              rpc1(0x21, tk + TICKS_S / 2, NULL);
              logf_("no block for 2.5 s: re-armed at tick %lu\n",
                    (unsigned long)(tk + TICKS_S / 2));
            }
        }

      if (t - t_sf >= 0.25)
        {
          t_sf = t;
          g_sfpend = 0;
          for (int k = 0; k < 16; k++)
            {
              uint32_t res;
              if (rpc(0x16, 0, NULL, NULL, 0, 0x38, &res) < 0 ||
                  (res & 0xff) != 1)
                {
                  break;
                }

              handle_subframe(&nav, g_r.buf);
            }

          /* each record's own receive tick (gps_sta_meas.c A3) */

          for (int k = 0; k < g_sfpend; k++)
            {
              gsm_subframe(g_sfprn[k], g_sfw[k], g_sftag[k]);
            }

          g_sfpend = 0;

          if (g_subframes != sfcount && nav.tow > 0)
            {
              sfcount = g_subframes;
              tow_sf = nav.tow;            /* TOW of the next subframe */
              t_tow = t;
            }
        }

      if (t - t_ch >= 1.0)
        {
          uint32_t st;

          t_ch = t;
          if (rpc0(0x05, &st) == OK)
            {
              g_state = st & 0xff;
            }

          channels(&nav, t - t_log >= 10.0);
          if (t - t_log >= 10.0)
            {
              t_log = t;
            }

          gst_nco_update(&g_gst, &nav);

          /* save at the first fix, then every 5 min while the time is
           * live (eph, almanac, fix, offset)
           */

          if (tow_sf >= 0 && ((nav.fixes > 0 && fix_saved == 0) ||
                              t - t_save >= 300.0))
            {
              t_save = t;
              fix_saved = nav.fixes > 0;
              gst_save(&nav, 1, fix_saved ? "fix" : "periodic");
            }

          if (tow_sf >= 0)                 /* GPS time keeps running */
            {
              nav.tow = fmod(tow_sf + (t - t_tow), 604800.0);
            }

          pthread_mutex_lock(&g_lock);
          memcpy(&g_nav, &nav, offsetof(struct gnav, buf));
          pthread_mutex_unlock(&g_lock);
        }

      if (t - t_sync >= 5.0)
        {
          t_sync = t;
          log_sync();
        }

      if (g_rpcerr > 50 || (g_hung && restarts >= 20))
        {
          logf_("too many rpc errors, giving up\n");
          g_phase = GPS_PHASE_ERROR;
          break;
        }

      usleep(50000);
    }

  gps_shutdown();
  gst_save(&nav, tow_sf >= 0, "stop");
  if (g_phase != GPS_PHASE_ERROR)
    {
      g_phase = GPS_PHASE_OFF;
    }

out:
  if (g_fd >= 0)
    {
      close(g_fd);
      g_fd = -1;
    }

  if (g_log != NULL)
    {
      log_sync();
      fclose(g_log);
      g_log = NULL;
    }

  g_run = 0;
  return 0;
}

static int gps_task(int argc, char *argv[])
{
  int ret = gps_task_body();

  g_alive = 0;
  return ret;
}

/* ---- API ---------------------------------------------------------------- */

static int gps_start2(const char *logpath)
{
  int pid;

  if (g_run)
    {
      return OK;
    }

  if (g_alive)
    {
      return -EBUSY;
    }

  g_logpath[0] = 0;
  if (logpath != NULL)
    {
      strlcpy(g_logpath, logpath, sizeof(g_logpath));
    }

  memset(&g_nav, 0, sizeof(g_nav));
  g_nav.week = -1;
  g_run = 1;
  g_alive = 1;
  g_phase = GPS_PHASE_BOOT;
  pid = task_create("gpsd", 80, 8192, gps_task, NULL);
  if (pid < 0)
    {
      g_run = 0;
      g_alive = 0;
      g_phase = GPS_PHASE_ERROR;
      return -errno;
    }

  return OK;
}

int gps_start(const char *rawlog)
{
  if (g_run)
    {
      return OK;
    }

  g_simmode = 0;
  return gps_start2(rawlog);
}

int gps_replay(const char *path, int speed)
{
  return -ENOSYS;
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
  return gps_start2(NULL);
}

int gps_stopped(void)
{
  return !g_run && !g_alive;
}

int gps_simulating(void)
{
  return g_simmode;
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
