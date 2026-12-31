/****************************************************************************
 * apps/examples/nuvigps/gps_garmin.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS service for the nuvi 200: an ST receiver with Garmin software behind
 * /dev/gps0 that computes the position itself.  Garmin serial packets:
 * 10, id, length, data, checksum, 10 03, with every 10 in between doubled.
 * Ids above 255 travel in a packet 123: length (4), id (2), data.  Used:
 *   153   once per second: position, speed, time, error estimates
 *   154   one per satellite, the last one has number 255
 *   47    to the receiver: start (0 = normal)
 *   1011..1013, 1180   battery voltage and temperature, by the receiver's ADC
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "gps_serial.h"

#define DLE            0x10
#define ETX            0x03
#define ID_ACK         6
#define ID_COMMAND     10
#define ID_START       47
#define ID_LONG        123
#define ID_PVT         153
#define ID_SAT         154
#define ID_ADC_ON      1011
#define ID_ADC_ASK     1012
#define ID_ADC_VALUE   1013
#define ID_ADC_CAL     1180
#define CMD_ADC_CAL    615
#define ADC_BATTERY    3
#define ADC_THERMISTOR 0
#define TEMP_TRIES     3                         /* measuring only */
#define BAT_SECS       10
#define MEASURE_MS     30000                     /* give up */

static uint8_t g_msg[3 + 255];                   /* id, length, data, sum */
static int g_len;                                /* -1: between packets */
static bool g_esc;
static int g_fd;
static int g_cal_lo;
static int g_temp_tries;                         /* before the battery */
static int g_cal_hi;

static int le16(FAR const uint8_t *p)
{
  return (int16_t)(p[0] | p[1] << 8);
}

static float lef(FAR const uint8_t *p)
{
  float v;

  memcpy(&v, p, sizeof(v));
  return v;
}

static double led(FAR const uint8_t *p)
{
  double v;

  memcpy(&v, p, sizeof(v));
  return v;
}

static int put(FAR uint8_t *b, int n, uint8_t c)
{
  b[n++] = c;
  if (c == DLE)
    {
      b[n++] = c;
    }

  return n;
}

static void send_raw(uint8_t id, FAR const uint8_t *d, int len)
{
  uint8_t b[64];
  uint8_t sum = id + len;
  int n = 0;

  b[n++] = DLE;
  b[n++] = id;
  n = put(b, n, len);
  for (int i = 0; i < len; i++)
    {
      n = put(b, n, d[i]);
      sum += d[i];
    }

  n = put(b, n, -sum);
  b[n++] = DLE;
  b[n++] = ETX;
  write(g_fd, b, n);
}

static void send_msg(int id, FAR const uint8_t *d, int len)
{
  uint8_t b[16] =
  {
    len, 0, 0, 0, id & 0xff, id >> 8
  };

  if (id < 256)
    {
      send_raw(id, d, len);
    }
  else
    {
      memcpy(b + 6, d, len);
      send_raw(ID_LONG, b, len + 6);
    }
}

/* One request per second: the receiver takes them one at a time */

static void next_request(uint32_t n)
{
  static const uint8_t on[1] =
  {
    1
  };

  static const uint8_t mode[1] =
  {
    0
  };

  static const uint8_t cal[2] =
  {
    CMD_ADC_CAL & 0xff, CMD_ADC_CAL >> 8
  };

  uint8_t ask[4] =
  {
    0, 0, ADC_BATTERY, 0
  };

  if (n == 1)
    {
      send_msg(ID_START, mode, sizeof(mode));
    }
  else if (n == 2)
    {
      send_msg(ID_ADC_ON, on, sizeof(on));
    }
  else if (g_cal_hi == g_cal_lo)
    {
      send_msg(ID_COMMAND, cal, sizeof(cal));
    }
  else if (g_gps_measure || n % BAT_SECS == 4 || n % BAT_SECS == 9)
    {
      if (g_gps_measure ? g_temp_tries > 0 : n % BAT_SECS == 9)
        {
          ask[2] = ADC_THERMISTOR;
          g_temp_tries--;
        }

      send_msg(ID_ADC_ASK, ask, sizeof(ask));
    }
}

static void tell_power(FAR const char *what, int value)
{
  char s[16];
  int fd = open("/dev/power", O_WRONLY);
  int n;

  if (fd >= 0)
    {
      n = snprintf(s, sizeof(s), "%s %d", what, value);
      write(fd, s, n);
      close(fd);
    }
}

/* Thermistor on the upper side of a divider.  Fitted, not measured parts:
 * 2.8 V supply, lower resistor 0.793 times the 25 C value, B = 3195; within
 * 0.3 C of the stock software's reading from -2 to 60 C.
 */

static void on_thermistor(int raw)
{
  float mv;
  float t;

  if (g_cal_hi <= g_cal_lo)
    {
      return;
    }

  mv = (raw - g_cal_lo) * 2500.0f / (g_cal_hi - g_cal_lo);
  if (mv > 200 && mv < 2400)                     /* else open or shorted */
    {
      t = 1 / (1 / 298.15f + logf((2800 - mv) / mv * 0.793f) / 3195);
      tell_power("temp", lrintf(t - 273.15f));
      g_temp_tries = 0;
    }
}

/* The calibration is the reading at 0 and at 2.5 V; divider 11.3k : 8.06k */

static void on_battery(int raw)
{
  if (g_cal_hi <= g_cal_lo)
    {
      return;
    }

  tell_power("bat", (raw - g_cal_lo) * 2500 / (g_cal_hi - g_cal_lo) *
                    1936 / 806);
  if (g_gps_measure)
    {
      g_gps_run = 0;                             /* that was all */
    }
}

static void on_sat(FAR const uint8_t *p)
{
  FAR struct gnav *n = &g_gps_work;
  FAR struct gnav_sat *s;
  float snr = lef(p + 12);

  if (p[0] >= GNAV_NSAT - 1)
    {
      return;                                    /* SBAS or end of the list */
    }

  s = &n->sat[p[0] + 1];
  s->ch = 1;
  s->cn0 = snr > 0 && snr < 99 ? lrintf(snr) : 0;
  s->tracked = s->cn0 > 0;
  s->used = s->tracked && n->fix.valid && p[10] != 0;
  s->seen_epoch = n->epochs;
  s->el = le16(p + 4);
  s->az = le16(p + 6);
  s->el_valid = le16(p + 4) >= 0 && (s->az != 0 || s->el != 0);
}

static void on_pvt(FAR const uint8_t *p)
{
  FAR struct gnav *n = &g_gps_work;
  FAR struct gnav_fix *f = &n->fix;
  int mode = le16(p + 2);                        /* 3, 5: 2D, 4, 6: 3D */
  int week = le16(p + 108);
  float ve = lef(p + 44);
  float vn = lef(p + 48);

  n->epochs++;
  f->nsv = 0;
  for (int i = 1; i < GNAV_NSAT; i++)
    {
      if (n->sat[i].seen_epoch + 3 < n->epochs)
        {
          n->sat[i].ch = 0;
          n->sat[i].tracked = 0;
          n->sat[i].used = 0;
          n->sat[i].cn0 = 0;
        }

      f->nsv += n->sat[i].used;
    }

  while (week < WEEK_MIN)
    {
      week += 1024;
    }

  f->valid = mode == 4 || mode == 6;
  f->pdop = lef(p + 80);
  f->hdop = lef(p + 84);
  f->vdop = lef(p + 88);
  f->tow = led(p + 28);
  f->week = week;
  if (mode >= 3)
    {
      n->week = week;
      n->tow = f->tow;
    }

  if (!f->valid)
    {
      return;
    }

  f->lat = led(p + 12) * (180.0 / M_PI);
  f->lon = led(p + 20) * (180.0 / M_PI);
  f->alt = lef(p + 56);
  gnav_lla2ecef(f->lat, f->lon, f->alt, f->ecef);
  f->speed = sqrtf(ve * ve + vn * vn);
  f->heading = atan2f(ve, vn) * (180.0 / M_PI);
  if (f->heading < 0)
    {
      f->heading += 360;
    }

  f->rms = 0;
  n->last_good = *f;
  if (n->fixes++ == 0)
    {
      n->first_fix_epoch = n->epochs;
    }
}

static void on_message(int id, FAR const uint8_t *p, int len)
{
  g_gps_work.packets++;
  if (id == ID_LONG && len >= 6)
    {
      static const uint8_t ack[2] =
      {
        ID_LONG, 0
      };

      send_raw(ID_ACK, ack, sizeof(ack));
      id = p[4] | p[5] << 8;
      p += 6;
      len -= 6;
    }

  if (id == ID_PVT && len == 136)
    {
      on_pvt(p);
      if (!g_gps_measure)
        {
          gps_publish();
        }

      next_request(g_gps_work.epochs);
    }
  else if (id == ID_SAT && len == 20)
    {
      on_sat(p);
    }
  else if (id == ID_ADC_CAL && len == 4)
    {
      g_cal_lo = le16(p);
      g_cal_hi = le16(p + 2);
    }
  else if (id == ID_ADC_VALUE && len == 4 && le16(p + 2) == ADC_BATTERY)
    {
      on_battery(le16(p));
    }
  else if (id == ID_ADC_VALUE && len == 4 &&
           le16(p + 2) == ADC_THERMISTOR)
    {
      on_thermistor(le16(p));
    }
}

static void on_byte(uint8_t c)
{
  uint8_t sum = 0;

  if (!g_esc && c == DLE)
    {
      g_esc = true;
      return;
    }

  if (g_esc && c == ETX)
    {
      g_esc = false;
      for (int i = 0; i < g_len; i++)
        {
          sum += g_msg[i];
        }

      if (g_len >= 3 && sum == 0 && g_msg[1] == g_len - 3)
        {
          on_message(g_msg[0], g_msg + 2, g_msg[1]);
        }
      else if (g_len >= 0)
        {
          g_gps_work.badck++;
        }

      g_len = -1;
      return;
    }

  if (g_esc && c != DLE)
    {
      g_len = 0;                                 /* start of a packet */
    }

  g_esc = false;
  if (g_len >= 0 && g_len < (int)sizeof(g_msg))
    {
      g_msg[g_len++] = c;
    }
}

int gps_receiver(void)
{
  uint8_t buf[256];
  uint32_t t;
  uint32_t t0 = gps_ms();

  g_fd = open("/dev/gps0", O_RDWR);              /* resets the receiver */
  if (g_fd < 0)
    {
      syslog(LOG_ERR, "gps: open /dev/gps0: %d\n", errno);
      return GPS_PHASE_ERROR;
    }

  gnav_init(&g_gps_work);
  g_len = -1;
  g_esc = false;
  g_cal_lo = 0;
  g_temp_tries = TEMP_TRIES;
  g_cal_hi = 0;
  t = gps_ms();
  while (g_gps_run && (!g_gps_measure || gps_ms() - t0 < MEASURE_MS))
    {
      int n = read(g_fd, buf, sizeof(buf));
      uint32_t good = g_gps_work.packets;

      for (int i = 0; i < n; i++)
        {
          on_byte(buf[i]);
        }

      if (g_gps_work.packets != good)
        {
          g_gps_phase = GPS_PHASE_RUN;
          t = gps_ms();
        }
      else if (gps_ms() - t > 10000)
        {
          syslog(LOG_WARNING, "gps: receiver silent, resetting it\n");
          close(g_fd);
          g_fd = open("/dev/gps0", O_RDWR);
          if (g_fd < 0)
            {
              return GPS_PHASE_ERROR;
            }

          g_gps_phase = GPS_PHASE_BOOT;
          g_gps_work.epochs = 0;                 /* send the start again */
          g_len = -1;
          g_esc = false;
          t = gps_ms();
        }
    }

  close(g_fd);
  return GPS_PHASE_OFF;
}
