/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_app.c -- see bubble_app.h. */
#include "bubble_app.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "diskspace.h"

static char g_root[BUB_PATH_CAP - 80], g_app[BUB_PATH_CAP - 80], g_apps[BUB_PATH_CAP - 80], g_own[16];
static bub_table g_t;
static int g_loaded;
static bub_check g_check;
static int g_offered = 1;

static int at(char *out, size_t cap, const char *name)
{
   return snprintf(out, cap, "%s/%s", g_root, name) < (int)cap ? 0 : -1;
}

static int there(const char *path)
{
   return bub_there(path) == 1;
}

/* a file of the package: "app0:name" or "dir/name" */
static void in_app(char *out, size_t cap, const char *name)
{
   snprintf(out, cap, "%s%s%s", g_app,
            g_app[0] && g_app[strlen(g_app) - 1] == ':' ? "" : "/", name);
}

void bubble_init(const char *root, const char *app, const char *apps, const char *own)
{
   snprintf(g_root, sizeof(g_root), "%s", root ? root : "");
   snprintf(g_app, sizeof(g_app), "%s", app ? app : "");
   snprintf(g_apps, sizeof(g_apps), "%s", apps ? apps : "");
   snprintf(g_own, sizeof(g_own), "%s", own ? own : "");
   bub_table_free(&g_t);
   g_loaded = 0;
}

/* ---- the dry run ----------------------------------------------------------- */

const char *bubble_check_state(unsigned *code)
{
   *code = g_check.code;
   return g_check.state[0] ? g_check.state : "none";
}
int bubble_offered(void) { return g_offered; }

static void check_is(const char *state, int code)
{
   snprintf(g_check.state, sizeof(g_check.state), "%s", state);
   g_check.code = (unsigned)code;
   (void)bub_check_write(g_root, &g_check);
}

int bubble_check(const char *version, int plain)
{
   char p[BUB_PATH_CAP];
   int rc, again;
   memset(&g_check, 0, sizeof(g_check));
   g_offered = 0;
   in_app(p, sizeof(p), "bubble.bin");
   if (!there(p))
   {
      snprintf(g_check.state, sizeof(g_check.state), "left_out");   /* make BUBBLES=0 */
      return 0;
   }
   if ((rc = bub_check_read(g_root, &g_check)) < 0)
      return 0;                        /* the card did not say: next time */
   if (!strcmp(g_check.state, "ok") || !strcmp(g_check.state, "off"))
      return g_offered = 1, 0;
   if (!strcmp(g_check.state, "trying"))
      check_is("gone", 0);             /* it never came up: not tried again */
   /* a refusal costs nothing to ask for again, once with every new version;
    * a run that was cut off after it had begun gets one more */
   again = !strcmp(g_check.state, "gone") ? 0
           : !strcmp(g_check.state, "refused") || !strcmp(g_check.state, "noservice")
                ? strcmp(g_check.app, version) != 0
           : !strcmp(g_check.state, "started") ? g_check.tries < 2
           : 1;                        /* no file yet, or a damaged one */
   if (!again || !plain)
      return 0;
   if (strcmp(g_check.app, version) != 0)
      g_check.tries = 0;
   snprintf(g_check.app, sizeof(g_check.app), "%s", version);
   snprintf(g_check.state, sizeof(g_check.state), "trying");
   g_check.tries++;
   g_check.code = 0;
   if (at(p, sizeof(p), "bubble") != 0)
      return 0;
   mkdir(p, 0777);
   return bub_check_write(g_root, &g_check) == 0;   /* not on the card: not tried */
}

void bubble_check_failed(int code)
{
   check_is("refused", code);
}

/* ---- the list ------------------------------------------------------------- */

static int load(void)
{
   char p[BUB_PATH_CAP];
   if (g_loaded)
      return 0;
   if (!g_root[0] || at(p, sizeof(p), "bubbles.txt") != 0 || bub_table_load(&g_t, p) != 0)
      return -1;
   g_loaded = 1;
   return 0;
}

static int save(void)
{
   char p[BUB_PATH_CAP];
   return at(p, sizeof(p), "bubbles.txt") == 0 ? bub_table_save(&g_t, p) : -1;
}

/* Is the title on the console?  1 / 0, or -1 = cannot say: a program without
 * extended permissions may not see ux0:app at all, and this app's own folder,
 * which is always there, tells the two apart. */
static int installed(const char *id)
{
   char p[BUB_PATH_CAP];
   if (!g_apps[0])
      return -1;
   snprintf(p, sizeof(p), "%s/%s/eboot.bin", g_apps, id);
   if (there(p))
      return 1;
   snprintf(p, sizeof(p), "%s/%s/eboot.bin", g_apps, g_own);
   return there(p) ? 0 : -1;
}

static int drop_new(void);

int bubble_has(const char *rom_path)
{
   int i;
   if (load() != 0 || (i = bub_table_find_path(&g_t, rom_path)) < 0)
      return 0;
   if (g_t.row[i].state == 'n')         /* one that was never finished */
      return installed(g_t.row[i].id) == 1;
   if (installed(g_t.row[i].id) == 0)
   {
      /* deleted on the home screen */
      bub_table_drop(&g_t, i);
      (void)save();
      return 0;
   }
   return 1;
}

int bubble_count(void)
{
   return load() == 0 ? g_t.n : 0;
}

static int request(const char *action, const bub_row *r)
{
   char dir[BUB_PATH_CAP], p[BUB_PATH_CAP], text[BUB_PATH_CAP * 2 + 256];
   int n;
   if (at(dir, sizeof(dir), "launch") != 0)
      return -1;
   mkdir(dir, 0777);
   if (at(p, sizeof(p), "launch/bubble-result.ini") == 0)
      remove(p);                /* an old answer is never read for this one */
   if (at(p, sizeof(p), "launch/bubble-list.txt") == 0)
      remove(p);
   n = snprintf(text, sizeof(text), "version=1\naction=%s\nid=%s\ntitle=%s\n"
                "path=%s\npkg=%s/bubble/pkg\n", action, r->id, r->title,
                r->path, g_root);
   if (n < 0 || n >= (int)sizeof(text) || at(p, sizeof(p), "launch/bubble.ini") != 0)
      return -1;
   return bub_file_put(p, text, (size_t)n);
}

static void clean(void)
{
   char p[BUB_PATH_CAP];
   if (at(p, sizeof(p), "bubble/pkg") == 0)
      bub_stage_clean(p);
   if (at(p, sizeof(p), "bubble/wait.a2") == 0)
      remove(p);
}

/* Everything of the package but head.bin. */
static int stage(const bub_row *r, const bub_art_in *art, const char *lost)
{
   char pkg[BUB_PATH_CAP], p[BUB_PATH_CAP + 64], text[BUB_PATH_CAP + 256];
   uint8_t sfo[2048], *b;
   size_t n;
   int ok;

   if (at(pkg, sizeof(pkg), "bubble") != 0)
      return -1;
   mkdir(pkg, 0777);
   if (at(pkg, sizeof(pkg), "bubble/pkg") != 0 || bub_stage_dirs(pkg) != 0)
      return -1;
   in_app(p, sizeof(p), "bubble/launcher.bin");
   b = bub_file_get(p, 1u << 20, &n);
   snprintf(p, sizeof(p), "%s/eboot.bin", pkg);
   ok = b && n > 0 && bub_file_put(p, b, n) == 0;
   free(b);
   n = bub_marker(r, text, sizeof(text));
   snprintf(p, sizeof(p), "%s/" BUB_MARKER, pkg);
   ok = ok && n && bub_file_put(p, text, n) == 0;
   n = bub_sfo(r->id, r->title, sfo, sizeof(sfo));
   snprintf(p, sizeof(p), "%s/sce_sys/param.sfo", pkg);
   ok = ok && n && bub_file_put(p, sfo, n) == 0;
   snprintf(p, sizeof(p), "%s/sce_sys/livearea/contents/template.xml", pkg);
   ok = ok && bub_file_put(p, bub_template_xml(), strlen(bub_template_xml())) == 0;
   snprintf(p, sizeof(p), "%s/message.a2", pkg);
   ok = ok && bub_art_message(lost, p) == 0;
   return ok && bub_art_write(art, pkg) == 0 ? 0 : -1;
}

int bubble_add(const char *rom_path, const bub_art_in *art, const char *wait,
               const char *lost)
{
   char p[BUB_PATH_CAP];
   uint64_t room = 0;
   bub_row r;
   int i;

   if (load() != 0)
      return BUBBLE_E_WRITE;
   (void)drop_new();
   if ((i = bub_table_find_path(&g_t, rom_path)) >= 0)
      return BUBBLE_E_NAME;             /* it has one: the page offers Remove */
   if (g_t.n >= BUB_MAX)
      return BUBBLE_E_MAX;
   if (ds_free_for(g_root, &room, NULL) && room < DS_LOW_BYTES)
      return BUBBLE_E_SPACE;
   memset(&r, 0, sizeof(r));
   if (snprintf(r.path, sizeof(r.path), "%s", rom_path) >= (int)sizeof(r.path) ||
       strpbrk(rom_path, "\t\r\n"))
      return BUBBLE_E_NAME;
   bub_title(art->title, r.title, sizeof(r.title));
   r.state = 'n';
   /* a number whose title is there already (somebody else's) is passed over */
   while (bub_id_make(g_t.next, r.id) == 0 && installed(r.id) == 1)
      g_t.next++;
   if (!r.id[0] || (i = bub_table_put(&g_t, &r)) < 0)
      return BUBBLE_E_MAX;
   if (save() != 0)
   {
      bub_table_drop(&g_t, i);
      return BUBBLE_E_WRITE;
   }
   clean();
   if (stage(&r, art, lost) != 0 || at(p, sizeof(p), "bubble/wait.a2") != 0 ||
       bub_art_message(wait, p) != 0 || request("add", &r) != 0)
   {
      bubble_cancel();
      return BUBBLE_E_WRITE;
   }
   return BUBBLE_READY;
}

int bubble_remove(const char *id, const char *rom_path, const char *wait)
{
   char p[BUB_PATH_CAP];
   bub_row r;
   int i;
   if (load() != 0)
      return BUBBLE_E_WRITE;
   i = id ? bub_table_find(&g_t, id) : bub_table_find_path(&g_t, rom_path);
   if (i >= 0)
      r = g_t.row[i];
   else if (id && bub_id_num(id))
   {
      /* an icon nobody knows the game of: bubble.bin looks at its marker */
      memset(&r, 0, sizeof(r));
      snprintf(r.id, sizeof(r.id), "%s", id);
      snprintf(r.title, sizeof(r.title), "%s", id);
   }
   else
      return BUBBLE_E_NAME;
   clean();
   if (at(p, sizeof(p), "bubble") == 0)
      mkdir(p, 0777);
   if (at(p, sizeof(p), "bubble/wait.a2") == 0)
      (void)bub_art_message(wait, p);
   if (request("remove", &r) != 0)
   {
      bubble_cancel();
      return BUBBLE_E_WRITE;
   }
   return BUBBLE_READY;
}

/* Rows still being made: nobody is making them now. */
static int drop_new(void)
{
   int i, n = 0;
   for (i = g_t.n - 1; i >= 0; i--)
      if (g_t.row[i].state == 'n')
      {
         bub_table_drop(&g_t, i);
         n++;
      }
   return n;
}

void bubble_cancel(void)
{
   char p[BUB_PATH_CAP];
   if (at(p, sizeof(p), "launch/bubble.ini") == 0)
      remove(p);
   clean();
   if (load() == 0 && drop_new())
      (void)save();
}

/* bubble-list.txt: what bubble.bin saw on the console.  The list follows it. */
static int follow_list(void)
{
   char p[BUB_PATH_CAP], seen[BUB_MAX];
   char *text, *s;
   size_t len;
   int i, whole = 0, changed = 0;
   if (at(p, sizeof(p), "launch/bubble-list.txt") != 0)
      return 0;
   text = (char *)bub_file_get(p, 1u << 20, &len);
   remove(p);
   if (!text)
      return 0;
   whole = len >= 4 && !strcmp(text + len - 4, "end\n");
   memset(seen, 0, sizeof(seen));
   for (s = strtok(text, "\n"); whole && s; s = strtok(NULL, "\n"))
   {
      bub_row r;
      char *path = strchr(s, '\t'), *title = path ? strchr(path + 1, '\t') : NULL;
      if (!title)
         continue;
      *path++ = *title++ = '\0';
      i = bub_table_find(&g_t, s);
      if (i < 0)
      {
         memset(&r, 0, sizeof(r));
         snprintf(r.id, sizeof(r.id), "%s", s);
         snprintf(r.path, sizeof(r.path), "%s", path);
         bub_title(title, r.title, sizeof(r.title));
         r.state = 'k';
         i = bub_table_put(&g_t, &r);
         changed = 1;
      }
      if (i >= 0)
         seen[i] = 1;
   }
   for (i = g_t.n - 1; whole && i >= 0; i--)
      if (!seen[i] && g_t.row[i].state == 'k')
      {
         bub_table_drop(&g_t, i);
         changed = 1;
      }
   free(text);
   return changed;
}

void bubble_collect(bubble_end *out, char *log, size_t cap)
{
   char req[BUB_PATH_CAP], res[BUB_PATH_CAP], id[BUB_ID_CAP], v[24], act[12];
   char *q, *a;
   size_t len;
   int i, rc = -1, changed;

   memset(out, 0, sizeof(*out));
   if (cap)
      log[0] = '\0';
   if (at(req, sizeof(req), "launch/bubble.ini") != 0 ||
       at(res, sizeof(res), "launch/bubble-result.ini") != 0 ||
       !(q = (char *)bub_file_get(req, 8192, &len)))
   {
      /* a cut between the list and the request: only the list knows */
      if (at(req, sizeof(req), "bubble/pkg") == 0 && there(req))
         bubble_cancel();
      return;
   }
   if (load() != 0)
   {
      free(q);
      return;
   }
   bub_line_value(q, "action", act, sizeof(act));
   bub_line_value(q, "id", id, sizeof(id));
   bub_line_value(q, "title", out->title, sizeof(out->title));
   free(q);
   snprintf(out->step, sizeof(out->step), "nostart");
   if ((a = (char *)bub_file_get(res, 4096, &len)) != NULL)
   {
      bub_line_value(a, "id", v, sizeof(v));
      if (!strcmp(v, id))
      {
         bub_line_value(a, "rc", v, sizeof(v));
         rc = v[0] ? atoi(v) : -1;
         bub_line_value(a, "step", out->step, sizeof(out->step));
         bub_line_value(a, "code", v, sizeof(v));
         out->code = (unsigned)strtoul(v, NULL, 16);
      }
      free(a);
   }
   i = bub_table_find(&g_t, id);
   if (!strcmp(act, "add"))
   {
      /* no word, or cut off half way: the console itself knows */
      if (rc != 0 && (rc == 1 || !strcmp(out->step, "nostart")) && installed(id) == 1)
         rc = 0;
      out->what = rc == 0 ? BUBBLE_ADDED : BUBBLE_ADD_FAILED;
      if (i >= 0 && rc == 0)
         g_t.row[i].state = 'k';
      else if (i >= 0)
         bub_table_drop(&g_t, i);
   }
   else
   {
      if (rc != 0 && installed(id) == 0)
         rc = 0;
      out->what = rc == 0 ? BUBBLE_REMOVED : BUBBLE_REMOVE_FAILED;
      if (i >= 0 && rc == 0)
         bub_table_drop(&g_t, i);
   }
   (void)drop_new();
   changed = follow_list();
   (void)save();
   remove(req);
   remove(res);
   clean();
   snprintf(log, cap, "action=%s id=%s rc=%d step=%s code=%08x icons=%d "
            "followed=%d", act, id, rc, out->step, out->code, g_t.n, changed);
}

int bubble_resolve(const char *param, bub_row *out)
{
   char p[BUB_PATH_CAP], *text;
   const char *id = param + sizeof(BUB_PARAM) - 1;
   size_t len;
   int i, rc = -1;

   memset(out, 0, sizeof(*out));
   if (strncmp(param, BUB_PARAM, sizeof(BUB_PARAM) - 1) != 0 || !bub_id_num(id))
      return -1;
   snprintf(out->id, sizeof(out->id), "%s", id);
   if (load() == 0 && (i = bub_table_find(&g_t, id)) >= 0)
   {
      *out = g_t.row[i];
      if (out->state != 'k')          /* it was tapped: it is there */
      {
         g_t.row[i].state = 'k';
         (void)save();
      }
      return 0;
   }
   /* the list was lost (the data folder deleted): the launcher's own note */
   if (at(p, sizeof(p), "launch/bubble.txt") == 0 &&
       (text = (char *)bub_file_get(p, 4096, &len)) != NULL)
   {
      bub_row r;
      if (bub_marker_read(text, &r) == 0 && !strcmp(r.id, id))
      {
         *out = r;
         if (g_loaded && bub_table_put(&g_t, &r) >= 0)
            (void)save();
         rc = 0;
      }
      free(text);
   }
   return rc;
}

int bubble_moved(const char *id, const char *new_path)
{
   int i;
   if (load() != 0 || (i = bub_table_find(&g_t, id)) < 0 ||
       strlen(new_path) >= sizeof(g_t.row[i].path))
      return -1;
   snprintf(g_t.row[i].path, sizeof(g_t.row[i].path), "%s", new_path);
   return save();
}

static int look_in(const char *dir, const char *name, int depth, int *left,
                   char *out, size_t cap)
{
   char p[BUB_PATH_CAP];
   DIR *d = opendir(dir);
   struct dirent *e;
   struct stat st;
   int found = 0;
   if (!d)
      return 0;
   /* the file itself first: one look, whatever the folder's size */
   if (snprintf(p, sizeof(p), "%s/%s", dir, name) < (int)sizeof(p) &&
       stat(p, &st) == 0 && S_ISREG(st.st_mode) && strlen(p) < cap)
   {
      strcpy(out, p);
      closedir(d);
      return 1;
   }
   while (!found && depth > 0 && (*left)-- > 0 && (e = readdir(d)) != NULL)
   {
      const char *dot = strrchr(e->d_name, '.');
      if (e->d_name[0] == '.' || (dot && strlen(dot) <= 5))
         continue;                      /* a file, by its look: no stat */
      if (snprintf(p, sizeof(p), "%s/%s", dir, e->d_name) < (int)sizeof(p) &&
          stat(p, &st) == 0 && S_ISDIR(st.st_mode))
         found = look_in(p, name, depth - 1, left, out, cap);
   }
   closedir(d);
   return found;
}

int bubble_look_for(const char *old_path, const char *const *dirs, int ndirs,
                    char *out, size_t cap)
{
   const char *name = strrchr(old_path, '/');
   int i, left = 6000;
   name = name ? name + 1 : old_path;
   for (i = 0; name[0] && i < ndirs; i++)
      if (dirs[i] && dirs[i][0] && look_in(dirs[i], name, 3, &left, out, cap))
         return strcasecmp(out, old_path) != 0;
   return 0;
}
