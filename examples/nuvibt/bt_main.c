/****************************************************************************
 * apps/examples/nuvibt/bt_main.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NSH "bt": nuvi 1390 Bluetooth (RoadTunes VM protocol, bt_vm.h).
 *   bt                  state + /dev/bc5 link status
 *   bt mon [SECS]       print VM messages (default 30 s; ring + new ones)
 *   bt raw OP [W ...]   send {len, 0x0201, OP, 2*n, W...} (hex), show replies
 *   bt on | off         VM power on / off
 *   bt dial NUMBER | answer | reject | end | vol 0..15
 *   bt mute on|off      call microphone mute
 *   bt pairsave         save the pairing list now (/dev/bc5 "pairsave")
 *   bt audio on|off     test hook: codec to the call (on) or media (off)
 * All messages are also logged to /mnt/garmin/btlog.txt by the service.
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <nuttx/audio/audio.h>
#include <unistd.h>

#include "bt_vm.h"

static void show_state(void)
{
  struct bt_state_s st;
  char line[200];
  int fd;

  bt_get_state(&st);
  printf("bt: service %s, btvm %s, power %s, dev %d, conn state %d "
         "(profiles %04x), call %d (state %d, audio %d), number '%s'\n",
         st.running ? "up" : "down", st.link ? "open" : "closed",
         st.powered < 0 ? "?" : st.powered ? "on" : "off", st.dev,
         st.conn_state, st.conn_profiles, st.call, st.call_state,
         st.call_audio, st.number);
  printf("    phone %s, mic %s, sco %d\n",
         bt_connected(&st) ? "connected" : "not connected",
         st.mic_muted ? "muted" : "on", st.sco);
  printf("    rx %lu (events %lu), last %03x, last reply %03x status %u\n",
         (unsigned long)st.rx, (unsigned long)st.events, st.last_id,
         st.last_reply_id, st.last_status);

  fd = open("/dev/bc5", O_RDONLY);
  if (fd >= 0)
    {
      ssize_t n = read(fd, line, sizeof(line) - 1);
      if (n > 0)
        {
          line[n] = 0;
          printf("    bc5: %s", line);
        }

      close(fd);
    }
}

static void monitor(uint32_t *pos, int ms)
{
  struct bt_msg_s m;
  char line[400];

  for (int t = 0; t <= ms; t += 50)
    {
      while (bt_next_msg(pos, &m))
        {
          bt_format_msg(&m, line, sizeof(line));
          fputs(line, stdout);
        }

      fflush(stdout);
      if (t < ms)
        {
          usleep(50 * 1000);
        }
    }
}

static int report(const char *what, int ret)
{
  if (ret < 0)
    {
      printf("bt: %s failed: %d\n", what, ret);
      return 1;
    }

  return 0;
}

int main(int argc, FAR char *argv[])
{
  uint32_t pos;
  struct bt_msg_s m;

  bt_service_start();
  usleep(100 * 1000);

  /* skip what is already in the ring for the commands below */

  pos = 0;
  while (bt_next_msg(&pos, &m));

  if (argc < 2 || strcmp(argv[1], "status") == 0)
    {
      show_state();
      return 0;
    }

  if (strcmp(argv[1], "mon") == 0)
    {
      int secs = argc > 2 ? atoi(argv[2]) : 30;
      uint32_t p0 = 0;

      monitor(&p0, secs * 1000);
      return 0;
    }

  if (strcmp(argv[1], "raw") == 0 && argc >= 3)
    {
      uint16_t a[BT_MSG_WORDS];
      int n = 0;

      for (int i = 3; i < argc && n < BT_MSG_WORDS - 4; i++)
        {
          a[n++] = (uint16_t)strtoul(argv[i], NULL, 16);
        }

      if (report("raw", bt_send((uint16_t)strtoul(argv[2], NULL, 16),
                                a, n)))
        {
          return 1;
        }

      monitor(&pos, 2000);
      return 0;
    }

  if (strcmp(argv[1], "audio") == 0 && argc >= 3)
    {
      /* test hook: codec to the call (1) or back to media (0) */

      int fd = open("/dev/audio0", O_WRONLY);
      int on = strcmp(argv[2], "on") == 0;
      int ret = fd < 0 ? -errno : ioctl(fd, _AUDIOIOC(0x73), on);

      if (fd >= 0)
        {
          close(fd);
        }

      printf("bt: call audio %s -> %d\n", on ? "on" : "off", ret);
      return ret < 0;
    }

  if (strcmp(argv[1], "mute") == 0 && argc >= 3)
    {
      if (report("mute", bt_mute(strcmp(argv[2], "on") == 0)))
        {
          return 1;
        }

      monitor(&pos, 2000);
      return 0;
    }

  if (strcmp(argv[1], "pairsave") == 0)
    {
      int fd = open("/dev/bc5", O_WRONLY);
      int ret = fd < 0 ? -errno : (write(fd, "pairsave", 8) < 0 ? -errno : 0);

      if (fd >= 0)
        {
          close(fd);
        }

      printf("bt: pairsave -> %d\n", ret);
      return ret < 0;
    }

  if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)
    {
      if (report(argv[1], bt_power(argv[1][1] == 'n')))
        {
          return 1;
        }

      monitor(&pos, 2000);
      return 0;
    }

  if (strcmp(argv[1], "dial") == 0 && argc >= 3)
    {
      if (report("dial", bt_dial(argv[2])))
        {
          return 1;
        }

      monitor(&pos, 3000);
      return 0;
    }

  if (strcmp(argv[1], "answer") == 0 || strcmp(argv[1], "reject") == 0 ||
      strcmp(argv[1], "end") == 0)
    {
      int ret = argv[1][0] == 'a' ? bt_answer() :
                argv[1][0] == 'r' ? bt_reject() : bt_end();

      if (report(argv[1], ret))
        {
          return 1;
        }

      monitor(&pos, 2000);
      return 0;
    }

  if (strcmp(argv[1], "vol") == 0 && argc >= 3)
    {
      if (report("vol", bt_volume(atoi(argv[2]))))
        {
          return 1;
        }

      monitor(&pos, 1000);
      return 0;
    }

  printf("usage: bt [status] | mon [secs] | raw OP [W..] | on | off |\n"
         "       mute on|off | pairsave | audio on|off |\n"
         "       dial NUMBER | answer | reject | end | vol 0..15\n");
  return 1;
}
