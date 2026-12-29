/* cover_preload.h -- the Home's cover tiles, read ahead of the row (#18).
 *
 * The menu loader reads nothing while the row is moving, so a cover already
 * on the card showed only after the row had rested.  This has its own thread
 * that reads the covers the row says it wants (the screen first, then ahead
 * in the direction of travel), keeps the last CP_SLOTS as finished 160 x 160
 * tiles in memory, and remembers the screen last rested on in one small file
 * (cache/home_tiles.bin) so the next start shows it at once.  It never makes
 * the caller wait for the card: every call here only takes a lock held for
 * bookkeeping and memory copies.  A game with no cover file answers CP_NONE
 * and is left to the menu loader (scene, title screen).
 */
#ifndef GBADHOC_COVER_PRELOAD_H
#define GBADHOC_COVER_PRELOAD_H

#include <stddef.h>
#include <stdint.h>

#define CP_EDGE     160     /* a tile's edge, as ML_TILE_EDGE            */
#define CP_SLOTS    64      /* tiles kept (about 6 MB while in the list) */
#define CP_WANT_MAX 32
#define CP_NAME     128     /* a longer stem is not read ahead           */
#define CP_ATLAS    10      /* tiles remembered for the next start       */

enum
{
   CP_NONE = -1,   /* no cover file: the menu loader's to show           */
   CP_WAIT = 0,    /* wanted, not read yet                               */
   CP_NEW  = 1,    /* copied into dst                                    */
   CP_OLD  = 2,    /* copied into dst: last visit's, being checked       */
   CP_SAME = 3     /* ready, and *ver is what the caller already has     */
};

/* The data root's picture folders are read by the thread.  0 = running. */
int  cover_preload_start(const char *root);
/* The stems wanted, most wanted first; replaces the list before it. */
void cover_preload_want(const char *const *stems, unsigned n);
/* See above.  dst: CP_EDGE * CP_EDGE RGBA, written for CP_NEW / CP_OLD. */
int  cover_preload_get(const char *stem, uint32_t *dst, unsigned *ver);
/* 1 while the menu loader should leave this stem's tile to us. */
int  cover_preload_has(const char *stem);
/* A picture was written or removed; NULL: any of them may have been. */
void cover_preload_changed(const char *stem);
/* The screen the row rests on: written for the next start. */
void cover_preload_remember(const char *const *stems, unsigned n);
/* Frees every tile (a game is starting); the next want reads again. */
void cover_preload_clear(void);
void cover_preload_stop(void);

/* The Home's tile from a picture: centre square, rounded corners.  dst is
 * CP_EDGE * CP_EDGE.  Shared with menu_files.c so both give the same pixels. */
void cover_tile_shape(const uint32_t *src, int sw, int sh, uint32_t *dst);

#endif
