/****************************************************************************
 * apps/examples/nuvihome/globe.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Software 3D globe for the GPS screen: an orthographic Earth textured with
 * a 512x256 equirectangular map (NASA Visible Earth Blue Marble,
 * land_shallow_topo_2048, public domain, earth512.rgb565), GPS orbits and satellites around it.
 *
 * Speed trick: for every pixel of the Earth disc a table holds which map
 * pixel it shows for the current tilt (camera latitude).  Spinning the
 * Earth is then a shift of the map column - one lookup per pixel.  The
 * table is rebuilt only when the tilt changes.  Orbit radii are compressed
 * (true GPS orbits are 4.2 Earth radii).
 *
 * No FPU on either unit: everything that runs per point and per frame is
 * Q14 integer maths.  The orbit maths (double, costly) runs only when its
 * input changes, and at most one orbit ring is computed per frame.
 ****************************************************************************/

#include <nuttx/config.h>

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "gps_nav.h"
#include "globe.h"

#ifdef CONFIG_EXAMPLES_NUVIGPS

#define TEX_W        512
#define TEX_H        256
#define RE_M         6378137.0
#define ORBIT_K      0.17f            /* display radius = R (1 + K (r/Re - 1)) */
#define NORB         120              /* points per orbit ring */

extern const uint16_t g_earth_tex[];  /* globe_tex.S */

struct gpix
{
  uint32_t off;                       /* offset from the disc's top-left */
  uint16_t u;
  uint8_t  v;
  uint8_t  shade;
  int8_t   nx, ny, nz;                /* surface normal, view frame, Q7 */
};

static struct gpix g_tab[(2 * GLOBE_RMAX + 1) * (2 * GLOBE_RMAX + 1)];
static uint32_t g_glow[8 * (2 * GLOBE_RMAX + 8)];  /* offset << 8 | alpha */
static int g_nglow;
static int g_ntab;
static int g_tab_r, g_tab_w;
static float g_tab_tilt = -999;
static uint16_t g_stars[GLOBE_MAXW * GLOBE_MAXH];
static int g_stars_w, g_stars_h;

/* orbit rings, cached per PRN (inertial ring expressed in the ECEF frame of
 * the time it was computed), display radius (compressed), Q14
 */

static int16_t g_orb[GNAV_NSAT][NORB][3];
static double g_orb_tow[GNAV_NSAT];
static double g_orb_toe[GNAV_NSAT];               /* 0 = no ring yet */

/* satellite positions (ECEF, m), recomputed when the time or orbit changes */

static struct
{
  const struct gnav_eph *e;
  double id, tow, pos[3];
} g_sv[GNAV_NSAT];

static int16_t g_cos[360];                        /* Q14, per degree */

static uint16_t shade565(uint16_t c, int s)        /* s 0..256 */
{
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;

  r = r * s >> 8;
  g = g * s >> 8;
  b = b * s >> 8;
  return (uint16_t)(r << 11 | g << 5 | b);
}

static uint16_t blend565(uint16_t a, uint16_t b, int t)  /* t 0..256 -> b */
{
  int ra = (a >> 11) & 31, ga = (a >> 5) & 63, ba = a & 31;
  int rb = (b >> 11) & 31, gb = (b >> 5) & 63, bb = b & 31;

  ra += (rb - ra) * t >> 8;
  ga += (gb - ga) * t >> 8;
  ba += (bb - ba) * t >> 8;
  return (uint16_t)(ra << 11 | ga << 5 | ba);
}

static void build_stars(int w, int h)
{
  uint32_t r = 0x2545f491;
  int i;

  for (i = 0; i < w * h; i++)
    {
      g_stars[i] = 0x0841;                         /* near-black blue */
    }

  for (i = 0; i < w * h / 180; i++)
    {
      int b;
      r = r * 1664525u + 1013904223u;
      b = 6 + ((r >> 28) & 15);                    /* brightness */
      g_stars[(r >> 8) % (uint32_t)(w * h)] =
        (uint16_t)((b * 31 / 21) << 11 | (b * 63 / 21) << 5 | (b * 31 / 21));
    }

  g_stars_w = w;
  g_stars_h = h;
}

/* NuttX's libm asinf (and atanf/atan2f, which call it) iterates sinf/cosf:
 * over 10k instructions per call without an FPU.  Polynomial instead
 * (Abramowitz & Stegun 4.4.49, error < 1e-6 in single precision).
 */

static float atan2_fast(float y, float x)
{
  static const float k[8] =
  {
    0.0028662257f, -0.0161657367f, 0.0429096138f, -0.0752896400f,
    0.1065626393f, -0.1420889944f, 0.1999355085f, -0.3333314528f
  };

  float ay = fabsf(y), ax = fabsf(x), q, q2, a = 0;
  int i;

  if (ax == 0 && ay == 0)
    {
      return 0;
    }

  q = ay > ax ? ax / ay : ay / ax;
  q2 = q * q;
  for (i = 0; i < 8; i++)
    {
      a = (a + k[i]) * q2;
    }

  a = a * q + q;
  if (ay > ax)
    {
      a = (float)M_PI_2 - a;
    }

  if (x < 0)
    {
      a = (float)M_PI - a;
    }

  return y < 0 ? -a : a;
}

static float asin_fast(float x)
{
  float c = 1.0f - x * x;

  return atan2_fast(x, c > 0 ? sqrtf(c) : 0);
}

static void build_table(const struct globe_view *v)
{
  float st = sinf(v->tilt * (float)M_PI / 180.0f);
  float ct = cosf(v->tilt * (float)M_PI / 180.0f);
  int r = v->r, n = 0, dx, dy;

  for (dy = -r; dy <= r; dy++)
    {
      for (dx = -r; dx <= r; dx++)
        {
          float x = (dx + 0.5f) / r, y = -(dy + 0.5f) / r;
          float d = x * x + y * y, z, wx, wy, wz, lat, lon;
          int u, vv, s;

          if (d >= 1.0f)
            {
              continue;
            }

          z = sqrtf(1.0f - d);
          wx = x;
          wy = y * ct + z * st;
          wz = -y * st + z * ct;
          lat = asin_fast(wy);
          lon = atan2_fast(wx, wz);
          u = (int)((lon / (2 * (float)M_PI) + 0.5f) * TEX_W) & (TEX_W - 1);
          vv = (int)((0.5f - lat / (float)M_PI) * TEX_H);
          if (vv > TEX_H - 1)
            {
              vv = TEX_H - 1;
            }

          s = (int)(70 + 186 * z);                 /* soft limb darkening */
          g_tab[n].off = (uint32_t)((dy + r) * v->w + dx + r);
          g_tab[n].u = (uint16_t)u;
          g_tab[n].v = (uint8_t)vv;
          g_tab[n].shade = (uint8_t)(s > 255 ? 255 : s);
          g_tab[n].nx = (int8_t)(x * 127);
          g_tab[n].ny = (int8_t)(y * 127);
          g_tab[n].nz = (int8_t)(z * 127);
          n++;
        }
    }

  g_ntab = n;

  /* atmosphere glow: a 4-pixel ring just outside the disc */

  g_nglow = 0;
  for (dy = -r - 5; dy <= r + 5; dy++)
    {
      for (dx = -r - 5; dx <= r + 5; dx++)
        {
          float d = sqrtf((float)(dx * dx + dy * dy)) - r;
          int x = v->cx + dx, y = v->cy + dy;

          if (d >= 0 && d < 4.5f && x >= 0 && y >= 0 && x < v->w && y < v->h &&
              g_nglow < (int)(sizeof(g_glow) / sizeof(g_glow[0])))
            {
              g_glow[g_nglow++] = (uint32_t)(y * v->w + x) << 8 |
                                  (uint32_t)(190 - 40 * d);
            }
        }
    }

  g_tab_r = r;
  g_tab_w = v->w;
  g_tab_tilt = v->tilt;
}

/* ---- day / night ------------------------------------------------------------ */

void globe_sun(double t, float sun[3])
{
  /* low-precision solar position (Astronomical Almanac), ~0.01 deg */

  double d = t / 86400.0 - 10957.5;                   /* days since J2000 */
  double g = (357.529 + 0.98560028 * d) * M_PI / 180;
  double q = 280.459 + 0.98564736 * d;
  double l = (q + 1.915 * sin(g) + 0.020 * sin(2 * g)) * M_PI / 180;
  double e = (23.439 - 0.00000036 * d) * M_PI / 180;
  double ra = atan2(cos(e) * sin(l), cos(l));
  double dec = asin(sin(e) * sin(l));
  double gmst = fmod(280.46061837 + 360.98564736629 * d, 360.0) * M_PI / 180;
  double lon = ra - gmst;

  sun[0] = (float)(cos(dec) * cos(lon));
  sun[1] = (float)(cos(dec) * sin(lon));
  sun[2] = (float)sin(dec);
}

static int g_sx, g_sy, g_sz;            /* sun in the view frame, Q14 */
static int g_light_on;

/* light factor 0..256 from cos(sun angle) in Q14: night 22 %, a soft
 * twilight band of about +-6 degrees
 */

static inline int light(int l)
{
  const int band = 1700;                /* sin(6 deg) in Q14 */

  if (!g_light_on || l >= band)
    {
      return 256;
    }

  if (l <= -band)
    {
      return 56;
    }

  return 56 + (200 * (l + band)) / (2 * band);
}

/* ---- per-pixel renderer (zoom) -------------------------------------------
 *
 * Every screen pixel inside the disc: integer maths with lookup tables, no
 * floating point (the ARM1136 here has no FPU).  Q14 fixed point.
 */

#define Q        16384
static uint16_t g_sqrt[1025];          /* sqrt(1 - i/1024) in Q14 */
static uint16_t g_asinv16[2049];       /* same, 1/16 rows (bilinear) */
static uint16_t g_atan[1025];          /* atan(i/1024) in 1/16 texture columns */
static int g_lut_ok;

static void build_luts(void)
{
  int i;

  for (i = 0; i <= 1024; i++)
    {
      g_sqrt[i] = (uint16_t)(sqrtf(1.0f - i / 1024.0f) * Q);
      g_atan[i] = (uint16_t)(atan2_fast(i, 1024.0f) * (TEX_W / (2 * (float)M_PI)) *
                             16.0f + 0.5f);
    }

  for (i = 0; i <= 2048; i++)
    {
      float wy = (i - 1024) / 1024.0f;
      {
        float vf = ((0.5f - asin_fast(wy) / (float)M_PI) * TEX_H - 0.5f) * 16.0f;
        g_asinv16[i] = (uint16_t)(vf < 0 ? 0 : vf > (TEX_H - 1) * 16 ?
                                  (TEX_H - 1) * 16 : vf);
      }
    }

  g_lut_ok = 1;
}

/* Faster zoom renderer: exact texture coordinates on an 8x8 pixel grid,
 * linear interpolation inside each block (sub-pixel accurate at these
 * sizes), bilinear texture filtering with packed-RGB565 integer maths.
 * Blocks touching the disc edge fall back to an exact per-pixel path.
 */

#define BLK     8
#define GW      (GLOBE_MAXW / BLK + 2)
#define GH      (GLOBE_MAXH / BLK + 2)
#define M565    0x07e0f81fu

struct gcorner
{
  int32_t u, v;                        /* 1/16 texel */
  int16_t sh;                          /* 0..32 */
  int16_t z;                           /* view depth, Q14 (limb test) */
  int8_t  in;
};

static struct gcorner g_gc[GH][GW];

static void corner(const struct globe_view *v, int ct, int st, int spin16,
                   int px, int py, struct gcorner *c)
{
  int32_t x = (int32_t)(((int64_t)(px - v->cx) << 14) / v->r);
  int32_t y = (int32_t)(((int64_t)(v->cy - py) << 14) / v->r);
  int64_t dd = (int64_t)x * x + (int64_t)y * y;
  int d, z, wy, wz, ax, az, a;

  c->in = dd < ((int64_t)1 << 28);
  if (!c->in)
    {
      return;
    }

  d = (int)(dd >> 18);
  z = g_sqrt[d > 1024 ? 1024 : d];
  wy = (y * ct + z * st) >> 14;
  wz = (z * ct - y * st) >> 14;
  ax = x < 0 ? -x : x;
  az = wz < 0 ? -wz : wz;
  if (ax <= az)
    {
      a = az ? g_atan[(ax << 10) / az] : 0;
    }
  else
    {
      a = 2048 - g_atan[(az << 10) / ax];
    }

  if (wz < 0)
    {
      a = 4096 - a;
    }

  if (x < 0)
    {
      a = -a;
    }

  c->u = a + spin16 + (TEX_W / 2) * 16 - 8;      /* -8: texel centres */
  c->v = g_asinv16[(wy + Q) >> 4];
  c->z = (int16_t)z;
  c->sh = (int16_t)(((70 + ((186 * z) >> 14)) *
                     light((x * g_sx + y * g_sy + z * g_sz) >> 14)) >> 11);
}

static inline uint32_t spread(uint16_t c)
{
  return ((uint32_t)c | (uint32_t)c << 16) & M565;
}

static inline uint16_t sample(int32_t u, int32_t v, int sh)
{
  int u0 = (u >> 4) & (TEX_W - 1), u1 = (u0 + 1) & (TEX_W - 1);
  int v0 = v >> 4, v1 = v0 < TEX_H - 1 ? v0 + 1 : v0;
  int fu = u & 15, fv = v & 15;
  const uint16_t *r0 = g_earth_tex + v0 * TEX_W, *r1 = g_earth_tex + v1 * TEX_W;
  uint32_t t = ((spread(r0[u0]) * (16 - fu) + spread(r0[u1]) * fu) >> 4) & M565;
  uint32_t b = ((spread(r1[u0]) * (16 - fu) + spread(r1[u1]) * fu) >> 4) & M565;
  uint32_t c = ((t * (16 - fv) + b * fv) >> 4) & M565;

  c = ((c * (uint32_t)sh) >> 5) & M565;
  return (uint16_t)(c | c >> 16);
}

static void earth_fast(uint16_t *fb, const struct globe_view *v)
{
  int ct = (int)(cosf(v->tilt * (float)M_PI / 180.0f) * Q);
  int st = (int)(sinf(v->tilt * (float)M_PI / 180.0f) * Q);
  int spin16 = (int)(v->lon0 / 360.0f * TEX_W * 16.0f);
  int gw = (v->w + BLK - 1) / BLK, gh = (v->h + BLK - 1) / BLK;
  int bx, by, needexact = 0;

  if (!g_lut_ok)
    {
      build_luts();
    }

  for (by = 0; by <= gh; by++)
    {
      for (bx = 0; bx <= gw; bx++)
        {
          corner(v, ct, st, spin16, bx * BLK, by * BLK, &g_gc[by][bx]);
        }
    }

  for (by = 0; by < gh; by++)
    {
      for (bx = 0; bx < gw; bx++)
        {
          struct gcorner *c00 = &g_gc[by][bx], *c10 = &g_gc[by][bx + 1];
          struct gcorner *c01 = &g_gc[by + 1][bx], *c11 = &g_gc[by + 1][bx + 1];
          int32_t u00, u10, u01, u11;
          int yy, ny = v->h - by * BLK < BLK ? v->h - by * BLK : BLK;
          int nx = v->w - bx * BLK < BLK ? v->w - bx * BLK : BLK;

          if (!(c00->in & c10->in & c01->in & c11->in))
            {
              if (c00->in | c10->in | c01->in | c11->in)
                {
                  needexact = 1;                 /* edge block */
                }

              continue;
            }

          /* unwrap the longitude seam */

          u00 = c00->u;
          u10 = c10->u; u01 = c01->u; u11 = c11->u;
#define UNWRAP(x) while ((x) - u00 > TEX_W * 8) (x) -= TEX_W * 16; \
                  while (u00 - (x) > TEX_W * 8) (x) += TEX_W * 16
          UNWRAP(u10);
          UNWRAP(u01);
          UNWRAP(u11);
#undef UNWRAP

          /* near the limb (or a pole) the mapping bends too much for a
           * straight line inside one block: do it exactly
           */

          {
            int32_t umin = u00, umax = u00, vmin = c00->v, vmax = c00->v;
#define MM(a, lo, hi) if ((a) < lo) lo = (a); if ((a) > hi) hi = (a)
            MM(u10, umin, umax); MM(u01, umin, umax); MM(u11, umin, umax);
            MM(c10->v, vmin, vmax); MM(c01->v, vmin, vmax); MM(c11->v, vmin, vmax);
#undef MM
            if (umax - umin > 4 * 16 || vmax - vmin > 4 * 16 ||
                c00->z < 6000 || c11->z < 6000 || c10->z < 6000 ||
                c01->z < 6000)
              {
                c00->in |= 2;                    /* mark: exact pass */
                needexact = 1;
                continue;
              }
          }

          for (yy = 0; yy < ny; yy++)
            {
              /* Q8 fixed point (1/256 texel), stepped per pixel */

              int32_t ul = (u00 << 4) + ((u01 - u00) << 4) * yy / BLK;
              int32_t ur = (u10 << 4) + ((u11 - u10) << 4) * yy / BLK;
              int32_t vl = (c00->v << 4) + ((c01->v - c00->v) << 4) * yy / BLK;
              int32_t vr = (c10->v << 4) + ((c11->v - c10->v) << 4) * yy / BLK;
              int32_t sl = (c00->sh << 8) + ((c01->sh - c00->sh) << 8) * yy / BLK;
              int32_t sr = (c10->sh << 8) + ((c11->sh - c10->sh) << 8) * yy / BLK;
              int32_t du = (ur - ul) / BLK, dv = (vr - vl) / BLK;
              int32_t ds = (sr - sl) / BLK;
              uint16_t *row = fb + (by * BLK + yy) * v->w + bx * BLK;
              int xx;

              for (xx = 0; xx < nx; xx++)
                {
                  row[xx] = sample(ul >> 4, vl >> 4, sl >> 8);
                  ul += du;
                  vl += dv;
                  sl += ds;
                }
            }
        }
    }

  if (needexact)
    {
      /* edge / strongly curved blocks: exact per-pixel path */

      for (by = 0; by < gh; by++)
        {
          for (bx = 0; bx < gw; bx++)
            {
              struct gcorner *c00 = &g_gc[by][bx], *c10 = &g_gc[by][bx + 1];
              struct gcorner *c01 = &g_gc[by + 1][bx], *c11 = &g_gc[by + 1][bx + 1];
              int all = c00->in & c10->in & c01->in & c11->in & 1;
              int any = (c00->in | c10->in | c01->in | c11->in) & 1;
              int xx, yy;

              if (all && !(c00->in & 2))
                {
                  continue;                      /* interpolated already */
                }

              /* also catches blocks whose corners are all outside but the
               * disc pokes in (small discs): test the block centre
               */

              if (!any)
                {
                  int dx = bx * BLK + BLK / 2 - v->cx, dy = by * BLK + BLK / 2 - v->cy;
                  if ((int64_t)dx * dx + (int64_t)dy * dy >
                      (int64_t)(v->r + BLK) * (v->r + BLK))
                    {
                      continue;
                    }
                }

              for (yy = by * BLK; yy < by * BLK + BLK && yy < v->h; yy++)
                {
                  for (xx = bx * BLK; xx < bx * BLK + BLK && xx < v->w; xx++)
                    {
                      struct gcorner c;
                      corner(v, ct, st, spin16, xx, yy, &c);
                      if (c.in)
                        {
                          fb[yy * v->w + xx] = sample(c.u, c.v, c.sh);
                        }
                    }
                }
            }
        }
    }
}

/* ECEF (m) -> screen; returns depth (> 0 = towards the viewer).
 * g_cl/g_sl/g_ct/g_st = view rotation, set once per frame.
 */

static float g_cl, g_sl, g_ct, g_st;

static int q14(float f)
{
  return (int)(f * 16384.0f + (f < 0 ? -0.5f : 0.5f));
}

static int sin_deg(int i)
{
  return g_cos[(i + 270) % 360];
}

/* Rotation ECEF -> view as a Q14 matrix, for longitude (cos, sin) cl, sl */

static void view_matrix(int m[3][3], float cl, float sl)
{
  m[0][0] = q14(-sl);
  m[0][1] = q14(cl);
  m[0][2] = 0;
  m[1][0] = q14(-cl * g_st);
  m[1][1] = q14(-sl * g_st);
  m[1][2] = q14(g_ct);
  m[2][0] = q14(cl * g_ct);
  m[2][1] = q14(sl * g_ct);
  m[2][2] = q14(g_st);
}

static void view_trig(const struct globe_view *v)
{
  float l0 = v->lon0 * (float)M_PI / 180.0f;
  float t = v->tilt * (float)M_PI / 180.0f;

  g_cl = cosf(l0);
  g_sl = sinf(l0);
  g_ct = cosf(t);
  g_st = sinf(t);
}

static float projectf(const struct globe_view *v, float x, float y, float z,
                      float *sx, float *sy, int compress)
{
  float xr = x * g_cl + y * g_sl;
  float yr = -x * g_sl + y * g_cl;
  float wx = yr, wy = z, wz = xr;
  float X = wx, Y = wy * g_ct - wz * g_st, Z = wy * g_st + wz * g_ct;

  if (compress)
    {
      float rr = sqrtf(X * X + Y * Y + Z * Z);
      float f = (1.0f + ORBIT_K * (rr - 1.0f)) / rr;
      X *= f;
      Y *= f;
      Z *= f;
    }

  *sx = v->cx + X * v->r;
  *sy = v->cy - Y * v->r;
  return Z;
}

static float project(const struct globe_view *v, const double p[3],
                     float *sx, float *sy, int compress)
{
  return projectf(v, (float)(p[0] / RE_M), (float)(p[1] / RE_M),
                  (float)(p[2] / RE_M), sx, sy, compress);
}

static int hidden(const struct globe_view *v, float sx, float sy, float z)
{
  float dx = sx - v->cx, dy = sy - v->cy;

  return z < 0 && dx * dx + dy * dy < (float)(v->r * v->r);
}

static void plot(uint16_t *fb, const struct globe_view *v, int x, int y,
                 uint16_t c)
{
  if (x >= 0 && y >= 0 && x < v->w && y < v->h)
    {
      fb[y * v->w + x] = c;
    }
}

static void dot(uint16_t *fb, const struct globe_view *v, int cx, int cy,
                int r, uint16_t c)
{
  int dx, dy;

  for (dy = -r; dy <= r; dy++)
    {
      for (dx = -r; dx <= r; dx++)
        {
          if (dx * dx + dy * dy <= r * r + r)
            {
              plot(fb, v, cx + dx, cy + dy, c);
            }
        }
    }
}

static void line(uint16_t *fb, const struct globe_view *v, int x0, int y0,
                 int x1, int y1, uint16_t c, int dash)
{
  int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
  int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
  int err = dx + dy, k = 0;

  for (;;)
    {
      if (!dash || (k++ & 4) == 0)
        {
          plot(fb, v, x0, y0, c);
        }

      if (x0 == x1 && y0 == y1)
        {
          break;
        }

      int e2 = 2 * err;
      if (e2 >= dy)
        {
          err += dy;
          x0 += sx;
        }

      if (e2 <= dx)
        {
          err += dx;
          y0 += sy;
        }
    }
}

static double orbit_id(const struct gnav_eph *e)   /* eph vs almanac, new eph */
{
  return e->toe + e->sqrta;
}

static const double *sv_pos(int prn, const struct gnav_eph *e, double tow)
{
  if (g_sv[prn].e != e || g_sv[prn].id != orbit_id(e) || g_sv[prn].tow != tow)
    {
      gnav_sv_pos(e, tow, g_sv[prn].pos);
      g_sv[prn].e = e;
      g_sv[prn].id = orbit_id(e);
      g_sv[prn].tow = tow;
    }

  return g_sv[prn].pos;
}

static void orbit_ring(int prn, const struct gnav_eph *e, double tow)
{
  /* one revolution (11 h 58 min) sampled, with the Earth's rotation during
   * that time undone, so the ring is the orbit in space as seen now
   */

  const double period = 43082.0;
  int k;

  for (k = 0; k < NORB; k++)
    {
      double dt = period * k / NORB, p[3], th = 7.2921151467e-5 * dt;
      double c = cos(th), s = sin(th), rr, f;

      gnav_sv_pos(e, tow + dt, p);
      rr = sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) / RE_M;
      f = 1.0 + ORBIT_K * (rr - 1.0);
      f = (f < 1.9 ? f : 1.9) / (rr * RE_M);       /* 1.9: fits in Q14 */
      g_orb[prn][k][0] = (int16_t)q14((float)((p[0] * c - p[1] * s) * f));
      g_orb[prn][k][1] = (int16_t)q14((float)((p[0] * s + p[1] * c) * f));
      g_orb[prn][k][2] = (int16_t)q14((float)(p[2] * f));
    }

  g_orb_tow[prn] = tow;
  g_orb_toe[prn] = orbit_id(e);
}

/* Best known orbit: broadcast ephemeris, else the almanac */

static const struct gnav_eph *orbit_of(const struct gnav_sat *s)
{
  return s->eph.valid ? &s->eph : s->alm.valid ? &s->alm : NULL;
}

static int shown(const struct globe_view *v, const struct gnav_sat *s)
{
  return orbit_of(s) != NULL &&
         (s->tracked ? v->show_tracked : v->show_untracked);
}

static uint16_t satcol(const struct gnav_sat *s)
{
  if (s->used)
    {
      return 0x360c;                       /* green  0x30c060 */
    }

  if (s->tracked)
    {
      return 0xe584;                       /* yellow 0xe0b020 */
    }

  return 0x8c71;                           /* grey */
}

/* Range rings: the sphere of measured distance around each satellite in the
 * fix cuts the Earth (at the fix's height) in a circle; all circles cross
 * at the receiver.  Distances are the solver's geometric ranges.
 */

static const uint16_t g_ringcol[8] =
{
  0x07ff, 0xfd20, 0xf81f, 0xffe0, 0x87f0, 0xfc18, 0x5d1f, 0xffff
};

static void range_rings(uint16_t *fb, const struct globe_view *v,
                        const struct gnav *n)
{
  const double *me = n->last_good.ecef;
  double rp = sqrt(me[0] * me[0] + me[1] * me[1] + me[2] * me[2]);
  int p, k = 0, i, j, vm[3][3];

  view_matrix(vm, g_cl, g_sl);
  for (p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];
      const double *sp;
      double rs, rho, ct, st, u[3], e1[3], e2[3], d;
      int a[3], b[3], c[3];
      uint16_t col;

      if (!s->used || !s->eph.valid)
        {
          continue;
        }

      sp = sv_pos(p, &s->eph, n->tow);
      rs = sqrt(sp[0] * sp[0] + sp[1] * sp[1] + sp[2] * sp[2]);
      rho = sqrt((sp[0] - me[0]) * (sp[0] - me[0]) +
                 (sp[1] - me[1]) * (sp[1] - me[1]) +
                 (sp[2] - me[2]) * (sp[2] - me[2]));
      ct = (rs * rs + rp * rp - rho * rho) / (2 * rs * rp);
      if (ct > 1 || ct < -1)
        {
          continue;
        }

      st = sqrt(1 - ct * ct);
      u[0] = sp[0] / rs; u[1] = sp[1] / rs; u[2] = sp[2] / rs;

      /* e1 = any unit vector perpendicular to u, e2 = u x e1 */

      e1[0] = -u[1]; e1[1] = u[0]; e1[2] = 0;
      d = sqrt(e1[0] * e1[0] + e1[1] * e1[1]);
      if (d < 1e-6)
        {
          e1[0] = 1; e1[1] = 0; d = 1;
        }

      e1[0] /= d; e1[1] /= d;
      e2[0] = u[1] * e1[2] - u[2] * e1[1];
      e2[1] = u[2] * e1[0] - u[0] * e1[2];
      e2[2] = u[0] * e1[1] - u[1] * e1[0];

      /* circle = a + b cos + c sin, in view coordinates */

      ct *= rp / RE_M;
      st *= rp / RE_M;
      for (j = 0; j < 3; j++)
        {
          a[j] = (vm[j][0] * q14((float)(ct * u[0])) +
                  vm[j][1] * q14((float)(ct * u[1])) +
                  vm[j][2] * q14((float)(ct * u[2]))) >> 14;
          b[j] = (vm[j][0] * q14((float)(st * e1[0])) +
                  vm[j][1] * q14((float)(st * e1[1])) +
                  vm[j][2] * q14((float)(st * e1[2]))) >> 14;
          c[j] = (vm[j][0] * q14((float)(st * e2[0])) +
                  vm[j][1] * q14((float)(st * e2[1])) +
                  vm[j][2] * q14((float)(st * e2[2]))) >> 14;
        }

      col = g_ringcol[k++ & 7];
      for (i = 0; i < 360; i++)
        {
          int ca = g_cos[i], sa = sin_deg(i);

          if (a[2] + ((b[2] * ca + c[2] * sa) >> 14) > 0)
            {
              int x = a[0] + ((b[0] * ca + c[0] * sa) >> 14);
              int y = a[1] + ((b[1] * ca + c[1] * sa) >> 14);

              plot(fb, v, v->cx + ((x * v->r) >> 14),
                   v->cy + ((-y * v->r) >> 14), col);
            }
        }
    }
}

void globe_render(uint16_t *fb, const struct globe_view *v,
                  const struct gnav *n, struct globe_out *out)
{
  int spin = (int)(v->lon0 / 360.0f * TEX_W);
  int i, p;
  uint16_t *base;

  if (g_stars_w != v->w || g_stars_h != v->h)
    {
      build_stars(v->w, v->h);
      for (i = 0; i < 360; i++)
        {
          g_cos[i] = (int16_t)q14(cosf(i * (float)M_PI / 180.0f));
        }
    }

  if (!v->pixmode &&
      (g_tab_tilt != v->tilt || g_tab_r != v->r || g_tab_w != v->w))
    {
      build_table(v);
    }

  view_trig(v);
  g_light_on = v->daynight;
  if (g_light_on)
    {
      float xr = v->sun[0] * g_cl + v->sun[1] * g_sl;
      float yr = -v->sun[0] * g_sl + v->sun[1] * g_cl;
      float wx = yr, wy = v->sun[2], wz = xr;

      g_sx = (int)(wx * 16384);
      g_sy = (int)((wy * g_ct - wz * g_st) * 16384);
      g_sz = (int)((wy * g_st + wz * g_ct) * 16384);
    }

  memcpy(fb, g_stars, (size_t)v->w * v->h * 2);

  for (i = 0; i < g_nglow && !v->pixmode; i++)
    {
      uint32_t o = g_glow[i] >> 8;
      fb[o] = blend565(fb[o], 0x4d7f, (int)(g_glow[i] & 0xff));
    }

  /* orbits behind the Earth, then the Earth, then everything in front */

  out->pending = 0;
  for (p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];
      const struct gnav_eph *e = orbit_of(s);

      out->sat[p].vis = 0;
      if (!shown(v, s) || v->pixmode)
        {
          continue;
        }

      if (g_orb_toe[p] != orbit_id(e) || fabs(n->tow - g_orb_tow[p]) > 120)
        {
          /* one ring is thousands of double sin/cos: one per frame, the
           * others keep their old ring (or none) until their turn
           */

          if (out->pending++ == 0)
            {
              orbit_ring(p, e, n->tow);
            }
        }
    }

  out->pending = out->pending > 1;

  /* project every orbit point once: behind-the-Earth points now, the rest
   * after the Earth is drawn
   */

  static int16_t px[GNAV_NSAT * NORB], py[GNAV_NSAT * NORB];
  static uint16_t pc[GNAV_NSAT * NORB];
  int nfront = 0;

  for (p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];
      float th, c, sn;
      int m[3][3];
      uint16_t col;

      if (!shown(v, s) || v->pixmode || g_orb_toe[p] == 0)
        {
          continue;
        }

      th = (float)(-7.2921151467e-5 * (n->tow - g_orb_tow[p]));
      c = cosf(th);
      sn = sinf(th);
      view_matrix(m, g_cl * c + g_sl * sn, g_sl * c - g_cl * sn);
      col = s->used ? 0x2b29 : s->tracked ? 0x4a44 : 0x2965;
      for (i = 0; i < NORB; i++)
        {
          const int16_t *o = g_orb[p][i];
          int X = (o[0] * m[0][0] + o[1] * m[0][1]) >> 14;
          int Y = (o[0] * m[1][0] + o[1] * m[1][1] + o[2] * m[1][2]) >> 14;
          int Z = o[0] * m[2][0] + o[1] * m[2][1] + o[2] * m[2][2];
          int sx = v->cx + ((X * v->r) >> 14);
          int sy = v->cy + ((-Y * v->r) >> 14);

          if (Z < 0)
            {
              if ((uint32_t)(X * X) + (uint32_t)(Y * Y) >= 1u << 28)
                {
                  plot(fb, v, sx, sy, col);        /* not behind the disc */
                }
            }
          else
            {
              px[nfront] = (int16_t)sx;
              py[nfront] = (int16_t)sy;
              pc[nfront] = col;
              nfront++;
            }
        }
    }

  if (v->pixmode)
    {
      earth_fast(fb, v);
    }
  else
    {
      base = fb + (v->cy - v->r) * v->w + v->cx - v->r;
      for (i = 0; i < g_ntab; i++)
        {
          const struct gpix *g = &g_tab[i];
          uint16_t c = g_earth_tex[g->v * TEX_W + ((g->u + spin) & (TEX_W - 1))];
          base[g->off] = shade565(c, g_light_on ?
                                  (g->shade * light((g->nx * g_sx + g->ny * g_sy +
                                                     g->nz * g_sz) >> 7)) >> 8 :
                                  g->shade);
        }
    }

  for (i = 0; i < nfront; i++)
    {
      plot(fb, v, px[i], py[i], pc[i]);
    }

  /* receiver position + lines to the satellites in the fix */

  out->me_vis = 0;
  if (n->last_good.valid)
    {
      float mx, my, mz = project(v, n->last_good.ecef, &mx, &my, 0);

      if (mz > 0)
        {
          out->me_vis = 1;
          out->me_x = (int16_t)mx;
          out->me_y = (int16_t)my;
        }

      if (v->show_rings)
        {
          range_rings(fb, v, n);
        }

      for (p = 1; p < GNAV_NSAT && mz > 0 && v->show_tracked; p++)
        {
          const struct gnav_sat *s = &n->sat[p];
          float sx, sy, z;

          if (!s->used)
            {
              continue;
            }

          z = project(v, sv_pos(p, &s->eph, n->tow), &sx, &sy, 1);
          if (!hidden(v, sx, sy, z))
            {
              line(fb, v, (int)mx, (int)my, (int)sx, (int)sy, 0x2c6a, 1);
            }
        }

      if (mz > 0)
        {
          if (v->pulse)
            {
              int pr = 5 + v->pulse / 12;            /* expanding ring */
              int k;
              for (k = 0; k < 360; k += 4)
                {
                  plot(fb, v, (int)mx + pr * g_cos[k] / 16384,
                       (int)my + pr * sin_deg(k) / 16384, 0xfbef);
                }
            }

          dot(fb, v, (int)mx, (int)my, 4, 0xffff);
          dot(fb, v, (int)mx, (int)my, 3, 0xf8a3);   /* red pin */
        }
    }

  /* satellites */

  for (p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *s = &n->sat[p];
      float sx, sy, z;

      if (!shown(v, s))
        {
          continue;
        }

      z = project(v, sv_pos(p, orbit_of(s), n->tow), &sx, &sy, 1);
      if (hidden(v, sx, sy, z))
        {
          continue;
        }

      dot(fb, v, (int)sx, (int)sy, 4, z >= 0 ? satcol(s)
                                             : shade565(satcol(s), 140));
      out->sat[p].vis = 1;
      out->sat[p].x = (int16_t)sx;
      out->sat[p].y = (int16_t)sy;
    }
}

#endif /* CONFIG_EXAMPLES_NUVIGPS */
