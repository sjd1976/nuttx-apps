/****************************************************************************
 * apps/examples/nuvinit/nuvinit_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NuttX init entry point for the nuvi 52 (CONFIG_INIT_ENTRYPOINT=
 * "nuvinit_main"): starts the launcher at boot - standalone, without a PC -
 * then runs NSH as before.  NSH on the USB console only starts its session
 * when a PC opens the port, so it cannot start the launcher itself.
 ****************************************************************************/

#include <nuttx/config.h>

#include <sched.h>
#include <stdio.h>

int home_main(int argc, char *argv[]);
int nsh_main(int argc, char *argv[]);

int main(int argc, char *argv[])
{
  int pid = task_create("home", CONFIG_EXAMPLES_NUVIHOME_PRIORITY,
                        CONFIG_EXAMPLES_NUVIHOME_STACKSIZE, home_main, NULL);

  if (pid < 0)
    {
      printf("nuvinit: launcher not started\n");
    }

  return nsh_main(argc, argv);
}
