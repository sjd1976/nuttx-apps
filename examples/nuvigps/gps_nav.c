/****************************************************************************
 * apps/examples/nuvigps/gps_nav.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * See gps_nav.h.  IS-GPS-200 formulas, ported from the project's earlier
 * host-side Python decoder/solver and verified against raw logs on the host
 * (tools/gpsnav_host).
 ****************************************************************************/

#include <math.h>
#include <string.h>

#include "gps_nav.h"

#define C_LIGHT    299792458.0
#define MU         3.986005e14
#define OMEGA_E    7.2921151467e-5
#define GPS_PI     3.1415926535898
#define D2R        (GPS_PI / 180.0)
#define F_REL      (-4.442807633e-10)
#define L1_HZ      1575.42e6

/* ---- small helpers -------------------------------------------------- */

static uint8_t unscr(uint8_t c)
{
  return (uint8_t)(((c << 5) | (c >> 3)) ^ 0x59);
}

static uint32_t u32hl(const uint8_t *u)    /* core u32 = hi16, lo16 (LE) */
{
  return ((uint32_t)(u[0] | u[1] << 8) << 16) | (uint32_t)(u[2] | u[3] << 8);
}

static double wrap_week(double t)
{
  if (t > 302400.0)
    {
      return t - 604800.0;
    }

  if (t < -302400.0)
    {
      return t + 604800.0;
    }

  return t;
}

/* ---- navigation subframes ------------------------------------------- */

static const uint32_t g_parmask[6] =
{
  /* data bits d1..d24 (d1 = bit 23) taking part in D25..D30 */

  0xec7cd2, 0x763e69, 0xbb1f34, 0x5d8f9a, 0xaec7cd, 0x2dea27
};

static int parity(uint32_t d, int p29, int p30)
{
  static const uint8_t lead[6] = { 0, 1, 0, 1, 1, 0 };   /* 0 = D29*, 1 = D30* */
  int out = 0;
  int k;

  for (k = 0; k < 6; k++)
    {
      uint32_t x = d & g_parmask[k];
      int v = lead[k] ? p30 : p29;

      x ^= x >> 16;
      x ^= x >> 8;
      x ^= x >> 4;
      x ^= x >> 2;
      x ^= x >> 1;
      out = out << 1 | ((v ^ (int)x) & 1);
    }

  return out;
}

/* 0x2b payload -> 10 words (24 data bits); returns a mask of the
 * parity-good words (bit i = word i + 1).
 */

static int sf_words(const uint8_t *u, uint32_t w[10])
{
  int good = 0, p29 = 0, p30 = 0;
  int i;

  for (i = 0; i < 10; i++)
    {
      const uint8_t *b = u + 6 + 4 * i;
      uint32_t v = (uint32_t)b[0] << 24 | (uint32_t)b[3] << 16 |
                   (uint32_t)b[2] << 8 | b[1];
      uint32_t d = v >> 8;
      int par = v & 63;

      good |= (parity(d, p29, p30) == par) << i;
      w[i] = d;
      p29 = par >> 1 & 1;
      p30 = par & 1;
    }

  return good;
}

/* field of n bits at 1-based data bit b of 1-based word wd */

static uint32_t bits(const uint32_t *w, int wd, int b, int n)
{
  uint32_t v = 0;
  int k;

  for (k = 0; k < n; k++)
    {
      int wi = (b - 1 + k) / 24, bi = (b - 1 + k) % 24;
      v = v << 1 | ((w[wd - 1 + wi] >> (23 - bi)) & 1);
    }

  return v;
}

static double sbits(const uint32_t *w, int wd, int b, int n)
{
  uint32_t v = bits(w, wd, b, n);

  if (v >> (n - 1))
    {
      return (double)(int64_t)((int64_t)v - ((int64_t)1 << n));
    }

  return (double)v;
}

static int decode_eph(FAR struct gnav_sat *s)
{
  const uint32_t *a = s->sf[1], *b = s->sf[2], *c = s->sf[3];
  struct gnav_eph e;

  memset(&e, 0, sizeof(e));
  e.week   = (int)bits(a, 3, 1, 10) + 2048;
  e.health = (int)bits(a, 3, 17, 6);
  e.tgd    = sbits(a, 7, 17, 8) * ldexp(1, -31);
  e.toc    = bits(a, 8, 9, 16) * 16.0;
  e.af2    = sbits(a, 9, 1, 8) * ldexp(1, -55);
  e.af1    = sbits(a, 9, 9, 16) * ldexp(1, -43);
  e.af0    = sbits(a, 10, 1, 22) * ldexp(1, -31);
  e.iode   = (int)bits(b, 3, 1, 8);
  e.crs    = sbits(b, 3, 9, 16) * ldexp(1, -5);
  e.dn     = sbits(b, 4, 1, 16) * ldexp(1, -43) * GPS_PI;
  e.m0     = sbits(b, 4, 17, 32) * ldexp(1, -31) * GPS_PI;
  e.cuc    = sbits(b, 6, 1, 16) * ldexp(1, -29);
  e.e      = bits(b, 6, 17, 32) * ldexp(1, -33);
  e.cus    = sbits(b, 8, 1, 16) * ldexp(1, -29);
  e.sqrta  = bits(b, 8, 17, 32) * ldexp(1, -19);
  e.toe    = bits(b, 10, 1, 16) * 16.0;
  e.cic    = sbits(c, 3, 1, 16) * ldexp(1, -29);
  e.omega0 = sbits(c, 3, 17, 32) * ldexp(1, -31) * GPS_PI;
  e.cis    = sbits(c, 5, 1, 16) * ldexp(1, -29);
  e.i0     = sbits(c, 5, 17, 32) * ldexp(1, -31) * GPS_PI;
  e.crc    = sbits(c, 7, 1, 16) * ldexp(1, -5);
  e.w      = sbits(c, 7, 17, 32) * ldexp(1, -31) * GPS_PI;
  e.omegadot = sbits(c, 9, 1, 24) * ldexp(1, -43) * GPS_PI;
  e.idot   = sbits(c, 10, 9, 14) * ldexp(1, -43) * GPS_PI;

  /* subframes 2 and 3 must belong to the same issue; GPS orbit sanity */

  if (e.iode != (int)bits(c, 10, 1, 8) || fabs(e.sqrta - 5153.6) > 2.0 ||
      e.e > 0.05)
    {
      return 0;
    }

  e.valid = 1;
  s->eph = e;
  return 1;
}

/* Almanac page (subframe 4 pages 2-5/7-10 = PRN 25-32, subframe 5 pages
 * 1-24 = PRN 1-24), IS-GPS-200 20.3.3.5.1.2.  Stored as an ephemeris with
 * no harmonic corrections.
 */

static void decode_alm(FAR struct gnav *n, const uint32_t *w)
{
  int svid = (int)bits(w, 3, 3, 6);
  struct gnav_eph e;
  FAR struct gnav_sat *s;

  if (svid < 1 || svid > 32)
    {
      return;                                   /* other page types */
    }

  memset(&e, 0, sizeof(e));
  e.e        = bits(w, 3, 9, 16) * ldexp(1, -21);
  e.toe      = bits(w, 4, 1, 8) * 4096.0;
  e.toc      = e.toe;
  e.i0       = (0.3 + sbits(w, 4, 9, 16) * ldexp(1, -19)) * GPS_PI;
  e.omegadot = sbits(w, 5, 1, 16) * ldexp(1, -38) * GPS_PI;
  e.health   = (int)bits(w, 5, 17, 8);
  e.sqrta    = bits(w, 6, 1, 24) * ldexp(1, -11);
  e.omega0   = sbits(w, 7, 1, 24) * ldexp(1, -23) * GPS_PI;
  e.w        = sbits(w, 8, 1, 24) * ldexp(1, -23) * GPS_PI;
  e.m0       = sbits(w, 9, 1, 24) * ldexp(1, -23) * GPS_PI;
  {
    uint32_t a0 = bits(w, 10, 1, 8) << 3 | bits(w, 10, 20, 3);
    e.af0 = (a0 & 0x400 ? (double)a0 - 2048 : (double)a0) * ldexp(1, -20);
  }

  e.af1      = sbits(w, 10, 9, 11) * ldexp(1, -38);

  if (fabs(e.sqrta - 5153.6) > 30.0 || e.e > 0.05 || e.health == 0x3f)
    {
      return;                                   /* dummy / not in use */
    }

  e.valid = 1;
  s = &n->sat[svid];
  if (!s->alm.valid)
    {
      n->nalm++;
    }

  s->alm = e;
}

/* ---- orbit ----------------------------------------------------------- */

static double ecc_anom(FAR const struct gnav_eph *e, double tk)
{
  double a = e->sqrta * e->sqrta;
  double n = sqrt(MU / (a * a * a)) + e->dn;
  double m = e->m0 + n * tk;
  double ea = m;
  int i;

  for (i = 0; i < 10; i++)
    {
      ea = m + e->e * sin(ea);
    }

  return ea;
}

void gnav_sv_pos(FAR const struct gnav_eph *e, double t, double xyz[3])
{
  double a = e->sqrta * e->sqrta;
  double tk = wrap_week(t - e->toe);
  double ea = ecc_anom(e, tk);
  double v = atan2(sqrt(1 - e->e * e->e) * sin(ea), cos(ea) - e->e);
  double phi = v + e->w;
  double s2 = sin(2 * phi), c2 = cos(2 * phi);
  double u = phi + e->cus * s2 + e->cuc * c2;
  double r = a * (1 - e->e * cos(ea)) + e->crs * s2 + e->crc * c2;
  double i = e->i0 + e->cis * s2 + e->cic * c2 + e->idot * tk;
  double x = r * cos(u), y = r * sin(u);
  double om = e->omega0 + (e->omegadot - OMEGA_E) * tk - OMEGA_E * e->toe;

  xyz[0] = x * cos(om) - y * cos(i) * sin(om);
  xyz[1] = x * sin(om) + y * cos(i) * cos(om);
  xyz[2] = y * sin(i);
}

void gnav_ecef2lla(const double x[3], double *lat, double *lon, double *h)
{
  const double a = 6378137.0, f = 1 / 298.257223563;
  double e2 = f * (2 - f);
  double p = sqrt(x[0] * x[0] + x[1] * x[1]);
  double la = atan2(x[2], p * (1 - e2));
  double hh = 0;
  int i;

  for (i = 0; i < 6; i++)
    {
      double sl = sin(la);
      double n = a / sqrt(1 - e2 * sl * sl);
      hh = p / cos(la) - n;
      la = atan2(x[2], p * (1 - e2 * n / (n + hh)));
    }

  *lat = la / D2R;
  *lon = atan2(x[1], x[0]) / D2R;
  *h = hh;
}

/* ---- least squares ------------------------------------------------------ */

static int invert4(double m[4][4], double inv[4][4])
{
  double a[4][8];
  int i, j, k;

  for (i = 0; i < 4; i++)
    {
      for (j = 0; j < 4; j++)
        {
          a[i][j] = m[i][j];
          a[i][j + 4] = i == j;
        }
    }

  for (k = 0; k < 4; k++)
    {
      int p = k;
      for (i = k + 1; i < 4; i++)
        {
          if (fabs(a[i][k]) > fabs(a[p][k]))
            {
              p = i;
            }
        }

      if (fabs(a[p][k]) < 1e-12)
        {
          return -1;
        }

      if (p != k)
        {
          for (j = 0; j < 8; j++)
            {
              double t = a[k][j];
              a[k][j] = a[p][j];
              a[p][j] = t;
            }
        }

      for (i = 0; i < 4; i++)
        {
          if (i != k)
            {
              double f = a[i][k] / a[k][k];
              for (j = 0; j < 8; j++)
                {
                  a[i][j] -= f * a[k][j];
                }
            }
        }
    }

  for (i = 0; i < 4; i++)
    {
      for (j = 0; j < 4; j++)
        {
          inv[i][j] = a[i][j + 4] / a[i][i];
        }
    }

  return 0;
}

/* Satellite position at transmit time and clock correction */

static void sv_at(FAR const struct gnav_eph *e, double t_tx, double xyz[3],
                  double *dt_sv)
{
  double dt = wrap_week(t_tx - e->toc);
  double d = e->af0 + e->af1 * dt + e->af2 * dt * dt - e->tgd;
  double tt = t_tx - d;
  double ea = ecc_anom(e, wrap_week(tt - e->toe));

  d += F_REL * e->e * e->sqrta * sin(ea);
  tt = t_tx - d;
  gnav_sv_pos(e, tt, xyz);
  *dt_sv = d;
}

static void solve(FAR struct gnav *n)
{
  FAR struct gnav_fix *f = &n->fix;
  double x[4] = { 0, 0, 0, 0 };            /* x, y, z, clock (m) */
  double svp[GNAV_NCH][3], tts[GNAV_NCH], res[GNAV_NCH], h[GNAV_NCH][4];
  double t_rx;
  int m = 0, it, i, j, k;
  uint8_t prn[GNAV_NCH];
  double tx[GNAV_NCH];

  f->valid = 0;
  for (i = 0; i < n->nmeas; i++)
    {
      FAR struct gnav_sat *s = &n->sat[n->mprn[i]];
      if (s->eph.valid && s->eph.health == 0)
        {
          prn[m] = n->mprn[i];
          tx[m] = n->mtx[i];
          m++;
        }
    }

  f->nsv = m;
  if (m < 4)
    {
      return;
    }

  if (n->last_good.valid)                  /* start from the last fix */
    {
      x[0] = n->last_good.ecef[0];
      x[1] = n->last_good.ecef[1];
      x[2] = n->last_good.ecef[2];
    }

  t_rx = tx[0];
  for (i = 1; i < m; i++)
    {
      if (tx[i] > t_rx)
        {
          t_rx = tx[i];
        }
    }

  t_rx += 0.075;

  for (i = 0; i < m; i++)
    {
      double dt_sv;
      sv_at(&n->sat[prn[i]].eph, tx[i], svp[i], &dt_sv);
      tts[i] = tx[i] - dt_sv;
    }

  for (it = 0; it < 12; it++)
    {
      double nn[4][4], b[4], inv[4][4], d[4];

      for (i = 0; i < m; i++)
        {
          double tau = t_rx - x[3] / C_LIGHT - tts[i];
          double th = OMEGA_E * tau;
          double sx = svp[i][0] * cos(th) + svp[i][1] * sin(th);
          double sy = -svp[i][0] * sin(th) + svp[i][1] * cos(th);
          double dx = sx - x[0], dy = sy - x[1], dz = svp[i][2] - x[2];
          double r = sqrt(dx * dx + dy * dy + dz * dz);

          res[i] = C_LIGHT * (t_rx - tts[i]) - x[3] - r;
          h[i][0] = -dx / r;
          h[i][1] = -dy / r;
          h[i][2] = -dz / r;
          h[i][3] = 1.0;
        }

      for (j = 0; j < 4; j++)
        {
          b[j] = 0;
          for (k = 0; k < 4; k++)
            {
              nn[j][k] = 0;
              for (i = 0; i < m; i++)
                {
                  nn[j][k] += h[i][j] * h[i][k];
                }
            }

          for (i = 0; i < m; i++)
            {
              b[j] += h[i][j] * res[i];
            }
        }

      if (invert4(nn, inv) < 0)
        {
          return;
        }

      for (j = 0; j < 4; j++)
        {
          d[j] = 0;
          for (k = 0; k < 4; k++)
            {
              d[j] += inv[j][k] * b[k];
            }

          x[j] += d[j];
        }

      if (fabs(d[0]) + fabs(d[1]) + fabs(d[2]) + fabs(d[3]) < 1e-3)
        {
          /* converged: DOP from the cofactor matrix, in local ENU */

          double lat, lon, alt, sl, cl, so, co, q[3][3], r[3][3];
          double rms = 0;

          gnav_ecef2lla(x, &lat, &lon, &alt);
          sl = sin(lat * D2R); cl = cos(lat * D2R);
          so = sin(lon * D2R); co = cos(lon * D2R);
          {
            double rr[3][3] =
            {
              { -so, co, 0 },                          /* east  */
              { -sl * co, -sl * so, cl },              /* north */
              { cl * co, cl * so, sl },                /* up    */
            };
            memcpy(r, rr, sizeof(r));
          }

          for (i = 0; i < 3; i++)
            {
              for (j = 0; j < 3; j++)
                {
                  q[i][j] = 0;
                  for (k = 0; k < 3; k++)
                    {
                      int l;
                      for (l = 0; l < 3; l++)
                        {
                          q[i][j] += r[i][k] * inv[k][l] * r[j][l];
                        }
                    }
                }
            }

          for (i = 0; i < m; i++)
            {
              rms += res[i] * res[i];
              n->sat[prn[i]].resid = (float)res[i];
              n->sat[prn[i]].used = 1;
            }

          f->rms = (float)sqrt(rms / m);
          f->hdop = (float)sqrt(q[0][0] + q[1][1]);
          f->vdop = (float)sqrt(q[2][2]);
          f->pdop = (float)sqrt(q[0][0] + q[1][1] + q[2][2]);
          f->ecef[0] = x[0];
          f->ecef[1] = x[1];
          f->ecef[2] = x[2];
          f->lat = lat;
          f->lon = lon;
          f->alt = alt;
          f->clk_m = x[3];
          f->tow = t_rx - x[3] / C_LIGHT;
          f->week = n->week;

          /* sanity: on/near the Earth, residuals sane */

          if (f->rms > 100 || alt < -1000 || alt > 20000)
            {
              return;
            }

          if (n->last_good.valid)
            {
              double de, dn2, dt = f->tow - n->last_good.tow;
              double dx = x[0] - n->last_good.ecef[0];
              double dy = x[1] - n->last_good.ecef[1];
              double dz = x[2] - n->last_good.ecef[2];

              de = r[0][0] * dx + r[0][1] * dy + r[0][2] * dz;
              dn2 = r[1][0] * dx + r[1][1] * dy + r[1][2] * dz;
              if (dt > 0.5 && dt < 10)
                {
                  f->speed = sqrt(de * de + dn2 * dn2) / dt;
                  f->heading = fmod(atan2(de, dn2) / D2R + 360.0, 360.0);
                }
            }

          f->valid = 1;
          n->fixes++;
          if (n->first_fix_epoch == 0)
            {
              n->first_fix_epoch = n->epochs;
            }

          n->last_good = *f;
          return;
        }
    }
}

/* Azimuth / elevation of every satellite with an ephemeris, seen from the
 * last good fix.
 */

static void update_azel(FAR struct gnav *n)
{
  double lat, lon, sl, cl, so, co;
  int p;

  if (!n->last_good.valid)
    {
      return;
    }

  lat = n->last_good.lat * D2R;
  lon = n->last_good.lon * D2R;
  sl = sin(lat); cl = cos(lat); so = sin(lon); co = cos(lon);

  for (p = 1; p < GNAV_NSAT; p++)
    {
      FAR struct gnav_sat *s = &n->sat[p];
      double dx, dy, dz, e, nn, u;

      if (!s->eph.valid)
        {
          continue;
        }

      gnav_sv_pos(&s->eph, n->tow, s->pos);
      dx = s->pos[0] - n->last_good.ecef[0];
      dy = s->pos[1] - n->last_good.ecef[1];
      dz = s->pos[2] - n->last_good.ecef[2];
      e = -so * dx + co * dy;
      nn = -sl * co * dx - sl * so * dy + cl * dz;
      u = cl * co * dx + cl * so * dy + sl * dz;
      s->el = (float)(atan2(u, sqrt(e * e + nn * nn)) / D2R);
      s->az = (float)fmod(atan2(e, nn) / D2R + 360.0, 360.0);
      s->el_valid = 1;
    }
}

/* One epoch from measurements a backend put in n->nmeas / mprn / mtx
 * (transmit times, GPS s of week): the nuvi 1390's gps_sta_meas.c.  Same
 * as the 52's end-of-epoch packet.
 */

void gnav_solve(FAR struct gnav *n)
{
  solve(n);
  update_azel(n);
}

/* ---- packets ------------------------------------------------------------ */

/* One navigation subframe of satellite prn: ten words of 24 source data
 * bits (parity already checked, data upright).  Returns 1 if taken.
 */

int gnav_subframe(FAR struct gnav *n, int prn, const uint32_t w[10])
{
  FAR struct gnav_sat *s;
  int sid = (w[1] >> 2) & 7;

  if (prn < 1 || prn > 32 || (w[0] >> 16) != 0x8b || sid < 1 || sid > 5)
    {
      return 0;
    }

  s = &n->sat[prn];
  s->subframes++;
  n->tow = (w[1] >> 7) * 6.0;
  if (sid >= 4)
    {
      decode_alm(n, w);
    }

  if (sid <= 3)
    {
      memcpy(s->sf[sid], w, sizeof(s->sf[sid]));
      s->sfhave |= 1 << sid;
      if (sid == 1)
        {
          n->week = (int)bits(w, 3, 1, 10) + 2048;
        }

      if ((s->sfhave & 0x0e) == 0x0e)
        {
          decode_eph(s);
        }
    }

  return 1;
}

/* Lowest C/N0 (dB-Hz) whose pseudorange enters the fix.  28 was too strict
 * (outdoor log 1: 20 adds 38 fixes in the weak tail, all within 24 m).
 */

#ifndef GNAV_MIN_CN0
#  define GNAV_MIN_CN0 20
#endif

static void on_packet(FAR struct gnav *n, uint8_t msg, const uint8_t *u,
                      int len)
{
  int p;

  switch (msg)
    {
      case 0x28:                                   /* epoch header */
        n->nmeas = 0;
        for (p = 1; p < GNAV_NSAT; p++)
          {
            n->sat[p].tracked = 0;
            n->sat[p].used = 0;
          }
        break;

      case 0x29:                                   /* channel record */
        if (len >= 0x22 && u[0] < GNAV_NCH && u[1] >= 1 && u[1] <= 32)
          {
            FAR struct gnav_sat *s = &n->sat[u[1]];
            uint32_t z = u32hl(u + 0x14), chips = u32hl(u + 0x18);
            int32_t dop = (int32_t)u32hl(u + 0x1e);

            s->cn0 = u[2];
            s->ch = u[0] + 1;
            s->seen_epoch = n->epochs;
            s->doppler = dop / 65536.0;
            if (z > 1000 && u[2] >= GNAV_MIN_CN0 && n->nmeas < GNAV_NCH)
              {
                s->tracked = 1;
                n->mprn[n->nmeas] = u[1];
                n->mtx[n->nmeas] = 1.5 * z +
                  (chips + (u[0x1c] | u[0x1d] << 8) / 65536.0) / 1.023e6;
                n->tow = n->mtx[n->nmeas];
                n->nmeas++;
              }
          }
        break;

      case 0x2b:                                   /* navigation subframe */
        if (len >= 46 && u[3] >= 1 && u[3] <= 32)
          {
            uint32_t w[10];
            int good = sf_words(u, w);

            /* Words 2-10 must all pass parity.  Only the TLM word may fail
             * (its D29* and D30* belong to the previous subframe) and it
             * carries no orbit data.  Accepting "9 of 10 good" let a
             * corrupted M0 into PRN 12's ephemeris (outdoor log 1:
             * 330 m error for 30 s).
             */

            if ((good & 0x3fe) == 0x3fe)
              {
                gnav_subframe(n, u[3], w);
              }
          }
        break;

      case 0x30:                                   /* end of epoch */
        solve(n);
        update_azel(n);
        break;

      default:
        break;
    }
}

void gnav_init(FAR struct gnav *n)
{
  memset(n, 0, sizeof(*n));
  n->week = -1;
}

uint32_t gnav_epoch_tick(FAR const struct gnav *n)
{
  return n->epoch_tick;
}

int gnav_feed(FAR struct gnav *n, FAR const uint8_t *p, int len,
              gnav_pkt_cb cb, void *arg)
{
  int epochs = 0;

  while (len > 0)
    {
      int take = (int)sizeof(n->buf) - n->blen;
      int i = 0;

      if (take > len)
        {
          take = len;
        }

      memcpy(n->buf + n->blen, p, take);
      n->blen += take;
      p += take;
      len -= take;

      for (;;)
        {
          int plen, k;
          uint8_t ck, *u = n->pl;

          while (i + 1 < n->blen && !(n->buf[i] == 0x04 && n->buf[i + 1] == 0x24))
            {
              i++;
            }

          if (i + 6 > n->blen)
            {
              break;
            }

          plen = (n->buf[i + 2] | n->buf[i + 3] << 8) & 0x3fff;
          if (plen < 9 || plen > (int)sizeof(n->buf))
            {
              i++;
              continue;
            }

          if (i + plen > n->blen)
            {
              break;
            }

          ck = 0;
          for (k = i + 2; k < i + plen - 3; k++)
            {
              ck ^= n->buf[k];
            }

          if (ck != n->buf[i + plen - 3])
            {
              n->badck++;
              i++;
              continue;
            }

          n->packets++;
          for (k = 0; k < plen - 9; k++)
            {
              u[k] = unscr(n->buf[i + 6 + k]);
            }

          if (n->buf[i + 4] == 0x2c && plen - 9 >= 4)
            {
              n->epochs++;
              n->epoch_tick = u32hl(u);
              epochs++;
            }

          on_packet(n, n->buf[i + 4], u, plen - 9);
          if (cb)
            {
              cb(arg, n->buf[i + 4], u, plen - 9);
            }

          i += plen;
        }

      memmove(n->buf, n->buf + i, n->blen - i);
      n->blen -= i;
    }

  return epochs;
}

/* ---- simulator ------------------------------------------------------------ */

/* A GPS-like constellation (6 planes x 5 satellites, 55 deg, circular,
 * 26,560 km) and a receiver at a fixed point.  Every call is one epoch:
 * satellites above 5 deg are acquired one by one, their "orbit data" becomes
 * available 30 s after lock, and synthetic pseudoranges (+ noise) go through
 * the real solver, so fix/DOP/residuals/az/el all come from the real code.
 */

static struct gnav_eph g_simeph[GNAV_NSAT];
static uint32_t g_simlock[GNAV_NSAT];        /* epoch of acquisition, 0 = no */
static uint32_t g_rand = 12345;

static double sim_noise(double amp)             /* uniform -amp..amp */
{
  g_rand = g_rand * 1103515245u + 12345u;
  return amp * (((g_rand >> 8) & 0xffff) / 32768.0 - 1.0);
}

void gnav_lla2ecef(double lat, double lon, double h, double x[3])
{
  const double a = 6378137.0, f = 1 / 298.257223563;
  double e2 = f * (2 - f);
  double sl = sin(lat * D2R), cl = cos(lat * D2R);
  double n = a / sqrt(1 - e2 * sl * sl);

  x[0] = (n + h) * cl * cos(lon * D2R);
  x[1] = (n + h) * cl * sin(lon * D2R);
  x[2] = (n * (1 - e2) + h) * sl;
}

void gnav_sim(FAR struct gnav *n, double lat, double lon, double alt,
              int week, double tow)
{
  double rx[3];
  int p, k, order[GNAV_NSAT], m = 0;

  if (!g_simeph[1].valid)
    {
      for (p = 1; p <= 30; p++)
        {
          struct gnav_eph *e = &g_simeph[p];
          int plane = (p - 1) / 5, slot = (p - 1) % 5;

          memset(e, 0, sizeof(*e));
          e->valid = 1;
          e->sqrta = 5153.6;
          e->i0 = 55.0 * D2R;
          e->omega0 = plane * 60.0 * D2R;
          e->m0 = (slot * 72.0 + plane * 15.0) * D2R;
          e->toe = tow;
          e->toc = tow;
          e->iode = 1;
        }
    }

  n->epochs++;
  n->week = week;
  n->tow = tow;
  gnav_lla2ecef(lat, lon, alt, rx);
  n->nmeas = 0;

  for (p = 1; p < GNAV_NSAT; p++)
    {
      FAR struct gnav_sat *s = &n->sat[p];
      double sp[3], dx, dy, dz, e, nn, u, el;
      double sl = sin(lat * D2R), cl = cos(lat * D2R);
      double so = sin(lon * D2R), co = cos(lon * D2R);

      s->tracked = 0;
      s->used = 0;
      if (!g_simeph[p].valid)
        {
          continue;
        }

      if (!s->alm.valid && n->epochs > 20)     /* "almanac collected" */
        {
          s->alm = g_simeph[p];
          n->nalm++;
        }

      gnav_sv_pos(&g_simeph[p], tow, sp);
      dx = sp[0] - rx[0];
      dy = sp[1] - rx[1];
      dz = sp[2] - rx[2];
      e = -so * dx + co * dy;
      nn = -sl * co * dx - sl * so * dy + cl * dz;
      u = cl * co * dx + cl * so * dy + sl * dz;
      el = atan2(u, sqrt(e * e + nn * nn)) / D2R;

      if (el < 5)
        {
          g_simlock[p] = 0;
          s->eph.valid = 0;
          if (s->ch)
            {
              s->cn0 = 3;
            }

          continue;
        }

      /* acquisition: one new satellite every 3 epochs after epoch 4 */

      if (g_simlock[p] == 0)
        {
          int locked = 0;
          for (k = 1; k < GNAV_NSAT; k++)
            {
              locked += g_simlock[k] != 0;
            }

          if (n->epochs < 4 || (n->epochs - 4) / 3 < (uint32_t)locked)
            {
              s->ch = (uint8_t)(p % 12 + 1);    /* "searching" */
              s->cn0 = (uint8_t)(8 + sim_noise(6) + 6);
              s->seen_epoch = n->epochs;
              continue;
            }

          g_simlock[p] = n->epochs;
        }

      order[m++] = p;
      s->cn0 = (uint8_t)(30 + 18 * sin(el * D2R) + sim_noise(1.5));
      s->seen_epoch = n->epochs;
      s->tracked = 1;
      s->doppler = sim_noise(3000);
      if (n->epochs - g_simlock[p] >= 30)
        {
          s->eph = g_simeph[p];                 /* "orbit data decoded" */
          s->subframes = (n->epochs - g_simlock[p]) / 6;
        }

      if (n->nmeas < GNAV_NCH)
        {
          double r = sqrt(dx * dx + dy * dy + dz * dz);
          double t_tx = tow - r / C_LIGHT;

          /* signal left the satellite earlier: recompute with Earth rotation */

          for (k = 0; k < 2; k++)
            {
              double th, sx, sy;

              gnav_sv_pos(&g_simeph[p], t_tx, sp);
              th = OMEGA_E * (tow - t_tx);
              sx = sp[0] * cos(th) + sp[1] * sin(th);
              sy = -sp[0] * sin(th) + sp[1] * cos(th);
              dx = sx - rx[0];
              dy = sy - rx[1];
              dz = sp[2] - rx[2];
              r = sqrt(dx * dx + dy * dy + dz * dz);
              t_tx = tow - r / C_LIGHT;
            }

          n->mprn[n->nmeas] = (uint8_t)p;
          n->mtx[n->nmeas] = t_tx + sim_noise(4.0) / C_LIGHT;
          n->nmeas++;
        }
    }

  (void)order;
  solve(n);
  update_azel(n);
}
