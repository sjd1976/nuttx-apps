/* snap: screenshot of the visible framebuffer to the console.
 * Output: "SNAP <width> <height>", then one line per screen row
 *   "<row>:<base64 of the row's RLE>", then "SNAPEND".
 * RLE (per row, so a lost line only blanks one row): control byte c;
 * c & 0x80 -> run of (c & 0x7f) copies of the next pixel, else c literal
 * pixels follow (RGB565 little endian).  Decode with tools/nuvi52/nuvisnap.py.
 */

#include <nuttx/config.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <nuttx/video/fb.h>

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
#  define W 320
#  define H 240
#else
#  define W 480
#  define H 272
#endif

static const char g_b64[] =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint8_t g_raw[W * 3 + 8];
static char g_txt[(W * 3 + 8) * 4 / 3 + 16];

static int rle_row(const volatile uint16_t *p)
{
  int n = 0;
  int i = 0;

  while (i < W)
    {
      int r = 1;

      while (i + r < W && r < 127 && p[i + r] == p[i])
        {
          r++;
        }

      if (r >= 2)
        {
          g_raw[n++] = 0x80 | r;
          g_raw[n++] = p[i] & 0xff;
          g_raw[n++] = p[i] >> 8;
          i += r;
        }
      else
        {
          int l = 1;

          while (i + l < W && l < 127 &&
                 !(i + l + 1 < W && p[i + l] == p[i + l + 1]))
            {
              l++;
            }

          g_raw[n++] = l;
          for (int k = 0; k < l; k++)
            {
              g_raw[n++] = p[i + k] & 0xff;
              g_raw[n++] = p[i + k] >> 8;
            }

          i += l;
        }
    }

  return n;
}

static int b64(const uint8_t *in, int n, char *out)
{
  int o = 0;

  for (int i = 0; i < n; i += 3)
    {
      uint32_t v = (in[i] << 16) | ((i + 1 < n ? in[i + 1] : 0) << 8) |
                   (i + 2 < n ? in[i + 2] : 0);

      out[o++] = g_b64[(v >> 18) & 63];
      out[o++] = g_b64[(v >> 12) & 63];
      out[o++] = i + 1 < n ? g_b64[(v >> 6) & 63] : '=';
      out[o++] = i + 2 < n ? g_b64[v & 63] : '=';
    }

  out[o] = '\0';
  return o;
}

int main(int argc, char *argv[])
{
#ifdef CONFIG_ARCH_CHIP_OMAP16XX
  /* What the panel shows: 32-byte palette, then portrait-scanned pixels */

  static uint16_t row[W];
  const volatile uint16_t *dma = (const volatile uint16_t *)0xfffee3c8;
  const volatile uint16_t *fb =
    (const volatile uint16_t *)(uintptr_t)
    ((dma[0] | (uint32_t)dma[1] << 16) + 32);
  uint32_t total = 0;
  bool land = (*(const volatile uint32_t *)0xfffec004 & 0x3ff) == W - 1;
#elif defined(CONFIG_ARCH_CHIP_MT3351)
  const volatile uint16_t *fb =
    (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)0x80130020;
  uint32_t total = 0;

  if ((uintptr_t)fb < 0x11c00000 || (uintptr_t)fb >= 0x11f00000)
    {
      fb = (const volatile uint16_t *)0x11d40000;
    }
#else
  /* Ask the driver: register addresses differ from chip to chip */

  struct fb_planeinfo_s pi;
  const volatile uint16_t *fb;
  uint32_t total = 0;
  int fd = open("/dev/fb0", O_RDWR);

  memset(&pi, 0, sizeof(pi));
  if (fd < 0 || ioctl(fd, FBIOGET_PLANEINFO, (unsigned long)&pi) < 0 ||
      pi.fbmem == NULL || pi.stride != W * 2)
    {
      printf("snap: no usable framebuffer\n");
      if (fd >= 0)
        {
          close(fd);
        }

      return 1;
    }

  close(fd);
  fb = (const volatile uint16_t *)pi.fbmem;
#endif

  printf("SNAP %d %d\n", W, H);
  for (int y = 0; y < H; y++)
    {
#ifdef CONFIG_ARCH_CHIP_OMAP16XX
      for (int x = 0; x < W; x++)
        {
          row[x] = land ? fb[y * W + x] : fb[x * H + y];
        }

      int n = rle_row(row);
#else
      int n = rle_row(fb + y * W);
#endif
      int t = b64(g_raw, n, g_txt);

      printf("%d:%s\n", y, g_txt);
      total += t;
      if ((y & 3) == 3)
        {
          fflush(stdout);
          usleep(total > 4000 ? 60000 : 10000);   /* <= ~50 KB/s */
          total = 0;
        }
    }

  printf("SNAPEND\n");
  fflush(stdout);
  return 0;
}
