/****************************************************************************
 * apps/examples/nuvihome/mp3play.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * MP3 player without a user interface: a list of songs and a thread that
 * decodes (libmad) and writes to /dev/audio0.  All calls return at once.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_MP3PLAY_H
#define __APPS_EXAMPLES_NUVIHOME_MP3PLAY_H

#include <stdbool.h>
#include <stdint.h>

struct mp3_status
{
  int      index;                                /* song, -1 = none */
  bool     active;                               /* playing or paused */
  bool     paused;
  bool     shuffle;
  uint32_t pos_ms;
  uint32_t len_ms;                               /* 0 = unknown */
  uint32_t songs;                                /* played since the start */
  uint32_t busy;                                 /* CPU time per 1000 */
  int      kbps;
  int      hz;
  char     title[96];
  char     artist[64];
  char     error[48];
};

int  mp3_scan(void);                             /* fills the list: count */
int  mp3_count(void);
void mp3_name(int i, char *buf, int len);        /* file name for lists */
void mp3_start(int i);
void mp3_pause(bool on);
void mp3_step(int d);                            /* +1 next, -1 previous */
void mp3_seek(uint32_t ms);
void mp3_stop(void);
void mp3_shuffle(bool on);
void mp3_get(struct mp3_status *st);
bool mp3_active(void);                           /* playing, not paused */

#endif
