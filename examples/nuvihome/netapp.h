/****************************************************************************
 * apps/examples/nuvihome/netapp.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_NETAPP_H
#define __APPS_EXAMPLES_NUVIHOME_NETAPP_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

void netapp_build(lv_obj_t *scr, int w);      /* fill an app screen */

#ifdef CONFIG_NET_SLIP
enum netapp_link_e
{
  NETAPP_NONE,
  NETAPP_BT,                           /* phone proxy, sl0 */
  NETAPP_USB,                          /* ESP32 on the USB port, sl1 */
};

enum netapp_link_e netapp_link(void);
bool netapp_online(void);              /* netapp_link() != NETAPP_NONE */
bool netapp_is_up(void);
int  netapp_ensure_up(void);
void netapp_sync_time_async(void);
bool netapp_time_synced(void);
#endif

#endif
