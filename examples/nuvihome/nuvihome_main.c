/****************************************************************************
 * apps/examples/nuvihome/nuvihome_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi home screen: a clock and GPS card plus big tiles that open "apps"
 * which live inside this one LVGL program.  A Home button on LVGL's top layer
 * returns from any app; the app's screen is deleted on the way back (and with
 * it any timers that were tied to it).
 *
 * This file: start, main loop, programs from the drive.  Each screen or
 * service has a file of its own; launcher.h lists what they share.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include <lvgl/lvgl.h>

#include "files.h"
#include "fwu.h"
#include "launcher.h"
#ifdef CONFIG_EXAMPLES_NUVIBT
#  include "bt_vm.h"
#endif
#ifdef CONFIG_OMAP16XX_FWUPDATE
#  include "fwu200.h"
#endif
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
#  include "myapps.h"
#endif

static volatile bool g_home_running;      /* one launcher instance */
static char g_home_req[128];               /* tile requested by a 2nd "home X" */

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
/* Threads in the group of a task; 0 = the task is gone. */

static int app_threads(pid_t pid)
{
  char path[40];
  char line[48];
  FILE *f;
  int n = 0;

  snprintf(path, sizeof(path), "/proc/%d/group/status", (int)pid);
  f = fopen(path, "r");
  if (f == NULL)
    {
      return kill(pid, 0) == 0 ? 1 : 0;
    }

  while (fgets(line, sizeof(line), f) != NULL)
    {
      if (sscanf(line, "Members: %d", &n) == 1)
        {
          break;
        }
    }

  fclose(f);
  return n;
}

/* Wait for a program from the drive.  The launcher is paused meanwhile, so
 * the power key closes the program: SIGTERM first (it may clean up), then
 * by force.  Not by force while it has more threads: they would go on
 * running in memory that is freed.
 */

static void app_wait(pid_t pid, FAR int *status)
{
  unsigned long p0 = 0;
  unsigned long l0 = 0;
  unsigned long p;
  unsigned long l;
  uint32_t asked = 0;
  uint32_t looked = lv_tick_get();
  bool stop = false;
  int pct;
  int ext;
  int mv;
  bool have = power_read(&pct, &ext, &p0, &l0, &mv);

  while (waitpid(pid, status, WNOHANG) == 0)
    {
      alive();
      usleep(30000);
      if (!have || lv_tick_elaps(looked) < 100)
        {
          continue;
        }

      looked = lv_tick_get();
      if (!stop)
        {
          if (power_read(&pct, &ext, &p, &l, &mv) && (p != p0 || l != l0))
            {
              printf("home: power key, closing the program\n");
              kill(pid, SIGTERM);
              stop = true;
              asked = looked;
            }
        }
      else if (lv_tick_elaps(asked) > 700)
        {
          if (app_threads(pid) == 1)
            {
              task_delete(pid);
            }

          asked = looked;
        }
    }
}

/* Forget the touches and key presses that were meant for the program. */

static void app_input_flush(void)
{
  lv_indev_t *in = NULL;

  while ((in = lv_indev_get_next(in)) != NULL)
    {
      lv_indev_read_cb_t rd = lv_indev_get_read_cb(in);
      lv_indev_data_t d;
      int n = 0;

      if (rd == NULL)
        {
          continue;
        }

      do
        {
          memset(&d, 0, sizeof(d));
          rd(in, &d);
        }
      while (d.continue_reading && ++n < 256);

      lv_indev_reset(in, NULL);
      if (d.state == LV_INDEV_STATE_PRESSED)
        {
          lv_indev_wait_release(in);
        }
    }

  g_power_init = false;
}
#endif

int main(int argc, FAR char *argv[])
{
  if (argc > 1 && strcmp(argv[1], "fwu") == 0)
    {
#ifdef CONFIG_OMAP16XX_FWUPDATE
      return fwu200_cli(argc, argv);           /* console: Slot A NAND update */
#else
      return fwu_cli(argc, argv);              /* console: update tests */
#endif
    }
#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
  if (argc > 1 && strcmp(argv[1], "b64dec") == 0)
    {
      return myapps_b64dec_cli(argc, argv);    /* console: binary push helper */
    }
#endif

  /* one launcher only: a second "home X" hands X to the running one */

  if (g_home_running)
    {
      if (argc > 2)
        {
          snprintf(g_home_req, sizeof(g_home_req), "%s %s", argv[1], argv[2]);
        }
      else if (argc > 1)
        {
          strlcpy(g_home_req, argv[1], sizeof(g_home_req));
        }

      printf("home: already running%s%s\n", argc > 1 ? ", opening " : "",
             argc > 1 ? g_home_req : "");
      return 0;
    }

  g_home_running = true;

  lv_nuttx_dsc_t info;
  lv_nuttx_result_t result;

  if (lv_is_initialized())
    {
      return 1;
    }

  lv_init();
  lv_nuttx_dsc_init(&info);
  info.input_path = "/dev/input0";
  lv_nuttx_init(&info, &result);

  if (result.disp == NULL)
    {
      printf("home: display init failed\n");
      return 1;
    }

#if LV_USE_PERF_MONITOR
  lv_sysmon_hide_performance(result.disp);     /* built for the benchmark */
#endif

  lv_display_add_event_cb(result.disp, diag_disp_cb, LV_EVENT_REFR_START,
                          NULL);
  lv_display_add_event_cb(result.disp, diag_disp_cb, LV_EVENT_REFR_READY,
                          NULL);
  lv_timer_create(diag_beat_cb, 100, NULL);
  settings_load();
  snd_setvol(g_volume_init);
  build_home();
  gps_apply();                                 /* fix ready when needed */
#ifdef CONFIG_EXAMPLES_NUVIBT
  bt_service_start();                          /* accept pairing/calls/SPP */
#endif
  printf("home: running\n");

  /* "home <tile>" opens a tile directly (for unattended screenshots). */

  /* "home /mnt/garmin/dir/pic.png" opens Files in that folder and shows
   * the picture.
   */

  if (argc > 1 && argv[1][0] == '/')
    {
      char *slash = strrchr(argv[1], '/');

      open_files();
      if (g_fl != NULL && slash != NULL && slash > argv[1])
        {
          *slash = '\0';
          strlcpy(g_fl->path, argv[1], sizeof(g_fl->path));
          files_fill();
          for (int i = 0; i < g_fl->n; i++)
            {
              if (strcmp(g_fl->e[i].name, slash + 1) == 0)
                {
                  pic_open(i);
                  break;
                }
            }
        }

      argc = 1;
    }

  if (argc > 2)
    {
      char req[128];
      snprintf(req, sizeof(req), "%s %s", argv[1], argv[2]);
      open_named(req);
    }
  else if (argc > 1)
    {
      open_named(argv[1]);
    }
  else if (g_autostart[0] != '\0')
    {
      printf("home: autostart %s\n", g_autostart);
      open_named(g_autostart);
    }

  for (; ; )
    {
      if (g_home_req[0])                     /* from a second "home X" */
        {
          open_named(g_home_req);
          g_home_req[0] = '\0';
        }

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)
      {
        char exec_path[128];
        if (myapps_take_pending_exec(exec_path, sizeof(exec_path)))
          {
            char *eargv[] = { exec_path, NULL };
            pid_t pid = -1;
            int status = 0;

            printf("home: exec %s\n", exec_path);
            if (posix_spawn(&pid, exec_path, NULL, NULL, eargv, NULL) == 0 &&
                pid > 0)
              {
                app_wait(pid, &status);
                printf("home: %s exited (%d)\n", exec_path, status);
              }
            else
              {
                printf("home: posix_spawn(%s) failed: %d\n", exec_path, errno);
                plugin_toast("ELF launch failed");
              }

            app_input_flush();
            lv_obj_invalidate(lv_screen_active());
            g_last_beat = lv_tick_get();
          }
      }
#endif

      uint32_t idle = lv_timer_handler();

      alive();
      usleep((idle ? idle : 1) * 1000);
    }

  return 0;
}
