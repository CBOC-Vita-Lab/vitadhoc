/* rename() as VitaSDK's newlib has it (destination removed first), under the wrapper the console builds link in. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int __wrap_rename(const char *from, const char *to);

int __real_rename(const char *from, const char *to)
{
	if (strcmp(from, to) == 0) return 0;
	if (unlink(to) != 0) rmdir(to);
	return rename(from, to);
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void put(const char *p, const char *s) { FILE *f = fopen(p, "wb"); fputs(s, f); fclose(f); }
static int holds(const char *p, const char *s)
{
	char b[32] = "";
	FILE *f = fopen(p, "rb");
	if (!f) return 0;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	return n == strlen(s) && memcmp(b, s, n) == 0;
}

int main(void)
{
	remove("rg.sav"); remove("rg.old"); remove("rg.tmp");
	/* a restore of a copy that is not there must not take the save with it */
	put("rg.sav", "save");
	errno = 0;
	CHECK(__wrap_rename("rg.old", "rg.sav") == -1);
	CHECK(errno == ENOENT);
	CHECK(holds("rg.sav", "save"));
	/* an existing source moves as before, over an existing destination too */
	put("rg.tmp", "new");
	CHECK(__wrap_rename("rg.tmp", "rg.sav") == 0);
	CHECK(holds("rg.sav", "new"));
	CHECK(access("rg.tmp", F_OK) != 0);
	CHECK(__wrap_rename("rg.sav", "rg.old") == 0);
	CHECK(holds("rg.old", "new"));
	CHECK(__wrap_rename("rg.none", "rg.gone") == -1);
	/* a file onto itself, and folders */
	CHECK(__wrap_rename("rg.old", "rg.old") == 0);
	CHECK(holds("rg.old", "new"));
	mkdir("rg.dir", 0777); rmdir("rg.dir2");
	CHECK(__wrap_rename("rg.nodir", "rg.dir") == -1);
	CHECK(access("rg.dir", F_OK) == 0);
	CHECK(__wrap_rename("rg.dir", "rg.dir2") == 0);
	CHECK(access("rg.dir2", F_OK) == 0);
	rmdir("rg.dir2");
	remove("rg.sav"); remove("rg.old");
	printf("rename_guard: %s\n", fails ? "FAILED" : "ok");
	return fails != 0;
}
