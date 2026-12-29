/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* install_core.h -- what bubble.bin does, without the console: the request
 * the app left, the checks, the order of the steps, the answer.
 *
 *   <root>/bubble/check.txt          state=trying: only a dry run is asked for
 *                                    (bubble_pkg.h, bi_check)
 *   <root>/launch/bubble.ini         the app's request (bubble_vita.c)
 *       version=1  action=add|remove|list  id=VADHnnnnn  path=  title=  pkg=
 *   <root>/launch/bubble-result.ini  the answer: id=, action=, rc= (0 done),
 *       step= (the step that said no), code= (its error code).  Written once
 *       before anything is touched (rc=1 step=started) and again at the end,
 *       so a cut in between reads as "started, not finished".
 *   <root>/launch/bubble-list.txt    VitAdhoc's icons that are on the console
 *       (id TAB path TAB title), closed by a line "end"
 *
 * What may be deleted: a title whose id is VADHnnnnn AND whose folder holds
 * the marker vitadhoc.txt with that id.  Nothing is ever put over a title
 * that is there, and "the card did not say" is never taken for "not there". */
#ifndef BUBBLE_INSTALL_CORE_H
#define BUBBLE_INSTALL_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

/* The home screen holds 500 titles (system software 3.10 on); PSP games, the
 * system's own and what the player still wants to install need some of them. */
#define BI_APPS_MAX 450

typedef struct
{
   const char *root;                       /* "ux0:data/GBAdhoc"             */
   const char *apps;                       /* "ux0:app"                      */
   const char *own;                        /* VitAdhoc's title: always there */
   int (*allowed)(void);                   /* 0: Enable Unsafe Homebrew is off, and the
                                            * system's installer is not to be asked */
   int (*open)(void);                      /* the system's installer; 0 = it is up */
   int (*registered)(const char *id);      /* 1 the system knows the title   */
   int (*promote)(const char *pkg);        /* install the folder; 0 = done   */
   int (*unpromote)(const char *id);       /* delete the title; 0 = done     */
   int (*head)(const char *pkg, const char *content_id); /* sce_sys/package/head.bin */
} bi_ops;

/* 1 = this start is a dry run (the app left state=trying). */
int bi_check_asked(const char *root);
/* The dry run: opens the installer, asks it for VitAdhoc's own title, writes
 * what came of it.  Installs and deletes nothing. */
void bi_check(const bi_ops *o);

/* 0 = done, else -1; the answer is on the card either way. */
int bi_run(const bi_ops *o);

#ifdef __cplusplus
}
#endif
#endif
