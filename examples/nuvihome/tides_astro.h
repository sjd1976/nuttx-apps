/****************************************************************************
 * apps/examples/nuvihome/tides_astro.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Clean-room pure-C solar and lunar ephemeris for the Tides app (zero heap):
 *   - NOAA solar equations: sunrise, sunset, solar noon, civil dawn/dusk,
 *     daylight length, daily delta vs yesterday, current solar altitude.
 *   - Jean Meeus low-precision lunar equations: phase angle, illumination %,
 *     lunar age, phase name, moonrise/moonset by hourly scan + bisection,
 *     days to next Full and New Moon.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_TIDES_ASTRO_H
#define __APPS_EXAMPLES_NUVIHOME_TIDES_ASTRO_H

#include <math.h>
#include <stdbool.h>
#include <time.h>

#ifndef M_PI
#  define M_PI 3.14159265358979323846
#endif

#define ASTRO_DEG2RAD(d) ((d) * (M_PI / 180.0))
#define ASTRO_RAD2DEG(r) ((r) * (180.0 / M_PI))

struct astro_day_s
{
  bool        sun_valid;
  int         sunrise_min;        /* minutes from local midnight, or -1 */
  int         sunset_min;
  int         noon_min;
  int         dawn_min;           /* civil twilight (-6 deg) */
  int         dusk_min;
  int         daylight_min;
  int         daylight_delta_sec; /* today minus yesterday */
  double      sun_alt_deg;        /* current altitude in degrees */
  double      sun_progress;       /* 0..1 sunrise->sunset, else <0 or >1 */
  double      moon_phase_deg;     /* 0=New, 90=1st Qtr, 180=Full, 270=Last */
  int         moon_illum_pct;     /* 0..100 */
  double      moon_age_days;      /* 0..29.530588 */
  int         moonrise_min;       /* minutes from local midnight, or -1 */
  int         moonset_min;
  int         days_to_full;
  int         days_to_new;
  const char *moon_phase_name;
};

static inline double astro_norm360(double x)
{
  x = fmod(x, 360.0);
  if (x < 0.0)
    {
      x += 360.0;
    }

  return x;
}

static inline double astro_jd_from_utc(time_t utc)
{
  return 2440587.5 + (double)utc / 86400.0;
}

static void astro_sun_eq(double jd, double *ra_deg, double *dec_deg,
                         double *eqtime_min, double *ecl_lon_deg)
{
  double t = (jd - 2451545.0) / 36525.0;
  double l0 = astro_norm360(280.46646 + t * (36000.76983 + t * 0.0003032));
  double m = astro_norm360(357.52911 + t * (35999.05029 - 0.0001537 * t));
  double mr = ASTRO_DEG2RAD(m);
  double e = 0.016708634 - t * (0.000042037 + 0.0000001267 * t);
  double c = (1.914602 - t * (0.004817 + 0.000014 * t)) * sin(mr)
           + (0.019993 - 0.000101 * t) * sin(2.0 * mr)
           + 0.000289 * sin(3.0 * mr);
  double true_lon = l0 + c;
  double omega = 125.04 - 1934.136 * t;
  double app_lon = true_lon - 0.00569 - 0.00478 * sin(ASTRO_DEG2RAD(omega));
  double eps0 = 23.0 + (26.0 + (21.448 - t * (46.8150 + t * (0.00059
              - t * 0.001813))) / 60.0) / 60.0;
  double eps = eps0 + 0.00256 * cos(ASTRO_DEG2RAD(omega));
  double epsr = ASTRO_DEG2RAD(eps);
  double lr = ASTRO_DEG2RAD(app_lon);

  if (ecl_lon_deg != NULL)
    {
      *ecl_lon_deg = astro_norm360(app_lon);
    }

  if (ra_deg != NULL)
    {
      *ra_deg = astro_norm360(ASTRO_RAD2DEG(atan2(cos(epsr) * sin(lr),
                                                  cos(lr))));
    }

  if (dec_deg != NULL)
    {
      *dec_deg = ASTRO_RAD2DEG(asin(sin(epsr) * sin(lr)));
    }

  if (eqtime_min != NULL)
    {
      double y = tan(epsr * 0.5);
      double l0r = ASTRO_DEG2RAD(l0);
      y *= y;
      double eot = y * sin(2.0 * l0r)
                 - 2.0 * e * sin(mr)
                 + 4.0 * e * y * sin(mr) * cos(2.0 * l0r)
                 - 0.5 * y * y * sin(4.0 * l0r)
                 - 1.25 * e * e * sin(2.0 * mr);
      *eqtime_min = 4.0 * ASTRO_RAD2DEG(eot);
    }
}

static void astro_moon_eq(double jd, double *ra_deg, double *dec_deg,
                          double *ecl_lon_deg, double *dist_km)
{
  double t = (jd - 2451545.0) / 36525.0;
  double lp = astro_norm360(218.3164477 + 481267.88123421 * t);
  double d  = astro_norm360(297.8501921 + 445267.1114034 * t);
  double m  = astro_norm360(357.5291092 + 35999.0502909 * t);
  double mp = astro_norm360(134.9633964 + 477198.8675055 * t);
  double f  = astro_norm360(93.2720950  + 483202.0175233 * t);

  double dr = ASTRO_DEG2RAD(d);
  double mr = ASTRO_DEG2RAD(m);
  double mpr = ASTRO_DEG2RAD(mp);
  double fr = ASTRO_DEG2RAD(f);

  double lam = lp
             + 6.288774 * sin(mpr)
             + 1.274027 * sin(2.0 * dr - mpr)
             + 0.658314 * sin(2.0 * dr)
             + 0.213618 * sin(2.0 * mpr)
             - 0.185116 * sin(mr)
             - 0.114332 * sin(2.0 * fr)
             + 0.058793 * sin(2.0 * dr - 2.0 * mpr)
             + 0.057066 * sin(2.0 * dr - mr - mpr)
             + 0.053322 * sin(2.0 * dr + mpr)
             + 0.045758 * sin(2.0 * dr - mr);

  double bet = 5.128122 * sin(fr)
             + 0.280602 * sin(mpr + fr)
             + 0.277693 * sin(mpr - fr)
             + 0.173237 * sin(2.0 * dr - fr)
             + 0.055413 * sin(2.0 * dr + fr - mpr)
             + 0.046271 * sin(2.0 * dr - fr - mpr);

  double eps = 23.439291 - 0.0130042 * t;
  double epsr = ASTRO_DEG2RAD(eps);
  double lr = ASTRO_DEG2RAD(lam);
  double br = ASTRO_DEG2RAD(bet);

  double x = cos(br) * cos(lr);
  double y = cos(epsr) * cos(br) * sin(lr) - sin(epsr) * sin(br);
  double z = sin(epsr) * cos(br) * sin(lr) + cos(epsr) * sin(br);

  if (ecl_lon_deg != NULL)
    {
      *ecl_lon_deg = astro_norm360(lam);
    }

  if (ra_deg != NULL)
    {
      *ra_deg = astro_norm360(ASTRO_RAD2DEG(atan2(y, x)));
    }

  if (dec_deg != NULL)
    {
      *dec_deg = ASTRO_RAD2DEG(asin(z));
    }

  if (dist_km != NULL)
    {
      *dist_km = 385000.56
               - 20905.355 * cos(mpr)
               - 3699.111 * cos(2.0 * dr - mpr)
               - 2955.968 * cos(2.0 * dr)
               - 569.925 * cos(2.0 * mpr);
    }
}

static double astro_gmst_deg(double jd)
{
  double t = (jd - 2451545.0) / 36525.0;
  double g = 280.46061837
           + 360.98564736629 * (jd - 2451545.0)
           + 0.000387933 * t * t
           - (t * t * t) / 38710000.0;
  return astro_norm360(g);
}

static double astro_alt_deg(double jd, double lat, double lon,
                            double ra_deg, double dec_deg)
{
  double lst = astro_norm360(astro_gmst_deg(jd) + lon);
  double ha = ASTRO_DEG2RAD(lst - ra_deg);
  double latr = ASTRO_DEG2RAD(lat);
  double decr = ASTRO_DEG2RAD(dec_deg);
  double s = sin(latr) * sin(decr) + cos(latr) * cos(decr) * cos(ha);

  if (s > 1.0)
    {
      s = 1.0;
    }
  else if (s < -1.0)
    {
      s = -1.0;
    }

  return ASTRO_RAD2DEG(asin(s));
}

static double astro_moon_alt_topo(double jd, double lat, double lon)
{
  double ra;
  double dec;
  double dist;
  double alt;
  double parallax;

  astro_moon_eq(jd, &ra, &dec, NULL, &dist);
  alt = astro_alt_deg(jd, lat, lon, ra, dec);
  parallax = ASTRO_RAD2DEG(asin(6378.14 / dist));
  return alt - parallax * cos(ASTRO_DEG2RAD(alt)) + 0.125;
}

static void astro_solar_times_for_day(time_t local_midnight_utc,
                                      double lat, double lon, int utcoff_min,
                                      int *rise_min, int *set_min,
                                      int *noon_min, int *dawn_min,
                                      int *dusk_min, int *daylight_sec)
{
  double jd_noon = astro_jd_from_utc(local_midnight_utc + 12 * 3600);
  double dec;
  double eqtime;
  double latr = ASTRO_DEG2RAD(lat);
  double noon_m;
  double cos_ha;
  double cos_civ;

  astro_sun_eq(jd_noon, NULL, &dec, &eqtime, NULL);
  noon_m = 720.0 - 4.0 * lon - eqtime + (double)utcoff_min;
  if (noon_min != NULL)
    {
      *noon_min = (int)floor(noon_m + 0.5);
    }

  /* Standard sunrise/sunset zenith 90.833 deg (altitude -0.833 deg) */

  double decr = ASTRO_DEG2RAD(dec);
  cos_ha = (cos(ASTRO_DEG2RAD(90.833)) / (cos(latr) * cos(decr)))
         - tan(latr) * tan(decr);

  if (cos_ha > 1.0 || cos_ha < -1.0)
    {
      *rise_min = -1;
      *set_min = -1;
      if (daylight_sec != NULL)
        {
          *daylight_sec = (cos_ha < -1.0) ? 86400 : 0;
        }
    }
  else
    {
      double ha_deg = ASTRO_RAD2DEG(acos(cos_ha));
      double r = noon_m - 4.0 * ha_deg;
      double s = noon_m + 4.0 * ha_deg;

      *rise_min = (int)floor(r + 0.5);
      *set_min  = (int)floor(s + 0.5);
      if (daylight_sec != NULL)
        {
          *daylight_sec = (int)floor((s - r) * 60.0 + 0.5);
        }
    }

  /* Civil twilight zenith 96.0 deg (altitude -6.0 deg) */

  cos_civ = (cos(ASTRO_DEG2RAD(96.0)) / (cos(latr) * cos(decr)))
          - tan(latr) * tan(decr);
  if (dawn_min != NULL && dusk_min != NULL)
    {
      if (cos_civ > 1.0 || cos_civ < -1.0)
        {
          *dawn_min = -1;
          *dusk_min = -1;
        }
      else
        {
          double ha_civ = ASTRO_RAD2DEG(acos(cos_civ));
          *dawn_min = (int)floor(noon_m - 4.0 * ha_civ + 0.5);
          *dusk_min = (int)floor(noon_m + 4.0 * ha_civ + 0.5);
        }
    }
}

static const char *astro_phase_name(double phase_deg)
{
  double p = astro_norm360(phase_deg);

  if (p < 11.25 || p >= 348.75) return "New Moon";
  if (p < 78.75)                return "Waxing Crescent";
  if (p < 101.25)               return "First Quarter";
  if (p < 168.75)               return "Waxing Gibbous";
  if (p < 191.25)               return "Full Moon";
  if (p < 258.75)               return "Waning Gibbous";
  if (p < 281.25)               return "Last Quarter";
  return "Waning Crescent";
}

static void astro_compute(time_t now_utc, double lat, double lon,
                          int utcoff_min, struct astro_day_s *out)
{
  time_t local_sec = now_utc + (time_t)utcoff_min * 60;
  time_t local_mid_sec = local_sec - (local_sec % 86400);
  if (local_sec < 0 && (local_sec % 86400) != 0)
    {
      local_mid_sec -= 86400;
    }

  time_t local_mid_utc = local_mid_sec - (time_t)utcoff_min * 60;
  int now_min = (int)((local_sec - local_mid_sec) / 60);
  int y_rise;
  int y_set;
  int y_day_sec = 0;
  int t_day_sec = 0;
  double jd_now = astro_jd_from_utc(now_utc);
  double sun_ra;
  double sun_dec;
  double sun_lon;
  double moon_lon;

  astro_solar_times_for_day(local_mid_utc, lat, lon, utcoff_min,
                            &out->sunrise_min, &out->sunset_min,
                            &out->noon_min, &out->dawn_min, &out->dusk_min,
                            &t_day_sec);
  astro_solar_times_for_day(local_mid_utc - 86400, lat, lon, utcoff_min,
                            &y_rise, &y_set, NULL, NULL, NULL, &y_day_sec);

  out->sun_valid = (out->sunrise_min >= 0 && out->sunset_min >= 0);
  out->daylight_min = t_day_sec / 60;
  out->daylight_delta_sec = t_day_sec - y_day_sec;

  astro_sun_eq(jd_now, &sun_ra, &sun_dec, NULL, &sun_lon);
  out->sun_alt_deg = astro_alt_deg(jd_now, lat, lon, sun_ra, sun_dec);

  if (out->sun_valid && out->sunset_min > out->sunrise_min)
    {
      double now_f = (double)(local_sec - local_mid_sec) / 60.0;
      out->sun_progress = (now_f - (double)out->sunrise_min)
                        / (double)(out->sunset_min - out->sunrise_min);
    }
  else
    {
      out->sun_progress = -1.0;
    }

  astro_moon_eq(jd_now, NULL, NULL, &moon_lon, NULL);
  out->moon_phase_deg = astro_norm360(moon_lon - sun_lon);
  out->moon_illum_pct = (int)floor(
      50.0 * (1.0 - cos(ASTRO_DEG2RAD(out->moon_phase_deg))) + 0.5);
  out->moon_age_days = out->moon_phase_deg / 360.0 * 29.530588;
  out->moon_phase_name = astro_phase_name(out->moon_phase_deg);

  double to_full = astro_norm360(180.0 - out->moon_phase_deg);
  double to_new  = astro_norm360(360.0 - out->moon_phase_deg);
  out->days_to_full = (int)floor(to_full / 360.0 * 29.530588 + 0.5);
  out->days_to_new  = (int)floor(to_new  / 360.0 * 29.530588 + 0.5);
  if (now_min < 0)
    {
      now_min = 0;
    }

  /* Scan 24 h of the local civil day in 1-hour steps + 6-step bisection */

  out->moonrise_min = -1;
  out->moonset_min = -1;
  double prev_alt = astro_moon_alt_topo(astro_jd_from_utc(local_mid_utc),
                                        lat, lon);
  for (int h = 1; h <= 24; h++)
    {
      time_t t0 = local_mid_utc + (h - 1) * 3600;
      time_t t1 = local_mid_utc + h * 3600;
      double alt = astro_moon_alt_topo(astro_jd_from_utc(t1), lat, lon);

      if (prev_alt <= 0.0 && alt > 0.0 && out->moonrise_min < 0)
        {
          double a = (double)t0;
          double b = (double)t1;
          for (int k = 0; k < 6; k++)
            {
              double m = 0.5 * (a + b);
              double ma = astro_moon_alt_topo(astro_jd_from_utc((time_t)m),
                                              lat, lon);
              if (ma <= 0.0)
                {
                  a = m;
                }
              else
                {
                  b = m;
                }
            }

          out->moonrise_min = (int)floor((0.5 * (a + b) - local_mid_utc)
                                         / 60.0 + 0.5);
        }
      else if (prev_alt > 0.0 && alt <= 0.0 && out->moonset_min < 0)
        {
          double a = (double)t0;
          double b = (double)t1;
          for (int k = 0; k < 6; k++)
            {
              double m = 0.5 * (a + b);
              double ma = astro_moon_alt_topo(astro_jd_from_utc((time_t)m),
                                              lat, lon);
              if (ma > 0.0)
                {
                  a = m;
                }
              else
                {
                  b = m;
                }
            }

          out->moonset_min = (int)floor((0.5 * (a + b) - local_mid_utc)
                                        / 60.0 + 0.5);
        }

      prev_alt = alt;
    }
}

#endif /* __APPS_EXAMPLES_NUVIHOME_TIDES_ASTRO_H */
