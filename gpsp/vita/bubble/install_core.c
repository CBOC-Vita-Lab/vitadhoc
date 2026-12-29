/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* install_core.c -- see install_core.h. */
#include "install_core.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bubble_pkg.h"

typedef struct
{
   char action[12], id[BUB_ID_CAP], pkg[BUB_PATH_CAP];
   const char *step;
   int code;
} bi_job;

static int answer(const bi_ops *o, const bi_job *j, int rc)
{
   char path[BUB_PATH_CAP], text[256];
   int n = snprintf(text, sizeof(text), "version=1\nid=%s\naction=%s\nrc=%d\n"
                    "step=%s\ncode=0x%08x\n", j->id, j->action, rc, j->step,
                    (unsigned)j->code);
   snprintf(path, sizeof(path), "%s/launch/bubble-result.ini", o->root);
   return bub_file_put(path, text, (size_t)n);
}

/* The marker of an installed title of ours; 0 = it is one. */
static int marker_of(const bi_ops *o, const char *id, bub_row *r)
{
   char path[BUB_PATH_CAP];
   size_t len;
   char *text;
   int rc = -1;
   if (!bub_id_num(id))
      return -1;
   snprintf(path, sizeof(path), "%s/%s/" BUB_MARKER, o->apps, id);
   text = (char *)bub_file_get(path, 4096, &len);
   if (text && bub_marker_read(text, r) == 0 && !strcmp(r->id, id))
      rc = 0;
   free(text);
   return rc;
}

/* Does the system know the title?  Only its folder is asked when the installer
 * does not even know VitAdhoc: its word means nothing then. */
static int known(const bi_ops *o, const char *id)
{
   char path[BUB_PATH_CAP];
   if (o->registered(o->own))
      return o->registered(id);
   snprintf(path, sizeof(path), "%s/%s", o->apps, id);
   return bub_there(path);
}

/* 1 there, 0 not there, -1 the card did not say */
static int is_there(const bi_ops *o, const char *id)
{
   char path[BUB_PATH_CAP];
   int rc;
   snprintf(path, sizeof(path), "%s/%s", o->apps, id);
   rc = bub_there(path);
   return rc ? rc : known(o, id);
}

static int count_apps(const bi_ops *o)
{
   DIR *d = opendir(o->apps);
   struct dirent *e;
   int n = 0;
   if (!d)
      return -1;
   while ((e = readdir(d)) != NULL)
      if (e->d_name[0] != '.')
         n++;
   closedir(d);
   return n;
}

/* The package is ours and whole: the ids agree, the pictures are of the kind
 * the LiveArea takes. */
static int package_ok(const bi_job *j, char *cid, size_t cap)
{
   static const struct { const char *file; int w, h; } pics[] = {
      { "sce_sys/icon0.png", 128, 128 },
      { "sce_sys/livearea/contents/bg.png", 840, 500 },
      { "sce_sys/livearea/contents/startup.png", 280, 158 } };
   char path[BUB_PATH_CAP + 64], id[BUB_ID_CAP];
   uint8_t *b;
   size_t len, i;
   bub_row m;
   int ok;

   snprintf(path, sizeof(path), "%s/" BUB_MARKER, j->pkg);
   b = bub_file_get(path, 4096, &len);
   ok = b && bub_marker_read((char *)b, &m) == 0 && !strcmp(m.id, j->id);
   free(b);
   if (!ok)
      return 0;
   snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", j->pkg);
   b = bub_file_get(path, 8192, &len);
   ok = b && bub_sfo_get(b, len, "TITLE_ID", id, sizeof(id)) == 0 &&
        !strcmp(id, j->id) && bub_sfo_get(b, len, "CONTENT_ID", cid, cap) == 0 &&
        strlen(cid) == 36 && !strncmp(cid + 7, id, BUB_ID_LEN);
   free(b);
   for (i = 0; ok && i < sizeof(pics) / sizeof(pics[0]); i++)
   {
      snprintf(path, sizeof(path), "%s/%s", j->pkg, pics[i].file);
      b = bub_file_get(path, 1u << 20, &len);
      ok = bub_png_ok(b, len, pics[i].w, pics[i].h);
      free(b);
   }
   snprintf(path, sizeof(path), "%s/sce_sys/livearea/contents/template.xml", j->pkg);
   ok = ok && bub_there(path) == 1;
   snprintf(path, sizeof(path), "%s/eboot.bin", j->pkg);
   return ok && bub_there(path) == 1;
}

static int do_add(const bi_ops *o, bi_job *j, const char *path)
{
   char cid[64], p[BUB_PATH_CAP];
   bub_row was;
   int rc = is_there(o, j->id), n;

   if (rc < 0)
      return j->step = "card", -1;
   if (rc)
   {
      /* the same icon, finished by a run that never got to say so */
      if (marker_of(o, j->id, &was) == 0 && !strcmp(was.path, path) &&
          known(o, j->id) == 1)
         return j->step = "there", 0;
      return j->step = "taken", -1;
   }
   if ((n = count_apps(o)) < 0)
      return j->step = "card", -1;
   if (n >= BI_APPS_MAX)
      return j->step = "full", -1;
   if (!package_ok(j, cid, sizeof(cid)))
      return j->step = "package", -1;
   if ((rc = o->head(j->pkg, cid)) != 0)
      return j->step = "head", j->code = rc, -1;
   if ((rc = o->promote(j->pkg)) != 0)
      return j->step = "promote", j->code = rc, -1;
   snprintf(p, sizeof(p), "%s/%s/eboot.bin", o->apps, j->id);
   if (bub_there(p) != 1)
      return j->step = "check", -1;
   return j->step = "done", 0;
}

static int do_remove(const bi_ops *o, bi_job *j)
{
   bub_row m;
   int rc = is_there(o, j->id);
   if (rc < 0)
      return j->step = "card", -1;
   if (!rc)
      return j->step = "gone", 0;      /* deleted on the home screen already */
   if (marker_of(o, j->id, &m) != 0)
      return j->step = "not_ours", -1;
   if (known(o, j->id) == 0)
      return j->step = "gone", 0;      /* files of an install cut short: no icon */
   if ((rc = o->unpromote(j->id)) != 0)
      return j->step = "delete", j->code = rc, -1;
   return j->step = "done", 0;
}

static void list_ours(const bi_ops *o)
{
   const size_t cap = (BUB_MAX * 2) * (BUB_PATH_CAP + BUB_TITLE_CAP + 16) + 8;
   char path[BUB_PATH_CAP], *text = (char *)malloc(cap);
   DIR *d = opendir(o->apps);
   struct dirent *e;
   size_t n = 0;
   int whole = 1;
   snprintf(path, sizeof(path), "%s/launch/bubble-list.txt", o->root);
   remove(path);
   while (text && d && (e = readdir(d)) != NULL)
   {
      bub_row r;
      if (!bub_id_num(e->d_name) || marker_of(o, e->d_name, &r) != 0 ||
          known(o, e->d_name) == 0)
         continue;
      if (n + BUB_PATH_CAP + BUB_TITLE_CAP + 32 > cap)
      {
         whole = 0;                    /* no "end": nobody drops a row for it */
         break;
      }
      n += (size_t)snprintf(text + n, cap - n, "%s\t%s\t%s\n", r.id, r.path,
                            r.title);
   }
   if (d)
      closedir(d);
   if (text && d)
   {
      if (whole)
         n += (size_t)snprintf(text + n, cap - n, "end\n");
      (void)bub_file_put(path, text, n);
   }
   free(text);
}

int bi_check_asked(const char *root)
{
   bub_check c;
   return bub_check_read(root, &c) == 0 && !strcmp(c.state, "trying");
}

void bi_check(const bi_ops *o)
{
   bub_check c;
   int rc;
   if (bub_check_read(o->root, &c) != 0)
      return;
   strcpy(c.state, "started");
   if (bub_check_write(o->root, &c) != 0)
      return;
   if (!o->allowed())
      strcpy(c.state, "off");
   else if ((rc = o->open()) != 0)
   {
      strcpy(c.state, "noservice");
      c.code = (unsigned)rc;
   }
   else
   {
      strcpy(c.state, "ok");
      c.code = o->registered(o->own) ? 0 : 1;   /* 1: known() asks the folders */
   }
   (void)bub_check_write(o->root, &c);
}

int bi_run(const bi_ops *o)
{
   char path[BUB_PATH_CAP], game[BUB_PATH_CAP], want[BUB_PATH_CAP];
   char *text;
   size_t len;
   bi_job j;
   int rc = -1;

   memset(&j, 0, sizeof(j));
   j.step = "started";
   snprintf(path, sizeof(path), "%s/launch/bubble.ini", o->root);
   text = (char *)bub_file_get(path, 8192, &len);
   if (!text)
      return -1;
   bub_line_value(text, "action", j.action, sizeof(j.action));
   bub_line_value(text, "id", j.id, sizeof(j.id));
   bub_line_value(text, "path", game, sizeof(game));
   bub_line_value(text, "pkg", j.pkg, sizeof(j.pkg));
   free(text);
   if (answer(o, &j, 1) != 0)
      return -1;                       /* the card takes no answer: touch nothing */

   /* the one folder a package is taken from, whatever the request says */
   snprintf(want, sizeof(want), "%s/bubble/pkg", o->root);
   /* asked before anything of the system's is touched; without the permission
    * or the installer nothing below is known for certain, the list neither */
   if (!o->allowed())
      j.step = "unsafe";
   else if ((j.code = o->open()) != 0)
      j.step = "service";
   if (strcmp(j.step, "started") != 0)
   {
      bub_stage_clean(want);
      (void)answer(o, &j, -1);
      return -1;
   }
   if (!strcmp(j.action, "list"))
      rc = 0, j.step = "done";
   else if (!bub_id_num(j.id))
      j.step = "request";
   else if (!strcmp(j.action, "add") && game[0] && !strcmp(j.pkg, want))
      rc = do_add(o, &j, game);
   else if (!strcmp(j.action, "remove"))
      rc = do_remove(o, &j);
   else
      j.step = "request";

   list_ours(o);
   bub_stage_clean(want);
   (void)answer(o, &j, rc);
   return rc;
}
