/* prof [SECONDS]: report of the tick-ISR sampling profiler (ring written by
 * arch/arm/src/mt3351/mt3351_timerisr.c at 0x11e00000): CPU share per task
 * and the hottest PCs of the last SECONDS (default 5).  Resolve the PCs on
 * the host: tools/nuvi52/nuviprof.py (arm-none-eabi-addr2line on the nuttx ELF).
 */

#include <nuttx/config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sched.h>

#define PROF_BASE   0x11e00000u
#define PROF_MAGIC  0x464f5250u
#define NHASH       2048
#define NPID        64

struct hent { uint32_t pc; uint32_t n; };

static struct hent g_h[NHASH];

int main(int argc, char *argv[])
{
  volatile uint32_t *hdr = (volatile uint32_t *)PROF_BASE;
  volatile uint32_t *e = (volatile uint32_t *)(PROF_BASE + 0x10);
  uint32_t pidn[NPID];
  uint32_t secs = argc > 1 ? strtoul(argv[1], NULL, 0) : 5;
  uint32_t n;
  uint32_t idx;
  uint32_t want;
  uint32_t other = 0;

  if (hdr[0] != PROF_MAGIC)
    {
      printf("prof: no profiler ring\n");
      return 1;
    }

  n    = hdr[1];
  idx  = hdr[2];
  want = secs * 1000;
  if (want > n)
    {
      want = n;
    }

  if (want > idx)
    {
      want = idx;
    }

  memset(g_h, 0, sizeof(g_h));
  memset(pidn, 0, sizeof(pidn));

  for (uint32_t k = idx - want; k != idx; k++)
    {
      uint32_t j = (k & (n - 1)) * 2;
      uint32_t pc = e[j];
      uint32_t pid = e[j + 1];
      uint32_t h = (pc >> 2) & (NHASH - 1);

      pidn[pid < NPID ? pid : NPID - 1]++;
      for (int p = 0; p < 16; p++, h = (h + 1) & (NHASH - 1))
        {
          if (g_h[h].n == 0 || g_h[h].pc == pc)
            {
              g_h[h].pc = pc;
              g_h[h].n++;
              goto next;
            }
        }

      other++;
next:
      ;
    }

  printf("PROF %lu samples (%lu s)\n", (unsigned long)want,
         (unsigned long)(want / 1000));
  printf("PROF tasks:");
  for (int p = 0; p < NPID; p++)
    {
      if (pidn[p] != 0)
        {
          printf(" pid%d=%lu%%", p,
                 (unsigned long)(pidn[p] * 100 / (want ? want : 1)));
        }
    }

  printf("\n");

  for (int t = 0; t < 20; t++)
    {
      int best = -1;

      for (int i = 0; i < NHASH; i++)
        {
          if (g_h[i].n != 0 && (best < 0 || g_h[i].n > g_h[best].n))
            {
              best = i;
            }
        }

      if (best < 0)
        {
          break;
        }

      printf("PROF pc %08lx %lu\n", (unsigned long)g_h[best].pc,
             (unsigned long)g_h[best].n);
      g_h[best].n = 0;
    }

  if (other)
    {
      printf("PROF unhashed %lu\n", (unsigned long)other);
    }

  return 0;
}
