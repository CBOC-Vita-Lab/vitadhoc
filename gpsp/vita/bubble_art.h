/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_art.h -- the pictures of a game's home screen icon, made from its
 * cover on the console: the round icon, the LiveArea's page and its Start
 * gate, and the words the two small programs show (they have no font).
 *
 * Text goes through playerkit's glyphs (pk_glyphs.h: the embedded Inter, then
 * the CJK files of the package), so a Japanese name reads as it does in the
 * game list.  Everything is drawn into plain memory; the GPU is not used. */
#ifndef GBADHOC_BUBBLE_ART_H
#define GBADHOC_BUBBLE_ART_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
   const uint16_t *art;         /* the cover as the UI's textures have it (PSP
                                 * order: red in the low bits); NULL: none    */
   int             stride, w, h;
   const char     *title;       /* bub_title()'s                              */
   const char     *console;     /* "Game Boy Advance"                         */
   const char     *badge;       /* "GBA"                                      */
   uint16_t        pal[3];      /* the console's colours, dark to light (red in
                                 * the high bits, as ui_psp.c's skins)        */
   const uint8_t  *glyph;       /* a 64 x 64 A8 cartridge for a game without a
                                 * cover, rows `glyph_stride` apart, or NULL  */
   int             glyph_stride;
} bub_art_in;

/* The icon alone, 128 x 128 x RGB (the page's preview, and icon0.png). */
void bub_art_icon(const bub_art_in *in, uint8_t rgb[128 * 128 * 3]);

/* PNGs into <pkg>/sce_sys/...  0 = all three written. */
int  bub_art_write(const bub_art_in *in, const char *pkg);

/* `text` as a message.a2 (bubble_pkg.h), wrapped to two lines.  0 = written. */
int  bub_art_message(const char *text, const char *path);

#ifdef __cplusplus
}
#endif

#endif
