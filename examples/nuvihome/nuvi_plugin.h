/****************************************************************************
 * apps/examples/nuvihome/nuvi_plugin.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host/plugin ABI for dlopen()-loaded LVGL apps on /mnt/garmin/apps/<name>.so.
 ****************************************************************************/

#ifndef __NUVI_PLUGIN_H
#define __NUVI_PLUGIN_H

#include <stdbool.h>
#include <stdint.h>
#include <lvgl/lvgl.h>

#define NUVI_PLUGIN_ABI_VER 1
#define NUVI_PLUGIN_EXPORT  __attribute__((visibility("default")))

struct nuvi_host_api_s
{
  uint32_t    abi_version;
  bool        imperial;
  int       (*get_utcoff_min)(void);
  void      (*toast)(const char *msg);
  void      (*go_home)(void);
  lv_obj_t *(*app_screen)(uint32_t bg_hex);
};

struct nuvi_plugin_info_s
{
  uint32_t    abi_version;
  const char *name;
  const char *icon;
  uint32_t    color;
  void      (*build)(lv_obj_t *scr, const struct nuvi_host_api_s *host);
  void      (*destroy)(void);
};

typedef const struct nuvi_plugin_info_s *(*nuvi_plugin_info_fn)(void);

#endif /* __NUVI_PLUGIN_H */
