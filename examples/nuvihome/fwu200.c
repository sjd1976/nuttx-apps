/****************************************************************************
 * apps/examples/nuvihome/fwu200.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Console helper for nuvi 200 in-OS Slot A updates (/dev/fwupdate):
 *   home fwu status
 *   home fwu check [ram|PATH]
 *   home fwu install [ram|PATH]
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <arch/board/board.h>

#include "fwu200.h"

static void print_status(void)
{
  char buf[160];
  int fd = open("/dev/fwupdate", O_RDONLY);
  ssize_t n;

  if (fd < 0)
    {
      printf("fwu: open /dev/fwupdate failed: %d\n", -errno);
      return;
    }

  n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n > 0)
    {
      buf[n] = '\0';
      printf("%s", buf);
    }
}

static int load_file(int fd, const char *path)
{
  const size_t chunk = 16384;
  uint8_t *buf;
  int in;
  ssize_t n;
  int ret = 0;

  if (ioctl(fd, FWU200IOC_RESET, 0) < 0)
    {
      return -errno;
    }

  in = open(path, O_RDONLY);
  if (in < 0)
    {
      return -errno;
    }

  buf = malloc(chunk);
  if (buf == NULL)
    {
      close(in);
      return -ENOMEM;
    }

  while ((n = read(in, buf, chunk)) > 0)
    {
      ssize_t w = write(fd, buf, (size_t)n);
      if (w != n)
        {
          ret = (w < 0) ? -errno : -EIO;
          break;
        }
    }

  if (n < 0)
    {
      ret = -errno;
    }

  free(buf);
  close(in);
  return ret;
}

int fwu200_cli(int argc, char *argv[])
{
  const char *cmd = (argc > 2) ? argv[2] : "status";
  const char *src = (argc > 3) ? argv[3] : "ram";
  int fd;
  int ret;

  if (strcmp(cmd, "status") == 0)
    {
      print_status();
      return 0;
    }

  if (strcmp(cmd, "check") != 0 && strcmp(cmd, "install") != 0)
    {
      printf("usage: home fwu status | check [ram|PATH] | install [ram|PATH]\n");
      return 1;
    }

  fd = open("/dev/fwupdate", O_RDWR);
  if (fd < 0)
    {
      printf("fwu: open /dev/fwupdate failed: %d\n", -errno);
      return 1;
    }

  if (strcmp(src, "ram") == 0)
    {
      ret = ioctl(fd, FWU200IOC_LOADRAM, 0);
      if (ret < 0)
        {
          ret = -errno;
          close(fd);
          printf("fwu: loadram failed: %d\n", ret);
          print_status();
          return 1;
        }
    }
  else
    {
      ret = load_file(fd, src);
      if (ret < 0)
        {
          close(fd);
          printf("fwu: load %s failed: %d\n", src, ret);
          return 1;
        }

      ret = ioctl(fd, FWU200IOC_CHECK, 0);
      if (ret < 0)
        {
          ret = -errno;
          close(fd);
          printf("fwu: check failed: %d\n", ret);
          print_status();
          return 1;
        }
    }

  if (strcmp(cmd, "install") == 0)
    {
      ret = ioctl(fd, FWU200IOC_INSTALL, 0);
      if (ret < 0)
        {
          ret = -errno;
          close(fd);
          printf("fwu: install failed: %d\n", ret);
          print_status();
          return 1;
        }
    }

  close(fd);
  print_status();
  return 0;
}
