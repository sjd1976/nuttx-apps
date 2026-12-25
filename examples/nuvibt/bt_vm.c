/****************************************************************************
 * apps/examples/nuvibt/bt_vm.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * RoadTunes VM protocol client (see bt_vm.h): service thread reading
 * /dev/btvm, state snapshot, event ring, log /mnt/garmin/btlog.txt.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <nuttx/audio/audio.h>
#include <unistd.h>

#include "bt_vm.h"

#define BT_DEV       "/dev/btvm"
#define BT_LOG       "/mnt/garmin/btlog.txt"
#define BT_LOG_MAX   (1024 * 1024)
#define BT_RING      32

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct bt_state_s g_st =
{
  .powered    = -1,
  .dev        = 1,
  .conn_state = -1,
  .call_state = -1,
};

static struct bt_msg_s g_ring[BT_RING];
static uint32_t g_ring_w;
static int g_fd = -1;
static FILE *g_log;
static struct timespec g_t0;
static uint32_t g_pair_due;                      /* 0 = no save pending */
static uint32_t g_route_retry_ms;
static int g_route_tries;

static const struct
{
  uint16_t id;
  const char *name;
}
g_names[] =
{
  { 0x00, "power_on" },     { 0x01, "power_off" },
  { 0x02, "local_02" },     { 0x04, "local_04" },
  { 0x06, "conn_06" },      { 0x08, "conn_08" },
  { 0x09, "connect" },      { 0x0b, "conn_prof" },
  { 0x0c, "disc_profile" }, { 0x0d, "dial" },
  { 0x0e, "call_end" },     { 0x0f, "call_answer" },
  { 0x10, "call_reject" }, { 0x11, "dtmf?" },
  { 0x12, "audio_12" },     { 0x16, "volume" },
  { 0x17, "chld?" },        { 0x18, "audio_18" },
  { 0x19, "voice_dial" },   { 0x1a, "phbk_1a" },
  { 0x1b, "phbk_1b" },      { 0x1c, "phbk_1c" },
  { 0x20, "phbk_20" },      { 0x24, "auth_reply" },
  { 0x26, "inquiry?" },     { 0x28, "pin_reply" },
  { 0x29, "local_29" },     { 0x34, "audio_route" },
  { 0x3a, "local_cfg" },
  { 0x200, "ev_200" },      { 0x201, "ev_201" },
  { 0x203, "ev_conn" },     { 0x204, "ev_ring" },
  { 0x205, "ev_call_state" },{ 0x206, "ev_caller_id" },
  { 0x207, "ev_number" },   { 0x20a, "ev_20a" },
  { 0x20b, "ev_phbk_20b" }, { 0x216, "ev_audio_216" },
  { 0x217, "ev_audio_217" },{ 0x21b, "ev_auth_req" },
  { 0x21c, "ev_21c" },      { 0x21d, "ev_pin_req" },
  { 0x21e, "ev_inquiry?" }, { 0x21f, "ev_21f" },
  { 0x220, "ev_status_220" },{ 0x221, "ev_status_221" },
  { 0x222, "ev_status_222" },{ 0x224, "ev_224" },
  { 0x227, "ev_227" },
};

const char *bt_id_name(uint16_t id)
{
  uint16_t op = id >= 0x100 && id < 0x200 ? id & 0xff : id;

  for (int i = 0; i < (int)(sizeof(g_names) / sizeof(g_names[0])); i++)
    {
      if (g_names[i].id == op)
        {
          return g_names[i].name;
        }
    }

  return "?";
}

static uint32_t now_ms(void)
{
  struct timespec t;

  clock_gettime(CLOCK_MONOTONIC, &t);
  return (t.tv_sec - g_t0.tv_sec) * 1000 +
         (t.tv_nsec - g_t0.tv_nsec) / 1000000;
}

/* Number fields: one character per 16-bit word (BlueCore VM strings). */

static void words_to_str(const uint16_t *w, int nw, char *s, int len)
{
  int k = 0;

  for (int i = 0; i < nw && k < len - 1; i++)
    {
      uint16_t c = w[i];

      if (c == 0)
        {
          break;
        }

      s[k++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
    }

  s[k] = 0;
}

int bt_format_msg(const struct bt_msg_s *m, char *buf, int len)
{
  uint16_t id = m->nw > 2 ? m->w[2] : 0xffff;
  int k = snprintf(buf, len, "%7lu.%03lu %s %03x %s:",
                   (unsigned long)(m->t_ms / 1000),
                   (unsigned long)(m->t_ms % 1000),
                   id >= 0x200 ? "EV" : id >= 0x100 ? "RE" : "TX", id,
                   bt_id_name(id));

  for (int i = 3; i < m->nw && k < len - 6; i++)
    {
      k += snprintf(buf + k, len - k, " %04x", m->w[i]);
    }

  if (k < len - 2)
    {
      buf[k++] = '\n';
      buf[k] = 0;
    }

  return k;
}

static void log_msg(const struct bt_msg_s *m)
{
  static char line[400];                         /* service task only */

  /* Opened on demand and closed at the next sync (<= 5 s): an open file
   * would keep USB drive mode from taking the GARMIN drive (-EBUSY).
   */

  if (g_log == NULL && (g_log = fopen(BT_LOG, "a")) == NULL)
    {
      return;
    }

  bt_format_msg(m, line, sizeof(line));
  fputs(line, g_log);
}

static void update_state(const struct bt_msg_s *m)
{
  uint16_t id = m->w[2];
  const uint16_t *p = m->w + 4;          /* payload words */
  int np = m->nw - 4;

  g_st.rx++;
  g_st.last_id = id;
  if (id >= 0x100 && id < 0x200)
    {
      g_st.last_reply_id = id;
      g_st.last_status = np > 0 ? p[0] : 0;
      if (id == 0x100)
        {
          g_st.powered = 1;
        }
      else if (id == 0x101)
        {
          g_st.powered = 0;
        }

      return;
    }

  g_st.events++;
  switch (id)
    {
      case BTEV_CONN:
        /* {dev, state, profiles}: 0 connected, 1 connecting, 2 failed,
         * 3 disconnected (audit 2026-12-18).
         */

        if (np >= 2 && p[0] != 0)
          {
            uint16_t prof = np >= 3 ? p[2] : 1;

            g_st.conn_state = p[1];
            if ((prof & BTPROF_HFP) != 0 || g_st.dev == 0)
              {
                g_st.dev = p[0];
              }

            if ((prof & BTPROF_SPP) != 0)
              {
                g_st.spp_dev = (p[1] == 0) ? p[0] : 0;
              }

            if (p[1] == 0)
              {
                g_st.conn_profiles |= prof;
              }
            else if (p[1] == 2 || p[1] == 3)
              {
                g_st.conn_profiles &= ~(np >= 3 ? p[2] : 0xffff);
                if ((g_st.conn_profiles & BTPROF_SPP) == 0)
                  {
                    g_st.spp_dev = 0;
                  }

                if ((g_st.conn_profiles & BTPROF_HFP) == 0)
                  {
                    g_st.phone_ms = 0;
                  }
              }
          }

        g_pair_due = m->t_ms + 5000;             /* keys may have changed */
        break;

      case 0x21b:                                /* pairing / auth request */
      case 0x21d:
        g_pair_due = m->t_ms + 8000;
        break;

      case 0x220:                                /* phone status: HFP is up */
      case 0x221:
      case 0x222:
        if (g_st.phone_ms == 0)
          {
            g_pair_due = m->t_ms + 5000;         /* first link after boot */
          }

        g_st.phone_ms = m->t_ms ? m->t_ms : 1;
        break;

      case BTEV_SCO:
        if (np >= 2)
          {
            g_st.sco = p[1];
          }
        break;

      case BTEV_RING:
        if (g_st.call == 0)
          {
            g_st.call = 1;
          }
        break;

      case BTEV_CALLER_ID:
      case BTEV_NUMBER:
        if (np > 2)
          {
            words_to_str(p + 2, np - 2, g_st.number, sizeof(g_st.number));
          }
        break;

      case BTEV_CALL_STATE:
        if (np >= 2)
          {
            if (p[0] != 0)
              {
                g_st.dev = p[0];
              }

            g_st.call_state = p[1];
            g_st.call = p[1] == 0 ? 0 : p[1] == 1 ? 1 :
                        p[1] == 2 || p[1] == 3 ? 2 : 3;
          }
        break;

      default:
        break;
    }
}

static void put_ring(const struct bt_msg_s *m)
{
  g_ring[g_ring_w % BT_RING] = *m;
  g_ring_w++;
}

int bt_next_msg(uint32_t *pos, struct bt_msg_s *m)
{
  int ret = 0;

  pthread_mutex_lock(&g_lock);
  if (g_ring_w - *pos > BT_RING)
    {
      *pos = g_ring_w - BT_RING;
    }

  if (*pos != g_ring_w)
    {
      *m = g_ring[*pos % BT_RING];
      (*pos)++;
      ret = 1;
    }

  pthread_mutex_unlock(&g_lock);
  return ret;
}

static void open_log(void)
{
  struct stat sb;

  if (stat(BT_LOG, &sb) == 0 && sb.st_size > BT_LOG_MAX)
    {
      unlink(BT_LOG ".old");
      rename(BT_LOG, BT_LOG ".old");
    }

  g_log = fopen(BT_LOG, "a");
  if (g_log != NULL)
    {
      fputs("=== bt service start ===\n", g_log);
      fclose(g_log);
      g_log = NULL;
    }
}

/* Log everything new in the ring (received and sent).  Service task only:
 * it owns the log FILE and log_msg()'s static line.
 */

static uint32_t g_logpos;

static void log_pending(void)
{
  struct bt_msg_s mm;

  while (bt_next_msg(&g_logpos, &mm))
    {
      log_msg(&mm);
    }
}

/* RoadTunes asks the host during pairing:
 *  0x21b {dev, flags}       -> op 0x24 {dev, flags, accept}   
 *  0x21d {dev, name...}     -> op 0x28 {dev, accept, len, PIN chars, 0}
 *                              (PIN "1234" = USR22, 1 char/word)
 * Without an answer the phone stalls on "pairing", then gives up.
 */

static void pairing_reply(const struct bt_msg_s *m)
{
  if (m->nw < 5)
    {
      return;
    }

  if (m->w[2] == 0x21b)
    {
      uint16_t a[3] = { m->w[4], m->nw > 5 ? m->w[5] : 0, 1 };
      bt_send(0x24, a, 3);
    }
  else if (m->w[2] == 0x21d)
    {
      uint16_t a[8] = { m->w[4], 1, 4, '1', '2', '3', '4', 0 };
      bt_send(0x28, a, 8);
    }
}

/* Call audio: the BC5 codec belongs to the call while
 * the call state is not idle - op 0x34 mode 0, amp on, our I2S stream and UI
 * sounds off (sta206x_pcm.c PCMIOC_CALL); back to mode 5 when idle.
 */

#define PCMIOC_CALL  _AUDIOIOC(0x73)

/* Mic: op 0x18 {0} = mic on, {1} = mute (the stock call screen's mute
 * toggle).  Sent whenever the call audio is switched on, like the stock
 * navigator's call screen does when it opens.
 */

static int mic_set(bool mute)
{
  uint16_t a[1] = { mute ? 1 : 0 };
  int ret = bt_send(BTOP_MIC_MUTE, a, 1);

  if (ret == 0)
    {
      pthread_mutex_lock(&g_lock);
      g_st.mic_muted = mute;
      pthread_mutex_unlock(&g_lock);
    }

  return ret;
}

/* Mic on once the call is active (raw 0x205 state 4) and the call audio
 * route is up: while ringing the app refuses 0x18 (reply status 7), live
 * 2026-12-18.  (g_st.call is the 0..3 summary; the raw state is call_state.)
 */

static void mic_sync(int call, int call_state)
{
  static bool mic_done;

  if (call == 0)
    {
      mic_done = false;
    }
  else if (call_state == 4 && !mic_done && g_st.call_audio)
    {
      mic_done = mic_set(false) == 0;
    }
}

static void call_audio_sync(void)
{
  int want;
  int fd;
  int ret = -ENODEV;

  int call;
  int call_state;

  pthread_mutex_lock(&g_lock);
  call = g_st.call;
  call_state = g_st.call_state;
  want = call != 0;
  pthread_mutex_unlock(&g_lock);

  if (want == g_st.call_audio)
    {
      mic_sync(call, call_state);
      return;
    }

  /* Back to media audio is refused while the SCO link is still up: retry
   * once a second (at most 20 times) instead of giving up.
   */

  if (!want && g_route_tries > 0 &&
      now_ms() - g_route_retry_ms < 1000)
    {
      return;
    }

  fd = open("/dev/audio0", O_WRONLY);
  if (fd >= 0)
    {
      ret = ioctl(fd, PCMIOC_CALL, want);
      ret = ret < 0 ? -errno : ret;
      close(fd);
    }

  if (ret < 0 && !want && ++g_route_tries < 20)
    {
      g_route_retry_ms = now_ms();               /* call_audio stays 1 */
      return;
    }

  if (ret < 0)
    {
      printf("bt: call audio %s failed: %d\n", want ? "on" : "off", ret);
    }

  g_route_tries = 0;
  pthread_mutex_lock(&g_lock);
  g_st.call_audio = want;
  pthread_mutex_unlock(&g_lock);
  mic_sync(call, call_state);
}

/* Save the paired phone (link keys) to the GARMIN drive: the BC5 keeps
 * them in its volatile RAM store only (sta206x_bc5.c "pairsave").
 */

static void pair_save_sync(void)
{
  int fd;

  if (g_pair_due == 0 || (int32_t)(now_ms() - g_pair_due) < 0)
    {
      return;
    }

  g_pair_due = 0;
  fd = open("/dev/bc5", O_WRONLY);
  if (fd >= 0)
    {
      if (write(fd, "pairsave", 8) < 0)
        {
          g_pair_due = now_ms() + 30000;         /* e.g. drive not mounted */
        }

      close(fd);
    }
}

static void *bt_thread(void *arg)
{
  uint8_t b[BT_MSG_WORDS * 2];
  struct bt_msg_s m;
  uint32_t last_sync = 0;

  (void)arg;
  for (; ; )
    {
      if (g_fd < 0)
        {
          g_fd = open(BT_DEV, O_RDWR);
          if (g_fd < 0)
            {
              sleep(1);
              continue;
            }

          pthread_mutex_lock(&g_lock);
          g_st.link = true;
          pthread_mutex_unlock(&g_lock);
        }

      ssize_t n = read(g_fd, b, sizeof(b));
      if (n >= 8)
        {
          memset(&m, 0, sizeof(m));
          m.t_ms = now_ms();
          m.nw = n / 2;
          for (int i = 0; i < m.nw; i++)
            {
              m.w[i] = b[2 * i] | b[2 * i + 1] << 8;
            }

          pthread_mutex_lock(&g_lock);
          update_state(&m);
          put_ring(&m);
          pthread_mutex_unlock(&g_lock);
          pairing_reply(&m);
        }
      else if (n < 0 && errno != EAGAIN)
        {
          usleep(200 * 1000);
        }

      call_audio_sync();
      pair_save_sync();
      log_pending();
      if (g_log != NULL && now_ms() - last_sync > 5000)
        {
          last_sync = now_ms();
          pthread_mutex_lock(&g_lock);
          if (g_log != NULL)
            {
              fclose(g_log);                     /* flushes; drive stays free */
              g_log = NULL;
            }

          pthread_mutex_unlock(&g_lock);
        }
    }

  return NULL;
}

static int bt_task(int argc, FAR char *argv[])
{
  open_log();                                    /* in this task's group */
  bt_thread(NULL);
  return 0;
}

int bt_service_start(void)
{
  int ret = 0;

  pthread_mutex_lock(&g_lock);
  if (!g_st.running)
    {
      /* An own task (not a pthread of the caller): it must outlive the
       * "bt" command that may start it, and it owns its files.
       */

      clock_gettime(CLOCK_MONOTONIC, &g_t0);
      ret = task_create("btvm", 100, 6144, bt_task, NULL);
      if (ret > 0)
        {
          g_st.running = true;
          ret = 0;
        }
      else
        {
          ret = errno;
        }
    }

  pthread_mutex_unlock(&g_lock);
  return -ret;
}

void bt_get_state(struct bt_state_s *st)
{
  pthread_mutex_lock(&g_lock);
  *st = g_st;
  pthread_mutex_unlock(&g_lock);
}

int bt_send(uint16_t op, const uint16_t *args, int nargs)
{
  uint8_t b[BT_MSG_WORDS * 2];
  struct bt_msg_s m;
  int nw = 4 + nargs;
  int fd;
  ssize_t n;

  if (nargs < 0 || nw > BT_MSG_WORDS)
    {
      return -EINVAL;
    }

  memset(&m, 0, sizeof(m));
  m.nw = nw;
  m.w[0] = nw;
  m.w[1] = 0x0201;
  m.w[2] = op;
  m.w[3] = nargs * 2;
  for (int i = 0; i < nargs; i++)
    {
      m.w[4 + i] = args[i];
    }

  for (int i = 0; i < nw; i++)
    {
      b[2 * i] = m.w[i] & 0xff;
      b[2 * i + 1] = m.w[i] >> 8;
    }

  /* Writes may come from any task: use an own descriptor. */

  fd = open(BT_DEV, O_WRONLY);
  if (fd < 0)
    {
      return -errno;
    }

  n = write(fd, b, nw * 2);
  close(fd);
  if (n < 0)
    {
      return -errno;
    }

  /* Ring only: the log FILE belongs to the service task (a stream opened
   * or used from the caller's task group crashed in stdio, 2026-12-18).
   * The service logs ring entries itself (log_pending).
   */

  pthread_mutex_lock(&g_lock);
  if (g_st.running)
    {
      m.t_ms = now_ms();
      put_ring(&m);
    }

  pthread_mutex_unlock(&g_lock);
  return 0;
}

static int cur_dev(void)
{
  int dev;

  pthread_mutex_lock(&g_lock);
  dev = g_st.dev;
  pthread_mutex_unlock(&g_lock);
  return dev;
}

int bt_power(bool on)
{
  return bt_send(on ? BTOP_POWER_ON : BTOP_POWER_OFF, NULL, 0);
}

/* Dial, as the stock navigator sends it: {0x26 words, 0x201, 0x0d, 0x44 bytes, dev, 0,
 * number[32 words]} - number copied with a 31-character limit.
 */

int bt_dial(const char *number)
{
  uint16_t a[2 + 32];
  int k = 0;

  memset(a, 0, sizeof(a));
  a[0] = cur_dev();
  a[1] = 0;
  for (const char *s = number; *s && k < 31; s++)
    {
      if ((*s >= '0' && *s <= '9') || *s == '+' || *s == '*' || *s == '#')
        {
          a[2 + k++] = (uint8_t)*s;
        }
    }

  if (k == 0)
    {
      return -EINVAL;
    }

  pthread_mutex_lock(&g_lock);
  strlcpy(g_st.number, number, sizeof(g_st.number));
  g_st.call = 2;
  pthread_mutex_unlock(&g_lock);
  return bt_send(BTOP_DIAL, a, 34);
}

int bt_answer(void)
{
  uint16_t a[1] = { (uint16_t)cur_dev() };
  int ret;

  ret = bt_send(BTOP_CALL_ANSWER, a, 1);       /* navigator: same bytes */

  if (ret == 0)
    {
      pthread_mutex_lock(&g_lock);
      g_st.call = 3;
      pthread_mutex_unlock(&g_lock);
    }

  return ret;
}

int bt_reject(void)
{
  uint16_t a[1] = { (uint16_t)cur_dev() };
  int ret = bt_send(BTOP_CALL_REJECT, a, 1);

  if (ret == 0)
    {
      pthread_mutex_lock(&g_lock);
      g_st.call = 0;
      pthread_mutex_unlock(&g_lock);
    }

  return ret;
}

int bt_end(void)
{
  uint16_t a[1] = { (uint16_t)cur_dev() };
  int ret;

  /* Hang-up (0x0e) does nothing while it rings (live): reject instead. */

  pthread_mutex_lock(&g_lock);
  ret = g_st.call == 1;
  pthread_mutex_unlock(&g_lock);
  if (ret)
    {
      return bt_reject();
    }

  ret = bt_send(BTOP_CALL_END, a, 1);

  if (ret == 0)
    {
      pthread_mutex_lock(&g_lock);
      g_st.call = 0;
      pthread_mutex_unlock(&g_lock);
    }

  return ret;
}

int bt_mute(bool mute)
{
  return mic_set(mute);
}

bool bt_connected(const struct bt_state_s *st)
{
  /* Any profile up (0x203 state 0 sets its bits, 2/3 clear them), or a
   * recent phone status event (0x220..0x222 only come over a live HFP link).
   */

  return st->conn_profiles != 0 ||
         (st->phone_ms != 0 && now_ms() - st->phone_ms < 90000);
}

int bt_volume(int level)
{
  uint16_t a[2] = { 1, (uint16_t)(level < 0 ? 0 : level > 15 ? 15 : level) };
  return bt_send(BTOP_VOLUME, a, 2);
}

int bt_spp_connect(int dev)
{
  uint16_t a[2] = { (uint16_t)(dev > 0 ? dev : 1), BTPROF_SPP };
  return bt_send(BTOP_CONN_PROF, a, 2);
}

int bt_spp_disconnect(int dev)
{
  uint16_t a[2] = { (uint16_t)(dev > 0 ? dev : 1), BTPROF_SPP };
  return bt_send(BTOP_DISC_PROF, a, 2);
}
