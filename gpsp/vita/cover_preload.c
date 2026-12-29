/* cover_preload.c -- see cover_preload.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cover_preload.h"
#include "plat.h"
#include "../psp/sidecar.h"
#include "../psp/stb_image.h"

#define CP_PATH    1024
#define CP_PIXELS  ((size_t)CP_EDGE * CP_EDGE)
#define CP_SRC_MAX (1024u * 1024u)     /* a larger cover: the menu loader's */
#define CP_FILE    (4u * 1024u * 1024u)
#define CP_SAVE_GAP_US 5000000u
#define CP_SCREEN  11                  /* the first of the list are on it */

/* S_SLOW: no thumbnail; its other files are looked for once the covers on
 * the screen that have one are read */
enum { S_EMPTY, S_SLOW, S_LOADING, S_READY, S_OLD, S_NONE };

typedef struct
{
   char      name[CP_NAME];
   int       state;
   unsigned  ver, used, gen;
   uint32_t *px;
} cp_slot;

static cp_slot  g_s[CP_SLOTS];
static char     g_want[CP_WANT_MAX][CP_NAME];
static unsigned g_want_n, g_stamp, g_ver;
static char     g_keep[CP_ATLAS][CP_NAME];
static unsigned g_keep_n;
static int      g_keep_dirty, g_atlas_due, g_index_due, g_quit, g_started;
static int      g_dead;                /* no memory for the thread          */
static unsigned g_clears;
static char     g_root[CP_PATH - 256];
/* names met in cache/boxart/ and boxart/: a failed open walks the whole
 * folder on the card, so a file that is not listed is not tried.  Read only
 * when a game first turns out to have no thumbnail: listing two folders of
 * thousands takes the card longer than the whole first screen's covers. */
static uint64_t *g_idx;
static size_t    g_idx_n, g_idx_cap;
static int       g_idx_ok;             /* the thread's own */
static uint64_t  g_fresh[64];          /* written since: try them anyway */
static unsigned  g_fresh_n;

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
static SceUID g_thread = -1, g_mtx = -1, g_wake = -1;
static void cp_lock(void)   { sceKernelLockMutex(g_mtx, 1, NULL); }
static void cp_unlock(void) { sceKernelUnlockMutex(g_mtx, 1); }
static void cp_wake(void)   { if (g_wake >= 0) sceKernelSignalSema(g_wake, 1); }
static void cp_wait(unsigned us)
{
   SceUInt t = us;
   sceKernelWaitSema(g_wake, 1, us ? &t : NULL);
}
#else
#include <pthread.h>
#include <time.h>
static pthread_t g_thread;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wc = PTHREAD_COND_INITIALIZER;
static int g_woken;
static void cp_lock(void)   { pthread_mutex_lock(&g_mtx); }
static void cp_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void cp_wake(void)
{
   pthread_mutex_lock(&g_wm);
   g_woken = 1;
   pthread_cond_signal(&g_wc);
   pthread_mutex_unlock(&g_wm);
}
static void cp_wait(unsigned us)
{
   struct timespec t;
   clock_gettime(CLOCK_REALTIME, &t);
   t.tv_sec += us / 1000000;
   t.tv_nsec += (long)(us % 1000000) * 1000;
   if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
   pthread_mutex_lock(&g_wm);
   while (!g_woken)
      if (!us)
         pthread_cond_wait(&g_wc, &g_wm);
      else if (pthread_cond_timedwait(&g_wc, &g_wm, &t))
         break;
   g_woken = 0;
   pthread_mutex_unlock(&g_wm);
}
#endif

/* ---- pixels ------------------------------------------------------------ */

void cover_tile_shape(const uint32_t *src, int sw, int sh, uint32_t *dst)
{
   const int edge = CP_EDGE, r = 20;
   int s = sw < sh ? sw : sh, x0 = (sw - s) / 2, y0 = (sh - s) / 2, x, y, c;
   for (y = 0; y < edge; y++)
      for (x = 0; x < edge; x++)
         if (s >= edge * 2)
         {
            int ax = x0 + x * s / edge, bx = x0 + (x + 1) * s / edge;
            int ay = y0 + y * s / edge, by = y0 + (y + 1) * s / edge, u, v;
            unsigned rr = 0, g = 0, b = 0, n = 0;
            for (v = ay; v < by; v++)
               for (u = ax; u < bx; u++)
               {
                  uint32_t p = src[v * sw + u];
                  rr += p & 255; g += (p >> 8) & 255; b += (p >> 16) & 255; n++;
               }
            if (!n) n = 1;
            dst[y * edge + x] = 0xff000000u | (b / n) << 16 | (g / n) << 8 |
                                rr / n;
         }
         else
            dst[y * edge + x] = src[(y0 + y * s / edge) * sw + x0 +
                                    x * s / edge];
   for (c = 0; c < 4; c++)
      for (y = 0; y < r; y++)
         for (x = 0; x < r; x++)
         {
            int sx, sy, hits = 0;
            for (sy = 0; sy < 4; sy++)
               for (sx = 0; sx < 4; sx++)
               {
                  float dx = (float)r - ((float)x + ((float)sx + 0.5f) / 4.0f);
                  float dy = (float)r - ((float)y + ((float)sy + 0.5f) / 4.0f);
                  if (dx * dx + dy * dy <= (float)(r * r))
                     hits++;
               }
            {
               int xx = (c & 1) ? edge - 1 - x : x;
               int yy = (c & 2) ? edge - 1 - y : y;
               uint32_t *p = dst + yy * edge + xx;
               *p = (*p & 0xffffffu) |
                    (((*p >> 24) * (unsigned)hits / 16u) << 24);
            }
         }
}

static uint32_t cp_rgba(unsigned v)
{
   unsigned r = v & 31, g = (v >> 5) & 63, b = (v >> 11) & 31;
   return 0xff000000u | (((b << 3) | (b >> 2)) << 16) |
          (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
}

/* ---- the card ---------------------------------------------------------- */

static uint64_t cp_hash(const char *dir, const char *name)
{
   uint64_t h = 1469598103934665603ull;
   const char *p[2] = { dir, name };
   int i;
   for (i = 0; i < 2; i++)
      for (; *p[i]; p[i]++)
      {
         unsigned c = (unsigned char)*p[i];
         if (c >= 'A' && c <= 'Z') c += 32;
         h = (h ^ c) * 1099511628211ull;
      }
   return h;
}

static int cp_cmp(const void *a, const void *b)
{
   uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

static const char *const k_dirs[2] = { SIDECAR_THUMB_DIR, "boxart" };

static void cp_index(void)
{
   int d;
   g_idx_n = 0;
   g_idx_ok = 0;
   for (d = 0; d < 2; d++)
   {
      char path[CP_PATH];
      DIR *dir;
      struct dirent *e;
      snprintf(path, sizeof(path), "%s/%s", g_root, k_dirs[d]);
      errno = 0;
      if (!(dir = opendir(path)))
      {
         if (errno != ENOENT)
            return;             /* not read: every name is tried */
         continue;              /* no folder: nothing in it */
      }
      while ((e = readdir(dir)) != NULL && !__atomic_load_n(&g_quit,
                                                            __ATOMIC_RELAXED))
      {
         if (g_idx_n == g_idx_cap)
         {
            size_t cap = g_idx_cap ? g_idx_cap * 2 : 1024;
            uint64_t *p = cap <= 65536 ?
               (uint64_t *)realloc(g_idx, cap * sizeof(*p)) : NULL;
            if (!p)
            {
               closedir(dir);
               return;          /* no index: every name is tried */
            }
            g_idx = p;
            g_idx_cap = cap;
         }
         g_idx[g_idx_n++] = cp_hash(k_dirs[d], e->d_name);
      }
      closedir(dir);
   }
   if (g_idx_n > 1)
      qsort(g_idx, g_idx_n, sizeof(*g_idx), cp_cmp);
   g_idx_ok = 1;
}

static int cp_listed(const char *dir, const char *file, const char *stem)
{
   uint64_t h = cp_hash(dir, file), s = cp_hash("", stem);
   unsigned i;
   int fresh = 0, due;
   cp_lock();
   due = g_index_due;
   g_index_due = 0;
   cp_unlock();
   if (due)
      cp_index();
   if (!g_idx_ok)
      return 1;
   if (g_idx_n && bsearch(&h, g_idx, g_idx_n, sizeof(*g_idx), cp_cmp))
      return 1;
   cp_lock();
   for (i = 0; i < 64 && !fresh; i++)
      fresh = g_fresh[i] == s;
   cp_unlock();
   return fresh;
}

/* A whole file.  Not through stdio: newlib would read it 1 KB at a time. */
static unsigned char *cp_slurp(const char *path, size_t *len)
{
   int fd = open(path, O_RDONLY);
   unsigned char *p = NULL;
   struct stat st;
   size_t at = 0, n = 0;
   if (fd < 0)
      return NULL;
   if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 16 &&
       st.st_size <= (off_t)CP_FILE)
      n = (size_t)st.st_size;
   if (n && (p = (unsigned char *)malloc(n)) != NULL)
   {
      while (at < n)
      {
         size_t part = n - at > 65536u ? 65536u : n - at;
         ssize_t r = read(fd, p + at, part);
         if (r <= 0)
            break;
         at += (size_t)r;
      }
      if (at != n)
      {
         free(p);
         p = NULL;
      }
   }
   close(fd);
   *len = p ? n : 0;
   return p;
}

/* A .565 / .v565 file (16-byte header "565R", w, h, stride) into a tile. */
static int cp_from_565(const unsigned char *f, size_t len, uint32_t *out)
{
   unsigned w = f[4] | f[5] << 8, h = f[6] | f[7] << 8;
   unsigned st = f[8] | f[9] << 8, x, y;
   uint32_t *p;
   if (memcmp(f, "565R", 4) || !w || !h || w > 960 || h > 544 || st < w ||
       len < 16u + (size_t)st * h * 2u)
      return -1;
   if (!(p = (uint32_t *)malloc((size_t)w * h * 4)))
      return -1;
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
      {
         const unsigned char *s = f + 16 + ((size_t)y * st + x) * 2;
         p[(size_t)y * w + x] = cp_rgba(s[0] | s[1] << 8);
      }
   cover_tile_shape(p, (int)w, (int)h, out);
   free(p);
   return 0;
}

static int cp_from_image(const unsigned char *f, size_t len, uint32_t *out)
{
   int w = 0, h = 0, n = 0, i;
   unsigned char *src;
   uint32_t *p;
   if (!stbi_info_from_memory(f, (int)len, &w, &h, &n) || w <= 0 || h <= 0 ||
       (unsigned)w > CP_SRC_MAX / (unsigned)h)
      return -1;
   if (!(src = stbi_load_from_memory(f, (int)len, &w, &h, &n, 4)))
      return -1;
   if ((p = (uint32_t *)malloc((size_t)w * h * 4)) != NULL)
   {
      for (i = 0; i < w * h; i++)
         p[i] = 0xff000000u | (uint32_t)src[4 * i + 2] << 16 |
                (uint32_t)src[4 * i + 1] << 8 | src[4 * i];
      cover_tile_shape(p, w, h, out);
      free(p);
   }
   stbi_image_free(src);
   return p ? 0 : -1;
}

static int cp_load_file(int dir, const char *stem, const char *ext,
                        uint32_t *out)
{
   char path[CP_PATH];
   size_t len = 0;
   unsigned char *f;
   int rc;
   snprintf(path, sizeof(path), "%s/%s/%s%s", g_root, k_dirs[dir], stem, ext);
   if (!(f = cp_slurp(path, &len)))
      return -1;
   rc = strstr(ext, "565") ? cp_from_565(f, len, out)
                           : cp_from_image(f, len, out);
   free(f);
   return rc;
}

/* The same files, in the same order, as menu_files.c's tile.  First the
 * thumbnail: every cover the app fetched or was given has one, so it is
 * opened without asking the names (which may not be read yet). */
static int cp_load_thumb(const char *stem, uint32_t *out)
{
   char file[CP_NAME + 16];
   int known;
   cp_lock();
   known = g_idx_ok && !g_index_due;
   cp_unlock();
   snprintf(file, sizeof(file), "%s.t2.565", stem);
   if (known && !cp_listed(k_dirs[0], file, stem))
      return -1;
   return cp_load_file(0, stem, ".t2.565", out);
}

static int cp_load_rest(const char *stem, uint32_t *out)
{
   static const struct { int dir; const char *ext; } k[] = {
      { 0, ".v565" }, { 1, ".v565" }, { 1, ".png" }, { 1, ".jpg" },
      { 1, ".jpeg" } };
   char file[CP_NAME + 16];
   unsigned i;
   /* a thumbnail an older version left in boxart/: the menu loader moves it
    * to where cp_load_thumb looks */
   snprintf(file, sizeof(file), "%s.t2.565", stem);
   if (cp_listed(k_dirs[1], file, "") && g_idx_ok)
      return -1;
   for (i = 0; i < sizeof(k) / sizeof(k[0]); i++)
   {
      snprintf(file, sizeof(file), "%s%s", stem, k[i].ext);
      if (cp_listed(k_dirs[k[i].dir], file, stem) &&
          cp_load_file(k[i].dir, stem, k[i].ext, out) == 0)
         return 0;
   }
   return -1;
}

/* ---- the slots (all under the lock) ------------------------------------ */

static int cp_find(const char *stem)
{
   int i;
   for (i = 0; i < CP_SLOTS; i++)
      if (g_s[i].name[0] && !strcmp(g_s[i].name, stem))
         return i;
   return -1;
}

static int cp_wanted(const char *stem)
{
   unsigned i;
   for (i = 0; i < g_want_n; i++)
      if (!strcmp(g_want[i], stem))
         return 1;
   return 0;
}

/* An empty slot, else the least recently wanted one not wanted now. */
static int cp_victim(void)
{
   int i, best = -1;
   for (i = 0; i < CP_SLOTS; i++)
   {
      if (!g_s[i].name[0])
         return i;
      if (!cp_wanted(g_s[i].name) &&
          (best < 0 || g_s[i].used < g_s[best].used))
         best = i;
   }
   return best;
}

static int cp_claim(const char *stem)
{
   int i = cp_victim();
   if (i < 0)
      return -1;
   snprintf(g_s[i].name, CP_NAME, "%s", stem);
   g_s[i].state = S_EMPTY;
   g_s[i].used = ++g_stamp;
   g_s[i].gen++;
   return i;
}

static int cp_put(int i, const uint32_t *px, int state)
{
   if (!g_s[i].px &&
       !(g_s[i].px = (uint32_t *)malloc(CP_PIXELS * 4)))
      return -1;
   memcpy(g_s[i].px, px, CP_PIXELS * 4);
   g_s[i].state = state;
   g_s[i].ver = ++g_ver;
   return 0;
}

/* ---- the remembered screen --------------------------------------------- */

#define CP_MAGIC "VAT1"

static void atlas_path(char *out, size_t cap, const char *suffix)
{
   snprintf(out, cap, "%s/cache/home_tiles.bin%s", g_root, suffix);
}

static void atlas_load(uint32_t *tile, uint16_t *raw)
{
   char path[CP_PATH], name[CP_NAME];
   unsigned char head[8];
   unsigned k, n, clears;
   size_t i;
   FILE *f;
   cp_lock();
   clears = g_clears;
   cp_unlock();
   atlas_path(path, sizeof(path), "");
   if (!(f = fopen(path, "rb")))
      return;
   setvbuf(f, NULL, _IONBF, 0);     /* straight into raw, not 1 KB at a time */
   n = fread(head, 1, 8, f) == 8 && !memcmp(head, CP_MAGIC, 4) ? head[4] : 0;
   for (k = 0; k < n && k < CP_ATLAS; k++)
   {
      int at;
      if (fread(name, 1, CP_NAME, f) != CP_NAME || name[CP_NAME - 1] ||
          fread(raw, 2, CP_PIXELS, f) != CP_PIXELS)
         break;
      for (i = 0; i < CP_PIXELS; i++)
         tile[i] = cp_rgba(raw[i]);
      cover_tile_shape(tile + 0, CP_EDGE, CP_EDGE, tile);   /* the corners */
      cp_lock();
      if (clears != g_clears)      /* a game is starting */
      {
         cp_unlock();
         break;
      }
      at = cp_find(name);
      if (at < 0)
         at = cp_claim(name);
      if (at >= 0 && g_s[at].state == S_EMPTY)
         cp_put(at, tile, S_OLD);
      cp_unlock();
   }
   fclose(f);
}

static void atlas_save(const char names[][CP_NAME], unsigned n, uint16_t *raw)
{
   char path[CP_PATH], tmp[CP_PATH];
   unsigned char head[8] = { 'V', 'A', 'T', '1', 0, 0, 0, 0 };
   unsigned k, done = 0;
   size_t i;
   FILE *f;
   int ok;
   atlas_path(path, sizeof(path), "");
   atlas_path(tmp, sizeof(tmp), ".tmp");
   if (!(f = fopen(tmp, "wb")))
      return;
   setvbuf(f, NULL, _IONBF, 0);
   ok = fwrite(head, 1, 8, f) == 8;
   for (k = 0; ok && k < n; k++)
   {
      int at;
      cp_lock();
      at = cp_find(names[k]);
      if (at >= 0 && g_s[at].state == S_READY)
         for (i = 0; i < CP_PIXELS; i++)
         {
            uint32_t p = g_s[at].px[i];
            raw[i] = (uint16_t)(((p & 255) >> 3) | (((p >> 8) & 255) >> 2) << 5 |
                                (((p >> 16) & 255) >> 3) << 11);
         }
      else
         at = -1;
      cp_unlock();
      if (at < 0)
         continue;
      ok = fwrite(names[k], 1, CP_NAME, f) == CP_NAME &&
           fwrite(raw, 2, CP_PIXELS, f) == CP_PIXELS;
      done++;
   }
   head[4] = (unsigned char)done;
   ok = ok && fseek(f, 0, SEEK_SET) == 0 && fwrite(head, 1, 8, f) == 8;
   ok = fclose(f) == 0 && ok;
   /* a cache: losing it costs one slower start, so no copy is kept.  The
    * old one goes first (the card's rename does not replace a file). */
   if (ok && done)
   {
      remove(path);
      ok = rename(tmp, path) == 0;
   }
   if (!ok || !done)
      remove(tmp);
}

/* ---- the thread -------------------------------------------------------- */

static void cp_run(void)
{
   uint32_t *tile = (uint32_t *)malloc(CP_PIXELS * 4);
   uint16_t *raw = (uint16_t *)malloc(CP_PIXELS * 2);
   uint64_t saved_at = 0;
   if (!tile || !raw)
      __atomic_store_n(&g_dead, 1, __ATOMIC_RELAXED);
   while (tile && raw && !__atomic_load_n(&g_quit, __ATOMIC_RELAXED))
   {
      char name[CP_NAME], keep[CP_ATLAS][CP_NAME];
      unsigned i, gen = 0, keep_n = 0;
      int at = -1, old = -1, slow = -1, was = S_EMPTY, atlas, save = 0;
      int sleep_us = 0;
      cp_lock();
      atlas = g_atlas_due && g_want_n;
      if (atlas)
         g_atlas_due = 0;
      cp_unlock();
      if (atlas)
         atlas_load(tile, raw);
      cp_lock();
      /* what is not there first; then last visit's tiles are checked */
      for (i = 0; i < g_want_n; i++)
      {
         at = cp_find(g_want[i]);
         if (at < 0)
            at = cp_claim(g_want[i]);
         if (at >= 0 && g_s[at].state == S_EMPTY)
         {
            if (slow >= 0 && i >= CP_SCREEN)
               at = slow;              /* the screen before what is ahead */
            break;
         }
         if (at >= 0 && g_s[at].state == S_SLOW && slow < 0)
            slow = at;
         if (at >= 0 && g_s[at].state == S_OLD && old < 0)
            old = at;
         at = -1;
      }
      if (at < 0)
         at = slow >= 0 ? slow : old;
      if (at >= 0)
      {
         snprintf(name, sizeof(name), "%s", g_s[at].name);
         gen = g_s[at].gen;
         was = g_s[at].state;
         if (was != S_OLD)
            g_s[at].state = S_LOADING;
      }
      else if (g_keep_dirty && g_keep_n)
      {
         uint64_t now = plat_time_us();
         if (saved_at && now - saved_at < CP_SAVE_GAP_US)
            sleep_us = 500000;
         else
         {
            save = 1;
            g_keep_dirty = 0;
            keep_n = g_keep_n;
            memcpy(keep, g_keep, sizeof(keep));
         }
      }
      cp_unlock();
      if (at >= 0)
      {
         int rc = was == S_SLOW ? -1 : cp_load_thumb(name, tile);
         if (rc != 0 && was != S_EMPTY)
            rc = cp_load_rest(name, tile);
         cp_lock();
         /* the slot may have been cleared or given away meanwhile */
         if (g_s[at].gen == gen && !strcmp(g_s[at].name, name))
         {
            if (rc != 0 && was == S_EMPTY)
               g_s[at].state = S_SLOW;
            else if (rc != 0 || cp_put(at, tile, S_READY) != 0)
               g_s[at].state = S_NONE;
         }
         cp_unlock();
      }
      else if (save)
      {
         atlas_save((const char (*)[CP_NAME])keep, keep_n, raw);
         saved_at = plat_time_us();
      }
      else
         cp_wait((unsigned)sleep_us);
   }
   free(tile);
   free(raw);
}

#ifdef __vita__
static int cp_entry(SceSize argc, void *argv)
{ (void)argc; (void)argv; cp_run(); return 0; }
#else
static void *cp_entry(void *arg) { (void)arg; cp_run(); return NULL; }
#endif

int cover_preload_start(const char *root)
{
   if (g_started)
      return 0;
   if (!root || snprintf(g_root, sizeof(g_root), "%s", root) >=
                   (int)sizeof(g_root))
      return -1;
   g_quit = 0;
   g_atlas_due = g_index_due = 1;
#ifdef __vita__
   g_mtx = sceKernelCreateMutex("cover-preload", 0, 0, NULL);
   g_wake = sceKernelCreateSema("cover-preload-wake", 0, 0, 1, NULL);
   /* below the menu loader (0xB8): the focused game's picture comes first */
   g_thread = sceKernelCreateThread("cover-preload", cp_entry, 0xBC, 0x10000,
                                    0, 0, NULL);
   if (g_mtx < 0 || g_wake < 0 || g_thread < 0 ||
       sceKernelStartThread(g_thread, 0, NULL) < 0)
   {
      if (g_thread >= 0) sceKernelDeleteThread(g_thread);
      if (g_wake >= 0)   sceKernelDeleteSema(g_wake);
      if (g_mtx >= 0)    sceKernelDeleteMutex(g_mtx);
      g_thread = g_wake = g_mtx = -1;
      return -1;
   }
   plat_thread_watch("cover-preload", g_thread);
#else
   if (pthread_create(&g_thread, NULL, cp_entry, NULL) != 0)
      return -1;
#endif
   g_started = 1;
   return 0;
}

/* ---- the calls --------------------------------------------------------- */

void cover_preload_want(const char *const *stems, unsigned n)
{
   unsigned i, m = 0;
   int at, changed = 0;
   if (!g_started)
      return;
   cp_lock();
   for (i = 0; i < n && m < CP_WANT_MAX; i++)
   {
      if (!stems[i] || !stems[i][0] || strlen(stems[i]) >= CP_NAME)
         continue;
      if (m >= g_want_n || strcmp(g_want[m], stems[i]))
      {
         snprintf(g_want[m], CP_NAME, "%s", stems[i]);
         changed = 1;
      }
      m++;
   }
   changed |= m != g_want_n;
   g_want_n = m;
   if (changed)
      for (i = 0; i < m; i++)
         if ((at = cp_find(g_want[i])) >= 0)
            g_s[at].used = ++g_stamp;
   cp_unlock();
   if (changed)
      cp_wake();
}

int cover_preload_get(const char *stem, uint32_t *dst, unsigned *ver)
{
   int at, rc = CP_WAIT;
   if (!g_started || strlen(stem) >= CP_NAME)
      return CP_NONE;
   cp_lock();
   at = cp_find(stem);
   if (at >= 0)
   {
      cp_slot *s = &g_s[at];
      if (s->state == S_NONE)
         rc = CP_NONE;
      else if (s->state == S_READY || s->state == S_OLD)
      {
         if (s->ver == *ver)
            rc = CP_SAME;
         else
         {
            memcpy(dst, s->px, CP_PIXELS * 4);
            *ver = s->ver;
            rc = s->state == S_OLD ? CP_OLD : CP_NEW;
         }
      }
   }
   cp_unlock();
   return rc;
}

int cover_preload_has(const char *stem)
{
   int at, rc;
   if (!g_started || __atomic_load_n(&g_dead, __ATOMIC_RELAXED) ||
       strlen(stem) >= CP_NAME)
      return 0;
   cp_lock();
   at = cp_find(stem);
   rc = at >= 0 ? g_s[at].state != S_NONE : cp_wanted(stem);
   cp_unlock();
   return rc;
}

void cover_preload_changed(const char *stem)
{
   int i;
   if (!g_started || (stem && strlen(stem) >= CP_NAME))
      return;
   cp_lock();
   if (stem)
      g_fresh[g_fresh_n++ % 64] = cp_hash("", stem);
   if (!stem || g_fresh_n % 64 == 0)
      g_index_due = 1;                 /* (or the ring forgets them) */
   for (i = 0; i < CP_SLOTS; i++)
      if (g_s[i].name[0] && (!stem || !strcmp(g_s[i].name, stem)))
      {
         g_s[i].state = S_EMPTY;
         g_s[i].gen++;
      }
   g_keep_dirty = g_keep_n != 0;
   cp_unlock();
   cp_wake();
}

void cover_preload_remember(const char *const *stems, unsigned n)
{
   unsigned i, m = 0;
   int changed = 0;
   if (!g_started)
      return;
   cp_lock();
   for (i = 0; i < n && m < CP_ATLAS; i++)
   {
      if (strlen(stems[i]) >= CP_NAME)
         continue;
      if (m >= g_keep_n || strcmp(g_keep[m], stems[i]))
      {
         memset(g_keep[m], 0, CP_NAME);
         snprintf(g_keep[m], CP_NAME, "%s", stems[i]);
         changed = 1;
      }
      m++;
   }
   changed |= m != g_keep_n;
   g_keep_n = m;
   g_keep_dirty |= changed;
   cp_unlock();
   if (changed)
      cp_wake();
}

void cover_preload_clear(void)
{
   int i;
   if (!g_started)
      return;
   cp_lock();
   g_clears++;
   for (i = 0; i < CP_SLOTS; i++)
   {
      free(g_s[i].px);
      g_s[i].px = NULL;
      g_s[i].name[0] = '\0';
      g_s[i].state = S_EMPTY;
      g_s[i].gen++;
   }
   g_want_n = g_keep_n = 0;
   g_keep_dirty = 0;
   g_atlas_due = g_index_due = 1;
   cp_unlock();
}

void cover_preload_stop(void)
{
   if (!g_started)
      return;
   __atomic_store_n(&g_quit, 1, __ATOMIC_RELAXED);
   cp_wake();
#ifdef __vita__
   {
      SceUInt t = 500000;
      if (sceKernelWaitThreadEnd(g_thread, NULL, &t) < 0)
         return;
      sceKernelDeleteThread(g_thread);
      cover_preload_clear();
      sceKernelDeleteSema(g_wake);
      sceKernelDeleteMutex(g_mtx);
      g_wake = g_mtx = -1;
   }
#else
   pthread_join(g_thread, NULL);
   cover_preload_clear();
#endif
   free(g_idx);
   g_idx = NULL;
   g_idx_n = g_idx_cap = 0;
   g_started = 0;
}
