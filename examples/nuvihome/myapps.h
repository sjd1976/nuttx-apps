/****************************************************************************
 * apps/examples/nuvihome/myapps.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher browser & runner for storage-backed apps:
 *   - /mnt/media/apps/NAME.so (dlopen() LVGL plugins)
 *   - /mnt/media/bin/NAME     (standalone loadable ELF binaries)
 ****************************************************************************/

#ifndef __EXAMPLES_NUVIHOME_MYAPPS_H
#define __EXAMPLES_NUVIHOME_MYAPPS_H

#include <stdbool.h>
#include <stddef.h>
#include <lvgl/lvgl.h>

#include "nuvi_plugin.h"

void myapps_build(lv_obj_t *scr, const struct nuvi_host_api_s *host);
void myapps_launch_plugin(const char *path,
                          const struct nuvi_host_api_s *host);
void myapps_unload_plugin(lv_obj_t *home_scr);
bool myapps_plugin_active(void);
void myapps_request_exec(const char *path);
bool myapps_take_pending_exec(char *out, size_t sz);
int  myapps_b64dec_cli(int argc, char *argv[]);

#endif /* __EXAMPLES_NUVIHOME_MYAPPS_H */
