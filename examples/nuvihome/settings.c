/****************************************************************************
 * apps/examples/nuvihome/settings.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher settings: the values, the settings file, the time zone.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <nuttx/input/touchscreen.h>

#include <lvgl/lvgl.h>

#include "launcher.h"

int g_volume_init = 50;                 /* from the settings file */

/* Settings (nuvi52.cfg) besides brightness, volume and calibration */

bool g_indoor;                          /* GPS receiver kept off */
bool g_gpssim;                          /* indoors: simulated satellites */
int g_screenoff_min;                    /* 0 = never */
char g_autostart[32];                   /* "" = Home screen */
int g_bat_cap;                          /* learned battery mAh, 0 = unknown */
bool g_imperial;                        /* feet instead of metres */
#ifndef CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN
#  define CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN 0
#endif

int g_utcoff_min = CONFIG_EXAMPLES_NUVIHOME_UTCOFF_MIN;
                                        /* local standard time = UTC + this */

/****************************************************************************
 * Settings, plain text:
 *   brightness N
 *   volume N
 *   calib a b c d e f
 *   indoor 0|1, gpssim 0|1 (indoors: simulator), screenoff MIN (0 = never), units 0|1 (1 = feet),
 *   utcoff MIN (local time - UTC)
 * Kept in /mnt/cfg, which the board code points at the unit's own memory (on
 * the 350: at the SD card).  The SD card is the fallback and the old
 * location (read when /mnt/cfg has no file yet).  Saved as NAME.new, then
 * renamed, so a power cut during a save keeps the previous file.
 ****************************************************************************/

#ifdef CONFIG_ARCH_BOARD_NUVI200                 /* may share a card with a 350 */
#  define SETTINGS_NAME "nuvi200"
#else
#  define SETTINGS_NAME "nuvi52"
#endif
#define SETTINGS_FILE "/mnt/cfg/" SETTINGS_NAME ".cfg"
#define SETTINGS_NEW  "/mnt/cfg/" SETTINGS_NAME ".new"
#define SETTINGS_SD   "/mnt/sd/" SETTINGS_NAME ".cfg"

static bool settings_write(FAR const char *path)
{
  int32_t cal[6];
  char tmp[48];
  char buf[8] = { 0 };
  FILE *f;
  int fd;

  fd = open("/dev/backlight", O_RDONLY);
  if (fd >= 0)
    {
      read(fd, buf, sizeof(buf) - 1);
      close(fd);
    }

  snprintf(tmp, sizeof(tmp), "%.*s.new", (int)(strlen(path) - 4), path);
  f = fopen(tmp, "w");
  if (f == NULL)
    {
      return false;
    }

  fprintf(f, "brightness %d\n", atoi(buf));
  fprintf(f, "volume %d\n", g_volume_init);
  fprintf(f, "indoor %d\ngpssim %d\nscreenoff %d\nunits %d\nutcoff %d\n",
          g_indoor, g_gpssim, g_screenoff_min, g_imperial, g_utcoff_min);
  if (g_autostart[0] != '\0')
    {
      fprintf(f, "autostart %s\n", g_autostart);
    }

  if (g_bat_cap > 0)
    {
      fprintf(f, "batcap %d\n", g_bat_cap);
    }

  fd = open("/dev/input0", O_RDONLY);
  if (fd >= 0)
    {
      if (ioctl(fd, TSIOC_GETCALIB, (unsigned long)cal) >= 0)
        {
          fprintf(f, "calib %ld %ld %ld %ld %ld %ld\n", (long)cal[0],
                  (long)cal[1], (long)cal[2], (long)cal[3], (long)cal[4],
                  (long)cal[5]);
        }

      close(fd);
    }

  bool ok = !ferror(f);

  if (fclose(f) != 0 || !ok)
    {
      unlink(tmp);
      return false;
    }

  unlink(path);                              /* FAT rename won't replace */
  if (rename(tmp, path) < 0)
    {
      return false;
    }

  sync();
  return true;
}

/* Does the board keep the settings folder on the SD card? */

static bool settings_on_card(void)
{
  char to[8] = { 0 };

  return readlink("/mnt/cfg", to, sizeof(to) - 1) > 0 &&
         strcmp(to, "/mnt/sd") == 0;
}

/* Returns where the settings went. */

enum settings_where_e settings_save(void)
{
  if (settings_write(SETTINGS_FILE))
    {
      return settings_on_card() ? SAVED_SD : SAVED_EMMC;
    }

  if (settings_write(SETTINGS_SD))
    {
      return SAVED_SD;
    }

  return SAVED_NOWHERE;
}

void settings_load(void)
{
  static FAR const char * const paths[] =
  {
    SETTINGS_FILE, SETTINGS_NEW, SETTINGS_SD
  };

  FAR const char *path = NULL;
  char line[128];
  FILE *f = NULL;

  for (int i = 0; i < 3 && f == NULL; i++)
    {
      path = paths[i];
      f = fopen(path, "r");
    }

  if (f == NULL)
    {
      return;
    }

  while (fgets(line, sizeof(line), f) != NULL)
    {
      long c[6];
      char auto_buf[32];
      int v;

      if (sscanf(line, "volume %d", &v) == 1)
        {
          g_volume_init = v;
        }
      else if (sscanf(line, "indoor %d", &v) == 1)
        {
          g_indoor = v != 0;
        }
      else if (sscanf(line, "gpssim %d", &v) == 1)
        {
          g_gpssim = v != 0;
        }
      else if (sscanf(line, "screenoff %d", &v) == 1)
        {
          g_screenoff_min = v;
        }
      else if (sscanf(line, "autostart %31s", auto_buf) == 1)
        {
          strlcpy(g_autostart, auto_buf, sizeof(g_autostart));
        }
      else if (sscanf(line, "units %d", &v) == 1)
        {
          g_imperial = v != 0;
        }
      else if (sscanf(line, "utcoff %d", &v) == 1)
        {
          g_utcoff_min = v;
        }
      else if (sscanf(line, "batcap %d", &v) == 1 && v >= 300 && v <= 900)
        {
          int pfd = open("/dev/power", O_WRONLY);

          g_bat_cap = v;
          if (pfd >= 0)
            {
              dprintf(pfd, "cap %d\n", v);    /* the gauge's learned value */
              close(pfd);
            }
        }
      else if (sscanf(line, "brightness %d", &v) == 1)
        {
          int fd = open("/dev/backlight", O_WRONLY);

          if (fd >= 0)
            {
              char b[8];

              write(fd, b, snprintf(b, sizeof(b), "%d", v));
              close(fd);
            }
        }
      else if (sscanf(line, "calib %ld %ld %ld %ld %ld %ld", &c[0], &c[1],
                      &c[2], &c[3], &c[4], &c[5]) == 6)
        {
          int32_t cal[6];
          int fd = open("/dev/input0", O_RDONLY);

          for (int i = 0; i < 6; i++)
            {
              cal[i] = (int32_t)c[i];
            }

          if (fd >= 0)
            {
              ioctl(fd, TSIOC_SETCALIB, (unsigned long)cal);
              close(fd);
            }
        }
    }

  fclose(f);
  printf("home: settings loaded from %s\n", path);
}

/* Offset in effect at 'utc': the standard offset, plus one hour while US
 * daylight saving time applies (CONFIG_EXAMPLES_NUVIHOME_US_DST).
 */

#ifdef CONFIG_EXAMPLES_NUVIHOME_US_DST
static int dow(int y, int m, int d)              /* 0 = Sunday */
{
  static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };

  if (m < 3)
    {
      y--;
    }

  return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}
#endif

int utcoff_at(time_t utc)
{
#ifdef CONFIG_EXAMPLES_NUVIHOME_US_DST
  struct tm tm;
  time_t std = utc + g_utcoff_min * 60;
  int y;
  int start;
  int end;
  int k;

  gmtime_r(&std, &tm);
  y = tm.tm_year + 1900;
  start = 8 + (7 - dow(y, 3, 8)) % 7;            /* 2nd Sunday in March */
  end = 1 + (7 - dow(y, 11, 1)) % 7;             /* 1st Sunday in November */

  /* month/day/hour key in local STANDARD time; DST ends at 02:00 daylight
   * = 01:00 standard.
   */

  k = (tm.tm_mon + 1) * 10000 + tm.tm_mday * 100 + tm.tm_hour;
  if (k >= 3 * 10000 + start * 100 + 2 && k < 11 * 10000 + end * 100 + 1)
    {
      return g_utcoff_min + 60;
    }
#endif

  return g_utcoff_min;
}

/* A time zone written by the PC (tools/nuvi52/nuvi.py settime) to utcoff on the
 * GARMIN drive or the microSD card is taken over into the settings.
 */

void utcoff_load(void)
{
  static const char * const paths[] =
  {
    "/mnt/media/utcoff", "/mnt/sd/utcoff"
  };

  for (int i = 0; i < 2; i++)
    {
      char buf[16] = { 0 };
      int fd = open(paths[i], O_RDONLY);

      if (fd < 0)
        {
          continue;
        }

      int n = read(fd, buf, sizeof(buf) - 1);

      close(fd);
      if (n > 0)
        {
          g_utcoff_min = atoi(buf);
          if (settings_save() != SAVED_NOWHERE)
            {
              unlink(paths[i]);
            }

          printf("home: time zone UTC%+d min from %s\n", g_utcoff_min,
                 paths[i]);
        }
    }
}
