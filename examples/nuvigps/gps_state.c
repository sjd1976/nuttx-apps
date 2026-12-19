/****************************************************************************
 * apps/examples/nuvigps/gps_state.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi 1390 GPS warm-start state (see gps_state.h).  Portable C, no OS
 * calls; never prints the position.
 ****************************************************************************/

#include <math.h>
#include <stddef.h>
#include <string.h>

#include "gps_state.h"

#define GST_MAGIC    0x47333147u           /* "G13G" */
#define GST_VERSION  1
#define C_LIGHT      299792458.0
#define L1_HZ        1575.42e6
#define D2R          (3.14159265358979323846 / 180.0)

/* Channel frequency = offset + gst_dop_sign * (-range rate / lambda).
 * +1 from the first outdoor log (tools/nuvi1390/gpssim/replay1390 --warm picks the
 * sign with the smaller spread and prints both).
 */

int gst_dop_sign = 1;

struct gst_hdr
{
  uint32_t magic;
  uint16_t version;
  uint16_t hdrsize;
  uint32_t bodysize;                 /* sizeof(struct gst) when written */
  uint32_t crc;                      /* CRC-32 of the body */
};

static uint32_t crc32_(const uint8_t *p, int n)
{
  uint32_t c = 0xffffffffu;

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

int gst_serialize(const struct gst *s, uint8_t *buf, int max)
{
  struct gst_hdr h;
  int n = (int)(sizeof(h) + sizeof(*s));

  if (n > max)
    {
      return -1;
    }

  h.magic = GST_MAGIC;
  h.version = GST_VERSION;
  h.hdrsize = sizeof(h);
  h.bodysize = sizeof(*s);
  h.crc = crc32_((const uint8_t *)s, sizeof(*s));
  memcpy(buf, &h, sizeof(h));
  memcpy(buf + sizeof(h), s, sizeof(*s));
  return n;
}

int gst_parse(struct gst *s, const uint8_t *buf, int len)
{
  struct gst_hdr h;

  if (len < (int)sizeof(h))
    {
      return -1;
    }

  memcpy(&h, buf, sizeof(h));
  if (h.magic != GST_MAGIC || h.version != GST_VERSION ||
      h.hdrsize != sizeof(h) || h.bodysize != sizeof(*s) ||
      len < (int)(sizeof(h) + sizeof(*s)) ||
      crc32_(buf + sizeof(h), sizeof(*s)) != h.crc)
    {
      return -1;
    }

  memcpy(s, buf + sizeof(h), sizeof(*s));
  return s->valid ? 0 : -1;
}

void gst_capture(struct gst *s, const struct gnav *n)
{
  s->valid = 1;
  s->week = n->week;
  s->tow = n->tow;
  if (n->last_good.valid)
    {
      s->pos_valid = 1;
      memcpy(s->ecef, n->last_good.ecef, sizeof(s->ecef));
    }

  /* keep what we had for satellites the session did not (re)decode */

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      if (n->sat[p].eph.valid)
        {
          s->eph[p] = n->sat[p].eph;
          s->eph_mask |= 1u << p;
        }

      if (n->sat[p].alm.valid)
        {
          s->alm[p] = n->sat[p].alm;
          s->alm_mask |= 1u << p;
        }
    }
}

int gst_apply(const struct gst *s, struct gnav *n)
{
  int ne = 0;

  if (!s->valid)
    {
      return 0;
    }

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      if ((s->eph_mask & (1u << p)) && s->eph[p].valid)
        {
          n->sat[p].eph = s->eph[p];
          ne++;
        }

      if ((s->alm_mask & (1u << p)) && s->alm[p].valid)
        {
          if (!n->sat[p].alm.valid)
            {
              n->nalm++;
            }

          n->sat[p].alm = s->alm[p];
        }
    }

  return ne;
}

/* seconds from a to b within a week, wrapped to +-half a week */

static double tow_diff(double b, double a)
{
  double d = fmod(b - a, 604800.0);

  if (d > 302400.0)
    {
      d -= 604800.0;
    }
  else if (d < -302400.0)
    {
      d += 604800.0;
    }

  return d;
}

int gst_age_check(struct gnav *n)
{
  int dropped = 0;

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      struct gnav_eph *e = &n->sat[p].eph;
      double age;

      if (!e->valid)
        {
          continue;
        }

      if (n->week >= 0 && e->week > 0)
        {
          age = (n->week - e->week) * 604800.0 + (n->tow - e->toe);
        }
      else
        {
          age = tow_diff(n->tow, e->toe);   /* week unknown: same week */
        }

      if (fabs(age) > GST_EPH_MAX_AGE)
        {
          e->valid = 0;
          dropped++;
        }
    }

  return dropped;
}

/* range rate of a satellite seen from rx at GPS time t (m/s, receiver at
 * rest)
 */

static double range_rate(const struct gnav_eph *e, double t,
                         const double rx[3])
{
  double a[3], b[3], d[3], r = 0, rr = 0;

  gnav_sv_pos(e, t - 0.5, a);
  gnav_sv_pos(e, t + 0.5, b);
  for (int k = 0; k < 3; k++)
    {
      d[k] = (a[k] + b[k]) / 2 - rx[k];
      r += d[k] * d[k];
    }

  r = sqrt(r);
  for (int k = 0; k < 3; k++)
    {
      rr += (b[k] - a[k]) * d[k] / r;
    }

  return rr;
}

static void sort_d(double *v, int n)
{
  for (int i = 1; i < n; i++)
    {
      double x = v[i];
      int j = i - 1;

      while (j >= 0 && v[j] > x)
        {
          v[j + 1] = v[j];
          j--;
        }

      v[j + 1] = x;
    }
}

int gst_nco_update(struct gst *s, const struct gnav *n)
{
  double off[GNAV_NSAT];
  int k = 0;
  int usefix = n->fix.valid;
  double m;

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_sat *sv = &n->sat[p];

      if (!sv->tracked || sv->doppler == 0)
        {
          continue;
        }

      if (usefix)
        {
          if (!sv->eph.valid)
            {
              continue;
            }

          off[k++] = sv->doppler - gst_dop_sign *
                     (-range_rate(&sv->eph, n->fix.tow, n->fix.ecef) *
                      L1_HZ / C_LIGHT);
        }
      else
        {
          off[k++] = sv->doppler;           /* Doppler averages out */
        }
    }

  if (k < (usefix ? 4 : 3))
    {
      return 0;
    }

  sort_d(off, k);
  m = k & 1 ? off[k / 2] : (off[k / 2 - 1] + off[k / 2]) / 2;

  /* a fix-based estimate replaces a coarse one; then a slow average */

  if (!s->nco_valid || (usefix && s->nco_n < 0))
    {
      s->nco = m;
      s->nco_n = usefix ? 1 : -1;           /* < 0: coarse (no fix) */
    }
  else if (usefix || s->nco_n < 0)
    {
      s->nco += (m - s->nco) * 0.1;
      if (usefix && s->nco_n < 1000)
        {
          s->nco_n++;
        }
    }

  s->nco_valid = 1;
  return 1;
}

int gst_order(const struct gst *s, uint8_t order[33])
{
  double el[GNAV_NSAT];
  int used[GNAV_NSAT];
  double lat, lon, h, sl, cl, so, co;
  int n = 0;

  memset(order, 0, 33);
  if (!s->valid || !s->pos_valid)
    {
      return 0;
    }

  gnav_ecef2lla(s->ecef, &lat, &lon, &h);
  sl = sin(lat * D2R); cl = cos(lat * D2R);
  so = sin(lon * D2R); co = cos(lon * D2R);

  for (int p = 1; p < GNAV_NSAT; p++)
    {
      const struct gnav_eph *e = NULL;
      double sp[3], dx, dy, dz, ee, nn, u;

      el[p] = -90;
      used[p] = 0;
      if ((s->eph_mask & (1u << p)) && s->eph[p].valid)
        {
          e = &s->eph[p];
        }
      else if ((s->alm_mask & (1u << p)) && s->alm[p].valid &&
               s->alm[p].health == 0)
        {
          e = &s->alm[p];
        }

      if (e == NULL)
        {
          continue;
        }

      gnav_sv_pos(e, s->tow, sp);
      dx = sp[0] - s->ecef[0];
      dy = sp[1] - s->ecef[1];
      dz = sp[2] - s->ecef[2];
      ee = -so * dx + co * dy;
      nn = -sl * co * dx - sl * so * dy + cl * dz;
      u = cl * co * dx + cl * so * dy + sl * dz;
      el[p] = atan2(u, sqrt(ee * ee + nn * nn)) / D2R;
    }

  for (;;)
    {
      int best = 0;

      for (int p = 1; p < GNAV_NSAT; p++)
        {
          if (!used[p] && el[p] > 0 && (best == 0 || el[p] > el[best]))
            {
              best = p;
            }
        }

      if (best == 0)
        {
          break;
        }

      used[best] = 1;
      order[n++] = (uint8_t)best;
    }

  return n;
}
