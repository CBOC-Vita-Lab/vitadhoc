/* save_sync.c: a save from another emulator.  Where it is looked for (import/,
 * beside the game, RetroArch's configured folder, Emu4Vita++), and Import save
 * over an existing one: staged, applied at the next start after a verified
 * backup, never a file lost.
 *   gcc -Wall -Wextra -Werror -I vita -I frontend-common \
 *       vita/tests/savesync/test_save_import.c vita/save_sync.c \
 *       frontend-common/fe_util.c -o /tmp/test_save_import */
#undef NDEBUG
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* test paths are short */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <utime.h>
#include <time.h>
#include "save_sync.h"
#include "fe_util.h"

void fe_evt(const char *f, ...) { (void)f; }

static char root[256];

static const char *at(const char *rel)
{
   static char p[8][600];
   static int i;
   i = (i + 1) % 8;
   snprintf(p[i], sizeof(p[i]), "%s/%s", root, rel);
   return p[i];
}

static void put(const char *rel, int byte, size_t n, long age)
{
   const char *p = at(rel);
   char cmd[1300];
   static unsigned char b[240000];
   struct utimbuf t;
   FILE *f;
   snprintf(cmd, sizeof(cmd), "mkdir -p \"$(dirname '%s')\"", p);
   assert(system(cmd) == 0);
   memset(b, byte, n);
   f = fopen(p, "wb");
   assert(f && fwrite(b, 1, n, f) == n && !fclose(f));
   t.actime = t.modtime = time(NULL) - age;
   assert(!utime(p, &t));
}

static void poke(const char *rel, long off, int byte, size_t n)
{
   FILE *f = fopen(at(rel), "r+b");
   assert(f && !fseek(f, off, SEEK_SET));
   while (n--)
      fputc(byte, f);
   assert(!fclose(f));
}

static int is(const char *rel, int byte, size_t n)
{
   static unsigned char b[240000];
   FILE *f = fopen(at(rel), "rb");
   size_t got, i;
   if (!f)
      return 0;
   got = fread(b, 1, sizeof(b), f);
   fclose(f);
   if (got != n)
      return 0;
   for (i = 0; i < n; i++)
      if (b[i] != byte)
         return 0;
   return 1;
}

static int there(const char *rel) { struct stat s; return stat(at(rel), &s) == 0; }

static int backups(void)
{
   char cmd[600];
   FILE *p;
   int n = 0;
   snprintf(cmd, sizeof(cmd), "ls '%s/backups' 2>/dev/null | wc -l", root);
   p = popen(cmd, "r");
   assert(p && fscanf(p, "%d", &n) == 1);
   pclose(p);
   return n;
}

static void fresh(void)
{
   char cmd[600];
   snprintf(cmd, sizeof(cmd), "rm -rf '%s'; mkdir -p '%s/roms'", root, root);
   assert(system(cmd) == 0);
   save_sync_init(root);
   save_sync_set_enabled(1);
}

int main(void)
{
   char out[512], note[200], rom[600], save[600], rsm[600];
   int from;
   FILE *f;

   snprintf(root, sizeof(root), "/tmp/save_import_test_%d", (int)getpid());
   snprintf(rom, sizeof(rom), "%s/roms/Game.gba", root);
   snprintf(save, sizeof(save), "%s/roms/Game.sav", root);
   snprintf(rsm, sizeof(rsm), "%s/roms/Game.rsm", root);
#define STAGE() save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note))
#define APPLY() save_sync_import_apply(save, rsm, note, sizeof(note))
#define FIND() save_sync_import_find(save, rom, SS_KIND_GBA, out, sizeof(out), &from)

   /* nothing anywhere */
   fresh();
   assert(FIND() == 0);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 0);
   assert(save_sync_import_apply(save, rsm, note, sizeof(note)) == 0 && !note[0]);

   /* RetroArch with its own savefile_directory */
   f = (put("retroarch/retroarch.cfg", ' ', 1, 0), fopen(at("retroarch/retroarch.cfg"), "w"));
   fprintf(f, "savefile_directory = \"%s\"\n", at("mysaves"));
   fclose(f);
   put("mysaves/mGBA/Game.srm", 0x11, 32768, 100);
   assert(FIND() == 1 && from == SS_FROM_RETROARCH && !strcmp(out, at("mysaves/mGBA/Game.srm")));

   /* Emu4Vita++, newer than RetroArch's: the newest */
   put("EMU4VITAPLUS/gpSP/savefiles/Game/Game.srm", 0x22, 131072, 10);
   assert(FIND() == 1 && from == SS_FROM_EMU4VITA);

   /* beside the game, then import/, come first whatever their age */
   put("roms/Game.srm", 0x33, 32768, 1000);
   assert(FIND() == 1 && from == SS_FROM_GAMEDIR);
   put("import/Game.sav", 0x44, 32768, 2000);
   assert(FIND() == 1 && from == SS_FROM_IMPORT);

   /* Import save over an existing save: nothing moves until the next start */
   put("roms/Game.sav", 0x55, 131072, 50);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 1 && note[0]);
   assert(is("roms/Game.sav", 0x55, 131072) && is("import/Game.sav", 0x44, 32768));
   /* the running game saves once more before it is closed */
   put("roms/Game.sav", 0x56, 131072, 0);
   put("roms/Game.rsm", 0x57, 1000, 0);          /* "Continue": the old save's */
   put("roms/Game.rsm.old", 0x58, 1000, 0);
   assert(save_sync_import_apply(save, rsm, note, sizeof(note)) == 1 && note[0]);
   assert(is("roms/Game.sav", 0x44, 32768));
   assert(backups() == 1);                       /* the last save is kept */
   assert(!there("import/Game.sav") && is("import/Game.sav.imported", 0x44, 32768));
   assert(save_sync_import_apply(save, rsm, note, sizeof(note)) == 0);   /* once */
   assert(!there("roms/Game.rsm") && is("roms/Game.rsm.pre-import", 0x57, 1000));
   assert(!there("roms/Game.rsm.old"));

   /* a second import keeps the first .imported */
   put("import/Game.sav", 0x66, 8192, 0);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 1);
   assert(save_sync_import_apply(save, rsm, note, sizeof(note)) == 1);
   assert(is("import/Game.sav.imported", 0x44, 32768));
   assert(is("import/Game.sav.imported2", 0x66, 8192));
   assert(is("roms/Game.rsm.pre-import", 0x57, 1000));  /* no Continue now: the
                                                         * one kept stays */

   /* from RetroArch: linked, so later saves go back to it */
   fresh();
   put("retroarch/savefiles/Game.srm", 0x77, 131072, 100);
   put("roms/Game.sav", 0x10, 131072, 0);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 1);
   assert(save_sync_import_apply(save, rsm, note, sizeof(note)) == 1);
   save_sync_game_start(save, note, sizeof(note));
   assert(is("roms/Game.sav", 0x77, 131072));
   put("roms/Game.sav", 0x78, 131072, 0);
   app_battery_written(save);
   assert(is("retroarch/savefiles/Game.srm", 0x78, 131072));
   /* and the only other save found now is the same one */
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 2);

   /* no verified backup: nothing is replaced, and the import does not come
    * back at some later start, over what has been played by then */
   fresh();
   put("import/Game.sav", 0x21, 32768, 0);
   put("roms/Game.sav", 0x22, 131072, 0);
   assert(STAGE() == 1);
   put("backups", 'x', 1, 0);                    /* a file where the folder goes */
   assert(APPLY() == -1 && note[0]);
   assert(is("roms/Game.sav", 0x22, 131072) && is("import/Game.sav", 0x21, 32768));
   assert(!remove(at("backups")));
   put("roms/Game.sav", 0x23, 131072, 0);
   assert(APPLY() == 0 && is("roms/Game.sav", 0x23, 131072));

   /* a second press takes it back */
   assert(STAGE() == 1 && STAGE() == 3 && APPLY() == 0);
   assert(is("roms/Game.sav", 0x23, 131072) && is("import/Game.sav", 0x21, 32768));

   /* a file with nothing saved in it, junk, or one too long for the game is
    * not a save, however new it is */
   fresh();
   put("retroarch/savefiles/mGBA/Game.srm", 0xFF, 131072, 0);
   put("retroarch/savefiles/gpSP/Game.srm", 0x00, 32768, 0);
   put("EMU4VITAPLUS/gpSP/savefiles/Game/Game.srm", 'j', 20, 0);
   put("EMU4VITAPLUS/mGBA/savefiles/Game/Game.srm", 'j', 220000, 0);
   assert(FIND() == 0);
   put("retroarch/savefiles/Game.srm", 0x24, 32768, 5000);
   assert(FIND() == 1 && from == SS_FROM_RETROARCH && !strcmp(out, at("retroarch/savefiles/Game.srm")));

   /* what is in import/ already: nothing older is dug up instead; and only a
    * file there is announced */
   put("roms/Game.sav", 0x25, 131072, 0);
   assert(!save_sync_import_waiting(save, rom, SS_KIND_GBA));
   put("import/Game.sav", 0x25, 131072, 0);
   assert(FIND() == 2 && !save_sync_import_waiting(save, rom, SS_KIND_GBA));
   put("import/Game.sav", 0x26, 131072, 0);
   assert(FIND() == 1 && save_sync_import_waiting(save, rom, SS_KIND_GBA));

   /* the clock trailer the save came with is still in our image: the same save,
    * not another one */
   fresh();
   put("roms/Game.sav", 0xFF, 131072, 0);
   poke("roms/Game.sav", 0, 0x27, 32768 + 16);
   put("retroarch/savefiles/Game.srm", 0x27, 32768 + 16, 100);
   assert(FIND() == 2);

   /* our own earlier save, as we wrote it for RetroArch, is not another one */
   fresh();
   put("retroarch/savefiles/Game.srm", 0x28, 131072, 100);
   put("roms/Game.sav", 0x29, 131072, 0);
   assert(STAGE() == 1 && APPLY() == 1);                    /* linked */
   save_sync_game_start(save, note, sizeof(note));
   put("roms/Game.sav", 0x2A, 131072, 0);
   app_battery_written(save);
   assert(is("retroarch/savefiles/Game.srm", 0x2A, 131072));
   save_sync_set_enabled(0);
   put("roms/Game.sav", 0x2B, 131072, 0);
   app_battery_written(save);
   assert(FIND() == 2);
   /* one RetroArch wrote since is; it plays on before our next start: that
    * save is not the one that was staged, and it is not lost when the sync is
    * on again */
   put("retroarch/savefiles/Game.srm", 0x2C, 131072, 0);
   assert(STAGE() == 1);
   put("retroarch/savefiles/Game.srm", 0x2D, 131072, 0);
   assert(APPLY() == 1 && is("roms/Game.sav", 0x2C, 131072));
   save_sync_set_enabled(1);
   save_sync_game_start(save, note, sizeof(note));
   {
      char cmd[600];
      snprintf(cmd, sizeof(cmd), "grep -rlaq -e '%c%c%c' '%s'", 0x2D, 0x2D, 0x2D, root);
      assert(system(cmd) == 0);
   }

   /* a first import from import/ or Emu4Vita++ says nothing about which is
    * newer, it or RetroArch's: RetroArch's file is not written over */
   fresh();
   put("retroarch/savefiles/Game.srm", 0x2E, 131072, 1000);
   put("roms/Game.sav", 0x2F, 131072, 0);         /* (main_vita.c just copied it) */
   save_sync_imported(save);
   save_sync_game_start(save, note, sizeof(note));
   assert(save_sync_heal_game(save, rom, SS_KIND_GBA, note, sizeof(note)) == 3);
   assert(is("retroarch/savefiles/Game.srm", 0x2E, 131072) && is("roms/Game.sav", 0x2F, 131072));

   /* Game Boy: Game.sav is a .gba game's when one has the name */
   fresh();
   snprintf(rom, sizeof(rom), "%s/roms/Game.gb", root);
   snprintf(save, sizeof(save), "%s/roms/Game.gb.sav", root);
   put("roms/Game.sav", 0x31, 32768, 0);
   assert(save_sync_import_find(save, rom, SS_KIND_GB, out, sizeof(out), &from) == 1);
   put("roms/Game.gba", 0, 16, 0);
   assert(save_sync_import_find(save, rom, SS_KIND_GB, out, sizeof(out), &from) == 0);
   assert(!remove(at("roms/Game.gba")));
   /* a GBA game's save of the same name does not fit an 8 KB cartridge: the
    * core would refuse the file, and the game could not save at all */
   fresh();
   put("roms/Game.gb", 0, 32768, 0);
   poke("roms/Game.gb", 0x149, 2, 1);
   put("import/Game.sav", 0x33, 131072, 0);
   assert(save_sync_import_find(save, rom, SS_KIND_GB, out, sizeof(out), &from) == 0);
   put("import/Game.sav", 0x33, 8192 + 48, 0);
   assert(save_sync_import_find(save, rom, SS_KIND_GB, out, sizeof(out), &from) == 1);

   /* only ENOENT means "no file": a record (or an ini) that is there but
    * will not open is not rewritten from nothing */
   fresh();
   assert(!symlink("saves-sync.txt", at("saves-sync.txt")));   /* ELOOP */
   put("roms/Game.sav", 0x41, 131072, 0);
   snprintf(save, sizeof(save), "%s/roms/Game.sav", root);
   save_sync_game_start(save, note, sizeof(note));
   {
      struct stat s;
      assert(!lstat(at("saves-sync.txt"), &s) && S_ISLNK(s.st_mode));
   }
   {
      static fe_ini_doc d;
      assert(!symlink("x.ini", at("x.ini")));
      assert(fe_ini_doc_load(&d, at("x.ini")) == -1);
      assert(fe_ini_doc_load(&d, at("none.ini")) == 0);
      assert(fe_ini_set(at("x.ini"), "a", "1") == -1);
      assert(fe_ini_set(at("none.ini"), "a", "1") == 0);
   }

   { char cmd[600]; snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root); assert(system(cmd) == 0); }
   puts("save import: ok");
   return 0;
}
