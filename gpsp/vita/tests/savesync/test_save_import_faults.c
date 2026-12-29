/* save_sync.c, Import save: the power cut before every card operation, the card
 * silent or full from every operation on, with the Vita's rename() (what has
 * the new name is deleted FIRST, whether or not the old name exists).  After
 * each: the player's save, the imported one and RetroArch's are all still
 * somewhere under the data folder, and what is played afterwards is never
 * replaced.
 *   gcc -Wall -Wextra -Werror -I vita -I frontend-common \
 *       vita/tests/savesync/test_save_import_faults.c frontend-common/fe_util.c \
 *       -o /tmp/test_save_import_faults */
#undef NDEBUG
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* test paths are short */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include "fe_util.h"
#include "fe_evt.h"
#include "save_sync.h"

enum { NONE, CUT, SILENT, ONCE, FULL };
static int mode, at_op, op;            /* the fault, and from which operation */

static int bad(int writes)             /* 1 = this operation fails */
{
   op++;
   if (mode == NONE || op < at_op)
      return 0;
   if (mode == CUT)
      _exit(9);                        /* nothing buffered reaches the card */
   if (mode == ONCE && op > at_op)
      return 0;
   if (mode == FULL && !writes)
      return 0;
   errno = mode == FULL ? ENOSPC : EIO;
   return 1;
}
static FILE *v_fopen(const char *p, const char *m) { return bad(m[0] == 'w') ? NULL : fopen(p, m); }
static size_t v_fwrite(const void *b, size_t s, size_t n, FILE *f) { return bad(1) ? 0 : fwrite(b, s, n, f); }
static int v_fclose(FILE *f) { int r = bad(0); return fclose(f) | (r ? EOF : 0); }
static int v_stat(const char *p, struct stat *s) { return bad(0) ? -1 : stat(p, s); }
static int v_remove(const char *p) { return bad(0) ? -1 : remove(p); }
static int v_mkdir(const char *p, mode_t m) { return bad(1) ? -1 : mkdir(p, m); }
static int v_rename(const char *a, const char *b)
{
   if (!bad(0) && strcmp(a, b))
      (void)remove(b);
   return bad(0) ? -1 : rename(a, b);
}
#define fopen v_fopen
#define fwrite v_fwrite
#define fclose v_fclose
#define stat(p, s) v_stat(p, s)
#define remove v_remove
#define mkdir v_mkdir
#define rename v_rename
#include "../../save_sync.c"
#undef fopen
#undef fwrite
#undef fclose
#undef stat
#undef remove
#undef mkdir
#undef rename

void fe_evt(const char *f, ...) { (void)f; }

#define SIZE 8192                      /* few operations: every one is a case */

static char root[200], save[300], rom[300], rsm[300], ra[300], imp[300];

static void put(const char *p, int byte, size_t n, long age)
{
   static unsigned char b[SIZE];
   struct utimbuf t;
   FILE *f = fopen(p, "wb");
   memset(b, byte, n);
   assert(f && fwrite(b, 1, n, f) == n && !fclose(f));
   t.actime = t.modtime = time(NULL) - age;
   assert(!utime(p, &t));
}

static int is(const char *p, int byte)     /* a file of only this byte */
{
   FILE *f = fopen(p, "rb");
   int c, n = 0;
   if (!f)
      return 0;
   while ((c = fgetc(f)) == byte)
      n++;
   fclose(f);
   return c == EOF && n;
}

static int somewhere(const char *dir, int byte)
{
   DIR *d = opendir(dir);
   struct dirent *e;
   int found = 0;
   while (d && !found && (e = readdir(d)))
   {
      char p[800];
      struct stat st;
      if (e->d_name[0] == '.')
         continue;
      snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
      if (!stat(p, &st))
         found = S_ISDIR(st.st_mode) ? somewhere(p, byte) : is(p, byte);
   }
   if (d)
      closedir(d);
   return found;
}

/* A game's start as main_vita.c game_boot does it, then the core's own load
 * (fe_host.c save_recover_bak). */
static int start(void)
{
   char note[200], b[400];
   int rc;
   save_sync_init(root);
   save_sync_set_enabled(1);
   rc = save_sync_import_apply(save, rsm, note, sizeof(note));
   save_sync_game_start(save, note, sizeof(note));
   save_sync_set_game(save, rom, SS_KIND_GBA);
   save_sync_heal_game(save, rom, SS_KIND_GBA, note, sizeof(note));
   snprintf(b, sizeof(b), "%s.old", save);
   if (access(save, F_OK) && !access(b, F_OK))
      assert(!rename(b, save));
   return rc;
}

/* cases: where the import comes from, and what is beside the save */
enum { FROM_IMPORT, FROM_RA, FROM_RA_PLAYED, SAVE_IS_OLD, NO_SAVE, UNLINKED, CASES };
enum { OURS = 0x11, OTHER = 0x22, RAS = 0x33, CONT = 0x44, LATER = 0x55, RA2 = 0x66 };

static void prepare(int k)
{
   char cmd[1200], b[400], note[200];
   snprintf(cmd, sizeof(cmd), "rm -rf '%s'; mkdir -p '%s/roms' '%s/import' '%s/states' "
            "'%s/retroarch/savefiles'", root, root, root, root, root);
   assert(!system(cmd));
   mode = NONE;
   save_sync_init(root);
   save_sync_set_enabled(1);
   if (k != NO_SAVE)
      put(save, OURS, SIZE, 50);
   if (k == FROM_IMPORT || k == SAVE_IS_OLD)
   {
      put(ra, OURS, SIZE, 60);       /* linked, in step */
      save_sync_game_start(save, note, sizeof(note));
      save_sync_heal_game(save, rom, SS_KIND_GBA, note, sizeof(note));
   }
   else if (k == UNLINKED)
      put(ra, RAS, SIZE, 60);        /* RetroArch's own progress */
   if (k == FROM_RA || k == FROM_RA_PLAYED)
      put(ra, OTHER, SIZE, 100);
   else
      put(imp, OTHER, 2048, 100);
   put(rsm, CONT, 1000, 0);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 1);
   if (k == FROM_RA_PLAYED)
      put(ra, RA2, SIZE, -5);        /* played in RetroArch before the restart */
   if (k == SAVE_IS_OLD)               /* the last write was cut between its renames */
   {
      snprintf(b, sizeof(b), "%s.old", save);
      assert(!rename(save, b));
   }
}

static void all_there(int k)
{
   if (k != NO_SAVE)
      assert(somewhere(root, OURS));
   if (k != FROM_RA_PLAYED || is(save, OTHER))     /* (else RetroArch replaced it itself) */
      assert(somewhere(root, OTHER));
   assert(somewhere(root, CONT));
   if (k == UNLINKED)
      assert(somewhere(root, RAS));
   if (k == FROM_RA_PLAYED)
      assert(somewhere(root, RA2));
}

/* What the player does next: a new Continue point and a new save. */
static void play(void)
{
   put(rsm, LATER, 1000, 0);
   put(save, LATER, SIZE, -10);
   app_battery_written(save);
}

/* One start with the fault; the ones after it are whole.  0 = the fault came
 * after the last operation. */
static int one(int k, int m, int n)
{
   int st, i, end;
   pid_t p;
   prepare(k);
   fflush(NULL);
   p = fork();
   assert(p >= 0);
   if (!p)
   {
      mode = m;
      at_op = n;
      op = 0;
      start();
      end = op < n;
      mode = NONE;                     /* the card answers again */
      all_there(k);
      play();
      _exit(end ? 0 : 1);
   }
   assert(waitpid(p, &st, 0) == p && WIFEXITED(st));
   end = WEXITSTATUS(st) == 0;
   if (m == CUT && !end)
   {
      /* the next start finishes it: the import is in, Continue is aside */
      all_there(k);
      start();
      all_there(k);
      assert(is(save, OTHER) && access(rsm, F_OK));
      if (k == UNLINKED)               /* its own progress: not written over */
         assert(is(ra, RAS));
      play();
   }
   /* what was played is there at every start from now on */
   for (i = 0; i < 3; i++)
   {
      start();
      assert(is(save, LATER) && is(rsm, LATER));
   }
   return !end;
}

/* The save must be whole while "Import save" itself is cut or fails. */
static int staging(int m, int n)
{
   int st, end;
   pid_t p;
   char note[200];
   prepare(FROM_IMPORT);
   assert(save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note)) == 3);   /* undone */
   assert(start() == 0 && is(save, OURS) && is(rsm, CONT));
   fflush(NULL);
   p = fork();
   assert(p >= 0);
   if (!p)
   {
      mode = m;
      at_op = n;
      op = 0;
      save_sync_import_stage(save, rom, SS_KIND_GBA, note, sizeof(note));
      _exit(op >= n ? 1 : 0);
   }
   assert(waitpid(p, &st, 0) == p && WIFEXITED(st));
   end = WEXITSTATUS(st) == 0;
   assert(is(save, OURS) && is(imp, OTHER) && is(rsm, CONT));
   start();
   assert(is(save, OURS) || (is(save, OTHER) && access(rsm, F_OK)));
   all_there(FROM_IMPORT);
   return !end;
}

int main(void)
{
   static const int faults[] = { CUT, SILENT, ONCE, FULL };
   int k, n, total = 0;
   unsigned f;
   snprintf(root, sizeof(root), "/tmp/save_import_faults_%d", (int)getpid());
   snprintf(save, sizeof(save), "%s/roms/Pok\xC3\xA9mon.sav", root);
   snprintf(rom, sizeof(rom), "%s/roms/Pok\xC3\xA9mon.gba", root);
   snprintf(imp, sizeof(imp), "%s/import/Pok\xC3\xA9mon.sav", root);
   snprintf(ra, sizeof(ra), "%s/retroarch/savefiles/Pok\xC3\xA9mon.srm", root);
   snprintf(rsm, sizeof(rsm), "%s/states/Pok\xC3\xA9mon.rsm", root);
   for (f = 0; f < 4; f++)
   {
      for (k = 0; k < CASES; k++)
      {
         for (n = 1; one(k, faults[f], n); n++)
            total++;
         assert(n > 20);
      }
      for (n = 1; staging(faults[f], n); n++)
         total++;
   }
   { char cmd[600]; snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root); assert(system(cmd) == 0); }
   printf("save import, %d faults: ok\n", total);
   return 0;
}
