/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_pkg.h -- the files of a home screen icon for one game (GitHub #14).
 *
 * A bubble is a tiny title of its own, VADHnnnnn, whose program (bubble/
 * launcher.c) starts VitAdhoc with "param=bubble:VADHnnnnn".  This module
 * makes what is in its package and keeps the list of the ones made:
 *
 *    <root>/bubbles.txt            the list: id, state, game, name
 *    <root>/bubble/pkg/            the package being made (staging)
 *       eboot.bin                  bubble/launcher.bin of VitAdhoc's package
 *       vitadhoc.txt               the marker: "this one is VitAdhoc's", the
 *                                  id, the game's path and its name
 *       message.a2                 "VitAdhoc is not installed" as a picture
 *       sce_sys/param.sfo, icon0.png, livearea/contents/{bg,startup}.png,
 *       template.xml
 *
 * sce_sys/package/head.bin and the promotion are bubble.bin's
 * (bubble/installer.c): the one program that needs extended permissions.
 *
 * Portable C over stdio/POSIX, no Sce call, nothing drawn: the same file in
 * the twin and in tests/bubble. */
#ifndef GBADHOC_BUBBLE_PKG_H
#define GBADHOC_BUBBLE_PKG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BUB_PREFIX     "VADH"     /* four capitals; never GBAD, VitAdhoc's own */
#define BUB_ID_LEN     9
#define BUB_ID_CAP     12
#define BUB_MAX        60         /* icons VitAdhoc makes at most              */
#define BUB_PATH_CAP   512
#define BUB_TITLE_CAP  128        /* param.sfo TITLE, with its NUL             */
#define BUB_STITLE_CAP 52         /* param.sfo STITLE, with its NUL            */
#define BUB_MARKER     "vitadhoc.txt"
#define BUB_MARKER_ID  "vitadhoc-bubble"
#define BUB_PARAM      "bubble:"  /* what the launcher passes in param=        */

/* ---- ids ------------------------------------------------------------------ */
/* "VADH00012"; -1 when n is not 1..99999 */
int  bub_id_make(unsigned n, char out[BUB_ID_CAP]);
/* the number, or 0 when `id` is not exactly one of ours */
unsigned bub_id_num(const char *id);

/* ---- names ---------------------------------------------------------------- */
/* A game's name as param.sfo takes it: valid UTF-8, no control characters or
 * line breaks, cut on a character to cap - 1 bytes, never empty. */
void bub_title(const char *name, char *out, size_t cap);

/* ---- param.sfo ------------------------------------------------------------ */
/* What `vita-mksfoex -s TITLE_ID=<id> -s APP_VER=01.00 -d ATTRIBUTE2=0
 * <title>` writes, byte for byte (with STITLE cut on a character).  Returns
 * the size, 0 when it does not fit. */
size_t bub_sfo(const char *id, const char *title, uint8_t *out, size_t cap);
/* A string of a param.sfo; 0 = found. */
int  bub_sfo_get(const uint8_t *sfo, size_t len, const char *key, char *out,
                 size_t cap);

/* ---- pictures ------------------------------------------------------------- */
/* 24-bit to at most 256 colours (median cut, error diffusion when `dither`).
 * idx: w * h bytes.  Returns the number of colours, 0 = no memory. */
int  bub_quant(const uint8_t *rgb, int w, int h, int dither, uint8_t *idx,
               uint8_t pal[768]);
/* An 8-bit palette PNG, the only kind the LiveArea takes.  malloc'ed. */
uint8_t *bub_png8(const uint8_t *idx, int w, int h, const uint8_t *pal,
                  int colours, size_t *len);
/* The two in one. */
uint8_t *bub_png_from_rgb(const uint8_t *rgb, int w, int h, int dither,
                          size_t *len);
/* 1 = a w x h, 8-bit, palette, non-interlaced PNG (its IHDR says so) */
int  bub_png_ok(const uint8_t *png, size_t len, int w, int h);

/* message.a2: "A2M1", u16 width, u16 height, then rows of 2-bit coverage
 * (four pixels a byte, the first in the low bits). */
#define BUB_A2_HEAD 8
size_t bub_a2_size(int w, int h);
void bub_a2_pack(const uint8_t *a8, int w, int h, uint8_t *out);

const char *bub_template_xml(void);

/* ---- the marker, and one line of the list ---------------------------------- */
typedef struct
{
   char id[BUB_ID_CAP];
   char state;                  /* 'k' on the home screen, 'n' being made     */
   char title[BUB_TITLE_CAP];
   char path[BUB_PATH_CAP];
} bub_row;

/* The marker's text; returns its length, 0 when it does not fit. */
size_t bub_marker(const bub_row *r, char *out, size_t cap);
/* "key=value" of a small text file (whole lines); "" when it is not there or
 * does not fit. */
void bub_line_value(const char *text, const char *key, char *out, size_t cap);
/* 0 = `text` is a marker of ours (r filled; `title` may stay empty) */
int  bub_marker_read(const char *text, bub_row *r);

/* ---- the list ------------------------------------------------------------- */
typedef struct
{
   bub_row *row;                /* BUB_MAX of them, or NULL before the load    */
   int      n;
   unsigned next;               /* the next number: numbers are never reused   */
} bub_table;

/* A missing file is an empty list.  -1 = no memory, or the file is there and
 * the card did not give it: nothing may be written over it then. */
int  bub_table_load(bub_table *t, const char *file);
/* temp file, read back, the old one aside, rename.  0 = written. */
int  bub_table_save(const bub_table *t, const char *file);
void bub_table_free(bub_table *t);
int  bub_table_find(const bub_table *t, const char *id);         /* or -1 */
int  bub_table_find_path(const bub_table *t, const char *path);  /* or -1 */
/* Adds or replaces the id's row; -1 = full.  Keeps `next` above it. */
int  bub_table_put(bub_table *t, const bub_row *r);
void bub_table_drop(bub_table *t, int i);

/* ---- the dry run ----------------------------------------------------------- */
/* <root>/bubble/check.txt: did bubble.bin ever start on this console and come
 * back?  Until it did, nothing in the menus offers an icon (bubble_app.h).
 *    trying    the app wrote this just before it started bubble.bin
 *    started   bubble.bin's first act
 *    ok        ... the system's installer opened for it (code 1: but did not
 *              know VitAdhoc itself)
 *    off       ... it runs, but Enable Unsafe Homebrew is off
 *    noservice ... the installer did not answer (code)
 *    refused   the system would not start it (code)
 *    gone      it never came up, and the app was closed with it */
#define BUB_CHECK_FILE "bubble/check.txt"
typedef struct
{
   char     app[32];            /* the VitAdhoc version that tried             */
   char     state[12];
   int      tries;
   unsigned code;
} bub_check;
/* 0 = read, 1 = there is none, -1 = the card did not answer */
int  bub_check_read(const char *root, bub_check *c);
int  bub_check_write(const char *root, const bub_check *c);

/* ---- files ---------------------------------------------------------------- */
/* 1 there, 0 not there, -1 the card did not say */
int  bub_there(const char *path);
int  bub_file_put(const char *path, const void *data, size_t len);
uint8_t *bub_file_get(const char *path, size_t max, size_t *len); /* + a NUL */
/* Removes the files a package of ours holds, and its folders; nothing else. */
void bub_stage_clean(const char *pkg);
/* The folders of an empty package.  0 = there. */
int  bub_stage_dirs(const char *pkg);

#ifdef __cplusplus
}
#endif

#endif
