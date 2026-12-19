/****************************************************************************
 * apps/examples/nuvigps/gps_sta_meas.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * See gps_sta_meas.h.  Block format: docs/nuvi1390_gps.md.
 *
 * Per channel record the coprocessor gives the time since the start of the
 * current 600-ms navigation word (word-synchronised, +0x0c == 1) or of the
 * current 20-ms bit (+0x0c == 0): whole ms (+0x02) + code phase (+0x04, in
 * 1/1614809592 ms).  That is the satellite's transmit time modulo 0.6 s (or
 * 0.02 s), sampled at the block's tick (+0x180).  The missing multiple of
 * 0.6 s comes from the subframes: a subframe's HOW TOW is the transmit time
 * of its end, which is a word boundary; it is tied to the latest boundary
 * of that PRN received before the subframe was drained (delivery latency
 * must stay below 0.6 s - the backend drains every 250 ms).  From then on
 * the PRN's word boundaries are counted in ticks ("anchor").  Satellites
 * without an anchor are resolved against the others (all transmit times of
 * one epoch lie within ~30 ms of each other), and once there is a fix,
 * against the predicted transmit time (that also resolves bit-sync-only
 * channels, 20-ms ambiguity).
 *
 * Live-confirmed (outdoor log 2026-12-18, 5 PRNs, 109 subframes):
 *  A1 ms + code COUNTS DOWN: it is the time UNTIL the next word (bit)
 *     boundary, sampled at the block tick (+0x180): it changes by
 *     -1 s (mod 0.6) per second.  frac (time since the boundary) =
 *     mod - value.  (The first version assumed "since": every fraction had
 *     the wrong sign and the solver rejected every epoch.)
 *  A2 word boundaries are aligned to the subframe edges (IS-GPS-200: yes).
 *  A3 the 0x16 subframe record carries its own receive tick at +0x2c: the
 *     PRN's subframe-end boundary is received 19 ms after it, for every
 *     PRN alike ((value + (tick - tag)) mod 0.6 = 0.0189 s on all 5 PRNs;
 *     the common offset goes into the clock bias).  gsm_subframe() takes
 *     that tag and ties the HOW TOW to the boundary nearest to it, so the
 *     drain latency no longer matters.
 *  A4 Doppler = s32 (+0x08) * 4092 / 2^22 Hz (display only, not in the fix).
 *  A5 C/N0 = 10 log10(power +0x14) (only gates GSM_MIN_CN0).
 *  The +0x184 "ms counter" and the subframe tag words are not used.
 ****************************************************************************/

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gps_sta_meas.h"

#define C_LIGHT     299792458.0
#define WORD_S      0.6
#define BIT_S       0.02
#define WEEK_S      604800.0
#define FIX_MAX_AGE 30.0                  /* s: predict from a recent fix only */

#ifndef GSM_MIN_CN0
#  define GSM_MIN_CN0 20
#endif

struct prn_s
{
  uint8_t  m_ok;                          /* last word-synced record */
  uint32_t m_tick;
  double   m_frac;                        /* s since the word start */
  uint8_t  pend;                          /* subframe not yet tied */
  uint32_t pend_tick;
  double   pend_tow;
  uint8_t  anch;                          /* boundary rx at a_tick = a_tow */
  uint32_t a_tick;
  double   a_tow;
};

static struct
{
  struct prn_s p[GNAV_NSAT];
  int      fix_ok;
  uint32_t fix_tick;
  double   fix_tow;
  double   fix_pos[3];
} g;

static double tick_s(uint32_t a, uint32_t b)      /* seconds a - b */
{
  return (int32_t)(a - b) / GSM_TICKS_S;
}

static double wrapw(double t)
{
  t = fmod(t, WEEK_S);
  return t < 0 ? t + WEEK_S : t;
}

/* x reduced to [-m/2, m/2) */

static double wrapm(double x, double m)
{
  return x - m * floor(x / m + 0.5);
}

static uint32_t le32(const uint8_t *b)
{
  return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t le16(const uint8_t *b)
{
  return b[0] | b[1] << 8;
}

void gsm_reset(void)
{
  memset(&g, 0, sizeof(g));
}

/* Tie a pending subframe end to the word boundary nearest to its tag */

static void tie(FAR struct prn_s *p)
{
  double b0;
  double j;

  if (!p->pend || !p->m_ok)
    {
      return;
    }

  b0 = -p->m_frac;                        /* boundary, s rel. to m_tick */
  j = floor((tick_s(p->pend_tick, p->m_tick) - b0) / WORD_S + 0.5);
  p->a_tick = p->m_tick + (uint32_t)(int32_t)lround((b0 + j * WORD_S) *
                                                   GSM_TICKS_S);
  p->a_tow = p->pend_tow;
  p->anch = 1;
  p->pend = 0;
}

void gsm_subframe(int prn, const uint32_t w[10], uint32_t tag_tick)
{
  FAR struct prn_s *p;

  if (prn < 1 || prn >= GNAV_NSAT)
    {
      return;
    }

  p = &g.p[prn];
  p->pend = 1;
  p->pend_tick = tag_tick;
  p->pend_tow = wrapw((w[1] >> 7) * 6.0);  /* end of this subframe */
  tie(p);
}

static int cmpd(const void *a, const void *b)
{
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

int gsm_block(FAR struct gnav *nav, const uint8_t *blk,
              FAR struct gsm_stats *st)
{
  uint32_t tick = le32(blk + 0x180);
  uint32_t mask = le32(blk + 0x18c);
  struct
  {
    int prn, sync, cn0, ok;
    double frac, tx;
  } r[GNAV_NCH];
  double ref[GNAV_NCH];
  int nr = 0, nref = 0, i;
  struct gsm_stats s0;

  if (st == NULL)
    {
      st = &s0;
    }

  memset(st, 0, sizeof(*st));
  for (i = 1; i < GNAV_NSAT; i++)
    {
      nav->sat[i].tracked = 0;
      nav->sat[i].used = 0;
    }

  /* records -> fraction of the word/bit, anchored transmit times */

  for (int ch = 0; ch < GNAV_NCH; ch++)
    {
      const uint8_t *m = blk + 0x18 * ch;
      int prn = le16(m);
      int32_t pwr = (int32_t)le32(m + 0x14);
      double ms;

      if (!(mask & (1u << ch)) || prn < 1 || prn >= GNAV_NSAT)
        {
          continue;
        }

      ms = le16(m + 2) + le32(m + 4) / GSM_CODE_UNIT;
      r[nr].prn = prn;
      r[nr].sync = le16(m + 0xc) == 1;
      {
        double mod = r[nr].sync ? WORD_S : BIT_S;
        double left = fmod(ms / 1000.0, mod);   /* until the boundary (A1) */

        r[nr].frac = left > 0 ? mod - left : 0;
      }
      r[nr].cn0 = pwr > 0 ? (int)lround(10.0 * log10((double)pwr)) : 0;
      r[nr].ok = 0;

      nav->sat[prn].ch = ch + 1;
      nav->sat[prn].cn0 = r[nr].cn0 > 99 ? 99 : r[nr].cn0;
      nav->sat[prn].doppler = (int32_t)le32(m + 8) * (4092.0 / 4194304.0);
      nav->sat[prn].seen_epoch = nav->epochs;
      st->nrec++;

      if (r[nr].sync)
        {
          FAR struct prn_s *p = &g.p[prn];

          st->nword++;
          p->m_ok = 1;
          p->m_tick = tick;
          p->m_frac = r[nr].frac;
          tie(p);
          if (p->anch)
            {
              double el = tick_s(tick, p->a_tick) - r[nr].frac;
              double n = floor(el / WORD_S + 0.5);

              r[nr].tx = wrapw(p->a_tow + n * WORD_S + r[nr].frac);
              r[nr].ok = 1;
              st->by_anchor++;
              ref[nref++] = r[nr].tx;
            }
        }

      nr++;
    }

  /* the rest: from a recent fix (20/600 ms), else from the anchored ones */

  for (i = 0; i < nr; i++)
    {
      FAR const struct gnav_sat *s = &nav->sat[r[i].prn];
      double mod = r[i].sync ? WORD_S : BIT_S;

      if (r[i].ok)
        {
          continue;
        }

      if (g.fix_ok && s->eph.valid &&
          fabs(tick_s(tick, g.fix_tick)) < FIX_MAX_AGE)
        {
          double t_rx = g.fix_tow + tick_s(tick, g.fix_tick);
          double sp[3], pred, d2 = 0;

          gnav_sv_pos(&s->eph, wrapw(t_rx - 0.075), sp);
          for (int k = 0; k < 3; k++)
            {
              d2 += (sp[k] - g.fix_pos[k]) * (sp[k] - g.fix_pos[k]);
            }

          pred = t_rx - sqrt(d2) / C_LIGHT + s->eph.af0;
          r[i].tx = wrapw(pred + wrapm(r[i].frac - pred, mod));
          r[i].ok = 1;
          st->by_fix++;
        }
      else if (nref > 0 && r[i].sync)
        {
          double med;

          qsort(ref, nref, sizeof(ref[0]), cmpd);
          med = ref[nref / 2];
          r[i].tx = wrapw(med + wrapm(r[i].frac - med, WORD_S));
          r[i].ok = 1;
          st->by_ref++;
        }
      else
        {
          st->unresolved++;
        }
    }

  /* to the solver */

  nav->nmeas = 0;
  for (i = 0; i < nr; i++)
    {
      if (r[i].ok && r[i].cn0 >= GSM_MIN_CN0 && nav->nmeas < GNAV_NCH)
        {
          nav->sat[r[i].prn].tracked = 1;
          nav->mprn[nav->nmeas] = (uint8_t)r[i].prn;
          nav->mtx[nav->nmeas] = r[i].tx;
          nav->nmeas++;
        }
    }

  st->nmeas = nav->nmeas;
  gnav_solve(nav);
  if (nav->fix.valid)
    {
      g.fix_ok = 1;
      g.fix_tick = tick;
      g.fix_tow = nav->fix.tow;
      memcpy(g.fix_pos, nav->fix.ecef, sizeof(g.fix_pos));
      nav->tow = nav->fix.tow;
      st->fix = 1;
    }

  return nav->nmeas;
}
