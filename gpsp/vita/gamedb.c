/* gamedb.c -- see gamedb.h. */
#include "gamedb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char *g_text;               /* the whole file, NUL-terminated lines */
static char **g_line;              /* each record's start, in file order   */
static int g_lines;
static const char **g_names;       /* the C and S records' values, sorted  */
static int g_nnames;

/* gamedb_open_later: the file is read by the first lookup instead of at
 * boot (on the console that was the 907 KB read and a sort of ten thousand
 * names before the game list could show; every lookup is made by a worker
 * thread anyway).  DB_LATER until a lookup claims the read, DB_READING
 * while it reads (the other lookups wait for it), DB_READY after. */
enum { DB_NONE = 0, DB_LATER, DB_READING, DB_READY };
static int g_db_state;
static char g_db_path[1024];
static int g_db_records = -1;
static int db_load(const char *path);

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
static void db_nap(void) { sceKernelDelayThread(1000); }
#else
#include <time.h>
static void db_nap(void)
{
   struct timespec t = { 0, 1000000 };
   nanosleep(&t, NULL);
}
#endif

int gamedb_open_later(const char *path)
{
   if (!path || strlen(path) >= sizeof(g_db_path))
      return -1;
   gamedb_close();
   strcpy(g_db_path, path);
   g_db_records = -1;
   __atomic_store_n(&g_db_state, DB_LATER, __ATOMIC_RELEASE);
   return 0;
}

int gamedb_records(void)
{
   return __atomic_load_n(&g_db_state, __ATOMIC_ACQUIRE) == DB_READY
          ? g_db_records : -1;
}

/* Before any lookup: the data is there, or there is none to wait for. */
static void db_ready(void)
{
   int st = __atomic_load_n(&g_db_state, __ATOMIC_ACQUIRE);
   if (st == DB_READY || st == DB_NONE)
      return;
   if (st == DB_LATER &&
       __atomic_compare_exchange_n(&g_db_state, &st, DB_READING, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
   {
      g_db_records = db_load(g_db_path);
      __atomic_store_n(&g_db_state, DB_READY, __ATOMIC_RELEASE);
      return;
   }
   while (__atomic_load_n(&g_db_state, __ATOMIC_ACQUIRE) == DB_READING)
      db_nap();
}

static void db_free(void)
{
   free(g_names);
   free(g_line);
   free(g_text);
   g_names = NULL;
   g_line = NULL;
   g_text = NULL;
   g_lines = g_nnames = 0;
}

void gamedb_close(void)
{
   free(g_names);
   free(g_line);
   free(g_text);
   g_names = NULL;
   g_line = NULL;
   g_text = NULL;
   g_lines = g_nnames = 0;
   __atomic_store_n(&g_db_state, DB_NONE, __ATOMIC_RELEASE);
}

static int name_cmp(const void *a, const void *b)
{
   return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int gamedb_open(const char *path)
{
   int n;
   gamedb_close();
   n = db_load(path);
   g_db_records = n;
   __atomic_store_n(&g_db_state, DB_READY, __ATOMIC_RELEASE);
   return n;
}

static int db_load(const char *path)
{
   FILE *f;
   long size;
   char *p, *end;
   int n = 0, k = 0;

   f = fopen(path, "rb");
   if (!f)
      return 0;
   if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) <= 0 ||
       size > 16L * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0 ||
       !(g_text = (char *)malloc((size_t)size + 1)))
   {
      fclose(f);
      return 0;
   }
   if (fread(g_text, 1, (size_t)size, f) != (size_t)size)
   {
      fclose(f);
      db_free();
      return 0;
   }
   fclose(f);
   g_text[size] = '\0';
   end = g_text + size;
   for (p = g_text; p < end; p++)
      if (*p == '\n')
         n++;
   g_line = (char **)malloc(((size_t)n + 1) * sizeof(char *));
   g_names = (const char **)malloc(((size_t)n + 1) * sizeof(char *));
   if (!g_line || !g_names)
   {
      db_free();
      return 0;
   }
   /* each line: "<key>\t<value>" -> "<key>\0<value>\0" */
   for (p = g_text; p < end;)
   {
      char *nl = memchr(p, '\n', (size_t)(end - p));
      char *tab;
      if (!nl)
         nl = end;
      *nl = '\0';
      tab = strchr(p, '\t');
      if (tab && tab > p)
      {
         *tab = '\0';
         g_line[g_lines++] = p;
         if (*p == 'C' || *p == 'S')
            g_names[k++] = tab + 1;
      }
      p = nl + 1;
   }
   g_nnames = k;
   qsort(g_names, (size_t)g_nnames, sizeof(char *), name_cmp);
   return g_lines;
}

static const char *lookup(const char *key)
{
   db_ready();
   int lo = 0, hi = g_lines - 1;
   while (lo <= hi)
   {
      int mid = (lo + hi) / 2;
      int c = strcmp(g_line[mid], key);
      if (!c)
         return g_line[mid] + strlen(g_line[mid]) + 1;
      if (c < 0)
         lo = mid + 1;
      else
         hi = mid - 1;
   }
   return NULL;
}

static void copy_out(char *out, size_t cap, const char *s)
{
   size_t n;
   if (!out || !cap)
      return;
   n = strlen(s);
   if (n >= cap)
      n = cap - 1;
   memcpy(out, s, n);
   out[n] = '\0';
}

int gamedb_get(const char *key, char *out, size_t cap)
{
   const char *v = key ? lookup(key) : NULL;
   if (!v)
      return 0;
   copy_out(out, cap, v);
   return 1;
}

int gamedb_known_name(const char *name)
{
   int lo, hi;
   db_ready();
   lo = 0;
   hi = g_nnames - 1;
   if (!name)
      return 0;
   while (lo <= hi)
   {
      int mid = (lo + hi) / 2;
      int c = strcmp(g_names[mid], name);
      if (!c)
         return 1;
      if (c < 0)
         lo = mid + 1;
      else
         hi = mid - 1;
   }
   return 0;
}

void gamedb_base_title(const char *name, char *out, size_t cap)
{
   char t[256];
   const char *par, *brk;
   size_t n, i;

   if (!out || !cap)
      return;
   out[0] = '\0';
   if (!name)
      return;
   par = strstr(name, " (");
   brk = strstr(name, " [");
   if (brk && (!par || brk < par))
      par = brk;
   n = par ? (size_t)(par - name) : strlen(name);
   if (n >= sizeof(t))
      n = sizeof(t) - 1;
   memcpy(t, name, n);
   t[n] = '\0';
   while (n && t[n - 1] == ' ')
      t[--n] = '\0';
   {
      const char *s = t;
      while (*s == ' ')
         s++;
      memmove(t, s, strlen(s) + 1);
      n = strlen(t);
   }
   /* the first ", The" / ", A" / ", An" that ends the title or a " - "
    * part of it goes back in front */
   for (i = 0; i + 2 < n; i++)
   {
      static const char *const art[3] = { "The", "A", "An" };
      int a;
      if (t[i] != ',' || t[i + 1] != ' ')
         continue;
      for (a = 0; a < 3; a++)
      {
         size_t l = strlen(art[a]);
         const char *after = t + i + 2 + l;
         if (strncmp(t + i + 2, art[a], l) == 0 &&
             (*after == '\0' || strncmp(after, " - ", 3) == 0))
         {
            char r[300];
            t[i] = '\0';
            snprintf(r, sizeof(r), "%s %s%s", art[a], t, after);
            copy_out(out, cap, r);
            return;
         }
      }
   }
   copy_out(out, cap, t);
}

/* U+00C0..U+00FF: the letter an accented one is, as NFKD takes it apart;
 * 0 for those it leaves whole (Æ, Ð, ×, Ø, Þ, ß, æ, ð, ÷, ø, þ). */
static const char g_fold[65] =
   "AAAAAA\0CEEEEIIII\0NOOOOO\0\0UUUUY\0\0aaaaaa\0ceeeeiiii\0nooooo\0\0uuuuy\0y";

void gamedb_title_key(const char *title, char *out, size_t cap)
{
   char k[300];
   size_t n = 0;
   const unsigned char *p = (const unsigned char *)title;

   if (!out || !cap)
      return;
   out[0] = '\0';
   if (!title)
      return;
   while (*p && n + 8 < sizeof(k))
   {
      unsigned c = *p++;
      char ch = 0;
      if (c == '&')
      {
         if (n && k[n - 1] != ' ')
            k[n++] = ' ';
         k[n++] = 'a'; k[n++] = 'n'; k[n++] = 'd';
         k[n++] = ' ';
         continue;
      }
      if (c >= 0x80)
      {
         /* UTF-8: a Latin-1 letter folds, anything else is a gap */
         if (c == 0xC3 && (*p & 0xC0) == 0x80)
         {
            ch = g_fold[(*p & 0x3F) | 0x00];
            p++;
         }
         else
            while ((*p & 0xC0) == 0x80)
               p++;
      }
      else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))
         ch = (char)c;
      else if (c >= 'A' && c <= 'Z')
         ch = (char)(c - 'A' + 'a');
      if (ch >= 'A' && ch <= 'Z')
         ch = (char)(ch - 'A' + 'a');
      if (ch)
         k[n++] = ch;
      else if (n && k[n - 1] != ' ')
         k[n++] = ' ';
   }
   while (n && k[n - 1] == ' ')
      n--;
   k[n] = '\0';
   {
      const char *s = k;
      size_t len = n;
      if (len >= 4 && strncmp(s, "the ", 4) == 0)
      {
         s += 4;
         len -= 4;
      }
      if (len >= 4 && strcmp(s + len - 4, " the") == 0)
         len -= 4;
      if (len >= cap)
         len = cap - 1;
      memmove(out, s, len);
      out[len] = '\0';
   }
}

/* A description is filed per console (U<letter><title key>, make_gamedb.py): it
 * is only the one of an article Wikidata lists for that console. */
static int blurb_find(char sys, const char *name, char *out, size_t cap)
{
   /* a file named the way people say it ("Pokemon - Emerald") misses the
    * word No-Intro adds: tried with each of them, and without */
   static const char *const more[4] = { "", " version", " edition", NULL };
   char base[256], key[300], art[256], wkey[300];
   int t;

   db_ready();
   if (!name || !g_lines)
      return 0;
   gamedb_base_title(name, base, sizeof(base));
   key[0] = 'U';
   key[1] = sys;
   gamedb_title_key(base, key + 2, sizeof(key) - 16);
   if (!key[2])
      return 0;
   for (t = 0; more[t]; t++)
   {
      size_t n = strlen(key);
      strcat(key, more[t]);
      if (gamedb_get(key, art, sizeof(art)))
      {
         snprintf(wkey, sizeof(wkey), "W%s", art);
         return gamedb_get(wkey, out, cap);
      }
      key[n] = '\0';
   }
   return 0;
}

int gamedb_blurb_sys(char sys, const char *name, char *out, size_t cap)
{
   /* the console's own games first, then the one it plays as well: a Game Boy
    * game on the Color, a WonderSwan one on the Color, a Disk System game that
    * is also on the NES, a Game Gear game in a .sms file */
   const char *partner = sys == 'B' ? "C" : sys == 'C' ? "B" : sys == 'G' ? "H"
                       : sys == 'H' ? "G" : sys == 'F' ? "E" : sys == 'J' ? "K" : "";
   if (!sys)
      return 0;
   if (blurb_find(sys, name, out, cap))
      return 1;
   return *partner && blurb_find(*partner, name, out, cap);
}

int gamedb_blurb(const char *name, char *out, size_t cap)
{
   const char *c;
   for (c = "ABCDEFGHIJKLM"; *c; c++)
      if (blurb_find(*c, name, out, cap))
         return 1;
   return 0;
}

int gamedb_name_by_code(const char code[4], char *out, size_t cap)
{
   char key[8];
   int i;
   key[0] = 'S';
   for (i = 0; i < 4; i++)
      key[1 + i] = code[i];
   key[5] = '\0';
   return gamedb_get(key, out, cap);
}

int gamedb_name_by_crc(uint32_t crc, char *out, size_t cap)
{
   char key[12];
   snprintf(key, sizeof(key), "C%08X", (unsigned)crc);
   return gamedb_get(key, out, cap);
}

int gamedb_name_loose(char sys, const char *name, char *out, size_t cap)
{
   char base[256], key[300], sq[300];
   size_t i, n = 0;
   if (!name || !out || !cap)
      return 0;
   gamedb_base_title(name, base, sizeof(base));
   gamedb_title_key(base, key, sizeof(key));
   sq[n++] = 'N';
   sq[n++] = sys;
   for (i = 0; key[i] && n + 1 < sizeof(sq); i++)
      if (key[i] != ' ')
         sq[n++] = key[i];
   sq[n] = '\0';
   if (n <= 2)
      return 0;
   if (gamedb_get(sq, out, cap))
      return 1;
   /* "Zelda - A Link to the Past" for "Legend of Zelda, The - ..." */
   if (!strncmp(sq + 2, "zelda", 5) && n + 8 < sizeof(sq))
   {
      memmove(sq + 2 + 8, sq + 2, n - 2 + 1);
      memcpy(sq + 2, "legendof", 8);
      return gamedb_get(sq, out, cap);
   }
   return 0;
}

int gamedb_read_code(const char *path, char code[4])
{
   unsigned char b[4];
   FILE *f = path ? fopen(path, "rb") : NULL;
   int i, ok;
   if (!f)
      return 0;
   ok = fseek(f, 0xAC, SEEK_SET) == 0 && fread(b, 1, 4, f) == 4;
   fclose(f);
   if (!ok)
      return 0;
   for (i = 0; i < 4; i++)
   {
      if (!((b[i] >= 'A' && b[i] <= 'Z') || (b[i] >= '0' && b[i] <= '9')))
         return 0;
      code[i] = (char)b[i];
   }
   return 1;
}

int gamedb_name_by_header(const char *path, char *out, size_t cap)
{
   char code[4], key[8], size[24];
   long have = -1;
   FILE *f;
   if (!gamedb_read_code(path, code))
      return 0;
   snprintf(key, sizeof(key), "Z%.4s", code);
   if (!gamedb_get(key, size, sizeof(size)))
      return 0;
   f = fopen(path, "rb");
   if (f)
   {
      if (fseek(f, 0, SEEK_END) == 0)
         have = ftell(f);
      fclose(f);
   }
   if (have < 0 || (unsigned long)have * 2 < strtoul(size, NULL, 10))
      return 0;
   return gamedb_name_by_code(code, out, cap);
}

/* What a Genesis / Mega Drive file is (see gamedb.h).  `size` is the file's
 * length; `path` only gives the extension (.smd: the SMD rule without its
 * AA BB marker). */
static int md_kind_of(FILE *f, long size, const char *path)
{
   unsigned char h[0x104];
   const char *ext = path ? strrchr(path, '.') : NULL;
   int has_sega, smd_size, smd_mark;
   if (size < 0x104 || fseek(f, 0, SEEK_SET) != 0 ||
       fread(h, 1, sizeof(h), f) != sizeof(h))
      return GAMEDB_MD_NONE;
   /* a Sega CD disc's data track (a cooked .bin or .iso) has the Genesis "SEGA" at 0x100 too, after "SEGADISCSYSTEM": it is a Sega CD game */
   if (!memcmp(h, "SEGADISCSYSTEM  ", 16))
      return GAMEDB_MD_CD;
   has_sega = !memcmp(h + 0x100, "SEGA", 4);
   smd_size = size >= 512 + 16384 && size % 16384 == 512;
   smd_mark = h[8] == 0xAA && h[9] == 0xBB;
   if (has_sega)
   {
      unsigned char t[8];
      if (fseek(f, 0x100, SEEK_SET) == 0 && fread(t, 1, 8, f) == 8 &&
          !memcmp(t, "SEGA 32X", 8))
         return GAMEDB_MD_32X;
      return GAMEDB_MD_PLAIN;
   }
   if (smd_size && (smd_mark || (ext && !strcasecmp(ext, ".smd"))))
      return GAMEDB_MD_SMD;
   return GAMEDB_MD_NONE;
}

static uint32_t g_crc_tab[4][256];
static int g_crc_state; /* 0 = uninit, 1 = building, 2 = ready */

static void crc32_init_tabs(void)
{
   int expect;
   uint32_t i, j;
   if (__atomic_load_n(&g_crc_state, __ATOMIC_ACQUIRE) == 2)
      return;
   expect = 0;
   if (__atomic_compare_exchange_n(&g_crc_state, &expect, 1, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
   {
      for (i = 0; i < 256; i++)
      {
         uint32_t v = i;
         for (j = 0; j < 8; j++)
            v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
         g_crc_tab[0][i] = v;
      }
      for (i = 0; i < 256; i++)
      {
         uint32_t v = g_crc_tab[0][i];
         g_crc_tab[1][i] = (v >> 8) ^ g_crc_tab[0][v & 0xFF];
         v = g_crc_tab[1][i];
         g_crc_tab[2][i] = (v >> 8) ^ g_crc_tab[0][v & 0xFF];
         v = g_crc_tab[2][i];
         g_crc_tab[3][i] = (v >> 8) ^ g_crc_tab[0][v & 0xFF];
      }
      __atomic_store_n(&g_crc_state, 2, __ATOMIC_RELEASE);
      return;
   }
   while (__atomic_load_n(&g_crc_state, __ATOMIC_ACQUIRE) != 2)
      ;
}

static uint32_t crc32_update(uint32_t c, const unsigned char *p, size_t n)
{
   while (n >= 4)
   {
      uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                   ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
      c ^= w;
      c = g_crc_tab[3][c & 0xFF] ^ g_crc_tab[2][(c >> 8) & 0xFF] ^
          g_crc_tab[1][(c >> 16) & 0xFF] ^ g_crc_tab[0][c >> 24];
      p += 4;
      n -= 4;
   }
   while (n--)
      c = g_crc_tab[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
   return c;
}

static int file_crc(const char *path, uint32_t *crc, volatile const int *abort,
                     int (*cancel)(void), int mode)
{
   unsigned char fallback[4096];
   unsigned char *heap_buf = NULL;
   unsigned char *buf = fallback;
   size_t buf_cap = sizeof(fallback);
   uint32_t c = 0xFFFFFFFFu;
   FILE *f;
   size_t got;
   unsigned long limit = 0;      /* mode 2: bytes of PRG + CHR to hash (0 = to the end) */
   long md_skip = 0;             /* mode 4: a copier header to leave out */

   crc32_init_tabs();
   f = path ? fopen(path, "rb") : NULL;
   if (!f)
      return -1;
   if (mode == 2)
   {
      /* NES: the iNES header (16 bytes, "NES\x1a") and its 512-byte trainer
       * (flag 6 bit 2) are no part of the cartridge the No-Intro CRCs are of;
       * a Famicom Disk System file may carry the 16-byte "FDS\x1a" header of
       * fwNES; UNIF and anything else is hashed whole. */
      unsigned char h[16];
      size_t skip = 0;
      if (fread(h, 1, 16, f) == 16)
      {
         if (!memcmp(h, "NES\x1a", 4))
         {
            /* the declared sizes bound the hash: bytes after CHR are no part of the
             * cartridge (iNES 1: 16 KiB and 8 KiB units; NES 2.0: 12-bit units, or the
             * exponent form when the high nibble is 15) */
            unsigned long prg, chr;
            int v2 = (h[7] & 0x0C) == 0x08;
            skip = 16 + ((h[6] & 4) ? 512 : 0);
            prg = h[4] | (v2 ? (unsigned long)(h[9] & 0x0F) << 8 : 0);
            chr = h[5] | (v2 ? (unsigned long)(h[9] >> 4) << 8 : 0);
            if (v2 && (h[9] & 0x0F) == 0x0F)
               prg = (1ul << (h[4] >> 2)) * ((h[4] & 3) * 2 + 1);
            else
               prg *= 16384ul;
            if (v2 && (h[9] >> 4) == 0x0F)
               chr = (1ul << (h[5] >> 2)) * ((h[5] & 3) * 2 + 1);
            else
               chr *= 8192ul;
            if (prg + chr > 0 && prg + chr < (64ul << 20))
               limit = prg + chr;
         }
         else if (!memcmp(h, "FDS\x1a", 4))
            skip = 16;
      }
      if (fseek(f, (long)skip, SEEK_SET) != 0)
      {
         fclose(f);
         return -1;
      }
   }
   else if (mode == 3 || mode == 4)
   {
      long size;
      int smd = 0;
      if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0)
      {
         fclose(f);
         return -1;
      }
      if (mode == 3)
         smd = md_kind_of(f, size, path) == GAMEDB_MD_SMD;
      else if (size % 16384 == 512)
         md_skip = 512;       /* a Master System family copier header */
      if (smd)
      {
         /* SMD: a 512-byte header, then 16 KiB blocks with the odd bytes in
          * the first half and the even bytes in the second (Genesis Plus GX
          * loadrom.c deinterleave_block), hashed as the plain ROM */
         unsigned char *smd_mem = (unsigned char *)malloc(32768);
         unsigned char *blk, *out;
         long left = size - 512;
         if (!smd_mem || fseek(f, 512, SEEK_SET) != 0)
         {
            free(smd_mem);
            fclose(f);
            return -1;
         }
         blk = smd_mem;
         out = smd_mem + 16384;
         while (left >= 16384)
         {
            int i;
            if ((abort && *abort) || (cancel && cancel()) ||
                fread(blk, 1, 16384, f) != 16384)
            {
               free(smd_mem);
               fclose(f);
               return -1;
            }
            for (i = 0; i < 8192; i++)
            {
               out[i * 2 + 0] = blk[8192 + i];
               out[i * 2 + 1] = blk[i];
            }
            c = crc32_update(c, out, 16384);
            left -= 16384;
         }
         free(smd_mem);
         fclose(f);
         *crc = c ^ 0xFFFFFFFFu;
         return 0;
      }
      if (fseek(f, md_skip, SEEK_SET) != 0)
      {
         fclose(f);
         return -1;
      }
   }
   else if (mode == 1)
   {
      long size;
      if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
          fseek(f, (size % 1024) == 512 ? 512 : 0, SEEK_SET) != 0)
      {
         fclose(f);
         return -1;
      }
   }
   heap_buf = (unsigned char *)malloc(128 * 1024);
   if (heap_buf)
   {
      buf = heap_buf;
      buf_cap = 128 * 1024;
   }
   for (;;)
   {
      if ((abort && *abort) || (cancel && cancel()))
      {
         free(heap_buf);
         fclose(f);
         return -1;
      }
      size_t want = buf_cap;
      if (mode == 2 && limit && limit < want)
         want = (size_t)limit;
      got = fread(buf, 1, want, f);
      if (!got)
         break;
      c = crc32_update(c, buf, got);
      if (mode == 2 && limit)
      {
         limit -= got;
         if (!limit)
            break;
      }
   }
   if (ferror(f))
   {
      free(heap_buf);
      fclose(f);
      return -1;
   }
   free(heap_buf);
   fclose(f);
   *crc = c ^ 0xFFFFFFFFu;
   return 0;
}

int gamedb_file_crc(const char *path, uint32_t *crc, volatile const int *abort)
{
   return file_crc(path, crc, abort, NULL, 0);
}

int gamedb_file_crc_cancel(const char *path, uint32_t *crc, int (*abort)(void))
{
   return file_crc(path, crc, NULL, abort, 0);
}

int gamedb_snes_crc_cancel(const char *path, uint32_t *crc, int (*abort)(void))
{
   return file_crc(path, crc, NULL, abort, 1);
}

int gamedb_nes_crc_cancel(const char *path, uint32_t *crc, int (*abort)(void))
{
   return file_crc(path, crc, NULL, abort, 2);
}

int gamedb_md_crc_cancel(const char *path, uint32_t *crc, int (*abort)(void))
{
   return file_crc(path, crc, NULL, abort, 3);
}

int gamedb_sms_crc_cancel(const char *path, uint32_t *crc, int (*abort)(void))
{
   return file_crc(path, crc, NULL, abort, 4);
}

int gamedb_md_rom_kind(const char *path)
{
   FILE *f = path ? fopen(path, "rb") : NULL;
   long size;
   int kind = GAMEDB_MD_NONE;
   if (!f)
      return GAMEDB_MD_NONE;
   if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) >= 0)
      kind = md_kind_of(f, size, path);
   fclose(f);
   return kind;
}

int gamedb_md_head_ok(const unsigned char *h, unsigned n, unsigned long size)
{
   /* as md_kind_of for a ".bin" (no ".smd" leniency): plain, not 32X, or SMD with its marker */
   if (!h || n < 0x108 || size < 0x104)
      return 0;
   if (!memcmp(h, "SEGADISCSYSTEM  ", 16))
      return 0;                            /* a Sega CD disc */
   if (!memcmp(h + 0x100, "SEGA", 4))
      return memcmp(h + 0x100, "SEGA 32X", 8) != 0;
   return size >= 512 + 16384 && size % 16384 == 512 && h[8] == 0xAA && h[9] == 0xBB;
}

int gamedb_md_accept(const char *path)
{
   const char *ext = path ? strrchr(path, '.') : NULL;
   if (!ext)
      return 0;
   if (!strcasecmp(ext, ".md") || !strcasecmp(ext, ".gen") ||
       !strcasecmp(ext, ".smd") || !strcasecmp(ext, ".68k"))
      return 1;
   if (!strcasecmp(ext, ".bin"))
   {
      int k;
      /* a track file of a disc ("Game (Track 02).bin", the way Redump and most rippers name them): never a Mega Drive ROM, and a Sega CD folder
       * holds dozens of them: not opened. (A track file named another way is opened once and refused by its content below.) */
      const char *base = path, *q, *tr;
      for (q = path; *q; q++)
         if (*q == '/' || *q == ':' || *q == '\\')
            base = q + 1;
      tr = strstr(base, "(Track ");
      if (tr && tr[7] >= '0' && tr[7] <= '9')
      {
         const char *d = tr + 7;                  /* only "(Track NN).bin" at the very end of the name */
         while (*d >= '0' && *d <= '9')
            d++;
         if (d[0] == ')' && !strcasecmp(d + 1, ".bin"))
            return 0;
      }
      k = gamedb_md_rom_kind(path);
      return k == GAMEDB_MD_PLAIN || k == GAMEDB_MD_SMD;
   }
   return 0;
}
