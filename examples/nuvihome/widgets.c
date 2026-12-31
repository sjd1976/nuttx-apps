/****************************************************************************
 * apps/examples/nuvihome/widgets.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: LVGL widgets demo
 ****************************************************************************/

#include <nuttx/config.h>

#include <lvgl/lvgl.h>
#include <lvgl/demos/lv_demos.h>

#include "launcher.h"

void open_widgets(void)
{
#if LV_USE_DEMO_WIDGETS
  app_screen(lv_color_white());
  lv_demo_widgets();
  lv_obj_move_foreground(g_homebtn);
#endif
}
