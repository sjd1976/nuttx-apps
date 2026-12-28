/****************************************************************************
 * apps/examples/nuvigps/gps_sirf.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS service for the nuvi 350: a SiRFstarIII receiver behind /dev/gps0
 * that computes the position itself.  Speaks SiRF binary (public protocol
 * reference): a0 a2, length, payload, 15-bit sum, b0 b3.  Used messages:
 *   4   tracker: azimuth, elevation, signal per channel
 *   2   solution: satellites in the fix (sent once per second)
 *   41  geodetic solution: position, time, speed, error estimates
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "gps_serial.h"

#define MAXPL          1023

static uint8_t g_msg[MAXPL + 8];
static int g_len;

static uint32_t be(FAR const uint8_t *p, int n)
{
  uint32_t v = 0;

  while (n-- > 0)
    {
      v = v << 8 | *p++;
    }

  return v;
}

static int32_t sbe(FAR const uint8_t *p, int n)
{
  return (int32_t)(be(p, n) << (32 - 8 * n)) >> (32 - 8 * n);
}

static void sirf_send(int fd, FAR const uint8_t *pl, int len)
{
  uint8_t b[32] =
  {
    0xa0, 0xa2, len >> 8, len & 0xff
  };

  unsigned int sum = 0;

  for (int i = 0; i < len; i++)
    {
      b[4 + i] = pl[i];
      sum += pl[i];
    }

  sum &= 0x7fff;
  b[4 + len] = sum >> 8;
  b[5 + len] = sum;
  b[6 + len] = 0xb0;
  b[7 + len] = 0xb3;
  write(fd, b, len + 8);
}

/* Message 166: send message id once per second */

static void sirf_enable(int fd, uint8_t id)
{
  const uint8_t pl[8] =
  {
    0xa6, 0, id, 1
  };

  sirf_send(fd, pl, sizeof(pl));
}

static void on_tracker(FAR const uint8_t *p, int len)
{
  FAR struct gnav *n = &g_gps_work;
  int ch = p[7];

  n->epochs++;
  for (int i = 1; i < GNAV_NSAT; i++)
    {
      n->sat[i].ch = 0;
      n->sat[i].tracked = 0;
      n->sat[i].cn0 = 0;
    }

  for (int c = 0; c < ch && 8 + 15 * (c + 1) <= len; c++)
    {
      FAR const uint8_t *q = p + 8 + 15 * c;
      int state = be(q + 3, 2);
      int sum = 0;

      if (q[0] < 1 || q[0] >= GNAV_NSAT)
        {
          continue;
        }

      for (int i = 0; i < 10; i++)
        {
          sum += q[5 + i];
        }

      FAR struct gnav_sat *s = &n->sat[q[0]];

      s->ch = c + 1;
      s->cn0 = sum / 10;
      s->seen_epoch = n->epochs;
      s->tracked = s->cn0 > 0 && (state & 0x01) != 0;
      s->az = q[1] * 1.5f;
      s->el = q[2] * 0.5f;
      s->el_valid = s->az != 0 || s->el != 0;
    }
}

static void on_solution(FAR const uint8_t *p)
{
  for (int i = 1; i < GNAV_NSAT; i++)
    {
      g_gps_work.sat[i].used = 0;
    }

  if ((p[19] & 7) == 0)
    {
      return;                                    /* no solution */
    }

  for (int i = 0; i < 12; i++)
    {
      if (i < p[28] && p[29 + i] < GNAV_NSAT)
        {
          g_gps_work.sat[p[29 + i]].used = 1;
        }
    }
}

static void on_geodetic(FAR const uint8_t *p)
{
  FAR struct gnav *n = &g_gps_work;
  FAR struct gnav_fix *f = &n->fix;
  int mode = p[4] & 7;                           /* 3..6: 2D or better */
  int week = be(p + 5, 2);

  while (week < WEEK_MIN)
    {
      week += 1024;
    }

  f->valid = be(p + 1, 2) == 0 && (mode == 4 || mode == 6);
  f->nsv = p[88];
  f->hdop = p[89] / 5.0f;
  f->tow = be(p + 7, 4) / 1000.0;
  f->week = week;

  /* The receiver reports a guessed time until it has seen satellites */

  if (be(p + 1, 2) == 0)
    {
      n->week = week;
      n->tow = f->tow;
    }

  if (!f->valid)
    {
      return;
    }

  f->lat = sbe(p + 23, 4) * 1e-7;
  f->lon = sbe(p + 27, 4) * 1e-7;
  f->alt = sbe(p + 31, 4) * 0.01;
  gnav_lla2ecef(f->lat, f->lon, f->alt, f->ecef);
  f->speed = be(p + 40, 2) * 0.01;
  f->heading = be(p + 42, 2) * 0.01;
  f->rms = 0;
  f->pdop = 0;
  f->vdop = 0;
  n->last_good = *f;
  if (n->fixes++ == 0)
    {
      n->first_fix_epoch = n->epochs;
    }
}

static void on_message(FAR const uint8_t *p, int len)
{
  g_gps_work.packets++;
  if (p[0] == 4 && len >= 8)
    {
      on_tracker(p, len);
    }
  else if (p[0] == 2 && len >= 41)
    {
      on_solution(p);
    }
  else if (p[0] == 41 && len >= 91)
    {
      on_geodetic(p);
    }
  else
    {
      return;
    }

  gps_publish();
}

static void sirf_byte(uint8_t c)
{
  int pl;
  unsigned int sum = 0;

  g_msg[g_len++] = c;
  if ((g_len == 1 && c != 0xa0) || (g_len == 2 && c != 0xa2))
    {
      g_len = c == 0xa0;
      g_msg[0] = c;
      return;
    }

  if (g_len < 4)
    {
      return;
    }

  pl = be(g_msg + 2, 2);
  if (pl == 0 || pl > MAXPL)
    {
      g_len = 0;
      return;
    }

  if (g_len < pl + 8)
    {
      return;
    }

  g_len = 0;
  for (int i = 0; i < pl; i++)
    {
      sum += g_msg[4 + i];
    }

  if ((sum & 0x7fff) == be(g_msg + 4 + pl, 2) && g_msg[pl + 6] == 0xb0)
    {
      on_message(g_msg + 4, pl);
    }
  else
    {
      g_gps_work.badck++;
    }
}

int gps_receiver(void)
{
  static const int bauds[] =
  {
    57600, 38400, 4800, 9600, 19200, 115200
  };

  uint8_t buf[256];
  int fd = open("/dev/gps0", O_RDWR);
  int b = 0;
  uint32_t t;
  uint32_t last = 0;

  if (fd < 0)
    {
      syslog(LOG_ERR, "gps: open /dev/gps0: %d\n", errno);
      return GPS_PHASE_ERROR;
    }

  gnav_init(&g_gps_work);
  g_len = 0;
  ioctl(fd, GPSIOC_BAUD, bauds[0]);
  t = gps_ms();
  while (g_gps_run)
    {
      int n = read(fd, buf, sizeof(buf));
      uint32_t good = g_gps_work.packets;

      for (int i = 0; i < n; i++)
        {
          sirf_byte(buf[i]);
        }

      if (g_gps_work.packets != good)
        {
          if (g_gps_phase != GPS_PHASE_RUN)
            {
              syslog(LOG_INFO, "gps: receiver at %d baud\n", bauds[b]);
              g_gps_phase = GPS_PHASE_RUN;
              sirf_enable(fd, 4);
              sirf_enable(fd, 2);
              sirf_enable(fd, 41);
            }

          t = gps_ms();
        }
      else if (gps_ms() - t > (g_gps_phase == GPS_PHASE_RUN ? 10000 : 3000))
        {
          /* Silence: try the next speed */

          b = (b + 1) % (sizeof(bauds) / sizeof(bauds[0]));
          ioctl(fd, GPSIOC_BAUD, bauds[b]);
          g_gps_phase = GPS_PHASE_BOOT;
          g_len = 0;
          t = gps_ms();
        }

      if (g_gps_phase == GPS_PHASE_RUN && gps_ms() - last > 60000)
        {
          last = gps_ms();
          sirf_enable(fd, 41);                   /* in case it was missed */
        }
    }

  close(fd);
  return GPS_PHASE_OFF;
}
