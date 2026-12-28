/****************************************************************************
 * apps/examples/nuvihome/netapp.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Settings page "Network" (CONFIG_NET_SLIP):
 *   - Toggle the SLIP link: sl1 (10.0.1.2) over /dev/usbnet when an ESP32
 *     on the USB port has internet, else sl0 (10.0.0.2) over /dev/btspp
 *   - Toggle Dropbear SSH server (port 22, requires /mnt/garmin/.passwd)
 *   - One-shot UDP SNTP clock sync (pool.ntp.org:123 -> CLOCK_REALTIME UTC)
 *   - Show SPP RX/TX/drop counters from /dev/bc5
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_NET_SLIP

#include <arpa/inet.h>
#include <builtin/builtin.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <lvgl/lvgl.h>
#include <netutils/netlib.h>

#ifdef CONFIG_EXAMPLES_NUVIBT
#  include "bt_vm.h"
#endif
#include "nuvi_paths.h"
#include "netapp.h"
#include "ui_font.h"

#define NET_IP_LOCAL   "10.0.0.2"           /* phone over Bluetooth */
#define NET_IP_GW      "10.0.0.1"
#define USB_IP_LOCAL   "10.0.1.2"           /* ESP32 over USB */
#define USB_IP_GW      "10.0.1.1"
#define NET_IP_MASK    "255.255.255.0"
#if CONFIG_NET_SLIP_NINTERFACES > 1
#  define BT_IF        "sl0"
#  define USB_IF       "sl1"
#else                                  /* nuvi 52: no Bluetooth */
#  define USB_IF       "sl0"
#endif
#define PASSWD_PATH  NUVI_DRIVE "/.passwd"
#define NTP_EPOCH_OFF  2208988800ULL

#ifdef CONFIG_NETUTILS_DROPBEAR
static pid_t g_ssh_pid = -1;
#endif
static pthread_mutex_t g_ntp_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_ntp_busy;
static bool g_ntp_synced;
static char g_ntp_msg[64] = "";

static lv_timer_t *g_net_timer;

static struct
{
  lv_obj_t *scr;
  lv_obj_t *sl0_val;
  lv_obj_t *sl0_btn;
  lv_obj_t *sl0_lbl;
  lv_obj_t *ssh_val;
  lv_obj_t *ssh_btn;
  lv_obj_t *ssh_lbl;
  lv_obj_t *clk_val;
  lv_obj_t *clk_btn;
  lv_obj_t *spp_val;
  lv_obj_t *msg_l;
} g_ui;

static bool bt_spp_connected(void)
{
#ifdef CONFIG_EXAMPLES_NUVIBT
  struct bt_state_s st;

  bt_get_state(&st);
  return st.spp_dev > 0 || (st.conn_profiles & BTPROF_SPP) != 0;
#else
  return false;
#endif
}

/* The ESP32 on the USB port reports internet access (sta206x_usbnet.c). */

static bool usb_connected(void)
{
#ifdef CONFIG_NET_USBSLIP
  int st = 0;
  int fd = open("/dev/usbnet", O_RDONLY | O_NONBLOCK);

  if (fd < 0)
    {
      return false;
    }

  if (ioctl(fd, TIOCMGET, (unsigned long)(uintptr_t)&st) < 0)
    {
      st = 0;
    }

  close(fd);
  return (st & TIOCM_CD) != 0;
#else
  return false;
#endif
}

enum netapp_link_e netapp_link(void)
{
  return usb_connected() ? NETAPP_USB :
         bt_spp_connected() ? NETAPP_BT : NETAPP_NONE;
}

bool netapp_online(void)
{
  return netapp_link() != NETAPP_NONE;
}

static bool if_is_up(const char *name)
{
  uint8_t flags = 0;

  return netlib_getifstatus(name, &flags) == 0 && IFF_IS_UP(flags);
}

static int if_bring_up(const char *name, const char *ip, const char *gw)
{
  struct in_addr addr;
  int ret;

  addr.s_addr = inet_addr(ip);
  ret = netlib_set_ipv4addr(name, &addr);
  if (ret < 0)
    {
      return ret;
    }

  addr.s_addr = inet_addr(NET_IP_MASK);
  ret = netlib_set_ipv4netmask(name, &addr);
  if (ret < 0)
    {
      return ret;
    }

  addr.s_addr = inet_addr(gw);
  ret = netlib_set_dripv4addr(name, &addr);
  if (ret < 0)
    {
      return ret;
    }

  return netlib_ifup(name);
}

bool netapp_is_up(void)
{
#ifdef BT_IF
  if (if_is_up(BT_IF))
    {
      return true;
    }
#endif

  return if_is_up(USB_IF);
}

static int net_down(void)
{
#ifdef BT_IF
  if (if_is_up(BT_IF))
    {
      return netlib_ifdown(BT_IF);
    }
#endif

  return netlib_ifdown(USB_IF);
}

/* Bring up the interface of the current link.  NuttX sends to the first
 * interface that is up, so the other one goes down.
 */

int netapp_ensure_up(void)
{
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  enum netapp_link_e link = netapp_link();
  int ret = 0;

  pthread_mutex_lock(&lock);
#ifdef BT_IF
  bool usb = link == NETAPP_USB;

  if (if_is_up(usb ? BT_IF : USB_IF))
    {
      netlib_ifdown(usb ? BT_IF : USB_IF);
    }

  if (!usb)
    {
      if (!if_is_up(BT_IF))
        {
          ret = if_bring_up(BT_IF, NET_IP_LOCAL, NET_IP_GW);
        }
    }
  else
#endif
  if (!if_is_up(USB_IF))
    {
      ret = if_bring_up(USB_IF, USB_IP_LOCAL, USB_IP_GW);
    }

  pthread_mutex_unlock(&lock);
  if (ret == 0 && link != NETAPP_NONE && !netapp_time_synced())
    {
      netapp_sync_time_async();
    }

  return ret;
}

bool netapp_time_synced(void)
{
  bool v;

  pthread_mutex_lock(&g_ntp_lock);
  v = g_ntp_synced;
  pthread_mutex_unlock(&g_ntp_lock);
  return v;
}

static int sntp_once(const char *host)
{
  struct addrinfo hints;
  struct addrinfo *res = NULL;
  uint8_t pkt[48];
  struct pollfd pfd;
  int sock;
  int ret;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  ret = getaddrinfo(host, "123", &hints, &res);
  if (ret != 0 || res == NULL)
    {
      return -EHOSTUNREACH;
    }

  sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0)
    {
      ret = -errno;
      freeaddrinfo(res);
      return ret;
    }

  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x1b;                       /* LI=0, VN=3, Mode=3 (client) */

  if (sendto(sock, pkt, sizeof(pkt), 0, res->ai_addr, res->ai_addrlen) < 0)
    {
      ret = -errno;
      close(sock);
      freeaddrinfo(res);
      return ret;
    }

  freeaddrinfo(res);

  memset(&pfd, 0, sizeof(pfd));
  pfd.fd = sock;
  pfd.events = POLLIN;
  ret = poll(&pfd, 1, 4000);
  if (ret <= 0)
    {
      close(sock);
      return ret == 0 ? -ETIMEDOUT : -errno;
    }

  ssize_t n = recv(sock, pkt, sizeof(pkt), 0);
  close(sock);
  if (n < 48)
    {
      return -EIO;
    }

  uint32_t secs = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
                  ((uint32_t)pkt[42] << 8)  |  (uint32_t)pkt[43];
  uint32_t frac = ((uint32_t)pkt[44] << 24) | ((uint32_t)pkt[45] << 16) |
                  ((uint32_t)pkt[46] << 8)  |  (uint32_t)pkt[47];
  if (secs < NTP_EPOCH_OFF)
    {
      return -EINVAL;
    }

  struct timespec ts;
  ts.tv_sec = (time_t)(secs - NTP_EPOCH_OFF);
  ts.tv_nsec = (long)(((uint64_t)frac * 1000000000ULL) >> 32);
  if (clock_settime(CLOCK_REALTIME, &ts) < 0)
    {
      return -errno;
    }

  return 0;
}

static FAR void *ntp_thread(FAR void *arg)
{
  static const char * const servers[] =
  {
    "pool.ntp.org",
    "time.cloudflare.com",
  };

  int ret = -ETIMEDOUT;
  char msg[64];

  (void)arg;
  for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]); i++)
    {
      ret = sntp_once(servers[i]);
      if (ret == 0)
        {
          break;
        }
    }

  if (ret == 0)
    {
      struct timespec now;
      struct tm tm;

      clock_gettime(CLOCK_REALTIME, &now);
      gmtime_r(&now.tv_sec, &tm);
      snprintf(msg, sizeof(msg), "Synced %02d:%02d:%02d UTC",
               tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
  else
    {
      snprintf(msg, sizeof(msg), "Sync failed (%d)", ret);
    }

  pthread_mutex_lock(&g_ntp_lock);
  if (ret == 0)
    {
      g_ntp_synced = true;
    }

  strlcpy(g_ntp_msg, msg, sizeof(g_ntp_msg));
  g_ntp_busy = false;
  pthread_mutex_unlock(&g_ntp_lock);
  return NULL;
}

void netapp_sync_time_async(void)
{
  pthread_attr_t attr;
  pthread_t th;

  if (!netapp_is_up())
    {
      return;
    }

  if (!netapp_online())
    {
      pthread_mutex_lock(&g_ntp_lock);
      if (!g_ntp_busy)
        {
          strlcpy(g_ntp_msg, "No internet link",
                  sizeof(g_ntp_msg));
        }

      pthread_mutex_unlock(&g_ntp_lock);
      return;
    }

  pthread_mutex_lock(&g_ntp_lock);
  if (g_ntp_busy)
    {
      pthread_mutex_unlock(&g_ntp_lock);
      return;
    }

  g_ntp_busy = true;
  strlcpy(g_ntp_msg, "Syncing via NTP...", sizeof(g_ntp_msg));
  pthread_mutex_unlock(&g_ntp_lock);

  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 6144);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, ntp_thread, NULL) != 0)
    {
      pthread_mutex_lock(&g_ntp_lock);
      g_ntp_busy = false;
      strlcpy(g_ntp_msg, "Sync thread failed", sizeof(g_ntp_msg));
      pthread_mutex_unlock(&g_ntp_lock);
    }

  pthread_attr_destroy(&attr);
}

#ifdef CONFIG_NETUTILS_DROPBEAR
static bool ssh_running(void)
{
  if (g_ssh_pid <= 0)
    {
      return false;
    }

  int status;
  pid_t r = waitpid(g_ssh_pid, &status, WNOHANG);
  if (r == g_ssh_pid || (r < 0 && errno == ECHILD))
    {
      g_ssh_pid = -1;
      return false;
    }

  return kill(g_ssh_pid, 0) == 0;
}
#endif

#ifdef BT_IF
static void read_spp_stats(unsigned long *rx, unsigned long *tx,
                           unsigned long *drop)
{
  char buf[512];
  ssize_t n;
  int fd;

  *rx = 0;
  *tx = 0;
  *drop = 0;
  fd = open("/dev/bc5", O_RDONLY);
  if (fd < 0)
    {
      return;
    }

  n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    {
      return;
    }

  buf[n] = '\0';
  char *p = strstr(buf, "spp:");
  if (p != NULL)
    {
      sscanf(p, "spp: rx=%lu tx=%lu drop=%lu", rx, tx, drop);
    }
}
#endif

static void refresh_ui(void)
{
  if (g_ui.scr == NULL)
    {
      return;
    }

  bool up = netapp_is_up();
  enum netapp_link_e link = netapp_link();
  struct timespec now;
  struct tm tm;
  char msg[64];

  if (up)
    {
      lv_label_set_text(g_ui.sl0_val, if_is_up(USB_IF) ?
#ifdef CONFIG_ARCH_CHIP_OMAP16XX                 /* narrow screen */
                        "USB " USB_IP_LOCAL :
#else
                        "UP  USB  " USB_IP_LOCAL " -> " USB_IP_GW :
#endif
                        "UP  BT  " NET_IP_LOCAL " -> " NET_IP_GW);
      lv_obj_set_style_text_color(g_ui.sl0_val, lv_color_hex(0x4ad67a), 0);
      lv_label_set_text(g_ui.sl0_lbl, "Disable");
      lv_obj_set_style_bg_color(g_ui.sl0_btn, lv_color_hex(0x8c3a3a), 0);
    }
  else
    {
      lv_label_set_text(g_ui.sl0_val, "DOWN");
      lv_obj_set_style_text_color(g_ui.sl0_val, lv_color_hex(0x9aa4ae), 0);
      lv_label_set_text(g_ui.sl0_lbl, "Enable");
      lv_obj_set_style_bg_color(g_ui.sl0_btn, lv_color_hex(0x278a52), 0);
    }

#ifdef CONFIG_NETUTILS_DROPBEAR
  bool has_pw = access(PASSWD_PATH, R_OK) == 0;

  if (ssh_running())
    {
      lv_label_set_text(g_ui.ssh_val, "Running on port 22");
      lv_obj_set_style_text_color(g_ui.ssh_val, lv_color_hex(0x4ad67a), 0);
      lv_label_set_text(g_ui.ssh_lbl, "Stop");
      lv_obj_set_style_bg_color(g_ui.ssh_btn, lv_color_hex(0x8c3a3a), 0);
    }
  else if (!has_pw)
    {
      lv_label_set_text(g_ui.ssh_val, "Set " PASSWD_PATH " first");
      lv_obj_set_style_text_color(g_ui.ssh_val, lv_color_hex(0xe0a040), 0);
      lv_label_set_text(g_ui.ssh_lbl, "Start");
      lv_obj_set_style_bg_color(g_ui.ssh_btn, lv_color_hex(0x454f5a), 0);
    }
  else
    {
      lv_label_set_text(g_ui.ssh_val, "Stopped");
      lv_obj_set_style_text_color(g_ui.ssh_val, lv_color_hex(0x9aa4ae), 0);
      lv_label_set_text(g_ui.ssh_lbl, "Start");
      lv_obj_set_style_bg_color(g_ui.ssh_btn, lv_color_hex(0x2a6fb0), 0);
    }
#endif

  clock_gettime(CLOCK_REALTIME, &now);
  gmtime_r(&now.tv_sec, &tm);
  pthread_mutex_lock(&g_ntp_lock);
  strlcpy(msg, g_ntp_msg, sizeof(msg));
  bool synced = g_ntp_synced;
  bool busy = g_ntp_busy;
  pthread_mutex_unlock(&g_ntp_lock);

  if (busy)
    {
      lv_label_set_text(g_ui.clk_val, msg);
      lv_obj_set_style_text_color(g_ui.clk_val, lv_color_hex(0x70b0f0), 0);
    }
  else
    {
#ifdef CONFIG_ARCH_CHIP_OMAP16XX
      lv_label_set_text_fmt(g_ui.clk_val, "%02d:%02d:%02d UTC",
                            tm.tm_hour, tm.tm_min, tm.tm_sec);
#else
      lv_label_set_text_fmt(g_ui.clk_val,
                            "%04d-%02d-%02d %02d:%02d:%02d UTC%s",
                            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                            tm.tm_hour, tm.tm_min, tm.tm_sec,
                            synced ? "  (NTP)" : "");
#endif
      lv_obj_set_style_text_color(g_ui.clk_val,
                                  synced ? lv_color_hex(0x4ad67a)
                                         : lv_color_white(), 0);
    }

  if (msg[0] != '\0' && !busy)
    {
      lv_label_set_text(g_ui.msg_l, msg);
    }

#ifdef BT_IF
  unsigned long rx;
  unsigned long tx;
  unsigned long drop;

  read_spp_stats(&rx, &tx, &drop);
  lv_label_set_text_fmt(g_ui.spp_val, "Internet: %s  |  BT RX %lu  TX %lu  drop %lu",
                        link == NETAPP_USB ? "USB (ESP32)" :
                        link == NETAPP_BT ? "Bluetooth" : "none",
                        rx, tx, drop);
#else
  lv_label_set_text_fmt(g_ui.spp_val, "Internet: %s",
                        link == NETAPP_USB ? "USB (ESP32)" : "none");
#endif
}

static void sl0_toggle_cb(lv_event_t *e)
{
  (void)e;
  if (netapp_is_up())
    {
      int ret = net_down();
      lv_label_set_text_fmt(g_ui.msg_l,
                            ret == 0 ? "Network down" : "ifdown failed (%d)",
                            ret);
    }
  else
    {
      int ret = netapp_ensure_up();
      lv_label_set_text_fmt(g_ui.msg_l,
                            ret == 0 ? "Network up"
                                     : "Network up failed (%d)", ret);
    }

  refresh_ui();
}

#ifdef CONFIG_NETUTILS_DROPBEAR
static void ssh_toggle_cb(lv_event_t *e)
{
  (void)e;
  if (ssh_running())
    {
      kill(g_ssh_pid, SIGTERM);
      usleep(200000);
      ssh_running();
      lv_label_set_text(g_ui.msg_l, "SSH stop requested");
      refresh_ui();
      return;
    }

  if (access(PASSWD_PATH, R_OK) != 0)
    {
      lv_label_set_text(g_ui.msg_l, "Missing " PASSWD_PATH);
      return;
    }

  if (!netapp_is_up())
    {
      int r = netapp_ensure_up();
      if (r < 0)
        {
          lv_label_set_text_fmt(g_ui.msg_l, "Network up failed (%d)", r);
          return;
        }
    }

  char *argv[] = { "dropbear", NULL };
  int pid = exec_builtin("dropbear", argv, NULL);
  if (pid < 0)
    {
      lv_label_set_text_fmt(g_ui.msg_l, "dropbear start failed (%d)", errno);
      return;
    }

  g_ssh_pid = (pid_t)pid;
  lv_label_set_text_fmt(g_ui.msg_l, "dropbear started (pid %d)", pid);
  refresh_ui();
}
#endif

static void sync_cb(lv_event_t *e)
{
  (void)e;
  if (!netapp_is_up())
    {
      int r = netapp_ensure_up();
      if (r < 0)
        {
          lv_label_set_text_fmt(g_ui.msg_l, "Network up failed (%d)", r);
          return;
        }
    }

  netapp_sync_time_async();
  refresh_ui();
}

static void timer_cb(lv_timer_t *t)
{
  (void)t;
  refresh_ui();
}

static void delete_cb(lv_event_t *e)
{
  lv_timer_t *t = lv_event_get_user_data(e);

  if (t != NULL)
    {
      lv_timer_delete(t);
      if (t == g_net_timer)
        {
          g_net_timer = NULL;
        }
    }

  if (lv_event_get_target(e) == g_ui.scr)
    {
      memset(&g_ui, 0, sizeof(g_ui));
    }
}

static lv_obj_t *make_row(lv_obj_t *parent, int w, int y, const char *heading,
                          lv_obj_t **val_out, const char *btn_txt,
                          lv_event_cb_t cb, lv_obj_t **btn_out,
                          lv_obj_t **lbl_out)
{
  lv_obj_t *c = lv_obj_create(parent);
  lv_obj_t *hl;
  lv_obj_t *vl;

  lv_obj_set_pos(c, 0, y);
  lv_obj_set_size(c, w, 48);
  lv_obj_set_style_bg_color(c, lv_color_hex(0x1e252d), 0);
  lv_obj_set_style_border_width(c, 0, 0);
  lv_obj_set_style_radius(c, 10, 0);
  lv_obj_set_style_pad_all(c, 0, 0);
  lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);

  hl = lv_label_create(c);
  lv_obj_set_style_text_font(hl, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(hl, lv_color_hex(0x8a96a3), 0);
  lv_obj_set_pos(hl, 10, 4);
  lv_label_set_text(hl, heading);

  vl = lv_label_create(c);
  lv_obj_set_style_text_font(vl, &UI_FONT_16, 0);
  lv_obj_set_style_text_color(vl, lv_color_white(), 0);
  lv_obj_set_pos(vl, 10, 23);
  lv_obj_set_width(vl, btn_txt != NULL ? w - 118 : w - 20);
  lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
  *val_out = vl;

  if (btn_txt != NULL)
    {
      lv_obj_t *b = lv_button_create(c);
      lv_obj_t *bl = lv_label_create(b);

      lv_obj_set_pos(b, w - 102, 7);
      lv_obj_set_size(b, 96, 34);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x2a6fb0), 0);
      lv_obj_set_style_radius(b, 8, 0);
      lv_obj_set_style_shadow_width(b, 0, 0);
      lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
      lv_obj_set_style_text_font(bl, &UI_FONT_14, 0);
      lv_label_set_text(bl, btn_txt);
      lv_obj_center(bl);
      if (btn_out != NULL)
        {
          *btn_out = b;
        }

      if (lbl_out != NULL)
        {
          *lbl_out = bl;
        }
    }

  return c;
}

void netapp_build(lv_obj_t *scr, int w)
{
  lv_timer_t *t;
  int y = 0;

  if (g_net_timer != NULL)
    {
      lv_timer_delete(g_net_timer);
      g_net_timer = NULL;
    }

  memset(&g_ui, 0, sizeof(g_ui));
  g_ui.scr = scr;

  make_row(scr, w, y, "Internet link", &g_ui.sl0_val,
           "Enable", sl0_toggle_cb, &g_ui.sl0_btn, &g_ui.sl0_lbl);
#ifdef CONFIG_NETUTILS_DROPBEAR
  y += 52;
  make_row(scr, w, y, "SSH (Dropbear)", &g_ui.ssh_val,
           "Start", ssh_toggle_cb, &g_ui.ssh_btn, &g_ui.ssh_lbl);
#endif
  y += 52;
  make_row(scr, w, y, "Clock (SNTP)", &g_ui.clk_val,
           "Sync Time", sync_cb, &g_ui.clk_btn, NULL);

  g_ui.spp_val = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.spp_val, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(g_ui.spp_val, lv_color_hex(0x9aa4ae), 0);
  lv_obj_set_pos(g_ui.spp_val, 2, y + 52);
  lv_obj_set_width(g_ui.spp_val, w - 4);

  g_ui.msg_l = lv_label_create(scr);
  lv_obj_set_style_text_font(g_ui.msg_l, &UI_FONT_14, 0);
  lv_obj_set_style_text_color(g_ui.msg_l, lv_color_hex(0x70b0f0), 0);
  lv_obj_set_pos(g_ui.msg_l, 2, y + 90);
  lv_obj_set_width(g_ui.msg_l, w - 4);
  lv_label_set_text(g_ui.msg_l, "");

  t = lv_timer_create(timer_cb, 1000, NULL);
  g_net_timer = t;
  lv_obj_add_event_cb(scr, delete_cb, LV_EVENT_DELETE, t);
  refresh_ui();
}

#endif /* CONFIG_NET_SLIP */
