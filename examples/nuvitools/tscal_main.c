/* tscal: five-point touch calibration for a panel whose raw orientation is
 * not known yet (nuvi 350).  Shows one cross after the other, reads
 * /dev/tsraw, fits x and y = a * rawx + b * rawy + c, installs the result
 * (TSIOC_SETCALIB) and prints it; then draws where the pen is for a while.
 * tscal [seconds to wait per target, default 60]
 */

#include <nuttx/config.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <nuttx/input/touchscreen.h>
#include <nuttx/video/fb.h>

#define W 320
#define H 240
#define NT 5
#define NAVG 12

static uint16_t *g_fb;
static int g_fd;

static void box(int x, int y, int w, int h, uint16_t c)
{
  struct fb_area_s a;

  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x;
  if (y + h > H) h = H - y;
  if (w <= 0 || h <= 0) return;
  for (int j = y; j < y + h; j++)
    for (int i = x; i < x + w; i++)
      g_fb[j * W + i] = c;
  a.x = x; a.y = y; a.w = w; a.h = h;
  ioctl(g_fd, FBIO_UPDATE, (unsigned long)&a);
}

static void cross(int x, int y, uint16_t c)
{
  box(x - 14, y, 29, 1, c);
  box(x, y - 14, 1, 29, c);
  box(x - 2, y - 2, 5, 5, c);
}

static void sample(int fd, int16_t *r)
{
  if (read(fd, r, 12) != 12) memset(r, 0, 12);
}

static bool solve(double m[3][4], double *out)
{
  for (int i = 0; i < 3; i++)
    {
      int p = i;

      for (int k = i + 1; k < 3; k++)
        if (fabs(m[k][i]) > fabs(m[p][i])) p = k;
      if (fabs(m[p][i]) < 1e-9) return false;
      for (int j = 0; j < 4; j++)
        { double t = m[i][j]; m[i][j] = m[p][j]; m[p][j] = t; }
      for (int k = 0; k < 3; k++)
        if (k != i)
          {
            double f = m[k][i] / m[i][i];

            for (int j = i; j < 4; j++) m[k][j] -= f * m[i][j];
          }
    }

  for (int i = 0; i < 3; i++) out[i] = m[i][3] / m[i][i];
  return true;
}

int main(int argc, char *argv[])
{
  static const int16_t t[NT][2] =
  {
    { 30, 30 }, { 290, 30 }, { 290, 210 }, { 30, 210 }, { 160, 120 }
  };

  struct fb_planeinfo_s pi;
  double raw[NT][2];
  double c[2][3];
  int32_t cal[6];
  int16_t r[6];
  int wait = argc > 1 ? atoi(argv[1]) : 60;
  int ts = open("/dev/tsraw", O_RDONLY);
  int in = open("/dev/input0", O_RDONLY | O_NONBLOCK);
  double worst = 0;

  g_fd = open("/dev/fb0", O_RDWR);
  if (ts < 0 || in < 0 || g_fd < 0 ||
      ioctl(g_fd, FBIOGET_PLANEINFO, (unsigned long)&pi) < 0)
    {
      printf("tscal: device missing\n");
      return 1;
    }

  g_fb = pi.fbmem;
  box(0, 0, W, H, 0);

  for (int i = 0; i < NT; i++)
    {
      int n = 0;
      int last;
      double sx = 0;
      double sy = 0;

      cross(t[i][0], t[i][1], 0xffff);
      sample(ts, r);
      last = r[0];
      for (int k = 0; n < NAVG + 4; k++)
        {
          usleep(10000);
          sample(ts, r);
          if (k > wait * 100)
            {
              printf("tscal: no tap on target %d\n", i);
              box(0, 0, W, H, 0);
              return 1;
            }

          if (!r[1]) { n = 0; sx = sy = 0; continue; }
          if (r[0] == last) continue;
          last = r[0];
          if (++n > 4) { sx += r[2]; sy += r[3]; }        /* skip the landing */
        }

      raw[i][0] = sx / NAVG;
      raw[i][1] = sy / NAVG;
      printf("tscal: target %d (%d,%d) raw %d %d z %d %d\n", i, t[i][0],
             t[i][1], (int)raw[i][0], (int)raw[i][1], r[4], r[5]);
      cross(t[i][0], t[i][1], 0x07e0);
      for (n = 0; n < 20; n++)                            /* 0.2 s released */
        {
          usleep(10000);
          sample(ts, r);
          if (r[1]) n = 0;
        }

      cross(t[i][0], t[i][1], 0);
    }

  for (int k = 0; k < 2; k++)
    {
      double m[3][4];

      memset(m, 0, sizeof(m));
      for (int i = 0; i < NT; i++)
        {
          double v[4] = { raw[i][0], raw[i][1], 1, t[i][k] };

          for (int a = 0; a < 3; a++)
            for (int b = 0; b < 4; b++) m[a][b] += v[a] * v[b];
        }

      if (!solve(m, c[k])) { printf("tscal: no solution\n"); return 1; }
    }

  for (int i = 0; i < NT; i++)
    {
      double ex = c[0][0] * raw[i][0] + c[0][1] * raw[i][1] + c[0][2] - t[i][0];
      double ey = c[1][0] * raw[i][0] + c[1][1] * raw[i][1] + c[1][2] - t[i][1];
      double e = sqrt(ex * ex + ey * ey);

      if (e > worst) worst = e;
    }

  for (int i = 0; i < 6; i++) cal[i] = (int32_t)lrint(c[i / 3][i % 3] * 65536);
  printf("tscal: cal %ld, %ld, %ld, %ld, %ld, %ld  worst error %d.%d px\n",
         (long)cal[0], (long)cal[1], (long)cal[2], (long)cal[3],
         (long)cal[4], (long)cal[5], (int)worst, (int)(worst * 10) % 10);
  if (worst > 12)
    {
      printf("tscal: taps too far off, not used\n");
      box(0, 0, W, H, 0xf800);
      return 1;
    }

  ioctl(in, TSIOC_SETCALIB, (unsigned long)cal);
  box(0, 0, W, 6, 0x07e0);
  for (int k = 0, moves = 0; k < 2000; k++)               /* 20 s of drawing */
    {
      struct touch_sample_s s;

      usleep(10000);
      while (read(in, &s, sizeof(s)) == sizeof(s))
        {
          if (s.point[0].flags & TOUCH_DOWN)
            printf("tscal: down %d %d\n", s.point[0].x, s.point[0].y);
          else if (s.point[0].flags & TOUCH_UP)
            printf("tscal: up after %d moves\n", moves);
          moves = s.point[0].flags & TOUCH_MOVE ? moves + 1 : 0;
          box(s.point[0].x - 1, s.point[0].y - 1, 3, 3, 0xffe0);
        }
    }

  printf("tscal: done\n");
  return 0;
}
