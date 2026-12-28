/****************************************************************************
 * apps/examples/nuvitools/recv_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * recv FILE LENGTH CRC32: store LENGTH raw bytes from the console in FILE
 * (sender: tools/nuvi350/send.py).  The data goes to FILE.part first; an
 * existing FILE is only replaced after the checksum was right.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <nuttx/crc32.h>

#define BUFSIZE 65536

static uint32_t ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Fill the buffer; gives up after 5 s without data */

static int get(FAR uint8_t *buf, int want)
{
  uint32_t t = ms();
  int got = 0;

  while (got < want)
    {
      int n = read(0, buf + got, want - got);

      if (n > 0)
        {
          got += n;
          t = ms();
        }
      else if (ms() - t > 5000)
        {
          return -1;
        }
      else
        {
          usleep(1000);
        }
    }

  return got;
}

int main(int argc, FAR char *argv[])
{
  char part[256];
  FAR uint8_t *buf;
  FAR const char *err = NULL;
  uint32_t len;
  uint32_t want;
  uint32_t crc = 0xffffffff;
  uint32_t t;
  int flags;
  int fd;

  if (argc != 4)
    {
      printf("usage: recv FILE LENGTH CRC32\n");
      return 1;
    }

  len = strtoul(argv[2], NULL, 0);
  want = strtoul(argv[3], NULL, 16);
  snprintf(part, sizeof(part), "%s.part", argv[1]);
  buf = malloc(BUFSIZE);
  fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (buf == NULL || fd < 0)
    {
      printf("recv: FAILED: cannot open %s: %d\n", part, errno);
      free(buf);
      return 1;
    }

  flags = fcntl(0, F_GETFL);
  fcntl(0, F_SETFL, flags | O_NONBLOCK);
  printf("recv: READY\n");
  fflush(stdout);
  t = ms();
  for (uint32_t done = 0; done < len && err == NULL; )
    {
      int n = len - done < BUFSIZE ? len - done : BUFSIZE;

      if (get(buf, n) < 0)
        {
          err = "no more data";
        }
      else if (write(fd, buf, n) != n)
        {
          err = "write error";
        }

      crc = crc32part(buf, n, crc);
      done += n;
    }

  fcntl(0, F_SETFL, flags);
  if (close(fd) < 0 && err == NULL)
    {
      err = "write error";
    }

  if (err == NULL && ~crc != want)
    {
      err = "wrong checksum";
    }

  /* Read it back from the card */

  if (err == NULL)
    {
      int n;

      crc = 0xffffffff;
      fd = open(part, O_RDONLY);
      while ((n = read(fd, buf, BUFSIZE)) > 0)
        {
          crc = crc32part(buf, n, crc);
        }

      close(fd);
      if (~crc != want)
        {
          err = "reads back wrong";
        }
    }

  free(buf);
  if (err != NULL)
    {
      unlink(part);
      printf("recv: FAILED: %s\n", err);
      return 1;
    }

  unlink(argv[1]);
  if (rename(part, argv[1]) < 0)
    {
      printf("recv: FAILED: rename: %d, data is in %s\n", errno, part);
      return 1;
    }

  t = ms() - t;
  printf("recv: OK %lu bytes, %lu KB/s\n", (unsigned long)len,
         (unsigned long)(len / (t > 0 ? t : 1)));
  return 0;
}
