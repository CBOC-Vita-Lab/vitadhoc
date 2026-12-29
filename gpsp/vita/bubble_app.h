/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_app.h -- a game's own icon on the Vita's home screen (GitHub #14):
 * the app's side.
 *
 *   add      bubble_add() writes the package into <root>/bubble/pkg and the
 *            request into <root>/launch/bubble.ini; the caller then starts
 *            app0:bubble.bin (plat_exec_program), which installs it with the
 *            system's own installer and starts this app again
 *   remove   the same with bubble_remove()
 *   back     bubble_collect() at the next start reads the answer and brings
 *            the list (bubbles.txt) in line with what is on the console
 *   tapped   the icon's launcher starts the app with "param=bubble:VADHnnnnn":
 *            bubble_resolve() says which game that is
 *
 * The order is such that a cut anywhere leaves nothing wrong behind: the list
 * has the new number before the package exists (a number is never used
 * twice), the package is only ever built in VitAdhoc's own folder, and an
 * icon the list does not know is taken into it again when it is tapped.
 *
 * Formats: bubble_pkg.h.  The other program: bubble/install_core.h.  UI thread
 * only; plain C, the twin runs the same file. */
#ifndef GBADHOC_BUBBLE_APP_H
#define GBADHOC_BUBBLE_APP_H

#include <stddef.h>

#include "bubble_art.h"
#include "bubble_pkg.h"

#ifdef __cplusplus
extern "C" {
#endif

/* root: the data folder; app: the package ("app0:"); apps: where installed
 * titles are ("ux0:app"); own: this app's title id.  All copied. */
void bubble_init(const char *root, const char *app, const char *apps,
                 const char *own);

/* THE DRY RUN.  Whether the system lets this app start bubble.bin is not known
 * before it was tried, and a menu entry that ends in an error is worse than
 * none.  So the first plain start of the app starts bubble.bin once with
 * nothing to do; it asks the system's installer one question and comes back.
 * Only a console where that worked is ever offered an icon.  check.txt
 * (bubble_pkg.h) remembers it; "trying" is on the card before the attempt, so
 * a console that closes the app over it does so once, not at every start.
 *
 * At the start, before anything else runs.  `plain`: nothing else is asked of
 * this start (no launcher's game, not back from another program).  1 = start
 * bubble.bin now; bubble_check_failed() when that call comes back. */
int  bubble_check(const char *version, int plain);
void bubble_check_failed(int code);
/* 1 = the menus may offer an icon.  Always, where bubble_check was not asked. */
int  bubble_offered(void);
/* check.txt in a word or two, for the log. */
const char *bubble_check_state(unsigned *code);

/* 1 = the game (the path as the list plays it) has an icon. */
int  bubble_has(const char *rom_path);
int  bubble_count(void);

enum
{
   BUBBLE_READY = 0,      /* now start bubble.bin                            */
   BUBBLE_E_MAX,          /* BUB_MAX icons already                           */
   BUBBLE_E_SPACE,        /* the card is (nearly) full                       */
   BUBBLE_E_NAME,         /* a path no list can hold (a tab, over the limit) */
   BUBBLE_E_WRITE         /* the card did not take a file, or no memory      */
};
/* `wait`: what bubble.bin shows meanwhile; `lost`: what the icon says when
 * VitAdhoc is not installed any more; both in the player's language. */
int  bubble_add(const char *rom_path, const bub_art_in *art, const char *wait,
                const char *lost);
/* by id, or by path when id is NULL */
int  bubble_remove(const char *id, const char *rom_path, const char *wait);
/* bubble.bin did not start: the request and what was staged go again. */
void bubble_cancel(void);

typedef enum
{
   BUBBLE_NONE = 0,       /* nothing was asked for                           */
   BUBBLE_ADDED, BUBBLE_REMOVED,
   BUBBLE_ADD_FAILED, BUBBLE_REMOVE_FAILED
} bubble_what;
typedef struct
{
   bubble_what what;
   char        title[BUB_TITLE_CAP];
   char        step[16];  /* bubble.bin's last step; "nostart": it never ran */
   unsigned    code;      /* the system's error code, or 0                   */
} bubble_end;
/* Once, at the start.  `log`: a line for the event log. */
void bubble_collect(bubble_end *out, char *log, size_t cap);

/* "bubble:VADHnnnnn" -> its row.  0 = known (the file may still be gone);
 * -1 = not one of ours, or nobody knows its game. */
int  bubble_resolve(const char *param, bub_row *out);
/* The game moved: the icon plays this file from now on. */
int  bubble_moved(const char *id, const char *new_path);
/* A file of that name in these folders or below (four levels).  1 = found. */
int  bubble_look_for(const char *old_path, const char *const *dirs, int ndirs,
                     char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
