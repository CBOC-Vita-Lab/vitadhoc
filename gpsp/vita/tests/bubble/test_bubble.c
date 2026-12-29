/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* test_bubble.c -- a game's home screen icon: the package's formats, the
 * list, the request to bubble.bin and back, with a pretend console.
 *
 *   test_bubble unit DIR ASSETS            every check, in an empty folder
 *   test_bubble make DIR ASSETS ID TITLE [ART565 W H]
 *                                          the pieces, for test_bubble.py
 */
#include <assert.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bubble/head_bin.h"
#include "bubble/install_core.h"
#include "bubble_app.c"           /* the free space it asks for is per file */
#include "pk_glyphs.h"

static int g_checks, g_failed;
static void check(int ok, const char *fmt, ...)
{
   va_list ap;
   g_checks++;
   if (ok)
      return;
   g_failed++;
   va_start(ap, fmt);
   printf("FAIL  ");
   vprintf(fmt, ap);
   printf("\n");
   va_end(ap);
}

static char g_dir[300];
static const char *in_dir(const char *fmt, ...)
{
   static char buf[8][700];
   static int k;
   char *b = buf[k++ & 7];
   int n = snprintf(b, 700, "%s/", g_dir);
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(b + n, 700 - (size_t)n, fmt, ap);
   va_end(ap);
   return b;
}
static void put(const char *p, const char *s) { check(bub_file_put(p, s, strlen(s)) == 0, "write %s", p); }

/* ---- the pretend console ------------------------------------------------- */

static int g_promote_rc, g_delete_rc, g_promotes, g_deletes, g_cut, g_off, g_open_rc, g_opens, g_blind;
static int f_allowed(void) { return !g_off; }
static int f_open(void) { g_opens++; return g_open_rc; }
static char g_registered[BUB_MAX * 2][BUB_ID_CAP];
static int  g_nreg;

static int f_registered(const char *id)
{
   int i;
   if (g_blind)
      return 0;                       /* an installer that knows nobody */
   if (!strcmp(id, "GBAD00001"))
      return 1;
   for (i = 0; i < g_nreg; i++)
      if (!strcmp(g_registered[i], id))
         return 1;
   return 0;
}
static int f_promote(const char *pkg)
{
   char cmd[1500], id[BUB_ID_CAP];
   size_t len;
   uint8_t *sfo = bub_file_get(in_dir("root/bubble/pkg/sce_sys/param.sfo"), 8192, &len);
   g_promotes++;
   check(there(in_dir("root/bubble/pkg/sce_sys/package/head.bin")), "head.bin is there when the installer is asked");
   assert(sfo && bub_sfo_get(sfo, len, "TITLE_ID", id, sizeof(id)) == 0);
   free(sfo);
   if (g_promote_rc)
      return g_promote_rc;
   snprintf(cmd, sizeof(cmd), "mv '%s' '%s'", pkg, in_dir("app/%s", id));
   assert(system(cmd) == 0);
   strcpy(g_registered[g_nreg++], id);
   if (g_cut)
      _exit(77);                      /* the power went, just now */
   return 0;
}
static int f_unpromote(const char *id)
{
   char cmd[900];
   int i;
   g_deletes++;
   if (g_delete_rc)
      return g_delete_rc;
   snprintf(cmd, sizeof(cmd), "rm -r '%s'", in_dir("app/%s", id));
   assert(system(cmd) == 0);
   for (i = 0; i < g_nreg; i++)
      if (!strcmp(g_registered[i], id))
      {
         g_nreg--;
         memmove(g_registered[i], g_registered[g_nreg], BUB_ID_CAP);
      }
   return 0;
}
static int f_head(const char *pkg, const char *cid)
{
   uint8_t h[HEAD_BIN_SIZE];
   char p[900];
   if (head_bin_make(cid, h) != 0)
      return -1;
   snprintf(p, sizeof(p), "%s/sce_sys/package", pkg);
   mkdir(p, 0777);
   strcat(p, "/head.bin");
   return bub_file_put(p, h, sizeof(h));
}
static int installer(void)
{
   static char root[400], apps[400];
   const bi_ops o = { root, apps, "GBAD00001", f_allowed, f_open, f_registered, f_promote, f_unpromote, f_head };
   snprintf(root, sizeof(root), "%s", in_dir("root"));
   snprintf(apps, sizeof(apps), "%s", in_dir("app"));
   if (bi_check_asked(root))
      return bi_check(&o), 0;
   return bi_run(&o);
}
static int g_visible = 1;             /* does the app see ux0:app at all */
static void app_starts(const char *assets)
{
   bubble_init(in_dir("root"), assets, g_visible ? in_dir("app") : in_dir("nothing"), "GBAD00001");
}
static bubble_end back(const char *assets)
{
   bubble_end e;
   char log[300];
   app_starts(assets);
   bubble_collect(&e, log, sizeof(log));
   return e;
}

static uint16_t g_art[256 * 200];
static bub_art_in art_of(const char *title)
{
   static const uint16_t pal[3] = { 0x2912, 0x5A58, 0x8C1F };
   bub_art_in a;
   memset(&a, 0, sizeof(a));
   a.art = g_art;
   a.stride = 256;
   a.w = 200;
   a.h = 200;
   a.title = title;
   a.console = "Game Boy Advance";
   a.badge = "GBA";
   memcpy(a.pal, pal, sizeof(pal));
   return a;
}

static uint64_t g_free = 1ull << 34;
static int f_space(const char *dev, uint64_t *mx, uint64_t *fr)
{
   (void)dev;
   *mx = 1ull << 35;
   *fr = g_free;
   return 1;
}

/* ---- the checks ------------------------------------------------------------ */

static void t_names(void)
{
   char id[BUB_ID_CAP], t[BUB_TITLE_CAP], s[BUB_STITLE_CAP];
   check(bub_id_make(12, id) == 0 && !strcmp(id, "VADH00012"), "VADH00012");
   check(bub_id_make(0, id) != 0 && bub_id_make(100000, id) != 0, "a number out of range");
   check(bub_id_num("VADH00012") == 12, "its number");
   check(!bub_id_num("GBAD00001") && !bub_id_num("VADH0001") && !bub_id_num("VADH000012") &&
         !bub_id_num("VADH0001x") && !bub_id_num("vadh00012") && !bub_id_num("") &&
         !bub_id_num("VADH0/../") && !bub_id_num(NULL), "ids that are not ours");
   bub_title("  Pok\xc3\xa9mon\n Emerald\t ", t, sizeof(t));
   check(!strcmp(t, "Pok\xc3\xa9mon Emerald"), "spaces and line breaks (%s)", t);
   bub_title("a\xff\xfe\x80z", t, sizeof(t));
   check(!strcmp(t, "a z"), "bytes that are no text (%s)", t);
   bub_title("", t, sizeof(t));
   check(!strcmp(t, "VitAdhoc"), "never empty");
   /* 20 kana are 60 bytes: STITLE holds 17 whole ones, not half of the 18th */
   bub_title("\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80\xe3\x82\xbc\xe3\x83\xab"
             "\xe3\x83\x80\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80\xe3\x82\xbc"
             "\xe3\x83\xab\xe3\x83\x80\xe3\x82\xbc\xe3\x83\xab", s, sizeof(s));
   check(strlen(s) == 51, "a Japanese name is cut on a character (%d)", (int)strlen(s));
}

static void t_table(void)
{
   const char *f = in_dir("t.txt");
   bub_table t = { 0 }, u = { 0 };
   bub_row r;
   int i;
   check(bub_table_load(&t, f) == 0 && t.n == 0 && t.next == 1, "no file is an empty list");
   memset(&r, 0, sizeof(r));
   for (i = 1; i <= BUB_MAX + 1; i++)
   {
      bub_id_make((unsigned)i, r.id);
      r.state = i == 3 ? 'n' : 'k';
      snprintf(r.path, sizeof(r.path), "ux0:ROMS/GBA/Game & %d %%20 \xe3\x82\xbc.gba", i);
      snprintf(r.title, sizeof(r.title), "Game %d", i);
      check((bub_table_put(&t, &r) >= 0) == (i <= BUB_MAX), "row %d", i);
   }
   check(t.n == BUB_MAX && t.next == BUB_MAX + 1, "the list holds %d", BUB_MAX);
   check(bub_table_save(&t, f) == 0 && bub_table_load(&u, f) == 0, "written and read");
   check(u.n == t.n && u.next == t.next && !memcmp(u.row, t.row, sizeof(r) * (size_t)t.n), "the same list comes back");
   check(bub_table_find_path(&u, "UX0:roms/gba/game & 7 %20 \xe3\x82\xbc.GBA") == 6, "found whatever the case");
   bub_table_drop(&u, 0);
   check(u.n == BUB_MAX - 1 && !strcmp(u.row[0].id, "VADH00002") && u.next == BUB_MAX + 1, "a number is not used again");
   check(bub_table_save(&u, f) == 0 && there(f) && !there(in_dir("t.txt.old")) && !there(in_dir("t.txt.tmp")), "one file on the card");
   /* a write cut between its two renames */
   assert(rename(f, in_dir("t.txt.old")) == 0);
   check(bub_table_load(&t, f) == 0 && t.n == BUB_MAX - 1, "the old file answers when the new one never came");
   strcpy(r.path, "ux0:a\tb");
   check(bub_table_put(&t, &r) < 0, "a path with a tab is refused");
   put(f, "next=7\nVADH00002\tok\nrubbish\nVADH00003\tok\tux0:x.gba\tX\nGBAD00001\tok\tux0:y\tY\nVADH00009\tnew\tux0:z.gb\t\n");
   check(bub_table_load(&t, f) == 0 && t.n == 2 && t.next == 10 && !strcmp(t.row[1].title, "VitAdhoc"), "damaged lines are left out (%d, %u)", t.n, t.next);
   bub_table_free(&t);
   bub_table_free(&u);
   remove(f);
   remove(in_dir("t.txt.old"));
}

static void t_marker(void)
{
   bub_row r = { "VADH00005", 'k', "T", "ux0:a.gba" }, b;
   char t[900];
   check(bub_marker(&r, t, sizeof(t)) > 0 && bub_marker_read(t, &b) == 0 && !memcmp(&r, &b, sizeof(r)), "the marker, both ways");
   check(bub_marker_read("id=VADH00005\npath=x\n", &b) != 0, "no first line");
   check(bub_marker_read("vitadhoc-bubble 1\nid=GBAD00001\npath=x\n", &b) != 0, "somebody else's id");
   check(bub_marker_read("vitadhoc-bubble 1\r\nid=VADH00001\r\npath=x\r\n", &b) == 0 && !strcmp(b.path, "x"), "CRLF");
}

static void t_quant(void)
{
   enum { W = 97, H = 41 };
   static uint8_t rgb[W * H * 3], idx[W * H], pal[768];
   int i, n, bad = 0;
   long worst = 0;
   unsigned seed = 7;
   for (i = 0; i < W * H; i++)
   {
      rgb[i * 3] = (uint8_t)(i % 7 * 40);
      rgb[i * 3 + 1] = (uint8_t)(i % 5 * 60);
      rgb[i * 3 + 2] = (uint8_t)(i % 3 * 120);
   }
   n = bub_quant(rgb, W, H, 0, idx, pal);
   for (i = 0; i < W * H; i++)
      bad += memcmp(pal + idx[i] * 3, rgb + i * 3, 3) != 0;
   check(n == 105 && !bad, "105 colours stay themselves (%d, %d wrong)", n, bad);
   for (i = 0; i < W * H * 3; i++)
      rgb[i] = (uint8_t)((seed = seed * 1103515245u + 12345u) >> 16);
   n = bub_quant(rgb, W, H, 0, idx, pal);
   for (i = 0; i < W * H * 3; i++)
      worst += labs((long)rgb[i] - pal[idx[i / 3] * 3 + i % 3]);
   check(n == 256 && worst / (W * H * 3) < 24, "noise in 256 colours, mean error %ld", worst / (W * H * 3));
   memset(rgb, 90, sizeof(rgb));
   check(bub_quant(rgb, W, H, 1, idx, pal) == 1 && pal[0] == 90, "one flat colour");
}

static int count_dir(const char *p)
{
   DIR *d = opendir(p);
   struct dirent *e;
   int n = 0;
   while (d && (e = readdir(d)) != NULL)
      n += e->d_name[0] != '.';
   if (d)
      closedir(d);
   return n;
}

static void t_console(const char *assets)
{
   const char *ga = "ux0:ROMS/GBA/A.gba", *sn = "ux0:ROMS/SNES/B & C.sfc";
   bub_art_in a = art_of("Game A"), b = art_of("B & C");
   bubble_end e;
   bub_row r;
   int rc, i;
   char *t = NULL;
   size_t len;

   mkdir(in_dir("root"), 0777);
   mkdir(in_dir("app"), 0777);
   mkdir(in_dir("app/GBAD00001"), 0777);
   put(in_dir("app/GBAD00001/eboot.bin"), "x");
   e = back(assets);
   check(e.what == BUBBLE_NONE && !bubble_has(ga), "nothing yet");

   /* add, the way it goes */
   check(bubble_add(ga, &a, "Adding", "Not installed") == BUBBLE_READY, "staged");
   check(!bubble_has(ga), "not there before it is there");
   check(installer() == 0 && g_promotes == 1, "installed");
   check(there(in_dir("app/VADH00001/eboot.bin")) && there(in_dir("app/VADH00001/message.a2")) &&
         there(in_dir("app/VADH00001/sce_sys/icon0.png")) && !there(in_dir("root/bubble/pkg")), "the package moved");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && !strcmp(e.title, "Game A"), "said so (%d %s)", e.what, e.step);
   check(bubble_has(ga) && !bubble_has(sn) && bubble_count() == 1, "the list has it");
   check(!there(in_dir("root/launch/bubble.ini")) && !there(in_dir("root/launch/bubble-result.ini")) &&
         !there(in_dir("root/launch/bubble-list.txt")) && !there(in_dir("root/bubble/wait.a2")), "nothing left lying");
   e = back(assets);
   check(e.what == BUBBLE_NONE, "said once");

   /* tapped */
   check(bubble_resolve("bubble:VADH00001", &r) == 0 && !strcmp(r.path, ga), "tapped: the game");
   check(bubble_resolve("bubble:VADH00002", &r) != 0, "an icon nobody knows");
   check(bubble_resolve("bubble:GBAD00001", &r) != 0 && bubble_resolve("ux0:x.gba", &r) != 0, "not a bubble");

   /* the installer says no; the program never starts; the card is full */
   g_promote_rc = (int)0x8010113D;
   check(bubble_add(sn, &b, "w", "l") == BUBBLE_READY && installer() != 0, "refused");
   e = back(assets);
   check(e.what == BUBBLE_ADD_FAILED && !strcmp(e.step, "promote") && e.code == 0x8010113Du && !bubble_has(sn), "the system's code (%s %08x)", e.step, e.code);
   g_promote_rc = 0;
   check(bubble_add(sn, &b, "w", "l") == BUBBLE_READY, "again");
   e = back(assets);
   check(e.what == BUBBLE_ADD_FAILED && !strcmp(e.step, "nostart") && !there(in_dir("root/bubble/pkg")), "bubble.bin never ran");
   g_free = 1000;
   check(bubble_add(sn, &b, "w", "l") == BUBBLE_E_SPACE, "no room");
   g_free = 1ull << 34;
   check(bubble_add("ux0:a\tb.gba", &b, "w", "l") == BUBBLE_E_NAME, "a name no list can hold");

   /* cut right after the title was there: the next start knows, no second one */
   check(bubble_add(sn, &b, "w", "l") == BUBBLE_READY, "third time");
   fflush(stdout);
   if (fork() == 0) { g_cut = 1; installer(); _exit(1); }
   wait(NULL);
   strcpy(g_registered[g_nreg++], "VADH00004");
   check(there(in_dir("app/VADH00004")), "it is on the console");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && bubble_has(sn) && bubble_count() == 2, "and in the list (%d %s)", e.what, e.step);

   /* somebody else's title under one of our numbers is never touched */
   mkdir(in_dir("app/VADH00005"), 0777);
   put(in_dir("app/VADH00005/eboot.bin"), "theirs");
   check(bubble_add("ux0:c.gb", &a, "w", "l") == BUBBLE_READY && installer() == 0 && there(in_dir("app/VADH00006/" BUB_MARKER)), "their number is passed over");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && bubble_count() == 3, "three");
   put(in_dir("root/bubbles.txt"), "next=7\nVADH00001\tok\tux0:ROMS/GBA/A.gba\tGame A\nVADH00005\tok\tux0:q.gb\tQ\n");
   app_starts(assets);
   check(bubble_remove("VADH00005", NULL, "w") == BUBBLE_READY && installer() != 0 && g_deletes == 0, "no marker, no deletion");
   e = back(assets);
   check(e.what == BUBBLE_REMOVE_FAILED && !strcmp(e.step, "not_ours") && there(in_dir("app/VADH00005/eboot.bin")), "left alone (%s)", e.step);
   check(bubble_has(ga) && bubble_has(sn) && bubble_has("ux0:c.gb") && !bubble_has("ux0:q.gb") && bubble_count() == 3, "the list follows the console (%d)", bubble_count());

   /* a number taken between the look and the installer */
   g_visible = 0;
   app_starts(assets);
   put(in_dir("root/bubbles.txt"), "next=5\nVADH00001\tok\tux0:ROMS/GBA/A.gba\tGame A\n");
   app_starts(assets);
   check(bubble_add("ux0:d.gb", &a, "w", "l") == BUBBLE_READY && installer() != 0, "taken");
   e = back(assets);
   t = (char *)bub_file_get(in_dir("app/VADH00005/eboot.bin"), 100, &len);
   check(!strcmp(e.step, "taken") && t && !strcmp(t, "theirs"), "never put over a title that is there (%s)", e.step);
   free(t);
   check(bubble_add("ux0:d.gb", &a, "w", "l") == BUBBLE_READY && installer() == 0, "the next try takes a new number");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && bubble_count() == 4, "four, without seeing ux0:app (%d)", bubble_count());

   /* remove; and one the player deleted on the home screen */
   check(bubble_remove(NULL, ga, "w") == BUBBLE_READY && installer() == 0 && g_deletes == 1 && !there(in_dir("app/VADH00001")), "removed");
   e = back(assets);
   check(e.what == BUBBLE_REMOVED && !strcmp(e.title, "Game A") && !bubble_has(ga), "said so");
   f_unpromote("VADH00004");
   check(bubble_has(sn), "cannot see it is gone");
   check(bubble_remove(NULL, sn, "w") == BUBBLE_READY && installer() == 0 && g_deletes == 2, "gone already");
   e = back(assets);
   check(e.what == BUBBLE_REMOVED && !bubble_has(sn), "fine too");
   g_visible = 1;

   /* the data folder was deleted: the launcher's note brings the game back */
   remove(in_dir("root/bubbles.txt"));
   app_starts(assets);
   put(in_dir("root/launch/bubble.txt"), "vitadhoc-bubble 1\nid=VADH00006\ntitle=Game A\npath=ux0:c.gb\n");
   check(bubble_resolve("bubble:VADH00007", &r) != 0, "another icon's note does not count");
   check(bubble_resolve("bubble:VADH00006", &r) == 0 && !strcmp(r.path, "ux0:c.gb") && bubble_has("ux0:c.gb"), "the note counts, and the list has it again");
   rc = bubble_add("ux0:e.gb", &a, "w", "l");
   check(rc == BUBBLE_READY && installer() == 0, "one more");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && bubble_count() == 3, "all three are known again (%d)", bubble_count());

   /* an icon whose game nobody knows can still be taken away */
   put(in_dir("root/bubbles.txt"), "next=9\n");
   app_starts(assets);
   i = g_deletes;
   check(bubble_remove("VADH00008", NULL, "w") == BUBBLE_READY && installer() == 0 && g_deletes == i + 1, "by its id alone");
   e = back(assets);
   check(e.what == BUBBLE_REMOVED && bubble_count() == 2, "and the list has the others again (%d)", bubble_count());

   /* a full home screen */
   for (i = 0; i < BI_APPS_MAX; i++)
      mkdir(in_dir("app/TEST%05d", i), 0777);
   check(bubble_add("ux0:f.gb", &a, "w", "l") == BUBBLE_READY && installer() != 0, "the home screen is full");
   e = back(assets);
   check(!strcmp(e.step, "full"), "says full (%s)", e.step);

   /* requests nobody made */
   i = count_dir(in_dir("app"));
   put(in_dir("root/launch/bubble.ini"), "action=remove\nid=TEST00001\n");
   check(installer() != 0 && count_dir(in_dir("app")) == i, "a strange id");
   put(in_dir("root/launch/bubble.ini"), "action=remove\nid=VADH00005\n");
   check(installer() != 0 && count_dir(in_dir("app")) == i, "a title without the marker");
   put(in_dir("root/launch/bubble.ini"), "action=add\nid=VADH00090\npath=x\npkg=/tmp\n");
   check(installer() != 0 && count_dir(in_dir("app")) == i, "a package from elsewhere");
   remove(in_dir("root/launch/bubble.ini"));
   check(installer() != 0, "no request at all");

   /* the game moved */
   mkdir(in_dir("roms"), 0777);
   mkdir(in_dir("roms/RPG"), 0777);
   mkdir(in_dir("roms/RPG/Long"), 0777);
   put(in_dir("roms/RPG/Long/Z.gba"), "rom");
   {
      const char *dirs[2] = { in_dir("none"), in_dir("roms") };
      char out[600];
      check(bubble_look_for("ux0:old/Z.gba", dirs, 2, out, sizeof(out)) == 1 && strstr(out, "/roms/RPG/Long/Z.gba"), "found in its new folder");
      check(bubble_look_for("ux0:old/Y.gba", dirs, 2, out, sizeof(out)) == 0, "not found");
      check(bubble_moved("VADH00006", in_dir("roms/RPG/Long/Z.gba")) == 0 && bubble_resolve("bubble:VADH00006", &r) == 0 && strstr(r.path, "Z.gba"), "the icon follows");
   }
}

static void t_limit(const char *assets)
{
   bub_art_in a = art_of("G");
   bub_table t = { 0 };
   bub_row r;
   int i;
   bub_table_load(&t, in_dir("root/none"));
   memset(&r, 0, sizeof(r));
   strcpy(r.title, "x");
   r.state = 'k';
   for (i = 1; i <= BUB_MAX; i++)
   {
      bub_id_make((unsigned)i, r.id);
      snprintf(r.path, sizeof(r.path), "ux0:%d.gba", i);
      bub_table_put(&t, &r);
   }
   bub_table_save(&t, in_dir("root/bubbles.txt"));
   bub_table_free(&t);
   app_starts(assets);
   check(bubble_add("ux0:more.gba", &a, "w", "l") == BUBBLE_E_MAX, "at most %d", BUB_MAX);
}

/* What may never happen, whatever is on the card. */
static void t_safety(const char *assets)
{
   bub_art_in a = art_of("S");
   bubble_end e;
   bub_row r;
   uint8_t *t, *was;
   size_t len, wlen;
   int i, n, p, d;

   {
      char cmd[900];
      snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s'", in_dir("root"), in_dir("app"));
      assert(system(cmd) == 0);
   }
   mkdir(in_dir("root"), 0777);
   mkdir(in_dir("app"), 0777);
   mkdir(in_dir("app/GBAD00001"), 0777);
   put(in_dir("app/GBAD00001/eboot.bin"), "x");
   g_nreg = 0;

   /* a foreign title with our prefix: with files of its own, with a marker that names another id, with one that is
    * nearly ours.  Asked for by a damaged list, by a crafted request, by a tapped id */
   mkdir(in_dir("app/VADH00001"), 0777);
   put(in_dir("app/VADH00001/eboot.bin"), "theirs");
   mkdir(in_dir("app/VADH00002"), 0777);
   put(in_dir("app/VADH00002/vitadhoc.txt"), "vitadhoc-bubble 1\nid=VADH00001\ntitle=x\npath=y\n");
   mkdir(in_dir("app/VADH00003"), 0777);
   put(in_dir("app/VADH00003/vitadhoc.txt"), "vitadhoc-bubble1\nid=VADH00003\npath=y\n");
   put(in_dir("app/VADH00002/eboot.bin"), "theirs");
   put(in_dir("app/VADH00003/eboot.bin"), "theirs");
   for (i = 1; i <= 3; i++)
      bub_id_make((unsigned)i, g_registered[g_nreg++]);
   put(in_dir("root/bubbles.txt"), "next=1\nVADH00001\tok\tux0:a.gba\tA\nVADH00002\tok\tux0:b.gba\tB\nVADH00003\tok\tux0:c.gba\tC\n");
   p = g_promotes;
   d = g_deletes;
   for (i = 1; i <= 3; i++)
   {
      char id[BUB_ID_CAP];
      app_starts(assets);
      bub_id_make((unsigned)i, id);
      check(bubble_remove(id, NULL, "w") == BUBBLE_READY && installer() != 0, "%s is not ours", id);
      e = back(assets);
      check(e.what == BUBBLE_REMOVE_FAILED && !strcmp(e.step, "not_ours") && g_deletes == d, "%s stays (%s)", id, e.step);
   }
   put(in_dir("root/bubbles.txt"), "next=1\n");
   for (g_visible = 0; g_visible < 2; g_visible++)
      for (i = 0; i < 4; i++)
      {
         app_starts(assets);
         if (bubble_add("ux0:s.gba", &a, "w", "l") == BUBBLE_READY)
            (void)installer();
         e = back(assets);
         if (e.what == BUBBLE_ADDED)
            break;
      }
   g_visible = 1;
   t = bub_file_get(in_dir("app/VADH00001/eboot.bin"), 64, &len);
   check(t && !strcmp((char *)t, "theirs") && there(in_dir("app/VADH00002/vitadhoc.txt")) && g_promotes == p + 1 && g_deletes == d, "no install over them either (%d, %d)", g_promotes - p, g_deletes - d);
   free(t);

   /* two icons for one game */
   app_starts(assets);
   check(bubble_has("ux0:s.gba") && bubble_add("UX0:S.gba", &a, "w", "l") != BUBBLE_READY, "a game has one icon");

   /* the package was changed on the way: its ids do not agree */
   check(bubble_add("ux0:t.gba", &a, "w", "l") == BUBBLE_READY, "staged");
   was = bub_file_get(in_dir("root/bubble/pkg/sce_sys/param.sfo"), 8192, &wlen);
   for (i = 0; i < (int)wlen - 9; i++)
      if (!memcmp(was + i, "HB0001-VADH", 11))
         memcpy(was + i + 7, "GBAD00001", 9);
   check(bub_file_put(in_dir("root/bubble/pkg/sce_sys/param.sfo"), was, wlen) == 0, "content id of VitAdhoc itself");
   free(was);
   p = g_promotes;
   check(installer() != 0 && g_promotes == p, "a content id that is not the title's is not installed");
   e = back(assets);
   check(!strcmp(e.step, "package"), "says package (%s)", e.step);

   /* Enable Unsafe Homebrew off: said so, and the system's installer is not even opened */
   g_off = 1;
   i = g_opens;
   p = g_promotes;
   n = bubble_count();
   check(bubble_add("ux0:t.gba", &a, "w", "l") == BUBBLE_READY && installer() != 0 && g_opens == i && g_promotes == p, "no permission, no question");
   e = back(assets);
   check(e.what == BUBBLE_ADD_FAILED && !strcmp(e.step, "unsafe") && bubble_count() == n && bubble_has("ux0:s.gba"), "names the switch, keeps the list (%s, %d)", e.step, bubble_count());
   check(bubble_remove(NULL, "ux0:s.gba", "w") == BUBBLE_READY && installer() != 0, "nor a removal");
   e = back(assets);
   check(e.what == BUBBLE_REMOVE_FAILED && !strcmp(e.step, "unsafe") && bubble_has("ux0:s.gba"), "the icon is still there (%s)", e.step);
   g_off = 0;
   g_open_rc = (int)0x80800001;
   check(bubble_add("ux0:t.gba", &a, "w", "l") == BUBBLE_READY && installer() != 0 && g_promotes == p, "the installer does not open");
   e = back(assets);
   check(!strcmp(e.step, "service") && e.code == 0x80800001u && bubble_count() == n, "its code (%s %08x)", e.step, e.code);
   g_open_rc = 0;

   /* an install cut in the middle left files the system does not know: "Added" would be a lie nobody could undo */
   check(bubble_add("ux0:half.gba", &a, "w", "l") == BUBBLE_READY, "staged");
   {
      char cmd[900], id[BUB_ID_CAP];
      strcpy(id, g_t.row[bub_table_find_path(&g_t, "ux0:half.gba")].id);
      snprintf(cmd, sizeof(cmd), "mv '%s' '%s'", in_dir("root/bubble/pkg"), in_dir("app/%s", id));
      assert(system(cmd) == 0);
      put(in_dir("root/launch/bubble-result.ini"), "version=1\n");
      snprintf(cmd, sizeof(cmd), "version=1\nid=%s\naction=add\nrc=1\nstep=started\n", id);
      put(in_dir("root/launch/bubble-result.ini"), cmd);
      e = back(assets);
      d = g_deletes;
      check(bubble_remove(NULL, "ux0:half.gba", "w") == BUBBLE_READY && installer() == 0 && g_deletes == d, "nothing to delete there");
      e = back(assets);
      check(e.what == BUBBLE_REMOVED && !bubble_has("ux0:half.gba"), "the game can have an icon again");
      check(bubble_add("ux0:half.gba", &a, "w", "l") == BUBBLE_READY && installer() == 0, "and gets it");
      e = back(assets);
      check(e.what == BUBBLE_ADDED && bubble_has("ux0:half.gba"), "under a new number");
   }

   /* an installer that does not even know VitAdhoc is not believed: the folders decide */
   g_blind = 1;
   n = bubble_count();
   check(bubble_add("ux0:blind.gba", &a, "w", "l") == BUBBLE_READY && installer() == 0, "added all the same");
   e = back(assets);
   check(e.what == BUBBLE_ADDED && bubble_count() > n && bubble_has("ux0:s.gba") && bubble_has("ux0:blind.gba"), "the list stays whole (%d)", bubble_count());
   check(bubble_remove(NULL, "ux0:blind.gba", "w") == BUBBLE_READY, "and removed");
   strcpy(g_registered[g_nreg++], "VADH00099");
   check(installer() == 0, "by its folder and marker");
   e = back(assets);
   check(e.what == BUBBLE_REMOVED, "said so");
   g_blind = 0;

   /* a list the card does not give is not an empty one (root reads everything: a folder in its place stands for it) */
   assert(rename(in_dir("root/bubbles.txt"), in_dir("root/keep.txt")) == 0);
   mkdir(in_dir("root/bubbles.txt"), 0777);
   app_starts(assets);
   check(bubble_add("ux0:u.gba", &a, "w", "l") == BUBBLE_E_WRITE && !bubble_has("ux0:s.gba"), "no icon while the list cannot be read");
   check(bubble_resolve("bubble:VADH00004", &r) != 0, "nor a guess");
   rmdir(in_dir("root/bubbles.txt"));
   assert(rename(in_dir("root/keep.txt"), in_dir("root/bubbles.txt")) == 0);
   check(bubble_has("ux0:s.gba"), "it is all there when the card answers again");

   /* crafted launch parameters */
   check(bubble_resolve("bubble:VADH00001/../GBAD00001", &r) != 0 && !r.id[0] && bubble_resolve("bubble:", &r) != 0 &&
         bubble_resolve("bubble:VADH0000100000000000000000000000", &r) != 0 && !r.id[0] && bubble_resolve("", &r) != 0, "crafted parameters");
}

/* bubble/check.txt, start by start. */
static int starts(int plain, const char *ver)
{
   int run;
   bubble_init(in_dir("root"), in_dir("pack"), "", "GBAD00001");
   run = bubble_check(ver, plain);
   return run * 2 + bubble_offered();
}
static void t_dry_run(void)
{
   char f[700];
   unsigned code;
   int i;
   snprintf(f, sizeof(f), "%s", in_dir("root/bubble/check.txt"));
   app_starts("x");
   check(bubble_offered(), "a machine that needs no dry run offers it");
   mkdir(in_dir("pack"), 0777);
   check(starts(1, "2.0.5") == 0 && !strcmp(bubble_check_state(&code), "left_out") && !there(f), "a package without bubble.bin: no row, no try");
   put(in_dir("pack/bubble.bin"), "SCE");
   check(starts(0, "2.0.5") == 0 && !there(f), "not on a start that has something else to do");

   /* it works */
   check(starts(1, "2.0.5") == 2, "tried once, not offered yet");
   check(installer() == 0 && starts(0, "2.0.5") == 1, "back: offered");
   for (i = 0; i < 3; i++)
      check(starts(1, i ? "2.0.6" : "2.0.5") == 1, "and never tried again");
   /* it works, the switch is off: the page can say which one */
   remove(f);
   g_off = 1;
   i = g_opens;
   check(starts(1, "2.0.5") == 2 && installer() == 0 && g_opens == i && starts(0, "2.0.5") == 1 && !strcmp(bubble_check_state(&code), "off"), "switch off (%s)", bubble_check_state(&code));
   g_off = 0;
   /* the installer does not open */
   remove(f);
   g_open_rc = (int)0x80800001;
   check(starts(1, "2.0.5") == 2 && installer() == 0 && starts(0, "2.0.5") == 0 && !strcmp(bubble_check_state(&code), "noservice") && code == 0x80800001u, "no installer, no row");
   g_open_rc = 0;
   check(starts(1, "2.0.5") == 0 && starts(1, "2.0.6") == 2, "asked again by the next version only");
   /* the system says no */
   remove(f);
   check(starts(1, "2.0.5") == 2, "a new try");
   bubble_check_failed((int)0x80800002);
   check(!bubble_offered() && starts(1, "2.0.5") == 0 && !strcmp(bubble_check_state(&code), "refused") && code == 0x80800002u, "refused: no row");
   check(starts(1, "2.0.6") == 2, "until the next version asks again");
   /* the app was closed over it: once, and never again by itself */
   check(starts(1, "2.0.6") == 0 && !strcmp(bubble_check_state(&code), "gone") && starts(1, "2.0.7") == 0 && starts(1, "2.0.8") == 0, "a console that closes the app does it once");
   /* cut after bubble.bin had begun: one more, not a third */
   remove(f);
   check(starts(1, "2.0.5") == 2, "a new try");
   put(f, "app=2.0.5\nstate=started\ntries=1\n");
   check(starts(1, "2.0.5") == 2, "one more");
   put(f, "app=2.0.5\nstate=started\ntries=2\n");
   check(starts(1, "2.0.5") == 0 && starts(1, "2.0.5") == 0, "not a third");
   /* the card does not take the note: not tried, for nothing would stop the next start from trying again */
   remove(f);
   mkdir(in_dir("root/bubble/check.txt.tmp"), 0777);
   check(starts(1, "2.0.5") == 0, "no note, no try");
   rmdir(in_dir("root/bubble/check.txt.tmp"));
   mkdir(f, 0777);
   check(starts(1, "2.0.5") == 0, "a note that cannot be read is not a missing one");
   rmdir(f);
   put(f, "garbage\xff\n=\nstate=whatever\n");
   check(starts(0, "2.0.5") == 0 && starts(1, "2.0.5") == 2, "a damaged one is no yes, only a new try");
   remove(f);
}

int main(int argc, char **argv)
{
   int i;
   if (argc < 4)
      return 2;
   snprintf(g_dir, sizeof(g_dir), "%s", argv[2]);
   pk_glyphs_set_dir(argv[3]);
   ds_set_query(f_space);
   for (i = 0; i < 256 * 200; i++)
      g_art[i] = (uint16_t)((i % 256 / 8) << 11 | (i / 256 / 4) << 5 | 9);
   if (!strcmp(argv[1], "make") && argc >= 6)
   {
      static uint8_t sfo[4096], head[HEAD_BIN_SIZE];
      bub_art_in a = art_of(argv[5]);
      char cid[64], marker[1200];
      bub_row r = { "", 'k', "", "ux0:ROMS/GBA/x.gba" };
      size_t n = bub_sfo(argv[4], argv[5], sfo, sizeof(sfo));
      uint16_t *art = NULL;
      size_t len;
      static uint8_t cartridge[64 * 64];
      if (argc >= 9)
      {
         art = (uint16_t *)bub_file_get(argv[6], 1u << 22, &len);
         a.art = art;
         a.stride = a.w = atoi(argv[7]);
         a.h = atoi(argv[8]);
      }
      else
      {
         for (i = 0; i < 64 * 64; i++)
            cartridge[i] = (uint8_t)(i % 64 > 12 && i % 64 < 52 && i / 64 > 6 && i / 64 < 58 ? 255 : 0);
         a.art = NULL;
         a.glyph = cartridge;
         a.glyph_stride = 64;
      }
      if (!n || bub_stage_dirs(in_dir("pkg")) != 0 || bub_art_write(&a, in_dir("pkg")) != 0 ||
          bub_file_put(in_dir("pkg/sce_sys/param.sfo"), sfo, n) != 0 ||
          bub_sfo_get(sfo, n, "CONTENT_ID", cid, sizeof(cid)) != 0 || head_bin_make(cid, head) != 0 ||
          bub_file_put(in_dir("head.bin"), head, sizeof(head)) != 0 ||
          bub_art_message("VitAdhoc is not installed. Install it again, then tap this icon.", in_dir("message.a2")) != 0 ||
          bub_file_put(in_dir("pkg/sce_sys/livearea/contents/template.xml"), bub_template_xml(), strlen(bub_template_xml())) != 0)
         return 1;
      snprintf(r.id, sizeof(r.id), "%s", argv[4]);
      bub_title(argv[5], r.title, sizeof(r.title));
      n = bub_marker(&r, marker, sizeof(marker));
      free(art);
      return bub_file_put(in_dir("pkg/" BUB_MARKER), marker, n) != 0;
   }
   t_names();
   t_table();
   t_marker();
   t_quant();
   t_console(argv[3]);
   t_limit(argv[3]);
   t_safety(argv[3]);
   t_dry_run();
   printf("bubble: %d checks, %d failed\n", g_checks, g_failed);
   return g_failed != 0;
}
