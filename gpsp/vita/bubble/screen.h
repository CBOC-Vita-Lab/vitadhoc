/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* screen.h -- one framebuffer, for the two small programs: a flat page, a
 * message.a2 (bubble_pkg.h, words the app drew in the player's language) and
 * filled shapes.  No font, no GPU. */
#ifndef BUBBLE_SCREEN_H
#define BUBBLE_SCREEN_H

#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SCR_W 960
#define SCR_H 544
#define SCR_PAGE 0xFF140906u          /* 0x060914, the app's page, as ABGR */

static uint32_t *g_scr;

static int scr_open(void)
{
   SceDisplayFrameBuf fb;
   void *base = NULL;
   int i;
   SceUID id = sceKernelAllocMemBlock("screen",
                  SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0x200000, NULL);
   if (id < 0 || sceKernelGetMemBlockBase(id, &base) < 0)
      return -1;
   g_scr = (uint32_t *)base;
   for (i = 0; i < SCR_W * SCR_H; i++)
      g_scr[i] = SCR_PAGE;
   memset(&fb, 0, sizeof(fb));
   fb.size = sizeof(fb);
   fb.base = base;
   fb.pitch = SCR_W;
   fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
   fb.width = SCR_W;
   fb.height = SCR_H;
   return sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

static inline void scr_rect(int x, int y, int w, int h, uint32_t c)
{
   int i, k;
   for (k = y < 0 ? 0 : y; g_scr && k < y + h && k < SCR_H; k++)
      for (i = x < 0 ? 0 : x; i < x + w && i < SCR_W; i++)
         g_scr[k * SCR_W + i] = c;
}

/* A whole small file, or NULL. */
static uint8_t *scr_file(const char *path, int max, int *len)
{
   SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
   uint8_t *b;
   *len = 0;
   if (f < 0)
      return NULL;
   if ((b = (uint8_t *)malloc((size_t)max + 1)) != NULL)
   {
      *len = sceIoRead(f, b, (SceSize)max);
      if (*len < 0)
         *len = 0;
      b[*len] = 0;
   }
   sceIoClose(f);
   return b;
}

/* message.a2, centred on the line at y, near white on the page */
static void scr_message(const char *path, int y)
{
   int len, w, h, i, k, x0;
   uint8_t *b = scr_file(path, 128 * 1024, &len);
   if (b && len > 8 && !memcmp(b, "A2M1", 4))
   {
      w = b[4] | b[5] << 8;
      h = b[6] | b[7] << 8;
      x0 = (SCR_W - w) / 2;
      if (w <= SCR_W && y + h <= SCR_H && len >= 8 + (w + 3) / 4 * h && g_scr)
         for (k = 0; k < h; k++)
            for (i = 0; i < w; i++)
            {
               static const uint32_t ink[4] = { SCR_PAGE, 0xFF615756u,
                                                0xFFAEA6A5u, 0xFFFCF7F5u };
               const int v = b[8 + (w + 3) / 4 * k + (i >> 2)] >> ((i & 3) * 2) & 3;
               if (v)
                  g_scr[(y + k) * SCR_W + x0 + i] = ink[v];
            }
   }
   free(b);
}

#endif
