/****************************************************************************
 * apps/examples/nuvihome/nuvi_paths.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_NUVI_PATHS_H
#define __APPS_EXAMPLES_NUVIHOME_NUVI_PATHS_H

#include <nuttx/config.h>

/* Where a unit keeps its files: the built-in GARMIN drive, or the SD card on
 * the 350 and 200 (nothing of ours is in their flash).  Always use this, so
 * that a feature works on every unit.
 */

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
#  define NUVI_DRIVE  "/mnt/sd"
#else
#  define NUVI_DRIVE  "/mnt/garmin"
#endif

#ifdef CONFIG_OMAP16XX_NAND
#  define NUVI_CFG_DIR "/mnt/cfg"
#else
#  define NUVI_CFG_DIR NUVI_DRIVE
#endif

#endif
