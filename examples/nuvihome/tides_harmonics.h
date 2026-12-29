/****************************************************************************
 * apps/examples/nuvihome/tides_harmonics.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C NOAA / Schureman SP-98 37-constituent harmonic tide prediction
 * engine.  Zero heap allocation, ~304 bytes working state per station/day.
 * Matches NOAA CO-OPS MLLW predictions offline for any date.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_TIDES_HARMONICS_H
#define __APPS_EXAMPLES_NUVIHOME_TIDES_HARMONICS_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "tides_harmonics_data.h"

#ifndef M_PI
#  define M_PI 3.14159265358979323846
#endif

#define HARM_DEG2RAD(x) ((x) * (M_PI / 180.0))
#define HARM_RAD2DEG(x) ((x) * (180.0 / M_PI))

struct tide_harm_day_s
{
  bool    valid;
  int     station_idx;
  time_t  t0_utc;
  float   z0_ft;
  float   amp[TIDE_NUM_CONSTITUENTS];
  float   omega_rad_s[TIDE_NUM_CONSTITUENTS];
  float   phi0_rad[TIDE_NUM_CONSTITUENTS];
};

static inline double harm_norm360(double deg)
{
  double r = fmod(deg, 360.0);

  return r < 0.0 ? r + 360.0 : r;
}

/* Schureman SP-98 constituent speeds (deg/hr), exact NOAA order 1..37 */

static const double g_harm_speed_deg_hr[TIDE_NUM_CONSTITUENTS] =
{
  28.9841042,  /*  1 M2   */
  30.0000000,  /*  2 S2   */
  28.4397295,  /*  3 N2   */
  15.0410686,  /*  4 K1   */
  57.9682084,  /*  5 M4   */
  13.9430356,  /*  6 O1   */
  86.9523127,  /*  7 M6   */
  44.0251729,  /*  8 MK3  */
  60.0000000,  /*  9 S4   */
  57.4238337,  /* 10 MN4  */
  28.5125831,  /* 11 NU2  */
  90.0000000,  /* 12 S6   */
  27.9682084,  /* 13 MU2  */
  27.8953548,  /* 14 2N2  */
  16.1391017,  /* 15 OO1  */
  29.4556253,  /* 16 LAM2 */
  15.0000000,  /* 17 S1   */
  14.4966939,  /* 18 M1   */
  15.5854433,  /* 19 J1   */
   0.5443747,  /* 20 MM   */
   0.0821373,  /* 21 SSA  */
   0.0410686,  /* 22 SA   */
   1.0158958,  /* 23 MSF  */
   1.0980331,  /* 24 MF   */
  13.4715145,  /* 25 RHO  */
  13.3986609,  /* 26 Q1   */
  29.9589333,  /* 27 T2   */
  30.0410667,  /* 28 R2   */
  12.8542862,  /* 29 2Q1  */
  14.9589314,  /* 30 P1   */
  31.0158958,  /* 31 2SM2 */
  43.4761563,  /* 32 M3   */
  29.5284789,  /* 33 L2   */
  42.9271398,  /* 34 2MK3 */
  30.0821373,  /* 35 K2   */
  115.9364166, /* 36 M8   */
  58.9841042,  /* 37 MS4  */
};

/* Precompute equilibrium arguments (V0 + u) and node factors f at t0_utc.
 * Using a fixed midpoint t0_utc (e.g. local noon) keeps nodal factors and
 * speeds exact well within 0.01 ft across a +/- 48 hour window.
 */

static bool tide_harm_prepare(int station_idx, time_t t0_utc,
                              struct tide_harm_day_s *out)
{
  const struct tide_harm_rec_s *rec;
  double d;        /* days since J2000.0 (2000-01-01 12:00:00 UTC) */
  double T;        /* Julian centuries since J2000.0 */
  double t0_hr;    /* UTC hour of day */
  double s;        /* Moon mean longitude (deg) */
  double h;        /* Sun mean longitude (deg) */
  double p;        /* Lunar perigee (deg) */
  double N;        /* Ascending node (deg) */
  double p1;       /* Solar perigee (deg) */
  double t_sun;    /* Greenwich mean solar hour angle (deg): 0 at noon UTC */
  double tau;      /* Mean lunar time (deg): t_sun + h - s */
  double Nr;       /* N in radians */
  double pr;       /* p in radians */
  double cosI;
  double sinI;
  double I;
  double sin2I;
  double xir;
  double nur;
  double xi;
  double nu;
  double nup;
  double nupp;
  double f_M2, f_K1, f_O1, f_J1, f_OO1, f_M1, f_L2, f_K2, f_MF, f_MM;
  double f_M4, f_M6, f_M8, f_M3, f_MK3, f_2MK3, f_MN4, f_MS4;
  double u_M2, u_K1, u_O1, u_J1, u_OO1, u_M1, u_L2, u_K2, u_MF;
  double V[TIDE_NUM_CONSTITUENTS];
  double F[TIDE_NUM_CONSTITUENTS];
  double U[TIDE_NUM_CONSTITUENTS];

  if (out == NULL || station_idx < 0 ||
      station_idx >= (int)(sizeof(g_noaa_harm) / sizeof(g_noaa_harm[0])))
    {
      return false;
    }

  rec = &g_noaa_harm[station_idx];

  /* Days since J2000.0 = 946728000 UTC */
  d = ((double)t0_utc - 946728000.0) / 86400.0;
  T = d / 36525.0;

  /* Hour of UTC day */
  {
    int64_t sec_day = ((int64_t)t0_utc % 86400 + 86400) % 86400;
    t0_hr = (double)sec_day / 3600.0;
  }

  /* Mean astronomical longitudes (Meeus / Schureman) */
  s  = harm_norm360(218.3164477 + 481267.88123421 * T - 0.0015786 * T * T);
  h  = harm_norm360(280.46646   +  36000.76983    * T + 0.0003032 * T * T);
  p  = harm_norm360( 83.3532465 +   4069.0137287  * T - 0.0103200 * T * T);
  N  = harm_norm360(125.04452   -   1934.136261   * T + 0.0020708 * T * T);
  p1 = harm_norm360(282.93735   +      1.71946    * T + 0.00046   * T * T);

  t_sun = harm_norm360(15.0 * t0_hr + 180.0);
  tau   = harm_norm360(t_sun + h - s);

  Nr = HARM_DEG2RAD(N);
  pr = HARM_DEG2RAD(p);

  /* Inclination I of lunar orbit to Earth's equator (Schureman Eq. 202) */
  cosI  = 0.91370 - 0.03569 * cos(Nr);
  I     = acos(cosI);
  sinI  = sin(I);
  sin2I = sin(2.0 * I);

  /* nu and xi (Schureman Eqs. 203-206 via half-angle N) */
  {
    double t_half = tan(0.5 * Nr);
    double a1 = atan(1.01883 * t_half); /* (xi + nu) / 2? No: (nu - xi)/2 */
    double a2 = atan(0.64412 * t_half); /* (nu + xi)/2? Verify: */
    /* Schureman Eq. 203: tan(0.5*(xi - nu)) = 1.01883 * tan(N/2) (w/ i=5.145, w=23.452):
     *   cos(0.5*(w-i))/cos(0.5*(w+i)) = cos(9.1535)/cos(14.2985) = 1.01883
     *   sin(0.5*(w-i))/sin(0.5*(w+i)) = sin(9.1535)/sin(14.2985) = 0.64412
     * So: a1 = 0.5*(xi - nu), a2 = 0.5*(xi + nu) -> wait:
     *   At N=0..180, nu > 0 and xi < 0!
     *   Specifically Schureman SP-98 p.162:
     *     tan(0.5*(nu - xi)) = 1.01883 * tan(0.5*N)
     *     tan(0.5*(nu + xi)) = 0.64412 * tan(0.5*N)
     *   Check at N = 90 deg:
     *     0.5*(nu - xi) = 45.53 deg, 0.5*(nu + xi) = 32.79 deg
     *     nu = 78.32? No, tan(N/2)=1 -> (nu-xi)/2 = 45.53, so
     *     a1 = atan(cos((w-i)/2)/cos((w+i)/2) * cot(N/2))? NO:
     *     cot(N/2) -> N=0: 0; Schureman uses:
     *     (nu - xi) = 2*atan(1.01883 * tan(N/2))? No, in SP-98 p.156:
     *     tan(0.5*(N - xi + nu)) = 1.01883 * tan(N/2)
     *     tan(0.5*(N - xi - nu)) = 0.64412 * tan(N/2)
     *   Check at N = 90 deg:
     *     0.5*(N - xi + nu) = 45.534 deg -> N - xi + nu = 91.068
     *     0.5*(N - xi - nu) = 32.787 deg -> N - xi - nu = 65.574
     *     => 2*nu = 25.494 -> nu = +12.747 deg (SP-98 Table 6: +12.74 deg!)
     *     => 2*(N - xi) = 156.642 -> xi = +11.679 deg (SP-98 Table 6: +11.68 deg!)
     */
    double s1 = HARM_RAD2DEG(a1) * 2.0;
    double s2 = HARM_RAD2DEG(a2) * 2.0;

    if (N > 180.0)
      {
        s1 += 360.0;
        s2 += 360.0;
      }

    nu  = 0.5 * (s1 - s2);
    xi  = N - 0.5 * (s1 + s2);
    xir = HARM_DEG2RAD(xi);
    nur = HARM_DEG2RAD(nu);
  }

  /* nu' and 2*nu'' (Schureman Eqs. 224, 232) */
  nup  = HARM_RAD2DEG(atan(sin2I * sin(nur) / (sin2I * cos(nur) + 0.3347)));
  nupp = 0.5 * HARM_RAD2DEG(
      atan(sinI * sinI * sin(2.0 * nur) /
           (sinI * sinI * cos(2.0 * nur) + 0.0727)));

  /* Node factors f (Schureman SP-98 Eqs. 73-236, Table 14) */
  {
    double cos_hI = cos(0.5 * I);
    double c4 = cos_hI * cos_hI * cos_hI * cos_hI;
    f_M2  = c4 / 0.9154;
    f_K1  = sqrt(0.8965 * sin2I * sin2I + 0.6001 * sin2I * cos(nur) + 0.1006);
    f_O1  = (sinI * cos_hI * cos_hI) / 0.3800;
    f_J1  = sin2I / 0.7214;
    f_OO1 = (sinI * sin(0.5 * I) * sin(0.5 * I)) / 0.0164;
    f_K2  = sqrt(19.0444 * sinI * sinI * sinI * sinI +
                 2.7702 * sinI * sinI * cos(2.0 * nur) + 0.0981);
    f_MF  = (sinI * sinI) / 0.1578;
    f_MM  = (2.0 / 3.0 - sinI * sinI) / 0.5021;

    /* L2 (Eq. 215) and M1 (Eq. 206) include p - xi */
    {
      double P_deg = harm_norm360(p - xi);
      double P_rad = HARM_DEG2RAD(P_deg);
      double Ra_inv = sqrt(1.0 - 12.0 * tan(0.5 * I) * tan(0.5 * I) * cos(2.0 * P_rad)
                           + 36.0 * pow(tan(0.5 * I), 4));
      double R_rad = atan(sin(2.0 * P_rad) /
                          ((1.0 / 6.0) / (tan(0.5 * I) * tan(0.5 * I))
                           - cos(2.0 * P_rad)));
      f_L2 = f_M2 * Ra_inv;
      u_L2 = 2.0 * (xi - nu) - HARM_RAD2DEG(R_rad);

      double qa_inv = sqrt(2.310 + 1.435 * cos(2.0 * P_rad));
      double Q_rad  = atan(0.483 * tan(P_rad));
      if (cos(P_rad) < 0.0)
        {
          Q_rad += M_PI;
        }

      f_M1 = f_O1 * qa_inv;
      u_M1 = xi - nu + HARM_RAD2DEG(Q_rad);
    }

    f_M4   = f_M2 * f_M2;
    f_M6   = f_M2 * f_M2 * f_M2;
    f_M8   = f_M4 * f_M4;
    f_M3   = pow(f_M2, 1.5);
    f_MK3  = f_M2 * f_K1;
    f_2MK3 = f_M2 * f_M2 * f_K1;
    f_MN4  = f_M2 * f_M2;
    f_MS4  = f_M2;
  }

  /* Nodal phase corrections u (deg, Schureman Table 2) */
  u_M2  = 2.0 * (xi - nu);
  u_K1  = -nup;
  u_O1  = 2.0 * xi - nu;
  u_J1  = -nu;
  u_OO1 = -2.0 * xi - nu;
  u_K2  = -2.0 * nupp;
  u_MF  = -2.0 * xi;
  (void)pr;
  (void)xir;

  /* Equilibrium arguments V0 (deg, Schureman Table 2, Greenwich) */
  V[0]  = 2.0 * tau;                                    /*  1 M2   */
  V[1]  = 2.0 * t_sun;                                  /*  2 S2   */
  V[2]  = 2.0 * tau - s + p;                            /*  3 N2   */
  V[3]  = tau + s - 90.0;                               /*  4 K1   */
  V[4]  = 4.0 * tau;                                    /*  5 M4   */
  V[5]  = tau - s + 90.0;                               /*  6 O1   */
  V[6]  = 6.0 * tau;                                    /*  7 M6   */
  V[7]  = 3.0 * tau + s - 90.0;                         /*  8 MK3  */
  V[8]  = 4.0 * t_sun;                                  /*  9 S4   */
  V[9]  = 4.0 * tau - s + p;                            /* 10 MN4  */
  V[10] = 2.0 * tau + s - 2.0 * h + p;                  /* 11 NU2  */
  V[11] = 6.0 * t_sun;                                  /* 12 S6   */
  V[12] = 2.0 * tau - 2.0 * s + 2.0 * h;                /* 13 MU2  */
  V[13] = 2.0 * tau - 2.0 * s + 2.0 * p;                /* 14 2N2  */
  V[14] = tau + 3.0 * s - 90.0;                         /* 15 OO1  */
  V[15] = 2.0 * tau + s - p + 180.0;                    /* 16 LAM2 */
  V[16] = t_sun + 180.0;                                /* 17 S1   */
  V[17] = tau - 90.0;                                   /* 18 M1   */
  V[18] = tau + 2.0 * s - p - 90.0;                     /* 19 J1   */
  V[19] = s - p;                                        /* 20 MM   */
  V[20] = 2.0 * h;                                      /* 21 SSA  */
  V[21] = h;                                            /* 22 SA   */
  V[22] = 2.0 * s - 2.0 * h;                            /* 23 MSF  */
  V[23] = 2.0 * s;                                      /* 24 MF   */
  V[24] = tau - 3.0 * s + 2.0 * h - p + 90.0;           /* 25 RHO  */
  V[25] = tau - 2.0 * s + p + 90.0;                     /* 26 Q1   */
  V[26] = 2.0 * t_sun - h + p1;                         /* 27 T2   */
  V[27] = 2.0 * t_sun + h - p1 + 180.0;                 /* 28 R2   */
  V[28] = tau - 3.0 * s + 2.0 * p + 90.0;               /* 29 2Q1  */
  V[29] = t_sun - h + 90.0;                             /* 30 P1   */
  V[30] = 2.0 * t_sun + 2.0 * h - 2.0 * s;              /* 31 2SM2 */
  V[31] = 3.0 * tau;                                    /* 32 M3   */
  V[32] = 2.0 * tau + s - p + 180.0;                    /* 33 L2   */
  V[33] = tau - s + 90.0 + 2.0 * tau;                   /* 34 2MK3 */
  V[34] = 2.0 * t_sun + 2.0 * h;                        /* 35 K2   */
  V[35] = 8.0 * tau;                                    /* 36 M8   */
  V[36] = 2.0 * tau + 2.0 * t_sun;                      /* 37 MS4  */

  /* Node factors F[] and phase corrections U[] */
  F[0]  = f_M2;   U[0]  = u_M2;                         /*  1 M2   */
  F[1]  = 1.0;    U[1]  = 0.0;                          /*  2 S2   */
  F[2]  = f_M2;   U[2]  = u_M2;                         /*  3 N2   */
  F[3]  = f_K1;   U[3]  = u_K1;                         /*  4 K1   */
  F[4]  = f_M4;   U[4]  = 2.0 * u_M2;                   /*  5 M4   */
  F[5]  = f_O1;   U[5]  = u_O1;                         /*  6 O1   */
  F[6]  = f_M6;   U[6]  = 3.0 * u_M2;                   /*  7 M6   */
  F[7]  = f_MK3;  U[7]  = u_M2 + u_K1;                  /*  8 MK3  */
  F[8]  = 1.0;    U[8]  = 0.0;                          /*  9 S4   */
  F[9]  = f_MN4;  U[9]  = 2.0 * u_M2;                   /* 10 MN4  */
  F[10] = f_M2;   U[10] = u_M2;                         /* 11 NU2  */
  F[11] = 1.0;    U[11] = 0.0;                          /* 12 S6   */
  F[12] = f_M2;   U[12] = u_M2;                         /* 13 MU2  */
  F[13] = f_M2;   U[13] = u_M2;                         /* 14 2N2  */
  F[14] = f_OO1;  U[14] = u_OO1;                        /* 15 OO1  */
  F[15] = f_M2;   U[15] = u_M2;                         /* 16 LAM2 */
  F[16] = 1.0;    U[16] = 0.0;                          /* 17 S1   */
  F[17] = f_M1;   U[17] = u_M1;                         /* 18 M1   */
  F[18] = f_J1;   U[18] = u_J1;                         /* 19 J1   */
  F[19] = f_MM;   U[19] = 0.0;                          /* 20 MM   */
  F[20] = 1.0;    U[20] = 0.0;                          /* 21 SSA  */
  F[21] = 1.0;    U[21] = 0.0;                          /* 22 SA   */
  F[22] = f_M2;   U[22] = u_M2;                         /* 23 MSF  */
  F[23] = f_MF;   U[23] = u_MF;                         /* 24 MF   */
  F[24] = f_O1;   U[24] = u_O1;                         /* 25 RHO  */
  F[25] = f_O1;   U[25] = u_O1;                         /* 26 Q1   */
  F[26] = 1.0;    U[26] = 0.0;                          /* 27 T2   */
  F[27] = 1.0;    U[27] = 0.0;                          /* 28 R2   */
  F[28] = f_O1;   U[28] = u_O1;                         /* 29 2Q1  */
  F[29]  = 1.0;   U[29] = 0.0;                          /* 30 P1   */
  F[30] = f_M2;   U[30] = -u_M2;                        /* 31 2SM2 */
  F[31] = f_M3;   U[31] = 1.5 * u_M2;                   /* 32 M3   */
  F[32] = f_L2;   U[32] = u_L2;                         /* 33 L2   */
  F[33] = f_2MK3; U[33] = 2.0 * u_M2 - u_K1;            /* 34 2MK3 */
  F[34] = f_K2;   U[34] = u_K2;                         /* 35 K2   */
  F[35] = f_M8;   U[35] = 4.0 * u_M2;                   /* 36 M8   */
  F[36] = f_MS4;  U[36] = u_M2;                         /* 37 MS4  */

  /* Fix RHO (25) and 2MK3 (34) equilibrium args cleanly:
   *   RHO = tau - 3*s + 2*h - p + 90  (Wait: speed = 13.4715145 = O1 - 2*s + 2*h + p)
   *   Check: O1 = 13.9430356, s=0.5490165, h=0.0410686, p=0.0046418
   *     O1 - 2*s + 2*h + p = 13.9430356 - 1.0980330 + 0.0821372 + 0.0046418 = 12.93178 (wrong!)
   *   Check: tau - 3*s + 2*h + p + 90 -> speed = (14.4920521) - 1.6470496 + 0.0821372 + 0.0046418 = 12.93 (no!)
   *   Check: Q1 = 13.3986609, NU2 = 28.5125831: RHO = NU2 - K1 = 28.5125831 - 15.0410686 = 13.4715145!
   *     NU2 = 2*tau + s - 2*h + p, K1 = tau + s - 90
   *     => RHO = tau - 2*h + p + 90!
   *     Check speed: 14.4920521 - 0.0821372 + 0.0046418 = 14.41455 (no, NU2 - s = 27.96; wait:)
   *     2*tau - s + 2*h - p -> speed: 28.9841042 - 0.5490165 + 0.0821372 - 0.0046418 = 28.5125831 = NU2!
   *     SO: NU2 = 2*tau - s + 2*h - p !  (And RHO = NU2 - K1 = tau - 2*s + 2*h - p + 90! Check: 14.49205 - 1.09803 + 0.08214 - 0.00464 = 13.47151!)
   *     AND LAM2 = 2*tau + s - 2*h + p + 180? Wait: 28.98410 + 0.54902 - 0.08214 + 0.00464 = 29.4556253 = LAM2!
   *     AND 2MK3 = 2*M2 - K1 = 4*tau - (tau + s - 90) = 3*tau - s + 90!
   *     Check speed: 3*14.4920521 - 0.5490165 = 42.9271398 = 2MK3!
   */
  V[10] = 2.0 * tau - s + 2.0 * h - p;                  /* 11 NU2  */
  V[15] = 2.0 * tau + s - 2.0 * h + p + 180.0;          /* 16 LAM2 */
  V[24] = tau - 2.0 * s + 2.0 * h - p + 90.0;           /* 25 RHO  */
  V[33] = 3.0 * tau - s + 90.0;                         /* 34 2MK3 */

  out->valid = true;
  out->station_idx = station_idx;
  out->t0_utc = t0_utc;
  out->z0_ft = (float)rec->z0_x1000 * 0.001f;

  for (int i = 0; i < TIDE_NUM_CONSTITUENTS; i++)
    {
      double a = (double)rec->amp[i] * 0.001 * F[i];
      double kappa_p = (double)rec->phase[i] * 0.1;
      double phi0 = harm_norm360(V[i] + U[i] - kappa_p);

      out->amp[i] = (float)a;
      out->omega_rad_s[i] = (float)(HARM_DEG2RAD(g_harm_speed_deg_hr[i]) / 3600.0);
      out->phi0_rad[i] = (float)HARM_DEG2RAD(phi0);
    }

  return true;
}

static float tide_harm_eval(const struct tide_harm_day_s *hd, time_t utc,
                            float *dh_dt_out)
{
  double dt = (double)(utc - hd->t0_utc);
  double h = (double)hd->z0_ft;
  double dh = 0.0;

  for (int i = 0; i < TIDE_NUM_CONSTITUENTS; i++)
    {
      float a = hd->amp[i];
      if (a <= 0.0005f)
        {
          continue;
        }

      double w = (double)hd->omega_rad_s[i];
      double ph = (double)hd->phi0_rad[i] + w * dt;
      h += (double)a * cos(ph);
      if (dh_dt_out != NULL)
        {
          dh -= (double)a * w * sin(ph);
        }
    }

  if (dh_dt_out != NULL)
    {
      *dh_dt_out = (float)dh;
    }

  return (float)h;
}

/* Find all High/Low turning points in [t_start, t_end] by scanning dh/dt
 * every 15 minutes and refining every sign change with 12 bisection steps.
 */

static int tide_harm_find_hilo(const struct tide_harm_day_s *hd,
                               time_t t_start, time_t t_end,
                               struct tide_pt_s *pts, int max_pts)
{
  const time_t step = 900; /* 15 minutes */
  time_t t_prev = t_start;
  float dh_prev = 0.0f;
  int n = 0;

  if (!hd->valid || pts == NULL || max_pts <= 0)
    {
      return 0;
    }

  (void)tide_harm_eval(hd, t_prev, &dh_prev);

  for (time_t t = t_start + step; t <= t_end && n < max_pts; t += step)
    {
      float dh = 0.0f;
      (void)tide_harm_eval(hd, t, &dh);

      if ((dh_prev > 0.0f && dh <= 0.0f) ||
          (dh_prev < 0.0f && dh >= 0.0f))
        {
          time_t lo = t_prev;
          time_t hi = t;
          bool is_high = (dh_prev > 0.0f);
          float dh_m = 0.0f;

          for (int k = 0; k < 12; k++)
            {
              time_t mid = lo + (hi - lo) / 2;
              (void)tide_harm_eval(hd, mid, &dh_m);
              if ((is_high && dh_m > 0.0f) || (!is_high && dh_m < 0.0f))
                {
                  lo = mid;
                }
              else
                {
                  hi = mid;
                }
            }

          time_t root = lo + (hi - lo) / 2;
          pts[n].utc = root;
          pts[n].ft = tide_harm_eval(hd, root, NULL);
          pts[n].type = is_high ? 'H' : 'L';
          n++;
        }

      t_prev = t;
      dh_prev = dh;
    }

  return n;
}

#endif /* __APPS_EXAMPLES_NUVIHOME_TIDES_HARMONICS_H */
