/****************************************************************************
 * apps/examples/nuvibt/bt_vm.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nuvi 1390 Bluetooth = CSR BC5 running Garmin's "RoadTunes" VM app (HFP,
 * phonebook, CVC on chip).  The host only speaks the VM message protocol
 * on BCSP channel 13 (kernel: /dev/btvm, sta206x_bc5.c).  Protocol notes:
 * docs/nuvi1390_bluetooth.md.
 *
 * Message = uint16 LE words {len_words, 0x0201, id, nbytes, payload...}.
 *   host -> chip: id = op 0x00..0x3f
 *   chip -> host: id = 0x100 | op (reply, payload[0] = status, 0 = OK)
 *                 id = 0x2xx       (unsolicited event)
 *
 * One service thread is the only reader of /dev/btvm; it keeps a state
 * snapshot, an event ring (for "bt mon") and a log on the GARMIN drive.
 * Flat build: the launcher's Phone screen and the "bt" command share it.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_NUVIBT_BT_VM_H
#define __APPS_EXAMPLES_NUVIBT_BT_VM_H

#include <stdbool.h>
#include <stdint.h>

/* Ops.  [L] live-verified, [V] as the stock navigator uses it (format and
 * use), [I] meaning inferred - confirm live (docs/nuvi1390_bluetooth.md).
 */

#define BTOP_POWER_ON     0x00  /* [L] {}                       */
#define BTOP_POWER_OFF    0x01  /* [V] {} reply 0x101 -> "off"  */
#define BTOP_CONNECT      0x09  /* [V] {1 << slot}; [I] connect paired slot */
#define BTOP_CONN_PROF    0x0b  /* [V] {dev, 1 << profile} connect profile */
#define BTOP_DISC_PROF    0x0c  /* [V] {slot+1, 1 << profile}; [I] disconnect */

#define BTPROF_HFP        0x0001
#define BTPROF_SPP        0x0020
#define BTOP_DIAL         0x0d  /* [V] {dev, 0, number as 1 char/word, 32 words} */
#define BTOP_CALL_END     0x0e  /* [V] {dev} hang up; while ringing it does nothing [L] */
#define BTOP_CALL_ANSWER  0x0f  /* [V] {dev} answer (stock "Answer" button;
                                 * state 5 -> 0x17 {dev,1}); audit 2026-12-18 */
#define BTOP_CALL_REJECT  0x10  /* [V] {dev} reject/ignore (stock "Ignore" button;
                                 * state 5 -> 0x17 {dev,4}); live: ends the call */
#define BTOP_DTMF         0x11  /* [I] {dev, char}                 */
#define BTOP_MIC_MUTE     0x18  /* [V] {1} mute / {0} mic on (navigator call screen sends {0}) */
#define BTOP_VOLUME       0x16  /* [L] {1, level 0..15} reply 0x116 */
#define BTOP_CHLD         0x17  /* [I] {dev, n} three-way calling (CSR hfp_chld) */
#define BTOP_VOICE_DIAL   0x19  /* [V] {dev, on}                   */
#define BTOP_AUDIO_ROUTE  0x34  /* [L] {mode, rate, rate} reply 0x12d */

/* Events [V] = handled by the stock navigator. */

#define BTEV_CONN         0x203 /* {dev, state (0 = connected, 3 = disconnected), profile mask} */
#define BTEV_RING         0x204 /* incoming call (navigator: state "incoming") */
#define BTEV_CALL_STATE   0x205 /* [V] {dev, state}: 0 idle, 1 incoming, 2/3 outgoing [I],
                                 * 4 active [L], 5 waiting, 7 held [I]; the stock navigator
                                 * routes call audio on for any state != 0 */
#define BTEV_SCO          0x209 /* [L] {2, 1} after a call became active, {2, 0x0d} after hang-up [I] (SCO up/down) */
#define BTEV_CALLER_ID    0x206 /* {?, ?, number 1 char/word, <= 31} */
#define BTEV_NUMBER       0x207 /* [I] number of the current/dialed call */

#define BT_NUM_MAX        32

struct bt_state_s
{
  bool     running;             /* service thread up */
  bool     link;                /* /dev/bc5 ready, /dev/btvm open */
  int      powered;             /* -1 unknown, 0 off, 1 on (reply 0x100/0x101) */
  int      dev;                 /* device index used in call ops (default 1) */
  int      spp_dev;             /* device index holding active SPP link (0 = none) */
  int      conn_state;          /* last BTEV_CONN state, -1 unknown */
  uint16_t conn_profiles;       /* last BTEV_CONN profile mask */
  int      call;                /* 0 idle, 1 ringing, 2 dialing, 3 in call */
  int      call_state;          /* raw BTEV_CALL_STATE state, -1 unknown */
  int      call_audio;          /* 1 = codec routed to the call (PCMIOC_CALL) */
  char     number[BT_NUM_MAX];  /* caller id / dialed number */
  bool     mic_muted;           /* last op 0x18 sent */
  int      sco;                 /* last BTEV_SCO value (1 up, 0x0d down [I]) */
  uint32_t phone_ms;            /* time of the last phone status event, 0 = none */
  uint32_t rx;                  /* messages received */
  uint32_t events;              /* of which 0x2xx */
  uint16_t last_id;
  uint16_t last_status;         /* payload[0] of the last reply */
  uint16_t last_reply_id;
};

/* One received message (words), for the event ring. */

#define BT_MSG_WORDS      64

struct bt_msg_s
{
  uint32_t t_ms;                /* since service start */
  uint16_t nw;
  uint16_t w[BT_MSG_WORDS];
};

int  bt_service_start(void);           /* idempotent */
void bt_get_state(struct bt_state_s *st);

/* Event ring: *pos = 0 initially; returns 1 and fills *m while new
 * messages exist (skips ahead if the reader fell behind), else 0.
 */

int  bt_next_msg(uint32_t *pos, struct bt_msg_s *m);

/* Senders: return 0 when the message went out (BCSP-acked), else -errno.
 * Replies arrive asynchronously (state.last_reply_id / last_status).
 */

int  bt_send(uint16_t op, const uint16_t *args, int nargs);
int  bt_power(bool on);
int  bt_dial(const char *number);
int  bt_answer(void);
int  bt_reject(void);
int  bt_end(void);
int  bt_volume(int level);
int  bt_mute(bool mute);
int  bt_spp_connect(int dev);
int  bt_spp_disconnect(int dev);
bool bt_connected(const struct bt_state_s *st);

const char *bt_id_name(uint16_t id);
int  bt_format_msg(const struct bt_msg_s *m, char *buf, int len);

#endif /* __APPS_EXAMPLES_NUVIBT_BT_VM_H */
