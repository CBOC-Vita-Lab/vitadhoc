/* pk_rename: VitaSDK's rename() removes the destination FIRST (sceIoRemove, then sceIoRename) and does it even
 * when the source does not exist. So every "put the set-aside copy back" (rename(x.old, x)) with no x.old, after
 * a stat or fopen of x that failed for some other reason, deleted the good file. Linked in with -Wl,--wrap=rename:
 * a missing source leaves the destination alone. An existing source behaves as before. MIT licence. */
#include <sys/stat.h>

int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to);

int __wrap_rename(const char *from, const char *to)
{
#ifndef PK_RENAME_NO_GUARD
	struct stat st;
	if (stat(from, &st) != 0) return -1;   /* errno is stat's (ENOENT): what rename itself would report */
#endif
	return __real_rename(from, to);
}
