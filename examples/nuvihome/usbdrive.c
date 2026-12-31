/****************************************************************************
 * apps/examples/nuvihome/usbdrive.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: USB drive mode.
 *
 * While this screen is open the GARMIN drive (writable,
 * with CONFIG_MT3351_EMMC_WRITE) and the microSD card (if inserted) belong
 * to the PC; NuttX unmounts them first and mounts them again afterwards.
 * Outside this mode the PC sees the GARMIN drive read-only.
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <lvgl/lvgl.h>

#include "launcher.h"
#include "ui_font.h"
#ifdef CONFIG_EXAMPLES_NUVIGPS
#  include "nuvigps.h"
#endif

static bool usbdrive_sd(void)
{
  char buf[8] = { 0 };
  int fd = open("/dev/usbdrive", O_RDONLY);

  if (fd >= 0)
    {
      read(fd, buf, sizeof(buf) - 1);
      close(fd);
    }

  return buf[0] == '1' && buf[2] == '1';
}

static int usbdrive_set(int on)
{
  int fd = open("/dev/usbdrive", O_WRONLY);
  int ret;

  if (fd < 0)
    {
      return -ENOSYS;                        /* no /dev/usbdrive */
    }

  ret = write(fd, on ? "1" : "0", 1) == 1 ? 0 : -errno;
  close(fd);
  return ret;
}

#ifdef CONFIG_EXAMPLES_NUVIGPS
static bool g_usbdrive_gps_paused;               /* GPS stopped for the mode */
#endif

static void usbdrive_del_cb(lv_event_t *e)
{
  usbdrive_set(0);                               /* card back to NuttX */
#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (g_usbdrive_gps_paused)
    {
      g_usbdrive_gps_paused = false;
      gps_apply();                               /* log file reopens */
    }
#endif
}

/* -EBUSY = a file on the drive is open; the GPS service may hold its log
 * (nuvi 1390: gpslog.txt on the GARMIN drive).  Stop it and try again.
 */

static int usbdrive_on(void)
{
  int ret = usbdrive_set(1);

#ifdef CONFIG_EXAMPLES_NUVIGPS
  if (ret == -EBUSY && !gps_stopped())
    {
      int i;

      gps_stop();
      for (i = 0; i < 40 && !gps_stopped(); i++)
        {
          usleep(100000);
        }

      g_usbdrive_gps_paused = true;
      ret = usbdrive_set(1);
      if (ret < 0)
        {
          g_usbdrive_gps_paused = false;
          gps_apply();
        }
    }
#endif

  return ret;
}

/* The board gives the drive back by itself when the computer ejects it:
 * then leave the screen as if Home had been tapped (usbdrive_del_cb).
 */

static void usbdrive_poll_cb(lv_timer_t *t)
{
  char buf[8] = { 0 };
  int fd = open("/dev/usbdrive", O_RDONLY);

  if (fd < 0)
    {
      return;
    }

  read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (buf[0] == '0')
    {
      lv_timer_pause(t);
      go_home_cb(NULL);
    }
}

static void open_usbdrive(void)
{
  lv_obj_t *scr = app_screen(lv_color_hex(0x182430));
  lv_obj_t *icon = lv_label_create(scr);
  lv_obj_t *msg = lv_label_create(scr);
  int ret = usbdrive_on();

  lv_obj_set_style_text_color(icon, lv_color_hex(0x60c0ff), 0);
  lv_obj_set_style_text_font(icon, &UI_FONT_24, 0);
  lv_label_set_text(icon, LV_SYMBOL_USB);
  lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 30);

  lv_obj_set_width(msg, SCR_W - 40);
  lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_color(msg, lv_color_white(), 0);
  lv_obj_set_style_text_font(msg, &UI_FONT_20, 0);
  lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 100);

  if (ret == 0)
    {
      lv_label_set_text(msg, usbdrive_sd() ?
                        "USB drive mode\n"
                        "The GARMIN drive and the microSD card are now "
                        "drives on your computer.\nEject them there; "
                        "the unit takes them back by itself." :
                        "USB drive mode\n"
                        "The GARMIN drive is now a drive on your computer "
                        "(no microSD card).\nEject it there; the unit "
                        "takes it back by itself (or tap " LV_SYMBOL_HOME
                        ").");
      lv_obj_add_event_cb(scr, usbdrive_del_cb, LV_EVENT_DELETE, NULL);
      owned_timer(scr, usbdrive_poll_cb, 500, NULL);
    }
  else if (ret == -ENOENT)
    {
      lv_label_set_text(msg, "No microSD card inserted.\n"
                        "Insert one, restart, then try again.");
    }
  else if (ret == -ENOSYS)
    {
      lv_label_set_text(msg, "This NuttX build has no USB drive support.");
    }
  else
    {
      lv_label_set_text_fmt(msg, "Could not hand the card over (%d).\n"
                            "Is a file on it still open?", ret);
    }
}

void usbdrive_btn_cb(lv_event_t *e)
{
  snd_click();
  open_usbdrive();
}
