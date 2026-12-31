/****************************************************************************
 * apps/examples/nuvihome/files.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher: state of the Files screen, shared with its WAV player and with
 * "home /path/picture".
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_FILES_H
#define __APPS_EXAMPLES_NUVIHOME_FILES_H

#include <nuttx/config.h>

#include <stdbool.h>
#include <stdint.h>

#include <lvgl/lvgl.h>

#define FILES_MAX    200
#define FILES_NAMELEN 64

struct fentry_s
{
  char     name[FILES_NAMELEN];
  bool     dir;
  uint32_t size;
};

struct files_s
{
  lv_obj_t *scr;
  lv_obj_t *title;
  lv_obj_t *list;
  lv_obj_t *viewer;
  lv_obj_t *pic;                     /* picture viewer (full screen) */
  lv_obj_t *pic_img;
  lv_obj_t *pic_lbl;
  int       pic_idx;
  bool      pic_swiped;
  char      path[256];
  int       n;
  struct fentry_s e[FILES_MAX];
};

struct wav_s
{
  char          path[340];
  volatile bool stop;
  volatile int  state;                   /* 0 playing, 1 done, <0 error */
  volatile uint32_t played_ms;
  uint32_t      total_ms;
  char          info[96];
  lv_obj_t     *box;
  lv_obj_t     *lbl;
  lv_obj_t     *btnlbl;
  lv_timer_t   *timer;
};

extern struct files_s *g_fl;
extern struct wav_s g_wav;

void pic_open(int idx);
bool files_is_wav(const char *name);
void wav_open(const struct fentry_s *fe);
void files_fill(void);

#endif
