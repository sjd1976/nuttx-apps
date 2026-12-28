/****************************************************************************
 * apps/examples/nuvitools/chgtest_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * chgtest [SECONDS]: nuvi 200 only.  Prints battery voltage, thermistor,
 * second temperature sensor and the charger status pin once per second,
 * pulls GPIO3.9 low (charger on? no effect seen) for SECONDS (default 0, at most
 * 30) and off again.  Off at once when the thermistor leaves 5..40 C, a
 * temperature rises by 3 C, the voltage rises by 200 mV, or the readings
 * stop.  (Sensor 2 always reads 68 C here, under the stock software too.)
 ****************************************************************************/

#include <nuttx/config.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define G3_SET  (*(volatile uint32_t *)0xfffbb4f0)
#define G3_CLR  (*(volatile uint32_t *)0xfffbb4b0)
#define G4_IN   (*(volatile uint32_t *)0xfffbbc2c)
#define G3_PIN  (*(volatile uint32_t *)0xfffbb42c)
#define CHG_OFF (1u << 9)
#define BEFORE  10
#define AFTER   10

static uint32_t ms(void)
{
  struct timespec t;

  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int put(uint8_t *o, int n, uint8_t c)
{
  o[n++] = c;
  if (c == 0x10) o[n++] = c;
  return n;
}

static void send_pkt(int fd, uint8_t id, const uint8_t *d, int len)
{
  uint8_t o[64];
  uint8_t sum = id + len;
  int n = 0;

  o[n++] = 0x10;
  o[n++] = id;
  n = put(o, n, len);
  for (int i = 0; i < len; i++)
    {
      n = put(o, n, d[i]);
      sum += d[i];
    }

  n = put(o, n, -sum);
  o[n++] = 0x10;
  o[n++] = 0x03;
  write(fd, o, n);
}

/* Thermistor, 0.1 C (standard NTC Beta=3435 K, 1:1 divider on 2.5 V) */

static int therm(int mv)
{
  float t;

  if (mv <= 0 || mv >= 2500)
    {
      return -999;
    }

  t = 1.0f / (1.0f / 298.15f + logf((2500.0f - mv) / mv) / 3435.0f) - 273.15f;
  return (int)(t * 10.0f);
}

int main(int argc, char *argv[])
{
  static uint8_t f[600];
  static uint8_t b[256];
  int pulse = argc > 1 ? atoi(argv[1]) : 0;
  int fd = open("/dev/gps0", O_RDWR);
  int val[4] = { 0, 0, 0, 0 };                   /* mV or 0.1 C */
  uint32_t seen[4] = { 0, 0, 0, 0 };
  int base[4];
  int lo = 0;
  int hi = 0;
  int n = -1;
  int step = 0;
  bool esc = false;
  bool on = false;
  bool done = false;
  uint32_t t0 = ms();
  uint32_t ask = 1500;
  uint32_t line = 4000;
  uint32_t t;
  uint32_t t_on = 0;

  if (fd < 0) { printf("no /dev/gps0\n"); return 1; }
  if (pulse < 0) pulse = 0;
  if (pulse > 30) pulse = 30;
  while ((t = ms() - t0) < (uint32_t)(4 + BEFORE + pulse + AFTER) * 1000)
    {
      const char *why = NULL;
      int k;

      if (t >= ask)
        {
          static const uint8_t chan[3] = { 0, 1, 3 };
          uint8_t q[10] = { 1, 0, 0, 0, 0, 0, 1, 0, 0, 0 };

          ask = t + 330;
          if (step == 0)
            {
              q[4] = 1011 & 0xff;
              q[5] = 1011 >> 8;
              send_pkt(fd, 123, q, 7);
            }
          else if (hi <= lo)
            {
              q[0] = 615 & 0xff;
              q[1] = 615 >> 8;
              send_pkt(fd, 10, q, 2);
            }
          else
            {
              q[0] = 4;
              q[4] = 1012 & 0xff;
              q[5] = 1012 >> 8;
              q[6] = 0;
              q[8] = chan[step % 3];
              send_pkt(fd, 123, q, 10);
            }

          step++;
        }

      k = read(fd, b, sizeof(b));
      for (int i = 0; i < k; i++)
        {
          uint8_t c = b[i];

          if (!esc && c == 0x10) { esc = true; continue; }
          if (esc && c == 0x03)
            {
              uint8_t s = 0;

              for (int j = 0; j < n; j++) s += f[j];
              if (n >= 9 && s == 0 && f[1] == n - 3 && f[0] == 123)
                {
                  uint8_t ack[2] = { 123, 0 };
                  int id = f[6] | f[7] << 8;
                  int v = (int16_t)(f[8] | f[9] << 8);
                  int w = (int16_t)(f[10] | f[11] << 8);

                  send_pkt(fd, 6, ack, 2);
                  if (id == 1180) { lo = v; hi = w; }
                  if (id == 1013 && hi > lo && w >= 0 && w < 4)
                    {
                      int mv = (v - lo) * 2500 / (hi - lo);

                      val[w] = w == 0 ? therm(mv) : w == 1 ? mv - 595 :
                               mv * 1936 / 806;
                      seen[w] = t;
                    }
                }

              n = -1;
              esc = false;
              continue;
            }

          if (esc && c != 0x10) n = 0;
          esc = false;
          if (n >= 0 && n < (int)sizeof(f)) f[n++] = c;
        }

      /* Limits, checked on every pass */

      for (int i = 0; i < 4; i++)
        {
          if (i == 2) continue;
          if (seen[i] == 0 || t - seen[i] > 4000) why = "no readings";
          else if (i == 0 && (val[i] < 50 || val[i] > 400)) why = "temperature";
          else if (on && i < 2 && val[i] > base[i] + 30) why = "warming up";
          else if (on && i == 3 && val[i] > base[i] + 200) why = "voltage";
        }

      if (!on && !done && pulse > 0 && t >= (4 + BEFORE) * 1000)
        {
          done = true;
          if (why != NULL) printf("charger NOT switched on: %s\n", why);
          else
            {
              for (int i = 0; i < 4; i++) base[i] = val[i];
              G3_CLR = CHG_OFF;
              on = true;
              t_on = t;
              printf("charger ON\n");
            }
        }
      else if (on && (why != NULL || t - t_on >= (uint32_t)pulse * 1000))
        {
          G3_SET = CHG_OFF;
          on = false;
          printf("charger OFF after %lu ms (%s)\n",
                 (unsigned long)(t - t_on), why ? why : "time");
        }

      if (t >= line)
        {
          line = t + 2000;
          printf("%2lu.%lu s  %d mV  thermistor %d  sensor2 %d (0.1 C)  status %d"
                 "  pin %d  charger %s\n", (unsigned long)t / 1000,
                 (unsigned long)t / 100 % 10, val[3], val[0],
                 val[1], (int)(G4_IN >> 14 & 1),
                 (int)(G3_PIN >> 9 & 1), on ? "ON" : "off");
        }

      usleep(5000);
    }

  G3_SET = CHG_OFF;
  close(fd);
  return 0;
}
