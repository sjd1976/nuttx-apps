/****************************************************************************
 * apps/examples/nuvigps/gps_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NSH command:  gps start [rawfile] | gps replay FILE [speed] | gps stop |
 *               gps sim [LAT LON [ALT]] | gps | gps sats |
 *               gps logcheck [FILE]
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nuvigps.h"

static const char *g_phasename[] =
{
  "off", "boot", "dsp download", "setup", "running", "error"
};

static struct gnav g_snap;

#ifdef CONFIG_MT3351_GPS
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <nuttx/fs/ioctl.h>

/* Same layout as gps_uart_stats_s in mt3351_gps.c */

static void print_uart(void)
{
  uint32_t s[4];
  int fd = open("/dev/gps0", O_RDONLY);

  if (fd >= 0)
    {
      if (ioctl(fd, _BOARDIOC(0x62), (unsigned long)(uintptr_t)s) == 0)
        {
          printf("  uart: %lu bytes, %lu overruns, %lu dropped, "
                 "%lu interrupts\n", (unsigned long)s[0],
                 (unsigned long)s[1], (unsigned long)s[2],
                 (unsigned long)s[3]);
        }

      close(fd);
    }
}
#endif

int main(int argc, char *argv[])
{
  struct gnav *n = &g_snap;
  int p;

  if (argc > 1 && strcmp(argv[1], "start") == 0)
    {
      int ret = gps_start(argc > 2 ? argv[2] : NULL);
      printf("gps: start %s\n", ret == 0 ? "ok" : "failed");
      return ret == 0 ? 0 : 1;
    }

  if (argc > 2 && strcmp(argv[1], "replay") == 0)
    {
      int ret = gps_replay(argv[2], argc > 3 ? atoi(argv[3]) : 1);
      printf("gps: replay %s\n", ret == 0 ? "started" : "failed");
      return ret == 0 ? 0 : 1;
    }

  if (argc > 1 && strcmp(argv[1], "sim") == 0)
    {
      /* default: the Royal Observatory, Greenwich (prime meridian) */

      int ret = gps_sim(argc > 3 ? atof(argv[2]) : 51.4769,
                        argc > 3 ? atof(argv[3]) : -0.0005,
                        argc > 4 ? atof(argv[4]) : 46.0);
      printf("gps: simulator %s\n", ret == 0 ? "started" : "failed (stop first)");
      return ret == 0 ? 0 : 1;
    }

  if (argc > 1 && strcmp(argv[1], "stop") == 0)
    {
      gps_stop();
      return 0;
    }

  /* gps logcheck [file]: scan the log on the unit for spliced lines (two
   * record starts in one line) - tells file damage from USB console loss
   * when reading it with cat (2026-12-18: cat of a 1.7 MB file over nsh
   * returns ~25 %, different each time).
   */

  if (argc > 1 && strcmp(argv[1], "logcheck") == 0)
    {
      FILE *f = fopen(argc > 2 ? argv[2] : "/mnt/garmin/gpslog.txt", "r");
      static char line[1024];
      unsigned long lines = 0, bad = 0, bytes = 0, sessions = 0;

      if (f == NULL)
        {
          printf("gps: logcheck: cannot open\n");
          return 1;
        }

      while (fgets(line, sizeof(line), f) != NULL)
        {
          const char *e = strstr(line, " EV ");
          bytes += strlen(line);
          lines++;
          sessions += strncmp(line, "=== gps start", 13) == 0;
          if (e != NULL && strstr(e + 4, " EV ") != NULL)
            {
              if (bad++ < 5)
                {
                  printf("bad %lu: %.100s", lines, line);
                }
            }
        }

      fclose(f);
      printf("gps: logcheck %lu bytes %lu lines %lu sessions %lu spliced\n",
             bytes, lines, sessions, bad);
      return 0;
    }

  gps_snapshot(n);
  printf("gps: %s, epochs %lu, packets %lu (bad %lu), fixes %lu",
         g_phasename[gps_phase()], (unsigned long)n->epochs,
         (unsigned long)n->packets, (unsigned long)n->badck,
         (unsigned long)n->fixes);
  if (n->first_fix_epoch)
    {
      printf(", first fix after %lu s", (unsigned long)n->first_fix_epoch);
    }

  if (gps_simulating())
    {
      printf(" (SIMULATED)");
    }

  printf("\n");
  if (n->info[0])
    {
      printf("  %s\n", n->info);
    }

#ifdef CONFIG_MT3351_GPS
  print_uart();
#endif

  if (n->week >= 0)
    {
      printf("  GPS week %d TOW %.1f\n", n->week, n->tow);
    }

  if (n->fix.valid || n->last_good.valid)
    {
      struct gnav_fix *f = n->fix.valid ? &n->fix : &n->last_good;
      printf("  %s fix: %.6f %.6f alt %.1f m, %d SVs, rms %.1f m, "
             "HDOP %.1f VDOP %.1f\n", n->fix.valid ? "3D" : "last",
             f->lat, f->lon, f->alt, f->nsv, f->rms, f->hdop, f->vdop);
    }

  if (argc > 1 && strcmp(argv[1], "sats") == 0)
    {
      printf("  PRN ch C/N0 sf  eph  az    el    doppler  resid\n");
      for (p = 1; p < GNAV_NSAT; p++)
        {
          struct gnav_sat *s = &n->sat[p];
          if (s->ch == 0 && !s->eph.valid)
            {
              continue;
            }

          printf("  %3d %2d %3d %4lu %s ", p, s->ch ? s->ch - 1 : -1, s->cn0,
                 (unsigned long)s->subframes, s->eph.valid ? "yes" : " - ");
          if (s->el_valid)
            {
              printf("%5.1f %5.1f", s->az, s->el);
            }
          else
            {
              printf("  -     -  ");
            }

          printf(" %8.1f %s", s->doppler, s->tracked ? "T" : " ");
          if (s->used)
            {
              printf(" %6.1f", s->resid);
            }

          printf("\n");
        }
    }

  return 0;
}
