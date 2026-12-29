/* A list the card will not open is not an empty list: it is never saved over.
 * From gpsp:
 *   gcc -Ivita -Ifrontend-common vita/tests/playlog/test_load_error.c \
 *       vita/play_log.c vita/i18n.c frontend-common/fe_collect.c -o /tmp/t && /tmp/t
 * (the card's error is a symlink to itself: open fails, and not with ENOENT) */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "play_log.h"
#include "fe_collect.h"
void fe_evt(const char *f, ...) { (void)f; }
int main(void)
{
   char dir[] = "/tmp/plXXXXXX", a[64], b[64];
   static fe_coll c;
   struct stat st;
   assert(mkdtemp(dir));
   snprintf(a, sizeof(a), "%s/playlog.txt", dir);
   snprintf(b, sizeof(b), "%s/collections.txt", dir);
   assert(play_log_load(a) == 0);                /* no file: an empty list */
   assert(fe_coll_load(&c, b) == 0 && !c.unread);
   assert(symlink(a, a) == 0 && symlink(b, b) == 0);
   assert(play_log_load(a) < 0);
   assert(play_log_add("x.gba", 1000, 5, 1) == 0);
   assert(play_log_save() < 0);
   assert(fe_coll_load(&c, b) < 0 && c.unread);
   assert(fe_coll_save(&c, b) != 0);
   assert(lstat(a, &st) == 0 && S_ISLNK(st.st_mode));   /* untouched */
   assert(lstat(b, &st) == 0 && S_ISLNK(st.st_mode));
   unlink(a); unlink(b); rmdir(dir);
   puts("load errors: ok");
   return 0;
}
