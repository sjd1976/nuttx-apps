/****************************************************************************
 * apps/examples/nuvitools/gpsraw_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * gpsraw SECONDS [-x ID] [SECOND:ID:HEX]...
 * Packets from the receiver of the nuvi 200 (Garmin serial framing: 10, id,
 * length, data, checksum, 10 03; 10 doubled).  Prints ids and lengths only:
 * the data can hold a position.  -x prints the data of one id (not of 153, the position).  The other
 * arguments are packets to send.
 ****************************************************************************/

#include <nuttx/config.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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
  uint8_t o[180];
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

/* ID:HEX, ids above 255 go into a packet 123: length (4), id (2), data */

static void send_arg(int fd, const char *p)
{
  uint8_t d[70];
  int id = strtol(p, (char **)&p, 10);
  int len = 0;

  if (*p == ':') p++;
  while (len < 64 && p[0] && p[1])
    {
      char h[3] = { p[0], p[1], 0 };

      d[6 + len++] = strtol(h, NULL, 16);
      p += 2;
    }

  printf("sent id %d len %d\n", id, len);
  if (id > 255)
    {
      d[0] = len;
      d[1] = d[2] = d[3] = 0;
      d[4] = id & 0xff;
      d[5] = id >> 8;
      send_pkt(fd, 123, d, len + 6);
    }
  else
    {
      send_pkt(fd, id, d + 6, len);
    }
}

int main(int argc, char *argv[])
{
  static uint8_t f[600];
  static uint8_t b[256];
  int secs = argc > 1 ? atoi(argv[1]) : 5;
  int show = -1;
  int fd = open("/dev/gps0", O_RDWR);
  uint32_t t0 = ms();
  uint32_t t;
  int sent = 2;
  int n = -1;
  bool esc = false;
  uint32_t total = 0;
  uint32_t bad = 0;

  if (fd < 0) { printf("no /dev/gps0\n"); return 1; }
  if (argc > 3 && strcmp(argv[2], "-x") == 0) { show = atoi(argv[3]); sent = 4; }
  while ((t = ms() - t0) < (uint32_t)secs * 1000)
    {
      int k;

      while (sent < argc)
        {
          char *e;

          if (t < strtoul(argv[sent], &e, 10) * 1000 || *e != ':') break;
          send_arg(fd, e + 1);
          sent++;
        }

      k = read(fd, b, sizeof(b));
      for (int i = 0; i < k; i++)
        {
          uint8_t c = b[i];

          total++;
          if (!esc && c == 0x10) { esc = true; continue; }
          if (esc && c == 0x03)
            {
              uint8_t s = 0;

              for (int j = 0; j < n; j++) s += f[j];
              if (n < 3 || s != 0 || f[1] != n - 3) bad++;
              else
                {
                  int id = f[0];
                  int len = f[1];
                  const uint8_t *p = f + 2;

                  if (id == 123 && len >= 6)
                    {
                      uint8_t ack[2] = { 123, 0 };

                      id = p[4] | p[5] << 8;
                      len -= 6;
                      p += 6;
                      send_pkt(fd, 6, ack, 2);
                    }

                  printf("%lu.%03lu id %d len %d", (unsigned long)t / 1000,
                         (unsigned long)t % 1000, id, len);
                  for (int j = 0; id == show && id != 153 && j < len; j++)
                    printf(" %02x", p[j]);
                  printf("\n");
                }

              n = -1;
              esc = false;
              continue;
            }

          if (esc && c != 0x10) n = 0;             /* start of a packet */
          esc = false;
          if (n >= 0 && n < (int)sizeof(f)) f[n++] = c;
        }
    }

  close(fd);
  printf("%lu bytes, %lu bad\n", (unsigned long)total, (unsigned long)bad);
  return 0;
}
