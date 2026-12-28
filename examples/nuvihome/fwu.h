/****************************************************************************
 * apps/examples/nuvihome/fwu.h
 *
 * SPDX-License-Identifier: Apache-2.0
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIHOME_FWU_H
#define __APPS_EXAMPLES_NUVIHOME_FWU_H

#include <nuttx/config.h>
#include <stddef.h>
#include <stdint.h>
#include <arch/board/board.h>

#ifdef CONFIG_ARCH_CHIP_OMAP16XX
/* No in-OS update on this unit: nothing here may write its flash.  With the
 * stubs below the launcher never finds an update and cannot install one.
 */

#  define FWU_NONE  1
#  define FWU_REAL  0
#  define FWU_TEST  1

struct nvu_header_s
{
  char     version[32];
  uint32_t payload_size;
};
#endif

#ifdef CONFIG_ARCH_BOARD_NUVI1390
#  define FWU_FILE "nuvi1390_update.nvu"
#else
#  define FWU_FILE "nuvi52_update.nvu"
#endif

enum fwu_phase_e
{
  FWU_IDLE = 0,
  FWU_LOADING,
  FWU_CHECKING,
  FWU_WRITING,
  FWU_DONE,
  FWU_FAILED
};

struct fwu_progress_s
{
  volatile int phase;
  volatile uint32_t loaded;
  volatile uint32_t total;
  volatile int err;
  char status[200];                 /* last /dev/fwupdate line */
};

#ifdef FWU_NONE
#  define fwu_read_header(path, h)  (-1)
#  define fwu_find(path, len, h)    (-1)
#  define fwu_status(buf, len)      (-1)
#  define fwu_run(path, mode, p)    ((p)->phase = FWU_FAILED)
#  define fwu_cli(argc, argv)       (1)
#else
int fwu_read_header(const char *path, struct nvu_header_s *h);
int fwu_find(char *path, size_t len, struct nvu_header_s *h);
int fwu_status(char *buf, size_t len);
int fwu_run(const char *path, int mode, struct fwu_progress_s *p);
int fwu_cli(int argc, char *argv[]);
#endif

#endif
