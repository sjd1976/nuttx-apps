/****************************************************************************
 * apps/examples/nuvihome/ui_font.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fonts of the launcher, named after their size on the 480x272 boards.  The
 * 320x240 nuvi 350 uses the next smaller one.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_UI_FONT_H
#define __APPS_EXAMPLES_NUVIHOME_UI_FONT_H

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
#  define UI_FONT_14  lv_font_montserrat_12
#  define UI_FONT_16  lv_font_montserrat_14
#  define UI_FONT_20  lv_font_montserrat_16
#  define UI_FONT_24  lv_font_montserrat_20
#  define UI_FONT_48  lv_font_montserrat_40
#else
#  define UI_FONT_14  lv_font_montserrat_14
#  define UI_FONT_16  lv_font_montserrat_16
#  define UI_FONT_20  lv_font_montserrat_20
#  define UI_FONT_24  lv_font_montserrat_24
#  define UI_FONT_48  lv_font_montserrat_48
#endif

#endif
