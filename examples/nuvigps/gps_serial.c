/****************************************************************************
 * apps/examples/nuvigps/gps_serial.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS service for receivers that compute the position themselves (nuvi 200
 * and 350): start, stop, snapshot and the simulator.  Same API as gps_proto.c.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gps_serial.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
volatile int g_gps_run;
static volatile int g_alive;
volatile int g_gps_phase;
volatile int g_gps_measure;
static volatile int g_simmode;
static struct gnav g_nav;                        /* published copy */
static double g_simlat;
static double g_simlon;
static double g_simalt;

struct gnav g_gps_work;                          /* the thread's own */

void gps_publish(void)
{
  pthread_mutex_lock(&g_lock);
  memcpy(&g_nav, &g_gps_work, offsetof(struct gnav, buf));
  pthread_mutex_unlock(&g_lock);
}

uint32_t gps_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Simulated receiver: GPS time from the system clock, one epoch a second */

static int sim_task(void)
{
  gnav_init(&g_gps_work);
  g_gps_phase = GPS_PHASE_RUN;
  while (g_gps_run)
    {
      struct timespec ts;
      double gps;

      clock_gettime(CLOCK_REALTIME, &ts);
      gps = ts.tv_sec - 315964800.0 + 18.0;
      gnav_sim(&g_gps_work, g_simlat, g_simlon, g_simalt, (int)(gps / 604800.0),
               fmod(gps, 604800.0));
      gps_publish();
      usleep(1000000);
    }

  return GPS_PHASE_OFF;
}

static int gps_task(int argc, FAR char *argv[])
{
  int ph = g_simmode ? sim_task() : gps_receiver();

  g_gps_phase = ph;
  g_gps_run = 0;
  g_alive = 0;
  return 0;
}

static void forget(void)
{
  pthread_mutex_lock(&g_lock);
  memset(&g_nav, 0, sizeof(g_nav));
  g_nav.week = -1;
  pthread_mutex_unlock(&g_lock);
}

static int start(int sim, int measure)
{
  if (g_gps_run)
    {
      if (g_gps_measure && !sim)
        {
          forget();
          g_gps_measure = 0;                     /* carry on as normal */
        }

      return OK;                                 /* already running */
    }

  if (g_alive)
    {
      return -EBUSY;                             /* still stopping */
    }

  if (!measure)
    {
      forget();                                  /* else keep the last fix */
    }

  g_simmode = sim;
  g_gps_measure = measure;
  g_gps_run = 1;
  g_alive = 1;
  g_gps_phase = GPS_PHASE_BOOT;

  /* Its own task: it must outlive the NSH command that started it */

  if (task_create("gpsd", 80, 6144, gps_task, NULL) < 0)
    {
      g_gps_run = 0;
      g_alive = 0;
      g_gps_phase = GPS_PHASE_ERROR;
      return -errno;
    }

  return OK;
}

int gps_start(const char *rawlog)
{
  return start(0, 0);                             /* no raw log here */
}

int gps_sim(double lat, double lon, double alt)
{
  if (g_gps_run || g_alive)
    {
      return -EBUSY;
    }

  g_simlat = lat;
  g_simlon = lon;
  g_simalt = alt;
  return start(1, 0);
}

int gps_measure(void)
{
  return g_gps_run ? -EBUSY : start(0, 1);
}

int gps_measuring(void)
{
  return g_gps_measure && !gps_stopped();
}

int gps_replay(const char *path, int speed)
{
  return -ENOSYS;
}

int gps_stopped(void)
{
  return !g_gps_run && !g_alive;
}

int gps_simulating(void)
{
  return g_simmode;
}

void gps_stop(void)
{
  g_gps_run = 0;
}

int gps_phase(void)
{
  return gps_measuring() ? GPS_PHASE_OFF : g_gps_phase;
}

void gps_snapshot(struct gnav *out)
{
  pthread_mutex_lock(&g_lock);
  memcpy(out, &g_nav, offsetof(struct gnav, buf));
  pthread_mutex_unlock(&g_lock);
}
