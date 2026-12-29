/* save_sync.c -- save_sync.h. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#endif

#include "save_sync.h"
#include "fe_evt.h"
#include "fe_util.h"

#define SS_PATH 512
#define SS_LINE (SS_PATH * 2 + 128)
#define SS_CHUNK 4096

static char g_root[SS_PATH];
static char g_ra[SS_PATH + 32];
static char g_rec_path[SS_PATH + 24];
static char g_racfg[SS_PATH + 48];  /* RetroArch's retroarch.cfg */
static int  g_on = 1;

static char g_ctx_rom[SS_PATH], g_ctx_save[SS_PATH];
static int  g_ctx_kind = -1;
static char g_late_note[160];

#ifdef __vita__
static SceKernelLwMutexWork g_ss_mx __attribute__((aligned(8)));
static int g_ss_mx_gate;

static int ss_lock_init(void)
{
   int s = __atomic_load_n(&g_ss_mx_gate, __ATOMIC_ACQUIRE), zero = 0;
   if (s == 2)
      return 1;
   if (s == 3)
      return 0;
   if (s == 0 && __atomic_compare_exchange_n(&g_ss_mx_gate, &zero, 1, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
   {
#ifdef SCE_KERNEL_LW_MUTEX_ATTR_TH_PRIO
      int rc = sceKernelCreateLwMutex(&g_ss_mx, "save_sync",
                                      SCE_KERNEL_LW_MUTEX_ATTR_TH_PRIO, 0, NULL);
#else
      int rc = sceKernelCreateLwMutex(&g_ss_mx, "save_sync", 0, 0, NULL);
#endif
      __atomic_store_n(&g_ss_mx_gate, rc >= 0 ? 2 : 3, __ATOMIC_RELEASE);
      return rc >= 0;
   }
   while (__atomic_load_n(&g_ss_mx_gate, __ATOMIC_ACQUIRE) == 1)
      sceKernelDelayThread(100);
   return __atomic_load_n(&g_ss_mx_gate, __ATOMIC_ACQUIRE) == 2;
}

static void ss_lock(void)
{
   if (ss_lock_init())
      (void)sceKernelLockLwMutex(&g_ss_mx, 1, NULL);
}

static void ss_unlock(void)
{
   if (__atomic_load_n(&g_ss_mx_gate, __ATOMIC_ACQUIRE) == 2)
      (void)sceKernelUnlockLwMutex(&g_ss_mx, 1);
}
#elif defined(__unix__) || defined(__APPLE__)
static pthread_mutex_t g_ss_mx = PTHREAD_MUTEX_INITIALIZER;
static void ss_lock(void)   { (void)pthread_mutex_lock(&g_ss_mx); }
static void ss_unlock(void) { (void)pthread_mutex_unlock(&g_ss_mx); }
#else
static void ss_lock(void)   { }
static void ss_unlock(void) { }
#endif

static int is_dir(const char *p);
static int is_blank(const char *p);
static int holds_save(const char *src, const char *save);
static void export_recover(const char *t);

/* Nothing has this name -- and the card said so.  A card that does not answer
 * is not "no file": rename() on the Vita deletes what it lands on first. */
static int absent(const char *p)
{
   struct stat st;
   return stat(p, &st) != 0 && (errno == ENOENT || errno == ENOTDIR);
}

typedef struct
{
   char     save[SS_PATH];
   char     src[SS_PATH];        /* "" = none */
   long     src_size;
   long     src_mtime;
   uint32_t src_crc;
   uint32_t our_crc;
   uint32_t sync_crc;           /* our_crc when the source last got it */
   int      src_ours;           /* 1 = the source's bytes were written by us
                                 * (so they are a copy of an earlier save of
                                 * ours); 0 = they came from RetroArch and must
                                 * be backed up before they are overwritten */
   int      flags;              /* SSF_*: what the 1.4 export has settled */
} ss_rec;

/* record flags (the 9th field; 1.3 ignores what follows its 8th) */
#define SSF_HEALED   1           /* the plain copy for other emulators is dealt
                                  * with: made, linked, or kept apart on purpose */
#define SSF_CONFLICT 2           /* ...kept apart: the other file differs */
#define SSF_IMPORTED 4           /* taken from another place than RetroArch's
                                  * file: the copy's date says nothing */

void save_sync_init(const char *app_root)
{
   ss_lock();
   snprintf(g_root, sizeof(g_root), "%s", app_root ? app_root : "");
   snprintf(g_rec_path, sizeof(g_rec_path), "%s/saves-sync.txt", g_root);
#ifdef __vita__
   if (!is_dir("ux0:data/retroarch") && is_dir("uma0:data/retroarch"))
   {
      snprintf(g_ra, sizeof(g_ra), "uma0:data/retroarch/savefiles");
      snprintf(g_racfg, sizeof(g_racfg), "uma0:data/retroarch/retroarch.cfg");
   }
   else
   {
      snprintf(g_ra, sizeof(g_ra), "ux0:data/retroarch/savefiles");
      snprintf(g_racfg, sizeof(g_racfg), "ux0:data/retroarch/retroarch.cfg");
   }
#else
   snprintf(g_ra, sizeof(g_ra), "%s/retroarch/savefiles", g_root);
   snprintf(g_racfg, sizeof(g_racfg), "%s/retroarch/retroarch.cfg", g_root);
#endif
   /* a record update cut between its two renames: put the old one back */
   {
      char old[SS_PATH + 32];
      struct stat st;
      snprintf(old, sizeof(old), "%s.old", g_rec_path);
      if (absent(g_rec_path) && stat(old, &st) == 0)
         (void)rename(old, g_rec_path);
   }
   g_ctx_kind = -1;
   g_ctx_rom[0] = g_ctx_save[0] = g_late_note[0] = 0;
   ss_unlock();
}

void save_sync_set_enabled(int on)
{
   ss_lock();
   g_on = on ? 1 : 0;
   ss_unlock();
}

int save_sync_enabled(void)
{
   int on;
   ss_lock();
   on = g_on;
   ss_unlock();
   return on;
}

const char *save_sync_ra_dir(void) { return g_ra; }

static const char *(*g_tr)(const char *key);

void save_sync_set_translator(const char *(*tr_fn)(const char *key)) { g_tr = tr_fn; }

/* 1 = on the battery writer's thread, where the catalogue (which a language
 * change frees) is not to be read: the sentence is made in save_sync_take_note */
static int g_writer;

/* the player's language, else the English given here */
static const char *tx(const char *key, const char *en) __attribute__((format_arg(2)));
static const char *tx(const char *key, const char *en)
{
   const char *t = g_tr && !g_writer ? g_tr(key) : NULL;
   return t && t[0] && strcmp(t, key) ? t : en;
}

/* A sentence cut at the end of its buffer never ends in part of a letter
 * (a path or a name in it may be long). */
static void note_whole(char *note, size_t cap)
{
   size_t n = note && cap ? strlen(note) : 0;
   if (n + 1 < cap || !n)
      return;
   while (n && ((unsigned char)note[n - 1] & 0xC0) == 0x80)
      n--;
   if (n && (unsigned char)note[n - 1] >= 0xC0)
      n--;
   note[n] = 0;
}

/* ---- small file helpers ---- */
static int stat_file(const char *p, long *size, long *mtime)
{
   struct stat st;
   if (stat(p, &st) != 0 || !S_ISREG(st.st_mode))
      return -1;
   if (size)
      *size = (long)st.st_size;
   if (mtime)
      *mtime = (long)st.st_mtime;
   return 0;
}

static int crc_file(const char *p, uint32_t *crc, long *size)
{
   unsigned char b[SS_CHUNK];
   FILE *f = fopen(p, "rb");
   size_t n;
   long total = 0;
   uint32_t c = 0;
   if (!f)
      return -1;
   while ((n = fread(b, 1, sizeof(b), f)) > 0)
   {
      c = fe_crc32(c, b, n);
      total += (long)n;
   }
   if (ferror(f))
   {
      fclose(f);
      return -1;
   }
   fclose(f);
   *crc = c;
   if (size)
      *size = total;
   return 0;
}

/* tmp -> dest, keeping the old dest as dest.old until the new one is in */
static int promote(const char *tmp, const char *dest)
{
   char old[SS_PATH * 2 + 16];
   struct stat st;
   int had = stat(dest, &st) == 0;
   if (!had && errno != ENOENT)
      return -1;                       /* the card did not answer */
   if (snprintf(old, sizeof(old), "%s.old", dest) >= (int)sizeof(old))
      return -1;
   if (had)
   {
      remove(old);
      if (rename(dest, old) != 0 || stat(dest, &st) == 0)
         return -1;
   }
   (void)rename(tmp, dest);
   if (stat(dest, &st) != 0)
   {
      if (had)
         (void)rename(old, dest);
      return -1;
   }
   if (had)
      remove(old);
   return 0;
}

static void ensure_dir(const char *dir)
{
   mkdir(dir, 0777);
}

/* Why the last backup_file() failed, as text for the player and the log. */
static char g_berr[96];

static void err_errno(void)
{
   snprintf(g_berr, sizeof(g_berr), "%s", errno ? strerror(errno) : "write incomplete");
}

static void err_text(const char *t)
{
   snprintf(g_berr, sizeof(g_berr), "%s", t);
}

/* Is `p` a whole file of `size` bytes with this CRC? */
static int file_is(const char *p, uint32_t crc, long size)
{
   uint32_t c;
   long s;
   return crc_file(p, &c, &s) == 0 && c == crc && s == size;
}

static int backup_do(const char *from, const uint32_t *expect, long *size_out)
{
   char dir[SS_PATH + 16], dest[SS_PATH * 2], tmp[SS_PATH * 2 + 8];
   const char *bn = strrchr(from, '/');
   uint32_t crc, c = 0;
   long size, copied = 0;
   FILE *in, *out;
   unsigned char b[SS_CHUNK];
   size_t n;
   int ok = 1;

   bn = bn ? bn + 1 : from;
   errno = 0;
   if (crc_file(from, &crc, &size) != 0)
   {
      err_errno();
      return -1;
   }
   *size_out = size;
   if (expect && crc != *expect)
   {
      err_text("the file changed while it was being synced");
      return -1;
   }
   if (size <= 0)
      return 0;                        /* nothing in it to lose */
   snprintf(dir, sizeof(dir), "%s/backups", g_root);
   ensure_dir(dir);
   if (snprintf(dest, sizeof(dest), "%s/%s.%08x.bak", dir, bn,
                (unsigned)crc) >= (int)sizeof(dest) ||
       snprintf(tmp, sizeof(tmp), "%s.tmp", dest) >= (int)sizeof(tmp))
   {
      err_text("backup path too long");
      return -1;
   }
   if (file_is(dest, crc, size))
      return 0;                        /* already there, and whole */
   errno = 0;
   in = fopen(from, "rb");
   if (!in)
   {
      err_errno();
      return -1;
   }
   out = fopen(tmp, "wb");
   if (!out)
   {
      err_errno();
      fclose(in);
      return -1;
   }
   while ((n = fread(b, 1, sizeof(b), in)) > 0)
   {
      if (fwrite(b, 1, n, out) != n)
      {
         err_errno();
         ok = 0;
         break;
      }
      c = fe_crc32(c, b, n);
      copied += (long)n;
   }
   if (ok && ferror(in))
   {
      err_errno();
      ok = 0;
   }
   fclose(in);
   if (fclose(out) != 0 && ok)
   {
      err_errno();
      ok = 0;
   }
   if (ok && (copied != size || c != crc))
   {
      err_text("the file changed while it was being copied");
      ok = 0;
   }
   if (ok && !file_is(tmp, crc, size))
   {
      err_text("the backup did not read back whole");
      ok = 0;
   }
   if (ok && promote(tmp, dest) != 0)
   {
      err_errno();
      ok = 0;
   }
   if (ok && !file_is(dest, crc, size))
   {
      err_text("the backup did not read back whole");
      ok = 0;
   }
   if (!ok)
      remove(tmp);
   return ok ? 0 : -1;
}

/* Copy `from` into backups/ once (named by its CRC) and check the copy by
 * reading it back (size and CRC).  0 = a whole copy is there, -1 = not (the
 * reason is in g_berr).  A backup is what lets a save be overwritten: every
 * caller leaves both files alone when this fails.  `expect`, if given, is the
 * CRC the caller has decided on; a file that no longer has it is refused. */
static int backup_file(const char *from, const char *why, const uint32_t *expect)
{
   long size = 0;
   int rc = backup_do(from, expect, &size);
   if (rc != 0)
      fe_evt("save_backup FAILED file=\"%s\" size=%ld why=%s err=\"%s\"",
             from, size, why, g_berr);
   else
      fe_evt("save_backup kept file=\"%s\" size=%ld why=%s", from, size, why);
   return rc;
}

/* "<what> - nothing was overwritten (<errno text>)" into the player's note. */
static void note_fail(char *note, size_t cap, const char *what)
{
   if (note && cap && !note[0])
      snprintf(note, cap, tx("app.sync_nothing_overwritten",
         "%s - nothing was overwritten (%s)"), what, g_berr);
}

/* ---- the record file ---- */
static int rec_parse(char *line, ss_rec *r)
{
   char *f[7];
   int i;
   char *p = line;
   for (i = 0; i < 7; i++)
   {
      f[i] = p;
      if (i < 6)
      {
         p = strchr(p, '\t');
         if (!p)
            return -1;
         *p++ = 0;
      }
   }
   p = f[6] + strlen(f[6]);
   while (p > f[6] && (p[-1] == '\n' || p[-1] == '\r'))
      *--p = 0;
   r->src_ours = 0;                    /* absent in older records */
   r->flags = 0;
   p = strchr(f[6], '\t');
   if (p)
   {
      char *q;
      *p++ = 0;
      r->src_ours = atoi(p) ? 1 : 0;
      q = strchr(p, '\t');
      if (q)
         r->flags = atoi(q + 1);
   }
   if (strlen(f[0]) >= SS_PATH || strlen(f[1]) >= SS_PATH)
      return -1;
   snprintf(r->save, sizeof(r->save), "%s", f[0]);
   snprintf(r->src, sizeof(r->src), "%s", strcmp(f[1], "-") ? f[1] : "");
   r->src_size = atol(f[2]);
   r->src_mtime = atol(f[3]);
   r->src_crc = (uint32_t)strtoul(f[4], NULL, 16);
   r->our_crc = (uint32_t)strtoul(f[5], NULL, 16);
   r->sync_crc = (uint32_t)strtoul(f[6], NULL, 16);
   return 0;
}

static int rec_get(const char *save, ss_rec *r)
{
   FILE *f = fopen(g_rec_path, "rb");
   char line[SS_LINE];
   int found = 0;
   if (!f)
      return 0;
   while (fgets(line, sizeof(line), f))
   {
      ss_rec t;
      if (rec_parse(line, &t) == 0 && !strcmp(t.save, save))
      {
         *r = t;
         found = 1;
         break;
      }
   }
   fclose(f);
   return found;
}

/* Replace (or add) the record for r->save: copy the file line by line. */
static int rec_put(const ss_rec *r)
{
   char line[SS_LINE], copy[SS_LINE];
   char tmp[SS_PATH + 32];
   FILE *in = fopen(g_rec_path, "rb"), *out;
   int ok = 1;

   /* only ENOENT means there is no record: rewriting one that would not
    * open would lose every other game's line */
   if (!in && errno != ENOENT)
      return -1;
   snprintf(tmp, sizeof(tmp), "%s.tmp", g_rec_path);
   out = fopen(tmp, "wb");
   if (!out)
   {
      if (in)
         fclose(in);
      return -1;
   }
   while (in && fgets(line, sizeof(line), in))
   {
      ss_rec t;
      snprintf(copy, sizeof(copy), "%s", line);
      if (rec_parse(copy, &t) == 0 && !strcmp(t.save, r->save))
         continue;
      if (fputs(line, out) < 0)
         ok = 0;
   }
   if (in)
      fclose(in);
   if (fprintf(out, "%s\t%s\t%ld\t%ld\t%08x\t%08x\t%08x\t%d\t%d\n", r->save,
               r->src[0] ? r->src : "-", r->src_size, r->src_mtime,
               (unsigned)r->src_crc, (unsigned)r->our_crc,
               (unsigned)r->sync_crc, r->src_ours ? 1 : 0, r->flags) < 0)
      ok = 0;
   if (fclose(out) != 0)
      ok = 0;
   if (ok)
      ok = promote(tmp, g_rec_path) == 0;
   if (!ok)
      remove(tmp);
   return ok ? 0 : -1;
}

/* ---- copying a source over the save, and the save over the source ---- */

/* from -> to (whole file, as it is), through to.import.  `crc` is what
 * `from` held when the caller chose it; a copy that is not that is dropped
 * and `to` stays as it was. */
static int copy_over(const char *from, const char *to, uint32_t crc)
{
   char tmp[SS_PATH * 2 + 16];
   unsigned char b[SS_CHUNK];
   FILE *in, *out;
   size_t n;
   int ok = 1;
   if (snprintf(tmp, sizeof(tmp), "%s.import", to) >= (int)sizeof(tmp))
   {
      err_text("destination path too long");
      return -1;
   }
   in = fopen(from, "rb");
   errno = in ? 0 : errno;
   out = in ? fopen(tmp, "wb") : NULL;
   if (!in || !out)
      ok = 0;
   while (ok && (n = fread(b, 1, sizeof(b), in)) > 0)
      if (fwrite(b, 1, n, out) != n)
         ok = 0;
   if (ok && ferror(in))
      ok = 0;
   if (!ok)
      err_errno();
   if (in)
      fclose(in);
   if (out && fclose(out) != 0 && ok)
   {
      err_errno();
      ok = 0;
   }
   if (ok)
   {
      uint32_t c;
      ok = crc_file(tmp, &c, NULL) == 0 && c == crc;
      if (!ok)
         err_text("the copy did not read back whole");
   }
   if (ok && promote(tmp, to) != 0)
   {
      err_errno();
      ok = 0;
   }
   if (!ok)
      remove(tmp);
   return ok ? 0 : -1;
}

/* The core length of a battery file of `size` bytes: the standard sizes a
 * trailer may follow (RetroArch/mGBA: 131072 + 16 and so on). */
static long core_len(long size)
{
   static const long base[] = { 131072, 65536, 32768, 16384, 8192, 2048, 512 };
   unsigned i;
   for (i = 0; i < sizeof(base) / sizeof(base[0]); i++)
      if (size >= base[i] && size - base[i] <= 64)
         return base[i];
   return size;
}

/* Does the save hold data (not 0xFF) in [from, to)? */
static int has_data_between(const char *save, long from, long to)
{
   unsigned char b[SS_CHUNK];
   FILE *f;
   long pos = from;
   if (to <= from)
      return 0;
   f = fopen(save, "rb");
   if (!f)
      return 1;                        /* cannot tell: assume yes */
   if (fseek(f, from, SEEK_SET) != 0)
   {
      fclose(f);
      return 1;
   }
   while (pos < to)
   {
      size_t want = (size_t)(to - pos > (long)sizeof(b) ? (long)sizeof(b) : to - pos);
      size_t n = fread(b, 1, want, f), i;
      if (!n)
         break;
      for (i = 0; i < n; i++)
         if (b[i] != 0xFF)
         {
            fclose(f);
            return 1;
         }
      pos += (long)n;
   }
   fclose(f);
   return 0;
}

/* Write the save back to its source in the source's size: the save's bytes
 * as far as both reach, the source's own bytes for what the save lacks.
 * Updates r on success. */
static int sync_out(ss_rec *r, long ours_len)
{
   char tmp[SS_PATH + 16];
   unsigned char b[SS_CHUNK];
   FILE *in, *old, *out;
   long cur_size, cur_mtime, i, limit, written = 0;
   uint32_t cur_crc, crc = 0;
   long clen;
   int ok = 1;

   if (stat_file(r->src, &cur_size, &cur_mtime) != 0)
      return -1;                       /* the source is gone: leave it so */
   if (crc_file(r->src, &cur_crc, &cur_size) != 0)
      return -1;
   if (cur_size != r->src_size || cur_crc != r->src_crc)
   {
      fe_evt("save_sync_out skipped: source changed since the last sync "
             "src=\"%s\"", r->src);
      return 1;
   }
   clen = core_len(cur_size);
   /* (our image holds the source's trailer bytes right after the save when
    * the save was taken from it: they are not save data) */
   if (ours_len >= 131072 && clen < 131072 &&
       has_data_between(r->save, cur_size, 131072))
   {
      fe_evt("save_sync_out skipped: the save is larger than the source "
             "(%ld) src=\"%s\"", cur_size, r->src);
      return 1;
   }
   /* RetroArch's own bytes are kept before the first time we write over
    * them.  Without a whole, verified copy the source is left as it is and
    * the write is tried again at the next start. */
   if (!r->src_ours &&
       backup_file(r->src, "RetroArch save about to be written over", &cur_crc) != 0)
   {
      fe_evt("save_sync_out DEFERRED: no backup of src=\"%s\"", r->src);
      return -2;
   }
   limit = ours_len < cur_size ? ours_len : cur_size;
   /* a smaller save inside our 128 KB image: what follows it there is not
    * the source's clock trailer, which stays its own */
   if (ours_len >= 131072 && clen < 131072 && limit > clen)
      limit = clen;
   snprintf(tmp, sizeof(tmp), "%s.import", r->src);
   in = fopen(r->save, "rb");
   old = fopen(r->src, "rb");
   out = (in && old) ? fopen(tmp, "wb") : NULL;
   if (!out)
      ok = 0;
   for (i = 0; ok && i < cur_size; )
   {
      long want = cur_size - i > (long)sizeof(b) ? (long)sizeof(b) : cur_size - i;
      size_t n;
      if (i < limit)
      {
         if (want > limit - i)
            want = limit - i;
         n = fread(b, 1, (size_t)want, in);
      }
      else
      {
         if (fseek(old, i, SEEK_SET) != 0)
            ok = 0;
         n = ok ? fread(b, 1, (size_t)want, old) : 0;
      }
      if (n != (size_t)want || fwrite(b, 1, n, out) != n)
         ok = 0;
      else
      {
         crc = fe_crc32(crc, b, n);
         i += (long)n;
         written += (long)n;
      }
   }
   if (in)
      fclose(in);
   if (old)
      fclose(old);
   if (out && fclose(out) != 0)
      ok = 0;
   if (ok)
      ok = promote(tmp, r->src) == 0;
   if (!ok)
   {
      remove(tmp);
      fe_evt("save_sync_out FAILED src=\"%s\"", r->src);
      return -1;
   }
   r->src_size = written;
   r->src_crc = crc;
   if (stat_file(r->src, NULL, &r->src_mtime) != 0)
      r->src_mtime = 0;
   r->sync_crc = r->our_crc;
   r->src_ours = 1;
   fe_evt("save_sync_out ok src=\"%s\" size=%ld crc=%08x", r->src, written,
          (unsigned)crc);
   return 0;
}

/* ---- the hooks ---- */

static void save_sync_link_locked(const char *save_path, const char *src_path)
{
   ss_rec r;
   memset(&r, 0, sizeof(r));
   snprintf(r.save, sizeof(r.save), "%s", save_path);
   snprintf(r.src, sizeof(r.src), "%s", src_path);
   if (crc_file(src_path, &r.src_crc, &r.src_size) != 0 ||
       stat_file(src_path, NULL, &r.src_mtime) != 0)
      return;
   r.our_crc = 0;                      /* "not known": backed up at the start */
   if (crc_file(save_path, &r.sync_crc, NULL) != 0)
      r.sync_crc = 0;
   if (rec_put(&r) == 0)
      fe_evt("save_sync_link save=\"%s\" src=\"%s\" size=%ld crc=%08x",
             save_path, src_path, r.src_size, (unsigned)r.src_crc);
}

void save_sync_link(const char *save_path, const char *src_path)
{
   ss_lock();
   save_sync_link_locked(save_path, src_path);
   ss_unlock();
}

static void save_sync_game_start_locked(const char *save_path, char *note, size_t cap)
{
   ss_rec r;
   long ours_size = 0, ours_mtime = 0;
   uint32_t ours_crc;
   int have, deferred = 0;

   if (note && cap)
      note[0] = 0;
   if (!save_path || !g_root[0] ||
       stat_file(save_path, &ours_size, &ours_mtime) != 0 || ours_size <= 0 ||
       crc_file(save_path, &ours_crc, NULL) != 0)
      return;
   have = rec_get(save_path, &r);
   if (!have)
   {
      memset(&r, 0, sizeof(r));
      snprintf(r.save, sizeof(r.save), "%s", save_path);
   }

   if (g_on && r.src[0])
   {
      long s_size, s_mtime;
      uint32_t s_crc;
      export_recover(r.src);           /* a write of it that was cut short */
      if (stat_file(r.src, &s_size, &s_mtime) == 0 &&
          crc_file(r.src, &s_crc, &s_size) == 0)
      {
         int src_changed = s_size != r.src_size || s_crc != r.src_crc;
         int ours_known = have && r.our_crc != 0;
         int ours_changed = ours_known && ours_crc != r.our_crc;
         if (src_changed && s_size > 0 && s_crc != ours_crc &&
             !holds_save(r.src, save_path))
         {
            /* Equal times: if only the source changed it is the newer one;
             * if both may have changed there is nothing to pick by. */
            int tie = s_mtime == ours_mtime;
            int both = ours_changed || !ours_known;
            int take = (s_mtime > ours_mtime || (tie && !both)) &&
                       !is_blank(r.src);     /* (nothing in it to take) */
            fe_evt("save_sync_conflict save=\"%s\" src=\"%s\" ours_changed=%d "
                   "src_mtime=%ld ours_mtime=%ld take=%s", save_path, r.src,
                   ours_changed, s_mtime, ours_mtime,
                   tie && both ? "neither" : take ? "source" : "ours");
            if (tie && both)
            {
               /* Keep both, overwrite nothing, and ask again at the next
                * start: the record is left as it was. */
               int a = backup_file(save_path, "both saves changed at the same time",
                                   &ours_crc);
               int c = backup_file(r.src, "both saves changed at the same time",
                                   &s_crc);
               deferred = 1;
               if (a == 0 && c == 0)
               {
                  if (note)
                     snprintf(note, cap, tx("app.sync_both",
                        "Both saves changed at the same time - "
                              "kept both, copies are in backups, nothing overwritten"));
               }
               else
                  note_fail(note, cap, tx("app.sync_both_failed",
                     "Both saves changed at the same time and "
                            "could not be backed up"));
            }
            else if (take)
            {
               if (backup_file(save_path, "replaced by a newer RetroArch save",
                               &ours_crc) != 0)
               {
                  deferred = 1;
                  note_fail(note, cap, tx("app.sync_ra_newer_not_used",
                     "A newer RetroArch save was not used: "
                            "yours could not be backed up"));
               }
               else if (copy_over(r.src, save_path, s_crc) == 0)
               {
                  r.src_size = s_size;
                  r.src_mtime = s_mtime;
                  r.src_crc = s_crc;
                  r.src_ours = 0;
                  r.our_crc = s_crc;
                  r.sync_crc = s_crc;
                  ours_crc = s_crc;
                  if (note)
                     snprintf(note, cap,
                              tx("app.sync_ra_newer",
                                 "Newer save from RetroArch used - kept in sync"));
               }
               else
               {
                  deferred = 1;
                  fe_evt("save_sync copy from source FAILED src=\"%s\"", r.src);
                  if (note)
                     snprintf(note, cap, tx("app.sync_copy_failed",
                        "RetroArch's newer save could not be "
                              "copied - nothing was overwritten (%s)"), g_berr);
               }
            }
            else
            {
               if (backup_file(r.src, "RetroArch save older than this one",
                               &s_crc) != 0)
               {
                  deferred = 1;      /* RetroArch's file is left alone */
                  note_fail(note, cap, tx("app.sync_ra_older_no_backup",
                     "RetroArch's older save could not be "
                            "backed up"));
               }
               else
               {
                  r.src_size = s_size;     /* the next save goes over it */
                  r.src_mtime = s_mtime;
                  r.src_crc = s_crc;
                  r.src_ours = 0;
                  r.sync_crc = 0;          /* bring RetroArch's file up to date */
                  if (note)
                     snprintf(note, cap,
                              tx("app.sync_ours_newer",
                                 "Your save here is newer - RetroArch's old one is in backups"));
               }
            }
         }
         else if (src_changed)
         {
            /* the source holds what we hold (our write reached it, a power
             * cut kept the record from saying so): just note it */
            r.src_size = s_size;
            r.src_mtime = s_mtime;
            r.src_crc = s_crc;
            r.src_ours = 0;
            if (s_size > 0)
               r.sync_crc = ours_crc;
         }
      }
   }

   if (!deferred && (!have || r.our_crc != ours_crc))
   {
      /* A file the app did not write: one copy before it is saved over.  If
       * the copy cannot be made, the record keeps "not known" so the next
       * start tries again.  RetroArch's file may be the only one with the
       * save that was here before: it is kept too before it is written over. */
      r.src_ours = 0;
      if (backup_file(save_path, have && r.our_crc ? "changed outside the app"
                                                  : "first time the app uses this save",
                      &ours_crc) == 0)
         r.our_crc = ours_crc;
      else
         note_fail(note, cap, tx("app.sync_ours_no_backup",
            "Your save could not be backed up"));
   }
   (void)rec_put(&r);
   /* RetroArch's file is behind this one (a save made with sync off, or a
    * write that never got back): bring it up to date now. */
   if (!deferred && g_on && r.src[0] && r.sync_crc != ours_crc)
   {
      long len = 0;
      if (stat_file(save_path, &len, NULL) == 0)
      {
         int rc = sync_out(&r, len);
         if (rc == 0)
            (void)rec_put(&r);
         else if (rc == -2)
            note_fail(note, cap, tx("app.sync_ra_no_backup",
               "RetroArch's save could not be backed up"));
      }
   }
}

void save_sync_game_start(const char *save_path, char *note, size_t cap)
{
   ss_lock();
   save_sync_game_start_locked(save_path, note, cap);
   note_whole(note, cap);
   ss_unlock();
}

/* ======================================================================
 * 1.4: a plain copy of every save for RetroArch and other emulators
 *
 * 1.0 - 1.2 never wrote one (their battery file is Game.sav / Game.gb.sav /
 * Game.gbc.sav beside the game, a name RetroArch does not read), and 1.3 only
 * wrote back to a RetroArch file the save had been TAKEN from.  A save with no
 * record of one (every save made in 1.0 - 1.2, a new game, a copy taken from
 * import/ or from beside the game) was never written anywhere RetroArch looks.
 * save_sync_heal_game() does that once per game, at its start (and after the
 * first save of a new game), by these rules:
 *
 *  - the file is the app's save byte for byte: it already is the layout the
 *    cores load (GBA: the 128 KB gpSP image; Game Boy: cartridge RAM and, for a
 *    clock cartridge, the 48 byte trailer of mGBA, SameBoy and VBA-M; SNES: raw
 *    SRAM) -- nothing is converted, so nothing can be converted wrongly;
 *  - an existing RetroArch file of that game (its savefiles folder, a core's
 *    folder in it, or beside the game) is never replaced unless it is older
 *    than ours and a verified copy of it is in backups/; when it is as new or
 *    newer and differs, both are kept and the record says so;
 *  - where a new file goes follows RetroArch's own configuration.
 * ====================================================================== */

typedef struct
{
   int  have;
   int  in_content;                    /* savefiles_in_content_dir */
   int  sort_core;                     /* sort_savefiles_enable */
   int  sort_content;                  /* sort_savefiles_by_content_enable */
   char dir[SS_PATH];                  /* savefile_directory, "" = none/default */
} ra_cfg;

static void cfg_val(const char *line, const char *key, char *out, size_t cap)
{
   size_t kl = strlen(key);
   const char *p = line;
   while (*p == ' ' || *p == '\t')
      p++;
   if (strncmp(p, key, kl))
      return;
   p += kl;
   while (*p == ' ' || *p == '\t')
      p++;
   if (*p != '=')
      return;
   p++;
   while (*p == ' ' || *p == '\t' || *p == '"')
      p++;
   snprintf(out, cap, "%s", p);
   {
      size_t n = strlen(out);
      while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                   out[n - 1] == '"' || out[n - 1] == ' '))
         out[--n] = 0;
   }
}

static void ra_cfg_read(ra_cfg *c)
{
   FILE *f = fopen(g_racfg, "rb");
   char line[SS_PATH + 64], v[SS_PATH];
   memset(c, 0, sizeof(*c));
   if (!f)
      return;
   c->have = 1;
   while (fgets(line, sizeof(line), f))
   {
      v[0] = 0;
      cfg_val(line, "savefiles_in_content_dir", v, sizeof(v));
      if (v[0]) c->in_content = !strcmp(v, "true");
      v[0] = 0;
      cfg_val(line, "sort_savefiles_enable", v, sizeof(v));
      if (v[0]) c->sort_core = !strcmp(v, "true");
      v[0] = 0;
      cfg_val(line, "sort_savefiles_by_content_enable", v, sizeof(v));
      if (v[0]) c->sort_content = !strcmp(v, "true");
      v[0] = 0;
      cfg_val(line, "savefile_directory", v, sizeof(v));
      if (v[0] && strcmp(v, "default") && v[0] != ':' && v[0] != '~' &&
          (strchr(v, ':') || v[0] == '/'))
         snprintf(c->dir, sizeof(c->dir), "%s", v);
   }
   fclose(f);
}

static int is_dir(const char *p)
{
   struct stat st;
   return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int exists(const char *p)
{
   struct stat st;
   return stat(p, &st) == 0;
}

/* dst = src when it fits SS_PATH, else -1 (a record path is never cut) */
static int set_path(char *dst, const char *src)
{
   size_t n = strlen(src);
   if (n >= SS_PATH)
      return -1;
   memcpy(dst, src, n + 1);
   return 0;
}

static const char *kind_name(int k)
{
   static const char *const n[] = { "gba", "gb", "gbc", "snes", "nes", "wswan", "md", "sms", "gg", "sg", "scd" };
   return k >= 0 && k < 11 ? n[k] : "?";
}

/* "<dir of the game>" into dir (with its trailing slash), and the game's name
 * without its extension into stem. */
static int rom_parts(const char *rom, char *dir, size_t dcap, char *stem, size_t scap)
{
   const char *sl = strrchr(rom, '/'), *c = strrchr(rom, ':'), *bn, *dot;
   size_t dl;
   if (c && (!sl || c > sl))
      sl = c;
   bn = sl ? sl + 1 : rom;
   dl = (size_t)(bn - rom);
   if (dl >= dcap || !*bn)
      return -1;
   memcpy(dir, rom, dl);
   dir[dl] = 0;
   snprintf(stem, scap, "%s", bn);
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      stem[dot - stem] = 0;
   return stem[0] ? 0 : -1;
}

/* RetroArch's per-core folders, for the console, in the order to look. */
static const char *const k_sub_gb[] = { "", "/Gambatte", "/mGBA", "/SameBoy", "/TGB Dual",
   "/Gearboy", "/VBA-M", "/VBA Next", "/gpSP", NULL };
static const char *const k_sub_gba[] = { "", "/gpSP", "/mGBA", "/VBA-M", "/VBA Next", NULL };
static const char *const k_sub_snes[] = { "", "/Snes9x", "/Snes9x 2010", "/Snes9x 2005",
   "/bsnes", "/bsnes-mercury Balanced", NULL };
static const char *const k_sub_sega[] = { "", "/Genesis Plus GX", "/Genesis Plus GX Wide",
   "/PicoDrive", "/BlastEm", "/SMS Plus GX", NULL };
static const char *const k_sub_other[] = { "", "/FCEUmm", "/Nestopia", "/Mesen",
   "/QuickNES", "/Beetle WonderSwan", "/Beetle Cygne", NULL };

static const char *const *subs_for(int kind)
{
   return kind == 0 ? k_sub_gba : kind == 1 || kind == 2 ? k_sub_gb :
          kind == 3 ? k_sub_snes : kind >= 6 ? k_sub_sega : k_sub_other;
}

/* Is the data of the two files the same save?  Same bytes as far as both go;
 * what is left over is only a clock trailer (at most 64 bytes) or erased
 * (0xFF) -- a 32 KB copy of a 128 KB image, a trailer RetroArch wrote with
 * other clock bytes. */
static int same_save(const char *a, const char *b)
{
   unsigned char x[SS_CHUNK], y[SS_CHUNK];
   long sa = 0, sb = 0, i, cmp;
   FILE *fa, *fb;
   int same = 1;
   if (stat_file(a, &sa, NULL) != 0 || stat_file(b, &sb, NULL) != 0)
      return 0;
   cmp = core_len(sa) < core_len(sb) ? core_len(sa) : core_len(sb);
   fa = fopen(a, "rb");
   fb = fopen(b, "rb");
   if (!fa || !fb)
      same = 0;
   for (i = 0; same && i < cmp; )
   {
      size_t want = (size_t)(cmp - i > (long)sizeof(x) ? (long)sizeof(x) : cmp - i);
      if (fread(x, 1, want, fa) != want || fread(y, 1, want, fb) != want ||
          memcmp(x, y, want))
         same = 0;
      i += (long)want;
   }
   if (fa)
      fclose(fa);
   if (fb)
      fclose(fb);
   if (!same)
      return 0;
   /* (a save taken with its trailer has those bytes inside our longer image) */
   if (sa - cmp > 64 && has_data_between(a, sb - cmp <= 64 ? sb : cmp, sa))
      return 0;
   if (sb - cmp > 64 && has_data_between(b, sa - cmp <= 64 ? sa : cmp, sb))
      return 0;
   return 1;
}

/* Is `src`, a file of another length, what sync_out makes of `save`: the save's
 * bytes as far as both go (what follows is the source's own)? */
static int holds_save(const char *src, const char *save)
{
   unsigned char x[SS_CHUNK], y[SS_CHUNK];
   long ss = 0, sv = 0, i, n;
   FILE *a, *b;
   int same;
   if (stat_file(src, &ss, NULL) != 0 || stat_file(save, &sv, NULL) != 0)
      return 0;
   n = core_len(ss) < core_len(sv) ? core_len(ss) : core_len(sv);
   if (ss == sv || n < 128 || (sv > ss && has_data_between(save, ss, sv)))
      return 0;
   a = fopen(src, "rb");
   b = fopen(save, "rb");
   same = a && b;
   for (i = 0; same && i < n; )
   {
      size_t want = (size_t)(n - i > (long)sizeof(x) ? (long)sizeof(x) : n - i);
      same = fread(x, 1, want, a) == want && fread(y, 1, want, b) == want &&
             !memcmp(x, y, want);
      i += (long)want;
   }
   if (a)
      fclose(a);
   if (b)
      fclose(b);
   return same;
}

/* A save nobody has saved in: all 0xFF or all 0x00 (a clock trailer aside). */
static int is_blank(const char *p)
{
   unsigned char b[SS_CHUNK];
   long size = 0, pos = 0;
   int first = -1, blank = 1;
   FILE *f;
   if (stat_file(p, &size, NULL) != 0 || !(f = fopen(p, "rb")))
      return 0;
   size = core_len(size);
   while (blank && pos < size)
   {
      size_t want = (size_t)(size - pos > (long)sizeof(b) ? (long)sizeof(b) : size - pos);
      size_t n = fread(b, 1, want, f), i;
      if (!n)
      {
         blank = 0;                    /* cannot tell */
         break;
      }
      if (first < 0)
         first = b[0];
      for (i = 0; i < n && blank; i++)
         blank = b[i] == first && (first == 0xFF || first == 0);
      pos += (long)n;
   }
   fclose(f);
   return blank;
}

/* An existing RetroArch file of this game, wherever RetroArch could have put
 * it: its configured folder (and the core folders in it), the default folder,
 * beside the game.  `skip` (our own save) is never one. */
static int find_foreign(const char *skip, const char *rom_dir, const char *stem,
                        int kind, const ra_cfg *cfg, char *out, size_t cap)
{
   const char *bases[2];
   const char *const *sub = subs_for(kind);
   char p[SS_PATH * 2];
   int b, i;
   bases[0] = cfg->dir[0] ? cfg->dir : g_ra;
   bases[1] = cfg->dir[0] && strcmp(cfg->dir, g_ra) ? g_ra : NULL;
   for (b = 0; b < 2; b++)
   {
      if (!bases[b])
         continue;
      for (i = 0; sub[i]; i++)
      {
         if (snprintf(p, sizeof(p), "%s%s/%s.srm", bases[b], sub[i], stem) < (int)sizeof(p) &&
             strcmp(p, skip) && exists(p) && strlen(p) < cap)
         {
            snprintf(out, cap, "%s", p);
            return 1;
         }
      }
   }
   if (snprintf(p, sizeof(p), "%s%s.srm", rom_dir, stem) < (int)sizeof(p) &&
       strcmp(p, skip) && exists(p) && strlen(p) < cap)
   {
      snprintf(out, cap, "%s", p);
      return 1;
   }
   return 0;
}

/* Returns "GBA", "GB", or "GBC" if a sibling ROM beside `rom_path` would
 * share `<stem>.sav`, else NULL. */
static const char *gb_sav_owner(const char *rom_path, const char *rom_dir,
                                const char *stem)
{
   static const struct { const char *ext, *tag; } sibs[] = {
      { ".gba", "GBA" }, { ".gb", "GB" }, { ".gbc", "GBC" }
   };
   char p[SS_PATH * 2];
   size_t i;
   for (i = 0; i < sizeof(sibs) / sizeof(sibs[0]); i++)
   {
      if (snprintf(p, sizeof(p), "%s%s%s", rom_dir, stem, sibs[i].ext) < (int)sizeof(p) &&
          exists(p) && (!rom_path || strcasecmp(p, rom_path) != 0))
         return sibs[i].tag;
   }
   return NULL;
}

/* Where a NEW plain copy goes.  Returns a short name of the rule used. */
static const char *pick_target(const char *save_path, const char *rom_path,
                               const char *rom_dir, const char *stem, int kind,
                               const ra_cfg *cfg, char *out, size_t cap)
{
   char base[SS_PATH + 48], ra_root[SS_PATH + 48];
   const char *rule;
   const char *const *sub = subs_for(kind);
   int i;
   out[0] = 0;
   snprintf(ra_root, sizeof(ra_root), "%s", g_ra);
   {
      char *sl = strrchr(ra_root, '/');
      if (sl)
         *sl = 0;                      /* RetroArch's own folder */
   }
   if (cfg->have && cfg->in_content && !cfg->dir[0])
   {
      snprintf(out, cap, "%s%s.srm", rom_dir, stem);
      rule = "retroarch-config:beside-game";
   }
   else if (cfg->dir[0] || is_dir(g_ra) || is_dir(ra_root))
   {
      snprintf(base, sizeof(base), "%s", cfg->dir[0] ? cfg->dir : g_ra);
      if (cfg->sort_core)
      {
         for (i = 1; sub[i]; i++)
         {
            char d[SS_PATH * 2];
            if (snprintf(d, sizeof(d), "%s%s", base, sub[i]) < (int)sizeof(d) && is_dir(d))
            {
               snprintf(out, cap, "%s/%s.srm", d, stem);
               return "retroarch-core-folder";
            }
         }
      }
      snprintf(out, cap, "%s/%s.srm", base, stem);
      rule = cfg->dir[0] ? "retroarch-config:savefile_directory" : "retroarch-savefiles";
   }
   else
   {
      /* No RetroArch on the card: the plain .sav beside the game.  A GBA
       * game's save already is that (Game.sav); a Game Boy game's is named
       * Game.gb.sav, so it gets Game.sav -- unless a GBA or sibling GB/GBC
       * game beside it could collide on that name.  SNES, NES and WonderSwan
       * saves already are Game.srm. */
      if (kind == 1 || kind == 2)
      {
         char z[SS_PATH * 2], z7[SS_PATH * 2];
         if (!gb_sav_owner(rom_path, rom_dir, stem) &&
             snprintf(z, sizeof(z), "%s%s.zip", rom_dir, stem) < (int)sizeof(z) &&
             !exists(z) &&
             snprintf(z7, sizeof(z7), "%s%s.7z", rom_dir, stem) < (int)sizeof(z7) &&
             !exists(z7))
         {
            snprintf(out, cap, "%s%s.sav", rom_dir, stem);
            rule = "no-retroarch:beside-game-sav";
         }
         else
         {
            snprintf(out, cap, "%s%s.srm", rom_dir, stem);
            rule = "no-retroarch:beside-game-srm";
         }
      }
      else
      {
         snprintf(out, cap, "%s", save_path);   /* already the plain file */
         rule = "no-retroarch:save-is-plain";
      }
   }
   return rule;
}

static void ensure_parent(const char *path)
{
   char d[SS_PATH * 2];
   char *sl;
   snprintf(d, sizeof(d), "%s", path);
   sl = strrchr(d, '/');
   if (sl)
   {
      *sl = 0;
      ensure_dir(d);
   }
}

/* One census line per launch: never silent. */
static void census(const char *save, int kind, long size, uint32_t crc,
                   const char *found, const char *exported, const char *backup,
                   const char *skipped, const char *rule)
{
   /* reasons first: the log line is cut at 512 bytes and paths are long */
   fe_evt("save_census kind=%s bytes=%ld crc=%08x skipped=\"%s\" rule=%s backup=%s "
          "save=\"%s\" found=\"%s\" exported=\"%s\"", kind_name(kind), size,
          (unsigned)crc, skipped ? skipped : "-", rule ? rule : "-",
          backup ? backup : "none", save, found ? found : "-",
          exported ? exported : "-");
}

static void put_flags(ss_rec *r, int flags)
{
   r->flags |= flags;
   (void)rec_put(r);
}

/* Remove what an export cut short left behind: <target>.import, and put a
 * RetroArch file that was being replaced back (<target>.old). */
static void export_recover(const char *t)
{
   char a[SS_PATH * 2 + 16];
   if (snprintf(a, sizeof(a), "%s.import", t) < (int)sizeof(a) && exists(a))
   {
      remove(a);
      fe_evt("save_export removed an unfinished copy \"%s\"", a);
   }
   if (snprintf(a, sizeof(a), "%s.old", t) < (int)sizeof(a) && exists(a))
   {
      if (absent(t) && rename(a, t) == 0)
         fe_evt("save_export put back \"%s\" (a replacement was cut short)", t);
   }
}

/* The one-time "Save is now also at <path>", kept for save_sync_take_note. */
static const char *g_also_key, *g_also_en;
static char g_also[SS_PATH];

static void note_also(char *note, size_t cap, const char *key, const char *en, const char *path)
{
   g_also_key = key;
   g_also_en = en;
   snprintf(g_also, sizeof(g_also), "%.*s", (int)sizeof(g_also) - 1, path);
   snprintf(note, cap, tx(key, en), g_also);
}

static int save_sync_heal_game_locked(const char *save_path, const char *rom_path,
                                      int kind, char *note, size_t cap)
{
   ss_rec r;
   ra_cfg cfg;
   char rom_dir[SS_PATH], stem[SS_PATH], found[SS_PATH], target[SS_PATH * 2 + 16];
   long ours_len = 0, ours_mtime = 0;
   uint32_t ours_crc = 0;
   const char *rule;
   int have;

   if (note && cap)
      note[0] = 0;
   if (!save_path || !rom_path || !g_root[0])
      return 0;
   if (stat_file(save_path, &ours_len, &ours_mtime) != 0 || ours_len <= 0)
   {
      census(save_path, kind, 0, 0, NULL, NULL, NULL, "no save yet", NULL);
      return 0;
   }
   have = rec_get(save_path, &r);
   if (!have)
   {
      memset(&r, 0, sizeof(r));
      snprintf(r.save, sizeof(r.save), "%s", save_path);
   }
   if (r.flags & SSF_HEALED)
   {
      /* settled: one stat tells whether the linked file is still there */
      if (r.src[0] && !exists(r.src))
         census(save_path, kind, ours_len, 0, r.src, NULL, NULL,
                "RetroArch file was removed; not made again", NULL);
      else
         census(save_path, kind, ours_len, r.our_crc, r.src[0] ? r.src : "-",
                r.src[0] ? r.src : NULL, NULL,
                r.flags & SSF_CONFLICT ? "kept apart: the files differ" : "already done", NULL);
      return 0;
   }
   if (!g_on)
   {
      census(save_path, kind, ours_len, 0, NULL, NULL, NULL,
             "Sync RetroArch saves is off", NULL);
      return 0;
   }
   if (rom_parts(rom_path, rom_dir, sizeof(rom_dir), stem, sizeof(stem)) != 0 ||
       crc_file(save_path, &ours_crc, &ours_len) != 0)
   {
      census(save_path, kind, ours_len, 0, NULL, NULL, NULL, "cannot read the save or the game name", NULL);
      return -1;
   }
   ra_cfg_read(&cfg);

   /* A record that names a source: 1.3's own business, as long as it is there. */
   if (r.src[0])
   {
      if (exists(r.src))
      {
         r.flags |= SSF_HEALED;
         (void)rec_put(&r);
         census(save_path, kind, ours_len, ours_crc, r.src, r.src, NULL, "linked already", NULL);
         return 0;
      }
      census(save_path, kind, ours_len, ours_crc, r.src, NULL, NULL,
             "the linked RetroArch file is gone; looking again", NULL);
      r.src[0] = 0;
   }

   /* an export or a replacement that was cut short last time is put right
    * BEFORE the RetroArch file is looked for: a file waiting as <name>.old is
    * RetroArch's own and goes back where it was, never written over */
   rule = pick_target(save_path, rom_path, rom_dir, stem, kind, &cfg, target, sizeof(target));
   if (strcmp(target, save_path))
      export_recover(target);
   have = find_foreign(save_path, rom_dir, stem, kind, &cfg, found, sizeof(found));
   if (!have && strcmp(target, save_path) && !absent(target))
   {
      /* the name a new copy would get is taken (Game.sav of another emulator
       * beside a Game Boy game; a card that did not answer above): the same
       * rules, never simply written over */
      if (set_path(found, target) != 0)
         return -1;
      have = 1;
   }
   if (have)
   {
      long f_size = 0, f_mtime = 0;
      uint32_t f_crc = 0;
      export_recover(found);
      if (stat_file(found, &f_size, &f_mtime) != 0 ||
          crc_file(found, &f_crc, &f_size) != 0)
      {
         census(save_path, kind, ours_len, ours_crc, found, NULL, NULL, "cannot read it", NULL);
         return -1;
      }
      if (same_save(save_path, found))
      {
         snprintf(r.src, sizeof(r.src), "%s", found);
         r.src_size = f_size; r.src_mtime = f_mtime; r.src_crc = f_crc;
         r.src_ours = 0; r.our_crc = ours_crc; r.sync_crc = ours_crc;
         r.flags |= SSF_HEALED;
         (void)rec_put(&r);
         census(save_path, kind, ours_len, ours_crc, found, found, NULL,
                "RetroArch's file is the same save: linked, nothing written", NULL);
         return 2;
      }
      if (f_mtime >= ours_mtime || (r.flags & SSF_IMPORTED))
      {
         int a = backup_file(save_path, "RetroArch has a different save of this game", &ours_crc);
         int c = backup_file(found, "RetroArch has a different save of this game", &f_crc);
         if (a != 0 || c != 0)
         {
            note_fail(note, cap, tx("app.sync_differ_failed",
               "Your save and RetroArch's differ and could not be backed up"));
            census(save_path, kind, ours_len, ours_crc, found, NULL, "FAILED",
                   "no verified backup: retry at the next start", NULL);
            return -1;
         }
         r.our_crc = ours_crc;
         put_flags(&r, SSF_HEALED | SSF_CONFLICT);
         if (note)
            snprintf(note, cap, tx("app.sync_differ",
               "Your save here and RetroArch's save (%s) differ - "
                     "both kept, nothing overwritten"), found);
         census(save_path, kind, ours_len, ours_crc, found, NULL, "both",
                r.flags & SSF_IMPORTED ? "this one was imported and differs" :
                f_mtime > ours_mtime ? "RetroArch's is newer and differs" :
                                       "same time and different", NULL);
         return 3;
      }
      /* RetroArch's is older and differs: after a verified backup of it, ours
       * goes over it, in its own size and layout (sync_out). */
      snprintf(r.src, sizeof(r.src), "%s", found);
      r.src_size = f_size; r.src_mtime = f_mtime; r.src_crc = f_crc;
      r.src_ours = 0; r.our_crc = ours_crc; r.sync_crc = 0;
      {
         int rc = sync_out(&r, ours_len);
         if (rc == 0)
         {
            r.flags |= SSF_HEALED;
            (void)rec_put(&r);
            if (note)
               note_also(note, cap, "app.sync_now_also_older",
                         "Save is now also at %s, RetroArch can use it "
                         "(its older one is in backups)", found);
            census(save_path, kind, ours_len, ours_crc, found, found, "kept", "-", NULL);
            return 1;
         }
         if (rc == 1)
         {
            int a = backup_file(save_path, "RetroArch has a different save of this game", &ours_crc);
            int c = backup_file(found, "RetroArch has a different save of this game", &f_crc);
            r.src[0] = 0;
            if (a == 0 && c == 0)
            {
               r.our_crc = ours_crc;
               put_flags(&r, SSF_HEALED | SSF_CONFLICT);
               if (note)
                  snprintf(note, cap, tx("app.sync_differ",
                     "Your save here and RetroArch's save (%s) differ "
                           "- both kept, nothing overwritten"), found);
            }
            census(save_path, kind, ours_len, ours_crc, found, NULL,
                   a == 0 && c == 0 ? "both" : "FAILED", "the files do not fit each other", NULL);
            return 3;
         }
         if (rc == -2)
            note_fail(note, cap, tx("app.sync_ra_no_backup",
               "RetroArch's save could not be backed up"));
         census(save_path, kind, ours_len, ours_crc, found, NULL, rc == -2 ? "FAILED" : "none",
                rc == -2 ? "no verified backup: retry at the next start"
                         : "write failed: retry at the next start", NULL);
         return -1;
      }
   }

   if (!strcmp(target, save_path))
   {
      r.our_crc = ours_crc;
      put_flags(&r, SSF_HEALED);
      census(save_path, kind, ours_len, ours_crc, save_path, save_path, NULL, NULL, rule);
      return 0;
   }
   ensure_parent(target);
   if (copy_over(save_path, target, ours_crc) != 0)
   {
      note_fail(note, cap, tx("app.sync_ra_copy_failed",
         "A copy of your save for RetroArch could not be written"));
      fe_evt("save_export FAILED target=\"%s\" rule=%s err=\"%s\"", target, rule, g_berr);
      census(save_path, kind, ours_len, ours_crc, NULL, NULL, NULL,
             "write failed: nothing changed, retry at the next start", NULL);
      return -1;
   }
   if (set_path(r.src, target) != 0) r.src[0] = 0;
   r.src_size = ours_len; r.src_crc = ours_crc;
   if (stat_file(target, NULL, &r.src_mtime) != 0)
      r.src_mtime = 0;
   r.src_ours = 1;
   r.our_crc = ours_crc;
   r.sync_crc = ours_crc;
   r.flags |= SSF_HEALED;
   (void)rec_put(&r);
   if (note)
      note_also(note, cap, "app.sync_now_also",
                "Save is now also at %s, RetroArch can use it", target);
   fe_evt("save_export ok target=\"%s\" rule=%s", target, rule);
   census(save_path, kind, ours_len, ours_crc, NULL, target, "-", NULL, rule);
   return 1;
}

int save_sync_heal_game(const char *save_path, const char *rom_path, int kind,
                        char *note, size_t cap)
{
   int rc;
   ss_lock();
   rc = save_sync_heal_game_locked(save_path, rom_path, kind, note, cap);
   note_whole(note, cap);
   ss_unlock();
   return rc;
}

/* Files of an older version that are still beside the game although the game's
 * own folder (states/...) has the same file: the migration leaves both
 * alone ("kept"), and the old one would stay in the game folder for good.  A
 * verified copy goes to <data>/leftovers/ and the old file is removed; the
 * file in the game's folder is never touched, and an old file with no twin
 * stays where it is (it is what the game reads).  `old1` / `new1` are the
 * slot-1 state paths, beside the game and in the game's folder.  Returns the
 * number of files moved. */
static int save_sync_tidy_beside_rom_locked(const char *old1, const char *new1)
{
   static const char *const tail[] = { "", ".thumb", ".shot", ".p2", ".old" };
   static const char *const rtail[] = { "", ".pt", ".old" };
   char ba[SS_PATH], bb[SS_PATH], a[SS_PATH + 24], b[SS_PATH + 24], dir[SS_PATH + 16];
   size_t la, lb;
   int moved = 0, slot, t;

   if (!old1 || !new1 || !g_root[0])
      return 0;
   la = strlen(old1);
   lb = strlen(new1);
   if (la < 4 || lb < 4 || la >= sizeof(ba) || lb >= sizeof(bb) ||
       strcmp(old1 + la - 3, "st0") || strcmp(new1 + lb - 3, "st0") ||
       !strcmp(old1, new1))
      return 0;
   memcpy(ba, old1, la - 3); ba[la - 3] = 0;
   memcpy(bb, new1, lb - 3); bb[lb - 3] = 0;
   snprintf(dir, sizeof(dir), "%s/leftovers", g_root);
   for (slot = 0; slot < 11; slot++)
   {
      int nt = slot < 10 ? 5 : 3;
      for (t = 0; t < nt; t++)
      {
         const char *tl = slot < 10 ? tail[t] : rtail[t];
         char nm[40];
         uint32_t crc;
         long size;
         if (slot < 10)
            snprintf(nm, sizeof(nm), "st%d%s", slot, tl);
         else
            snprintf(nm, sizeof(nm), "rsm%s", tl);
         if (snprintf(a, sizeof(a), "%s%s", ba, nm) >= (int)sizeof(a) ||
             snprintf(b, sizeof(b), "%s%s", bb, nm) >= (int)sizeof(b) ||
             !exists(a) || !exists(b))
            continue;
         if (crc_file(a, &crc, &size) == 0)
         {
            char to[SS_PATH * 2 + 32];
            const char *bn = strrchr(a, '/');
            bn = bn ? bn + 1 : a;
            ensure_dir(dir);
            if (snprintf(to, sizeof(to), "%s/%s.%08x", dir, bn, (unsigned)crc) <
                   (int)sizeof(to) &&
                (file_is(to, crc, size) || copy_over(a, to, crc) == 0) &&
                file_is(to, crc, size) && remove(a) == 0)
            {
               moved++;
               fe_evt("save_tidy moved \"%s\" to leftovers (the game's folder has its own)", a);
            }
            else
               fe_evt("save_tidy kept \"%s\" beside the game (could not be copied away)", a);
         }
      }
   }
   return moved;
}

int save_sync_tidy_beside_rom(const char *old1, const char *new1)
{
   int moved;
   ss_lock();
   moved = save_sync_tidy_beside_rom_locked(old1, new1);
   ss_unlock();
   return moved;
}

void save_sync_set_game(const char *save_path, const char *rom_path, int kind)
{
   ss_lock();
   g_late_note[0] = 0;
   if (!save_path || !rom_path)
   {
      g_ctx_kind = -1;
      ss_unlock();
      return;
   }
   snprintf(g_ctx_save, sizeof(g_ctx_save), "%s", save_path);
   snprintf(g_ctx_rom, sizeof(g_ctx_rom), "%s", rom_path);
   g_ctx_kind = kind;
   ss_unlock();
}

int save_sync_take_note(char *note, size_t cap)
{
   ss_lock();
   if (!note || !cap || !g_late_note[0])
   {
      ss_unlock();
      return 0;
   }
   snprintf(note, cap, tx(g_also_key, g_also_en), g_also);
   note_whole(note, cap);
   g_late_note[0] = 0;
   ss_unlock();
   return 1;
}

/* "Export save for other emulators": the save as a plain file where the
 * player chose, whatever the setting says, after a verified backup of any file
 * it replaces. */
static int save_sync_export_now_locked(const char *save_path, const char *rom_path,
                                       int kind, int dest, char *where, size_t wcap,
                                       char *note, size_t cap)
{
   ra_cfg cfg;
   char rom_dir[SS_PATH], stem[SS_PATH], target[SS_PATH * 2 + 16];
   long ours_len = 0;
   uint32_t ours_crc = 0, t_crc;
   long t_size;
   ss_rec r;
   int have;

   if (note && cap)
      note[0] = 0;
   if (where && wcap)
      where[0] = 0;
   if (!save_path || !rom_path || !g_root[0] ||
       rom_parts(rom_path, rom_dir, sizeof(rom_dir), stem, sizeof(stem)) != 0 ||
       crc_file(save_path, &ours_crc, &ours_len) != 0 || ours_len <= 0)
   {
      if (note && cap)
         snprintf(note, cap, tx("app.sync_export_no_save",
            "This game has no save yet"));
      return -1;
   }
   ra_cfg_read(&cfg);
   if (dest == SS_DEST_ROM_SAV)
   {
      const char *owner;
      if (kind == 0 || kind >= 3)
         snprintf(target, sizeof(target), "%s", save_path);   /* it is that file already */
      else if ((owner = gb_sav_owner(rom_path, rom_dir, stem)) != NULL)
      {
         if (note && cap)
            snprintf(note, cap, tx("app.sync_export_owned",
               "%s.sav belongs to the %s game of the same name"),
                     stem, owner);
         return -1;
      }
      else
         snprintf(target, sizeof(target), "%s%s.sav", rom_dir, stem);
   }
   else
   {
      char found[SS_PATH];
      if (find_foreign(save_path, rom_dir, stem, kind, &cfg, found, sizeof(found)))
         snprintf(target, sizeof(target), "%s", found);
      else
         (void)pick_target(save_path, rom_path, rom_dir, stem, kind, &cfg, target, sizeof(target));
   }
   if (where && wcap)
      snprintf(where, wcap, "%s", target);
   if (!strcmp(target, save_path))
   {
      if (note && cap)
         snprintf(note, cap, tx("app.sync_export_plain",
            "The save is already a plain file: %s"), target);
      return 0;
   }
   export_recover(target);
   if (crc_file(target, &t_crc, &t_size) == 0)
   {
      if (t_crc == ours_crc && t_size == ours_len)
      {
         if (note && cap)
            snprintf(note, cap, tx("app.sync_export_already",
               "Already there: %s"), target);
         return 0;
      }
      if (backup_file(target, "replaced by Export save", &t_crc) != 0)
      {
         if (note && cap)
            snprintf(note, cap, tx("app.sync_export_no_backup",
               "Not exported: the file there could not be backed up (%s)"), g_berr);
         return -1;
      }
   }
   ensure_parent(target);
   if (copy_over(save_path, target, ours_crc) != 0)
   {
      if (note && cap)
         snprintf(note, cap, tx("app.sync_export_failed",
            "Not exported (%s) - nothing was changed"), g_berr);
      return -1;
   }
   if (dest == SS_DEST_RETROARCH)
   {
      have = rec_get(save_path, &r);
      if (!have)
      {
         memset(&r, 0, sizeof(r));
         snprintf(r.save, sizeof(r.save), "%s", save_path);
      }
      if (set_path(r.src, target) != 0) r.src[0] = 0;
      r.src_size = ours_len; r.src_crc = ours_crc;
      if (stat_file(target, NULL, &r.src_mtime) != 0)
         r.src_mtime = 0;
      r.src_ours = 1; r.our_crc = ours_crc; r.sync_crc = ours_crc;
      r.flags |= SSF_HEALED;
      r.flags &= ~SSF_CONFLICT;
      (void)rec_put(&r);
   }
   fe_evt("save_export ok target=\"%s\" rule=manual bytes=%ld crc=%08x", target, ours_len,
          (unsigned)ours_crc);
   if (note && cap)
      snprintf(note, cap, tx("app.sync_export_ok",
         "Saved a plain copy: %s"), target);
   return 0;
}

int save_sync_export_now(const char *save_path, const char *rom_path, int kind,
                         int dest, char *where, size_t wcap, char *note, size_t cap)
{
   int rc;
   ss_lock();
   rc = save_sync_export_now_locked(save_path, rom_path, kind, dest, where, wcap,
                                    note, cap);
   note_whole(note, cap);
   ss_unlock();
   return rc;
}

/* ---- a save from another emulator (save_sync.h) ---------------------------- */
#define SS_IMPORT_MAX (256L * 1024L)
#define SS_LOAD_TAIL  (64L * 1024L)    /* fe_host refuses a save with more after its image */

typedef struct
{
   const char *skip;                   /* the game's own save */
   int  have;                          /* ...and it exists */
   uint32_t own_crc;                   /* an earlier save of ours, as we last
                                        * wrote it for RetroArch (0 = none) */
   long min, max;                      /* sizes the game's core can load */
   char path[SS_PATH];
   long mtime;
   int  from, same;
} ss_pick;

/* Take `p` if it is a plausible save.  `newest`: only over an older pick. */
static void consider(ss_pick *k, const char *p, int from, int newest)
{
   long size = 0, mtime = 0;
   uint32_t crc;
   if ((!newest && k->path[0]) || !strcmp(p, k->skip) ||
       stat_file(p, &size, &mtime) != 0 || size < k->min || size > k->max ||
       strlen(p) >= SS_PATH)
      return;
   if (k->have && (same_save(k->skip, p) ||
                   (k->own_crc && crc_file(p, &crc, NULL) == 0 && crc == k->own_crc)))
   {
      k->same = 1;
      return;
   }
   if ((k->path[0] && mtime <= k->mtime) || is_blank(p))
      return;
   snprintf(k->path, sizeof(k->path), "%s", p);
   k->mtime = mtime;
   k->from = from;
}

/* The sizes that can be this game's save: a file fe_host would refuse to load
 * (a GBA game's 128 KB for an 8 KB Game Boy cartridge) leaves the game with no
 * saving at all. */
static void size_limits(ss_pick *k, const char *rom_path, int kind)
{
   static const long ram[] = { 0, 2048, 8192, 32768, 131072, 65536 };
   const char *dot = strrchr(rom_path, '.');
   unsigned char h[0x150];
   FILE *f;
   k->min = kind == SS_KIND_GBA ? 512 : 128;
   k->max = kind == SS_KIND_GBA ? 131072 + SS_LOAD_TAIL : SS_IMPORT_MAX;
   if (kind != SS_KIND_GB && kind != SS_KIND_GBC)
      return;
   k->max = 131072 + SS_LOAD_TAIL;
   if (!dot || (strcasecmp(dot, ".gb") && strcasecmp(dot, ".gbc")) ||
       !(f = fopen(rom_path, "rb")))
      return;                          /* (an archive: the header is not at hand) */
   if (fread(h, 1, sizeof(h), f) == sizeof(h) && h[0x149] < 6)
      k->max = ram[h[0x149]] + SS_LOAD_TAIL;
   fclose(f);
}

/* Emu4Vita++'s cores by console: <root>/<core>/savefiles/<game>/<game>.srm */
static const char *const k_e4v_gba[] = { "gpSP", "mGBA", "VBANext", NULL };
static const char *const k_e4v_gb[] = { "Gambatte", "TGBDual", "mGBA", NULL };
static const char *const k_e4v_nes[] = { "FCEUmm", "Nestopia", NULL };
static const char *const k_e4v_ws[] = { "MednafenWswan", NULL };

/* `waiting`: only <data>/import/ */
static void import_search(ss_pick *k, const char *rom_path, int kind, int waiting)
{
   char rom_dir[SS_PATH], stem[SS_PATH], p[SS_PATH * 2], e4v[SS_PATH + 24];
   const char *bn, *const *sub = subs_for(kind), *const *core;
   const char *bases[2];
   ra_cfg cfg;
   int i, b;

   if (rom_parts(rom_path, rom_dir, sizeof(rom_dir), stem, sizeof(stem)) != 0)
      return;
   size_limits(k, rom_path, kind);
   bn = rom_path + strlen(rom_dir);
   /* 1. import/: the whole name first, it is the most exact */
   for (i = 0; i < 4; i++)
      if (snprintf(p, sizeof(p), "%s/import/%s.%s", g_root, i < 2 ? bn : stem,
                   i & 1 ? "srm" : "sav") < (int)sizeof(p))
         consider(k, p, SS_FROM_IMPORT, 0);
   if (k->path[0] || k->same || waiting)
      return;
   /* 2. beside the game; Game.sav is a .gba's (or an archive's) when one is
    * there */
   if (snprintf(p, sizeof(p), "%s%s.srm", rom_dir, stem) < (int)sizeof(p))
      consider(k, p, SS_FROM_GAMEDIR, 0);
   if (kind == SS_KIND_GB || kind == SS_KIND_GBC)
   {
      static const char *const owner[] = { ".gba", ".zip", ".7z" };
      int owned = 0;
      for (i = 0; i < 3; i++)
         if (snprintf(p, sizeof(p), "%s%s%s", rom_dir, stem, owner[i]) >= (int)sizeof(p) ||
             (exists(p) && strcasecmp(p, rom_path) != 0))
            owned = 1;
      if (!owned && snprintf(p, sizeof(p), "%s%s.sav", rom_dir, stem) < (int)sizeof(p))
         consider(k, p, SS_FROM_GAMEDIR, 0);
   }
   if (k->path[0])
      return;
   /* 3. the newest of the other emulators' */
   ra_cfg_read(&cfg);
   bases[0] = g_ra;
   bases[1] = cfg.dir[0] && strcmp(cfg.dir, g_ra) ? cfg.dir : NULL;
   for (b = 0; b < 2; b++)
      for (i = 0; bases[b] && sub[i]; i++)
         if (snprintf(p, sizeof(p), "%s%s/%s.srm", bases[b], sub[i], stem) < (int)sizeof(p))
            consider(k, p, SS_FROM_RETROARCH, 1);
#ifdef __vita__
   snprintf(e4v, sizeof(e4v), "ux0:data/EMU4VITAPLUS");
#else
   snprintf(e4v, sizeof(e4v), "%s/EMU4VITAPLUS", g_root);
#endif
   core = kind == SS_KIND_GBA ? k_e4v_gba :
          kind == SS_KIND_GB || kind == SS_KIND_GBC ? k_e4v_gb :
          kind == SS_KIND_NES ? k_e4v_nes :
          kind == SS_KIND_WSWAN ? k_e4v_ws : NULL;
   for (i = 0; core && core[i]; i++)
      if (snprintf(p, sizeof(p), "%s/%s/savefiles/%s/%s.srm", e4v, core[i], stem, stem) < (int)sizeof(p))
         consider(k, p, SS_FROM_EMU4VITA, 1);
}

/* 1 = found, 2 = only the same save, 0 = none; `older` = ours has a later date */
static int import_find_locked(const char *save_path, const char *rom_path, int kind,
                              int waiting, char *out, size_t cap, int *from, int *older)
{
   ss_pick k;
   ss_rec r;
   long mtime = 0;
   memset(&k, 0, sizeof(k));
   if (out && cap)
      out[0] = 0;
   if (!save_path || !rom_path || !g_root[0])
      return 0;
   k.skip = save_path;
   k.have = exists(save_path);
   if (k.have && !waiting && rec_get(save_path, &r) && r.src_ours)
      k.own_crc = r.src_crc;
   import_search(&k, rom_path, kind, waiting);
   if (!k.path[0])
      return k.same ? 2 : 0;
   if (out && cap)
      snprintf(out, cap, "%s", k.path);
   if (from)
      *from = k.from;
   if (older)
      *older = k.have && stat_file(save_path, NULL, &mtime) == 0 && k.mtime < mtime;
   return 1;
}

int save_sync_import_find(const char *save_path, const char *rom_path, int kind,
                          char *out, size_t cap, int *from)
{
   int rc;
   ss_lock();
   rc = import_find_locked(save_path, rom_path, kind, 0, out, cap, from, NULL);
   ss_unlock();
   return rc;
}

int save_sync_import_waiting(const char *save_path, const char *rom_path, int kind)
{
   int rc;
   ss_lock();
   rc = import_find_locked(save_path, rom_path, kind, 1, NULL, 0, NULL, NULL);
   ss_unlock();
   return rc == 1;
}

void save_sync_imported(const char *save_path)
{
   ss_rec r;
   ss_lock();
   memset(&r, 0, sizeof(r));
   snprintf(r.save, sizeof(r.save), "%s", save_path);
   r.flags = SSF_IMPORTED;
   (void)rec_put(&r);
   ss_unlock();
}

/* <data>/import/pending/<save's name>.<CRC of its path>, and .from beside it */
static int pending_path(const char *save_path, const char *tail, char *out, size_t cap)
{
   const char *bn = strrchr(save_path, '/');
   bn = bn ? bn + 1 : save_path;
   return snprintf(out, cap, "%s/import/pending/%s.%08x%s", g_root, bn,
                   (unsigned)fe_crc32(0, (const unsigned char *)save_path,
                                      strlen(save_path)), tail) < (int)cap ? 0 : -1;
}

/* The staged import is dealt with (or given up).  It must not be there at a
 * later start, over progress made since: a card that will not delete it
 * empties it, and one that did not answer is asked again when the game has
 * written its next save (app_battery_written). */
static int g_drop_due;

static void pending_drop(const char *data, const char *meta)
{
   long size = 0;
   FILE *f;
   remove(data);
   if (!absent(data) && (f = fopen(data, "wb")) != NULL)
      fclose(f);
   remove(meta);
   g_drop_due = !absent(data) && (stat_file(data, &size, NULL) != 0 || size > 0);
}

/* `path` out of the way as <path><tail>, <tail>2, ...: the first name nothing
 * has, so an earlier one is never deleted.  0 = moved. */
static int move_aside(const char *path, const char *tail)
{
   char to[SS_PATH * 2];
   int i;
   for (i = 1; i < 100; i++)
   {
      char n[8] = "";
      if (i > 1)
         snprintf(n, sizeof(n), "%d", i);
      if (snprintf(to, sizeof(to), "%s%s%s", path, tail, n) >= (int)sizeof(to))
         break;
      if (absent(to))
         return rename(path, to) == 0 ? 0 : -1;
   }
   return -1;
}

int save_sync_import_retire(const char *path)
{
   return move_aside(path, ".imported");
}

/* A write of the save that was cut short left it as .old (or, a share's, as
 * .bak): put it back first, as fe_host does when it loads (save_recover_bak).
 * 1 = there is a save, 0 = there is none, -1 = the card did not say. */
static int save_put_back(const char *p)
{
   static const char *const side[] = { ".old", ".bak" };
   char a[SS_PATH * 2];
   int i;
   if (exists(p))
      return 1;
   if (!absent(p))
      return -1;
   for (i = 0; i < 2; i++)
   {
      if (snprintf(a, sizeof(a), "%s%s", p, side[i]) >= (int)sizeof(a))
         return -1;
      if (absent(a))
         continue;
      return rename(a, p) == 0 && exists(p) ? 1 : -1;
   }
   return 0;
}

int save_sync_import_stage(const char *save_path, const char *rom_path, int kind,
                           char *note, size_t cap)
{
   char src[SS_PATH], data[SS_PATH * 2], meta[SS_PATH * 2], dir[SS_PATH + 24];
   uint32_t crc;
   long size;
   int rc, from = 0, older = 0, ok;
   FILE *f;

   if (note && cap)
      note[0] = 0;
   ss_lock();
   if (!save_path || !g_root[0] ||
       pending_path(save_path, "", data, sizeof(data)) != 0 ||
       pending_path(save_path, ".from", meta, sizeof(meta)) != 0)
   {
      ss_unlock();
      return -1;
   }
   if (stat_file(data, &size, NULL) == 0 && size > 0)
   {
      /* the second press takes the first one back */
      pending_drop(data, meta);
      if (note && cap)
         snprintf(note, cap, "%s", tx("app.import_undone", "Import undone: your save stays"));
      fe_evt("save_import_stage undone save=\"%s\"", save_path);
      ss_unlock();
      return 3;
   }
   rc = import_find_locked(save_path, rom_path, kind, 0, src, sizeof(src), &from, &older);
   if (rc != 1)
   {
      if (note && cap)
         snprintf(note, cap, "%s", rc == 2
                  ? tx("app.import_same", "That save is the same as yours")
                  : tx("app.import_none", "No other save found. Put one in import/"));
      ss_unlock();
      return rc;
   }
   snprintf(dir, sizeof(dir), "%s/import", g_root);
   ensure_dir(dir);
   snprintf(dir, sizeof(dir), "%s/import/pending", g_root);
   ensure_dir(dir);
   ok = crc_file(src, &crc, &size) == 0;
   if (ok)
   {
      f = fopen(meta, "wb");
      ok = f && fprintf(f, "%d\n%s\n", from, src) > 0;
      if (f && fclose(f) != 0)
         ok = 0;
   }
   ok = ok && copy_over(src, data, crc) == 0;
   if (!ok)
      pending_drop(data, meta);
   if (note && cap)
      snprintf(note, cap, "%s", !ok
               ? tx("app.import_failed", "Import failed: your save is unchanged")
               : older ? tx("app.import_staged_old", "OLDER save found, used at next start. X: undo")
                       : tx("app.import_staged", "Save found, used at next start. X: undo"));
   fe_evt("save_import_stage ok=%d from=%d older=%d src=\"%s\"", ok, from, older, src);
   ss_unlock();
   return ok ? 1 : -1;
}

/* The steps are in this order so that a power cut between any two is finished
 * by the next start: the staged file goes last, and while it is there a save
 * that already holds it is not backed up or copied again. */
int save_sync_import_apply(const char *save_path, const char *resume_path,
                           char *note, size_t cap)
{
   char data[SS_PATH * 2], meta[SS_PATH * 2], src[SS_PATH + 8];
   uint32_t crc = 0, ours = 0, c = 0;
   long size = 0, ours_size = 0, sz = 0, mt = 0;
   int from = SS_FROM_IMPORT, ok, had, done = 0;
   FILE *f;
   ss_rec r;

   if (note && cap)
      note[0] = 0;
   ss_lock();
   g_drop_due = 0;                     /* (it was about the game before) */
   if (!save_path || !g_root[0] ||
       pending_path(save_path, "", data, sizeof(data)) != 0 ||
       pending_path(save_path, ".from", meta, sizeof(meta)) != 0 ||
       absent(data) || (stat_file(data, &size, NULL) == 0 && size == 0))
   {
      ss_unlock();
      return 0;
   }
   src[0] = 0;
   if ((f = fopen(meta, "rb")) != NULL)
   {
      char line[SS_PATH + 8];
      if (fgets(line, sizeof(line), f))
         from = atoi(line);
      if (fgets(line, sizeof(line), f))
      {
         line[strcspn(line, "\r\n")] = 0;
         snprintf(src, sizeof(src), "%s", line);
      }
      fclose(f);
   }
   had = save_put_back(save_path);
   ok = had >= 0 && crc_file(data, &crc, &size) == 0 && size > 0 && size <= SS_IMPORT_MAX;
   if (ok && had)
   {
      ok = crc_file(save_path, &ours, &ours_size) == 0;
      done = ok && ours == crc && ours_size == size;
      if (ok && !done)
         ok = backup_file(save_path, "replaced by an imported save", &ours) == 0;
   }
   if (ok && !done)
      ok = copy_over(data, save_path, crc) == 0;
   if (ok)
   {
      size_t n = strlen(src);
      /* "Continue" is a moment of the old save (a Game Boy state holds the
       * cartridge RAM and would put it back): kept aside.  Its .old is what a
       * cut write left, and would be taken for it */
      if (resume_path && resume_path[0])
      {
         char old[SS_PATH * 2];
         if (!absent(resume_path) && move_aside(resume_path, ".pre-import") != 0)
            fe_evt("save_import_apply continue_kept path=\"%s\"", resume_path);
         if (snprintf(old, sizeof(old), "%s.old", resume_path) < (int)sizeof(old) &&
             !absent(old))
            (void)move_aside(old, ".pre-import");
      }
      if (!rec_get(save_path, &r))
      {
         memset(&r, 0, sizeof(r));
         snprintf(r.save, sizeof(r.save), "%s", save_path);
      }
      r.our_crc = crc;
      if ((from == SS_FROM_RETROARCH || from == SS_FROM_GAMEDIR) && n > 4 &&
          !strcasecmp(src + n - 4, ".srm") &&
          crc_file(src, &c, &sz) == 0 && c == crc && stat_file(src, NULL, &mt) == 0 &&
          set_path(r.src, src) == 0)
      {
         r.sync_crc = crc;
         r.flags = SSF_HEALED;
      }
      else
      {
         /* a linked file gets this save, whatever the two dates say; what is
          * in it now is kept first (src_ours) */
         r.sync_crc = 0;
         if (r.src[0] && (crc_file(r.src, &c, &sz) != 0 ||
                          stat_file(r.src, NULL, &mt) != 0))
         {
            c = r.src_crc;
            sz = r.src_size;
            mt = r.src_mtime;
         }
         if (!(r.flags & SSF_HEALED))
            r.flags |= SSF_IMPORTED;
      }
      if (r.src[0])
      {
         r.src_crc = c;
         r.src_size = sz;
         r.src_mtime = mt;
         r.src_ours = 0;
      }
      (void)rec_put(&r);
      if (from == SS_FROM_IMPORT && src[0] && file_is(src, crc, size))
         (void)save_sync_import_retire(src);
   }
   /* put in place now or not at all: never at a later start, over what has
    * been played since */
   pending_drop(data, meta);
   if (note && cap)
      snprintf(note, cap, "%s", !ok
               ? tx("app.import_not_used", "Import not possible: your save is unchanged")
               : had ? tx("app.import_used", "Imported save in use. Old one is in backups")
                     : tx("app.import_used_new", "Imported save in use"));
   fe_evt("save_import_apply ok=%d had=%d done=%d size=%ld crc=%08x src=\"%s\"%s%s", ok, had,
          done, size, (unsigned)crc, src, ok ? "" : " err=", ok ? "" : g_berr);
   ss_unlock();
   return ok ? 1 : -1;
}

static void app_battery_written_locked(const char *save_path)
{
   ss_rec r;
   uint32_t crc;
   long len = 0;
   int have;

   if (g_drop_due && save_path)
   {
      char data[SS_PATH * 2], meta[SS_PATH * 2];
      if (pending_path(save_path, "", data, sizeof(data)) == 0 &&
          pending_path(save_path, ".from", meta, sizeof(meta)) == 0)
         pending_drop(data, meta);
   }
   if (!save_path || !g_root[0] || crc_file(save_path, &crc, &len) != 0)
      return;
   have = rec_get(save_path, &r);
   if (!have)
   {
      memset(&r, 0, sizeof(r));
      snprintf(r.save, sizeof(r.save), "%s", save_path);
   }
   if (have && r.our_crc == crc)
      return;                          /* nothing new on disk */
   r.our_crc = crc;
   if (g_on && r.src[0])
      (void)sync_out(&r, len);
   (void)rec_put(&r);
   /* a save with no RetroArch file yet (a new game, or one that could not be
    * dealt with at the start): its plain copy, now that there is something */
   if (g_on && g_ctx_kind >= 0 && !r.src[0] && !(r.flags & SSF_HEALED) &&
       !strcmp(g_ctx_save, save_path))
   {
      char n[160];
      g_writer = 1;
      if (save_sync_heal_game_locked(save_path, g_ctx_rom, g_ctx_kind, n, sizeof(n)) == 1 &&
          n[0])
         snprintf(g_late_note, sizeof(g_late_note), "%s", n);
      g_writer = 0;
   }
}

void app_battery_written(const char *save_path)
{
   ss_lock();
   app_battery_written_locked(save_path);
   ss_unlock();
}
