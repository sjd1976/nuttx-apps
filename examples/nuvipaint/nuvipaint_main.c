/* nuvipaint: finger painting on the nuvi52 (NuttX /dev/fb0 + /dev/input0). */

#include <nuttx/config.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <nuttx/input/touchscreen.h>
#include <nuttx/video/fb.h>

#define W        480
#define H        272
#define BAR      40                    /* palette bar height */
#define NCOL     8
#define SW       48                    /* swatch width */
#define RAD      3                     /* brush radius */

static uint16_t *g_fb;
static int g_stride;                   /* in pixels */

static const uint16_t g_pal[NCOL] =
{
  0x0000, 0xf800, 0xfd20, 0xffe0, 0x07e0, 0x07ff, 0x001f, 0xf81f
};

static void rect(int x0, int y0, int x1, int y1, uint16_t c)
{
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > W) x1 = W;
  if (y1 > H) y1 = H;
  for (int y = y0; y < y1; y++)
    {
      uint16_t *p = g_fb + y * g_stride;
      for (int x = x0; x < x1; x++) p[x] = c;
    }
}

static void dot(int cx, int cy, uint16_t c)
{
  for (int y = cy - RAD; y <= cy + RAD; y++)
    {
      if (y < BAR || y >= H) continue;
      for (int x = cx - RAD; x <= cx + RAD; x++)
        {
          if (x < 0 || x >= W) continue;
          int dx = x - cx, dy = y - cy;
          if (dx * dx + dy * dy <= RAD * RAD + 1) g_fb[y * g_stride + x] = c;
        }
    }
}

static void line(int x0, int y0, int x1, int y1, uint16_t c)
{
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;

  for (; ; )
    {
      dot(x0, y0, c);
      if (x0 == x1 && y0 == y1) break;
      int e2 = 2 * err;
      if (e2 >= dy) { err += dy; x0 += sx; }
      if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void draw_bar(int sel)
{
  for (int i = 0; i < NCOL; i++)
    {
      rect(i * SW, 0, (i + 1) * SW, BAR, 0x8410);           /* grey frame */
      rect(i * SW + 3, 3, (i + 1) * SW - 3, BAR - 3,
           g_pal[i] == 0x0000 ? 0x2104 : g_pal[i]);
      if (i == sel)
        {
          rect(i * SW, 0, (i + 1) * SW, 3, 0xffff);         /* highlight */
          rect(i * SW, BAR - 3, (i + 1) * SW, BAR, 0xffff);
        }
    }

  /* Clear button: white box with a red X. */

  rect(NCOL * SW, 0, W, BAR, 0x8410);
  rect(NCOL * SW + 3, 3, W - 3, BAR - 3, 0xffff);
  for (int k = 0; k < 28; k++)
    {
      int x = NCOL * SW + 34 + k, y1 = 6 + k, y2 = 33 - k;
      rect(x, y1, x + 3, y1 + 2, 0xf800);
      rect(x, y2, x + 3, y2 + 2, 0xf800);
    }
}

static void clear_canvas(void)
{
  rect(0, BAR, W, H, 0xffff);
}

int main(int argc, FAR char *argv[])
{
  struct fb_planeinfo_s pinfo;
  struct touch_sample_s s;
  int sel = 0;
  int lx = -1;
  int ly = -1;
  int fbfd;
  int tsfd;

  fbfd = open("/dev/fb0", O_RDWR);
  if (fbfd < 0 || ioctl(fbfd, FBIOGET_PLANEINFO,
                        (unsigned long)&pinfo) < 0)
    {
      printf("paint: cannot open /dev/fb0\n");
      return 1;
    }

  g_fb = (uint16_t *)pinfo.fbmem;
  g_stride = pinfo.stride / 2;

  tsfd = open("/dev/input0", O_RDONLY);
  if (tsfd < 0)
    {
      printf("paint: cannot open /dev/input0\n");
      return 1;
    }

  draw_bar(sel);
  clear_canvas();
  printf("paint: draw with your finger; top bar = colours, right = clear\n");

  for (; ; )
    {
      if (read(tsfd, &s, sizeof(s)) < (ssize_t)sizeof(s) || s.npoints < 1)
        {
          continue;
        }

      uint8_t f = s.point[0].flags;
      int x = s.point[0].x;
      int y = s.point[0].y;

      if (f & TOUCH_UP)
        {
          lx = ly = -1;
          continue;
        }

      if (y < BAR)
        {
          if ((f & TOUCH_DOWN) != 0)
            {
              if (x >= NCOL * SW)
                {
                  clear_canvas();
                }
              else
                {
                  sel = x / SW;
                  draw_bar(sel);
                }
            }

          lx = ly = -1;
          continue;
        }

      if (lx < 0 || (f & TOUCH_DOWN))
        {
          dot(x, y, g_pal[sel]);
        }
      else
        {
          line(lx, ly, x, y, g_pal[sel]);
        }

      lx = x;
      ly = y;
    }

  return 0;
}
