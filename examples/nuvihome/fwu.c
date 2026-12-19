/****************************************************************************
 * apps/examples/nuvihome/fwu.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Staged self-update: finds FWU_FILE (nuvi52_update.nvu / nuvi1390_update.nvu)
 * on the GARMIN drive or the microSD card and feeds it to /dev/fwupdate
 * (arch mt3351_emmc.c / sta206x_mnand.c), which checks it completely and
 * writes region 0x0e.  Update files are made with tools/mkupdate.py
 * --device 52 / --device 1390.  On the 1390 the path "ram" means: the file was
 * already put into the driver's RAM buffer by the host (m5 monitor upload,
 * tools/nuvi1390/nuvupdate1390.py) - FWUIOC_LOADRAM instead of reading a file.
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

#include "fwu.h"

static const char * const g_fwu_paths[] =
{
  "/mnt/garmin/" FWU_FILE, "/mnt/sd/" FWU_FILE
};

static uint32_t crc32_ieee(uint32_t c, const uint8_t *p, size_t n)
{
  c = ~c;
  while (n-- > 0)
    {
      c ^= *p++;
      for (int k = 0; k < 8; k++)
        {
          c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
        }
    }

  return ~c;
}

/* Header only (cheap): magic, header CRC, device.  The full check is done
 * by the driver before anything is written.
 */

int fwu_read_header(const char *path, struct nvu_header_s *h)
{
  int fd = open(path, O_RDONLY);
  ssize_t n;

  if (fd < 0)
    {
      return -errno;
    }

  n = read(fd, h, sizeof(*h));
  close(fd);
  if (n != sizeof(*h) || memcmp(h->magic, NVU_MAGIC, 8) != 0 ||
      h->header_size != sizeof(*h) ||
      crc32_ieee(0, (const uint8_t *)h,
                 offsetof(struct nvu_header_s, header_crc)) != h->header_crc)
    {
      return -EINVAL;
    }

  if (h->hwid != NVU_HWID)
    {
      return -ENODEV;
    }

  h->version[sizeof(h->version) - 1] = '\0';
  return 0;
}

int fwu_find(char *path, size_t len, struct nvu_header_s *h)
{
  for (size_t i = 0; i < sizeof(g_fwu_paths) / sizeof(g_fwu_paths[0]); i++)
    {
      if (fwu_read_header(g_fwu_paths[i], h) == 0)
        {
          strlcpy(path, g_fwu_paths[i], len);
          return 0;
        }
    }

  return -ENOENT;
}

/* One line from /dev/fwupdate, e.g. "state=writing ... done=12 total=5480" */

int fwu_status(char *buf, size_t len)
{
  int fd = open("/dev/fwupdate", O_RDONLY);
  ssize_t n;

  if (fd < 0)
    {
      return -errno;
    }

  n = read(fd, buf, len - 1);
  close(fd);
  buf[n > 0 ? n : 0] = '\0';
  return n > 0 ? 0 : -EIO;
}

/* Load PATH into the driver, check it, install it (mode FWU_REAL/FWU_TEST
 * or -1 = check only).  p (optional) is updated as it goes.
 */

int fwu_run(const char *path, int mode, struct fwu_progress_s *p)
{
  struct fwu_progress_s dummy;
  const size_t chunk = 32768;
  uint8_t *buf;
  int in;
  int fd;
  int ret = 0;

  if (p == NULL)
    {
      p = &dummy;
    }

  memset(p, 0, sizeof(*p));
  p->phase = FWU_LOADING;

  fd = open("/dev/fwupdate", O_RDWR);
  if (fd < 0)
    {
      p->err = -errno;
      p->phase = FWU_FAILED;
      return p->err;
    }

#ifdef FWUIOC_LOADRAM
  if (strcmp(path, "ram") == 0)
    {
      in = -1;
      buf = NULL;
      if (ioctl(fd, FWUIOC_LOADRAM, 0) < 0)
        {
          ret = -errno;
          goto out;
        }

      goto check;
    }
#endif

  in = open(path, O_RDONLY);
  buf = malloc(chunk);
  if (in < 0 || buf == NULL || ioctl(fd, FWUIOC_RESET, 0) < 0)
    {
      ret = in < 0 ? -ENOENT : buf == NULL ? -ENOMEM : -errno;
      goto out;
    }

  p->total = lseek(in, 0, SEEK_END);
  lseek(in, 0, SEEK_SET);
  for (; ; )
    {
      ssize_t n = read(in, buf, chunk);

      if (n < 0)
        {
          ret = -errno;
          goto out;
        }

      if (n == 0)
        {
          break;
        }

      if (write(fd, buf, n) != n)
        {
          ret = -errno;
          goto out;
        }

      p->loaded += n;
    }

#ifdef FWUIOC_LOADRAM
check:
#endif
  p->phase = FWU_CHECKING;
  if (ioctl(fd, FWUIOC_CHECK, 0) < 0)
    {
      ret = -errno;
      goto out;
    }

  if (mode < 0)
    {
      p->phase = FWU_DONE;
      goto out;
    }

  p->phase = FWU_WRITING;
  if (ioctl(fd, FWUIOC_INSTALL, (unsigned long)mode) < 0)
    {
      ret = -errno;
      goto out;
    }

  p->phase = FWU_DONE;

out:
  free(buf);
  if (in >= 0)
    {
      close(in);
    }

  close(fd);
  fwu_status(p->status, sizeof(p->status));
  if (ret < 0)
    {
      p->err = ret;
      p->phase = FWU_FAILED;
    }

  return ret;
}

/* "home fwu check|test|install [FILE]" on the console. */

int fwu_cli(int argc, char *argv[])
{
  struct nvu_header_s h;
  char path[64];
  int mode;
  int ret;

  if (argc < 3)
    {
      printf("usage: home fwu status|check|test|install [file|ram]\n");
      return 1;
    }

  if (strcmp(argv[2], "status") == 0)
    {
      char line[200];

      fwu_status(line, sizeof(line));
      printf("%s", line);
      return 0;
    }

  mode = strcmp(argv[2], "check") == 0 ? -1 :
         strcmp(argv[2], "test") == 0 ? FWU_TEST :
         strcmp(argv[2], "install") == 0 ? FWU_REAL : -2;
  if (mode == -2)
    {
      printf("fwu: unknown command %s\n", argv[2]);
      return 1;
    }

  if (argc > 3 && strcmp(argv[3], "ram") == 0)
    {
      strlcpy(path, "ram", sizeof(path));
      strlcpy(h.version, "(RAM)", sizeof(h.version));
      ret = 0;
    }
  else if (argc > 3)
    {
      strlcpy(path, argv[3], sizeof(path));
      ret = fwu_read_header(path, &h);
    }
  else
    {
      ret = fwu_find(path, sizeof(path), &h);
    }

  printf("fwu: %s: header %s%s%s\n", argc > 3 ? path : "staged file",
         ret == 0 ? "OK, version " : "not usable",
         ret == 0 ? h.version : "", ret == 0 ? "" : "");

  struct fwu_progress_s p;
  ret = fwu_run(path, mode, &p);
  printf("fwu: %s -> %d\n%s", argc > 2 ? argv[2] : "", ret, p.status);
  return ret < 0 ? 1 : 0;
}
