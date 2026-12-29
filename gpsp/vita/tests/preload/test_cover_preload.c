/* cover_preload.c on a host.  From gpsp/vita:
 *   cc -O1 -g -Wall -I. -I../psp -I../frontend-common tests/preload/test_cover_preload.c \
 *      cover_preload.c ../psp/stb_impl.c -Wl,--wrap=opendir -lm -lpthread -o /tmp/t && /tmp/t
 * (also with -fsanitize=thread / address). */
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "cover_preload.h"
#include "plat.h"

uint64_t plat_time_us(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* how often the folders were listed: on the card that is the slow part */
static int g_lists;
DIR *__real_opendir(const char *p);
DIR *__wrap_opendir(const char *p)
{
   __atomic_add_fetch(&g_lists, 1, __ATOMIC_RELAXED);
   return __real_opendir(p);
}
#define LISTS() __atomic_load_n(&g_lists, __ATOMIC_RELAXED)

#define N 200
static char root[64] = "/tmp/cpXXXXXX";
static uint32_t px[CP_EDGE * CP_EDGE];

static void thumb(const char *stem, unsigned colour)
{
   char p[256];
   unsigned char h[16] = { '5', '6', '5', 'R', 160, 0, 200, 0, 160, 0 };
   int i;
   FILE *f;
   snprintf(p, sizeof(p), "%s/cache/boxart/%s.t2.565", root, stem);
   assert((f = fopen(p, "wb")));
   fwrite(h, 1, 16, f);
   for (i = 0; i < 160 * 200; i++)
   {
      unsigned char c[2] = { colour & 255, colour >> 8 };
      fwrite(c, 1, 2, f);
   }
   fclose(f);
}

/* `name` (with its folder) as a copy of the thumbnail of `stem`, or a PNG */
static void put(const char *name, const char *stem)
{
   static const unsigned char png[] = {      /* 2 x 2, all green */
      0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
      0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x02, 0x00, 0x00, 0x00, 0xfd, 0xd4, 0x9a,
      0x73, 0x00, 0x00, 0x00, 0x19, 0x49, 0x44, 0x41, 0x54, 0x78, 0x01, 0x01, 0x0e, 0x00, 0xf1, 0xff,
      0x00, 0x00, 0xff, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0xff, 0x00, 0x1b, 0xf2,
      0x03, 0xfd, 0xd9, 0x27, 0xab, 0x53, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42,
      0x60, 0x82 };
   char p[256];
   size_t n = sizeof(png);
   static unsigned char b[70000];
   FILE *f;
   memcpy(b, png, sizeof(png));
   if (stem)
   {
      snprintf(p, sizeof(p), "%s/cache/boxart/%s.t2.565", root, stem);
      assert((f = fopen(p, "rb")));
      n = fread(b, 1, sizeof(b), f);
      fclose(f);
   }
   snprintf(p, sizeof(p), "%s/%s", root, name);
   assert((f = fopen(p, "wb")));
   fwrite(b, 1, n, f);
   fclose(f);
}

static void want_range(int from, int n)
{
   static char name[CP_WANT_MAX][16];
   const char *p[CP_WANT_MAX];
   int i;
   for (i = 0; i < n; i++)
   {
      snprintf(name[i], 16, "g%03d", from + i);
      p[i] = name[i];
   }
   cover_preload_want(p, (unsigned)n);
}

/* Waits for the answer to stop being CP_WAIT / CP_OLD. */
static int settle(const char *stem, unsigned *ver)
{
   int i, rc = CP_WAIT;
   for (i = 0; i < 2000; i++)
   {
      *ver = 0;
      rc = cover_preload_get(stem, px, ver);
      if (rc != CP_WAIT && rc != CP_OLD)
         break;
      usleep(1000);
   }
   return rc;
}

#define RED 31
#define GREEN (63 << 5)
#define AT(x, y) px[(y) * CP_EDGE + (x)]

int main(void)
{
   char p[256], q[256], s[16];
   unsigned ver, v2;
   int i, rc;
   const char *keep[2] = { "g000", "g001" };
   struct stat st;

   assert(mkdtemp(root));
   snprintf(p, sizeof(p), "%s/cache", root);
   mkdir(p, 0777);
   snprintf(p, sizeof(p), "%s/cache/boxart", root);
   mkdir(p, 0777);
   snprintf(p, sizeof(p), "%s/boxart", root);
   mkdir(p, 0777);
   for (i = 0; i < N; i++)
   {
      snprintf(s, sizeof(s), "g%03d", i);
      thumb(s, RED);
   }

   assert(cover_preload_start(root) == 0);
   want_range(0, CP_WANT_MAX);
   assert(settle("g000", &ver) == CP_NEW);
   assert((AT(80, 80) & 0xffffff) == 0x0000ff);       /* red, */
   assert((AT(0, 0) >> 24) == 0);                     /* round corners */
   v2 = ver;
   assert(cover_preload_get("g000", px, &v2) == CP_SAME);
   want_range(0, 8);
   assert(settle("g007", &ver) == CP_NEW);
   want_range(8, CP_WANT_MAX);
   assert(settle("g039", &ver) == CP_NEW);
   assert(LISTS() == 0);           /* thumbnails are opened, no folder read */

   /* a game without any cover is the loader's, and is not asked for twice */
   {
      const char *none = "nothing";
      cover_preload_want(&none, 1);
      assert(settle("nothing", &ver) == CP_NONE);
      assert(!cover_preload_has("nothing"));
      assert(LISTS() == 2);        /* now the names are known */
   }

   /* a picture with no thumbnail comes after the covers of the screen; a
    * thumbnail an old version left in boxart/ is the menu loader's to move */
   {
      const char *mix[4] = { "pic", "old", "g050", "g051" };
      put("boxart/pic.png", NULL);
      put("boxart/old.png", NULL);
      put("boxart/old.t2.565", "g000");
      cover_preload_changed(NULL);
      cover_preload_want(mix, 4);
      assert(settle("g051", &ver) == CP_NEW);
      assert(settle("pic", &ver) == CP_NEW);
      assert((AT(80, 80) & 0xffffff) == 0x00ff00);
      assert(settle("old", &ver) == CP_NONE);
      assert(LISTS() == 4);        /* listed again once, after the change */
   }

   /* recently seen are kept; far more than CP_SLOTS later they are gone */
   for (i = 0; i < N; i += 16)
   {
      want_range(i, i + 16 <= N ? 16 : N - i);
      snprintf(s, sizeof(s), "g%03d", (i + 16 <= N ? i + 16 : N) - 1);
      assert(settle(s, &ver) == CP_NEW);
   }
   ver = 0;
   assert(cover_preload_get("g000", px, &ver) == CP_WAIT);
   assert(cover_preload_get("g199", px, &ver) == CP_NEW);
   ver = 0;
   assert(cover_preload_get("g160", px, &ver) == CP_NEW);   /* 40 ago */

   /* a cover written again shows the new picture */
   want_range(0, 8);
   assert(settle("g000", &ver) == CP_NEW);
   thumb("g000", GREEN);
   cover_preload_changed("g000");
   assert(settle("g000", &ver) == CP_NEW);
   assert((AT(80, 80) & 0xffffff) == 0x00ff00);

   /* one that appears later, the folder already listed */
   {
      const char *late = "late";
      cover_preload_want(&late, 1);
      assert(settle("late", &ver) == CP_NONE);
      thumb("late", RED);
      cover_preload_changed("late");
      assert(settle("late", &ver) == CP_NEW);
      /* ...and is still found after many others came and it was let go */
      for (i = 0; i < 100; i++)
      {
         snprintf(s, sizeof(s), "n%03d", i);
         thumb(s, RED);
         cover_preload_changed(s);
      }
      for (i = 0; i < N; i += 16)
      {
         want_range(i, 16);
         snprintf(s, sizeof(s), "g%03d", i + 15 < N ? i + 15 : N - 1);
         assert(settle(s, &ver) == CP_NEW);
      }
      ver = 0;
      assert(cover_preload_get("late", px, &ver) == CP_WAIT);
      cover_preload_want(&late, 1);
      assert(settle("late", &ver) == CP_NEW);
   }

   /* a folder the card will not list is not an empty one */
   {
      const char *v = "vv";
      put("cache/boxart/vv.v565", "g001");
      snprintf(p, sizeof(p), "%s/boxart", root);
      snprintf(q, sizeof(q), "%s/boxart.away", root);
      assert(rename(p, q) == 0 && symlink(p, p) == 0);     /* a loop */
      cover_preload_changed(NULL);
      cover_preload_want(&v, 1);
      assert(settle("vv", &ver) == CP_NEW);
      unlink(p);
      assert(rename(q, p) == 0);
      cover_preload_changed(NULL);
   }

   /* the remembered screen: written, then shown after a clear even before
    * its covers are read (and replaced when they are) */
   want_range(0, 8);
   assert(settle("g001", &ver) == CP_NEW);
   cover_preload_remember(keep, 2);
   snprintf(p, sizeof(p), "%s/cache/home_tiles.bin", root);
   for (i = 0; i < 3000 && stat(p, &st); i++)
      usleep(1000);
   assert(!stat(p, &st) && st.st_size == 8 + 2 * (CP_NAME + CP_EDGE * CP_EDGE * 2));
   cover_preload_stop();
   thumb("g000", RED);              /* changed while the app was closed */
   assert(cover_preload_start(root) == 0);
   usleep(20000);
   ver = 0;
   assert(cover_preload_get("g000", px, &ver) == CP_WAIT);   /* not before asked */
   {
      const char *asked[1] = { "g150" };   /* wakes it; g000 stays unread */
      cover_preload_want(asked, 1);
   }
   for (i = 0, rc = CP_WAIT; i < 2000 && rc == CP_WAIT; i++)
   {
      ver = 0;
      rc = cover_preload_get("g000", px, &ver);
      usleep(100);
   }
   assert(rc == CP_OLD);
   assert((AT(80, 80) & 0xffffff) == 0x00ff00 && (AT(0, 0) >> 24) == 0);
   want_range(0, 2);
   assert(settle("g000", &ver) == CP_NEW);
   assert((AT(80, 80) & 0xffffff) == 0x0000ff);

   /* a damaged atlas is ignored */
   cover_preload_stop();
   assert(truncate(p, 100) == 0);
   assert(cover_preload_start(root) == 0);
   want_range(0, 2);
   assert(settle("g000", &ver) == CP_NEW);

   /* clear while reading */
   for (i = 0; i < 200; i++)
   {
      want_range(i % 100, CP_WANT_MAX);
      if (i % 3 == 0)
         cover_preload_changed(NULL);
      if (i % 5 == 0)
         cover_preload_clear();
      usleep((unsigned)(i % 7) * 100);
   }
   cover_preload_stop();
   snprintf(p, sizeof(p), "rm -rf %s", root);
   if (system(p)) return 1;
   puts("cover_preload: ok");
   return 0;
}
