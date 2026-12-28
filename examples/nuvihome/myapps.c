/****************************************************************************
 * apps/examples/nuvihome/myapps.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launcher "My Apps" screen:
 *   - Scans /mnt/garmin/apps/*.so (dlopen LVGL plugins)
 *   - Scans /mnt/garmin/bin/*     (standalone loadable ELF binaries)
 ****************************************************************************/

#include <nuttx/config.h>

#if defined(CONFIG_ELF) || defined(CONFIG_LIBC_DLFCN)

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lvgl/lvgl.h>
#include <netutils/base64.h>

#include "nuvi_paths.h"
#include "myapps.h"

#define MYAPPS_PLUGIN_DIR NUVI_DRIVE "/apps"
#define MYAPPS_BIN_DIR    NUVI_DRIVE "/bin"
#define MYAPPS_MAX_ITEMS  24

struct myapps_item_s
{
  char name[48];
  char path[96];
  bool is_plugin;
};

static struct myapps_item_s g_items[MYAPPS_MAX_ITEMS];
static int g_nitems;
static const struct nuvi_host_api_s *g_host;
static lv_obj_t *g_list_box;
static char g_pending_exec[128];

static struct
{
  void                            *handle;
  const struct nuvi_plugin_info_s *info;
  lv_obj_t                        *scr;
} g_plugin;

static bool is_elf_file(const char *path)
{
  unsigned char magic[4];
  struct stat st;
  int fd;
  ssize_t n;

  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 52)
    {
      return false;
    }

  fd = open(path, O_RDONLY);
  if (fd < 0)
    {
      return false;
    }

  n = read(fd, magic, sizeof(magic));
  close(fd);
  return n == 4 &&
         magic[0] == 0x7f && magic[1] == 'E' &&
         magic[2] == 'L'  && magic[3] == 'F';
}

static bool has_so_suffix(const char *name)
{
  size_t len = strlen(name);
  return len > 3 && strcmp(name + len - 3, ".so") == 0;
}

static void scan_dir(const char *dir_path, bool plugin_mode)
{
  DIR *d = opendir(dir_path);
  struct dirent *de;

  if (d == NULL)
    {
      return;
    }

  while ((de = readdir(d)) != NULL && g_nitems < MYAPPS_MAX_ITEMS)
    {
      if (de->d_name[0] == '.')
        {
          continue;
        }

      if (plugin_mode && !has_so_suffix(de->d_name))
        {
          continue;
        }

      char full[96];
      snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
      if (!is_elf_file(full))
        {
          continue;
        }

      struct myapps_item_s *it = &g_items[g_nitems++];
      strlcpy(it->name, de->d_name, sizeof(it->name));
      strlcpy(it->path, full, sizeof(it->path));
      it->is_plugin = plugin_mode;
    }

  closedir(d);
}

static void rescan(void)
{
  g_nitems = 0;
  scan_dir(MYAPPS_PLUGIN_DIR, true);
  scan_dir(MYAPPS_BIN_DIR, false);
}

bool myapps_plugin_active(void)
{
  return g_plugin.handle != NULL;
}

void myapps_unload_plugin(lv_obj_t *home_scr)
{
  void *handle = g_plugin.handle;
  const struct nuvi_plugin_info_s *info = g_plugin.info;
  lv_obj_t *scr = g_plugin.scr;

  if (handle == NULL)
    {
      return;
    }

  g_plugin.handle = NULL;
  g_plugin.info = NULL;
  g_plugin.scr = NULL;

  if (info != NULL && info->destroy != NULL)
    {
      info->destroy();
    }

  if (scr != NULL)
    {
      if (home_scr != NULL && lv_screen_active() == scr)
        {
          lv_screen_load(home_scr);
        }

      lv_obj_delete(scr);
    }

  dlclose(handle);
}

void myapps_launch_plugin(const char *path,
                          const struct nuvi_host_api_s *host)
{
  void *h;
  nuvi_plugin_info_fn info_fn;
  const struct nuvi_plugin_info_s *info;
  lv_obj_t *scr;

  if (host == NULL || path == NULL || path[0] == '\0')
    {
      return;
    }

  myapps_unload_plugin(NULL);

#ifdef CONFIG_LIBC_DLFCN
  h = dlopen(path, RTLD_NOW);
  if (h == NULL)
    {
      const char *err = dlerror();
      printf("myapps: dlopen(%s) failed: %s\n", path, err ? err : "?");
      if (host->toast != NULL)
        {
          host->toast("Plugin load failed");
        }

      return;
    }

  info_fn = (nuvi_plugin_info_fn)dlsym(h, "nuvi_plugin_info");
  if (info_fn == NULL)
    {
      printf("myapps: %s missing nuvi_plugin_info\n", path);
      dlclose(h);
      if (host->toast != NULL)
        {
          host->toast("Bad plugin entry");
        }

      return;
    }

  info = info_fn();
  if (info == NULL || info->abi_version != NUVI_PLUGIN_ABI_VER ||
      info->build == NULL)
    {
      printf("myapps: %s bad plugin ABI\n", path);
      dlclose(h);
      if (host->toast != NULL)
        {
          host->toast("Plugin ABI mismatch");
        }

      return;
    }

  scr = host->app_screen(info->color ? info->color : 0x15191d);
  g_plugin.handle = h;
  g_plugin.info = info;
  g_plugin.scr = scr;
  printf("myapps: loaded plugin '%s' from %s\n",
         info->name ? info->name : path, path);
  info->build(scr, host);
#else
  (void)h;
  (void)info_fn;
  (void)info;
  (void)scr;
  if (host->toast != NULL)
    {
      host->toast("dlopen disabled");
    }
#endif
}

void myapps_request_exec(const char *path)
{
  if (path != NULL && path[0] != '\0')
    {
      strlcpy(g_pending_exec, path, sizeof(g_pending_exec));
    }
}

bool myapps_take_pending_exec(char *out, size_t sz)
{
  if (g_pending_exec[0] == '\0')
    {
      return false;
    }

  strlcpy(out, g_pending_exec, sz);
  g_pending_exec[0] = '\0';
  return true;
}

static void item_cb(lv_event_t *e)
{
  int idx = (int)(uintptr_t)lv_event_get_user_data(e);

  if (idx < 0 || idx >= g_nitems)
    {
      return;
    }

  if (g_items[idx].is_plugin)
    {
      myapps_launch_plugin(g_items[idx].path, g_host);
    }
  else
    {
      myapps_request_exec(g_items[idx].path);
    }
}

static void populate_list(void)
{
  if (g_list_box == NULL)
    {
      return;
    }

  lv_obj_clean(g_list_box);
  rescan();

  if (g_nitems == 0)
    {
      lv_obj_t *l = lv_label_create(g_list_box);
      lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
      lv_obj_set_style_text_color(l, lv_color_hex(0x9aa4ae), 0);
      lv_obj_set_width(l, 420);
      lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
      lv_label_set_text(l,
                        "No apps found.\n\n"
                        "Drop .so plugins in " MYAPPS_PLUGIN_DIR "\n"
                        "or ELF binaries in " MYAPPS_BIN_DIR);
      lv_obj_set_pos(l, 12, 24);
      return;
    }

  for (int i = 0; i < g_nitems; i++)
    {
      lv_obj_t *b = lv_button_create(g_list_box);
      lv_obj_t *l = lv_label_create(b);

      lv_obj_set_pos(b, 0, i * 48);
      lv_obj_set_size(b, 444, 42);
      lv_obj_set_style_bg_color(b,
                                lv_color_hex(g_items[i].is_plugin ? 0x265c4b
                                                                  : 0x274c77),
                                0);
      lv_obj_set_style_radius(b, 8, 0);
      lv_obj_set_style_shadow_width(b, 0, 0);
      lv_obj_add_event_cb(b, item_cb, LV_EVENT_CLICKED,
                          (void *)(uintptr_t)i);

      lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
      lv_obj_set_style_text_color(l, lv_color_white(), 0);
      lv_label_set_text_fmt(l, "%s  %s",
                            g_items[i].is_plugin ? "[UI]" : "[ELF]",
                            g_items[i].name);
      lv_obj_align(l, LV_ALIGN_LEFT_MID, 12, 0);
    }
}

static void refresh_cb(lv_event_t *e)
{
  (void)e;
  populate_list();
}

static void list_del_cb(lv_event_t *e)
{
  if (lv_event_get_target(e) == g_list_box)
    {
      g_list_box = NULL;
    }
}

void myapps_build(lv_obj_t *scr, const struct nuvi_host_api_s *host)
{
  lv_obj_t *title;
  lv_obj_t *rb;
  lv_obj_t *rl;

  g_host = host;

  title = lv_label_create(scr);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
  lv_label_set_text(title, LV_SYMBOL_SD_CARD " My Apps");
  lv_obj_set_pos(title, 12, 10);

  rb = lv_button_create(scr);
  lv_obj_set_pos(rb, 300, 8);
  lv_obj_set_size(rb, 96, 32);
  lv_obj_set_style_bg_color(rb, lv_color_hex(0x2a6fb0), 0);
  lv_obj_set_style_radius(rb, 8, 0);
  lv_obj_set_style_shadow_width(rb, 0, 0);
  lv_obj_add_event_cb(rb, refresh_cb, LV_EVENT_CLICKED, NULL);
  rl = lv_label_create(rb);
  lv_obj_set_style_text_font(rl, &lv_font_montserrat_14, 0);
  lv_label_set_text(rl, LV_SYMBOL_REFRESH " Refresh");
  lv_obj_center(rl);

  g_list_box = lv_obj_create(scr);
  lv_obj_set_pos(g_list_box, 12, 50);
  lv_obj_set_size(g_list_box, 456, 212);
  lv_obj_set_style_bg_opa(g_list_box, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(g_list_box, 0, 0);
  lv_obj_set_style_pad_all(g_list_box, 0, 0);
  lv_obj_add_event_cb(g_list_box, list_del_cb, LV_EVENT_DELETE, NULL);

  populate_list();
}

static uint32_t crc32_step(uint32_t crc, const uint8_t *buf, size_t len)
{
  for (size_t i = 0; i < len; i++)
    {
      crc ^= buf[i];
      for (int b = 0; b < 8; b++)
        {
          crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }

  return crc;
}

int myapps_b64dec_cli(int argc, char *argv[])
{
  char inbuf[1024];
  char clean[1024];
  uint8_t outbuf[768];
  size_t cpos = 0;
  size_t total = 0;
  uint32_t crc = 0xffffffffu;
  FILE *fin;
  FILE *fout;

  if (argc != 4)
    {
      printf("usage: home b64dec <in_b64> <out_bin>\n");
      return 1;
    }

  fin = fopen(argv[2], "r");
  if (fin == NULL)
    {
      printf("b64dec: open %s failed: %d\n", argv[2], errno);
      return 1;
    }

  fout = fopen(argv[3], "wb");
  if (fout == NULL)
    {
      printf("b64dec: create %s failed: %d\n", argv[3], errno);
      fclose(fin);
      return 1;
    }

  for (; ; )
    {
      size_t n = fread(inbuf, 1, sizeof(inbuf), fin);
      if (n == 0)
        {
          break;
        }

      for (size_t i = 0; i < n; i++)
        {
          unsigned char ch = (unsigned char)inbuf[i];
          if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            {
              continue;
            }

          clean[cpos++] = (char)ch;
          if (cpos == sizeof(clean))
            {
              size_t outlen = sizeof(outbuf);
              base64_decode(clean, cpos, outbuf, &outlen);
              if (outlen > 0 && fwrite(outbuf, 1, outlen, fout) != outlen)
                {
                  printf("b64dec: write failed\n");
                  fclose(fin);
                  fclose(fout);
                  return 1;
                }

              crc = crc32_step(crc, outbuf, outlen);
              total += outlen;
              cpos = 0;
            }
        }
    }

  if (cpos > 0)
    {
      size_t outlen = sizeof(outbuf);
      base64_decode(clean, cpos, outbuf, &outlen);
      if (outlen > 0 && fwrite(outbuf, 1, outlen, fout) != outlen)
        {
          printf("b64dec: write failed\n");
          fclose(fin);
          fclose(fout);
          return 1;
        }

      crc = crc32_step(crc, outbuf, outlen);
      total += outlen;
    }

  fclose(fin);
  fclose(fout);
  printf("b64dec: OK %u crc32=%08lx\n",
         (unsigned)total, (unsigned long)(crc ^ 0xffffffffu));
  return 0;
}

#endif /* CONFIG_ELF || CONFIG_LIBC_DLFCN */
