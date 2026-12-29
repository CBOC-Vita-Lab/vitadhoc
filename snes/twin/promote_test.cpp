/* frontend/promote.h under a rename() like the Vita's, with a power cut after every file operation. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static int g_ops_left = 1000;      /* file operations until the power goes */
static int cut_unlink(const char *p) { return g_ops_left-- > 0 ? unlink(p) : -1; }
static int vita_rename(const char *from, const char *to)
{
	struct stat st;
	if (stat(from, &st) != 0) return -1;            /* playerkit/vita/pk_rename.c */
	cut_unlink(to);                                 /* newlib: destination first */
	if (g_ops_left-- <= 0) return -1;
	return link(from, to) == 0 && unlink(from) == 0 ? 0 : -1;
}
static int g_stat_errno;           /* the card does not answer: stat fails with this */
static int card_stat(const char *p, struct stat *st) { if (g_stat_errno) { errno = g_stat_errno; return -1; } return stat(p, st); }
#define stat(p, s) card_stat(p, s)
#define rename vita_rename
#define remove cut_unlink
#include "../frontend/promote.h"
#undef stat
#undef rename
#undef remove

static void put(const char *p, const char *s) { FILE *f = fopen(p, "wb"); fputs(s, f); fclose(f); }
static std::string get(const char *p)
{
	char b[16] = "";
	FILE *f = fopen(p, "rb");
	if (!f) return "";
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	return std::string(b, n);
}

int main()
{
	int fails = 0;
	for (int cut = 0; cut <= 6; cut++) {
		unlink("pm.srm"); unlink("pm.srm.tmp"); unlink("pm.srm.old");
		put("pm.srm", "old"); put("pm.srm.tmp", "new");
		g_ops_left = cut;
#ifdef PLAIN_RENAME      /* what the code did before: rename over the save, move aside only if refused */
		vita_rename("pm.srm.tmp", "pm.srm");
#else
		promote("pm.srm.tmp", "pm.srm");
#endif
		g_ops_left = 1000;                             /* next start */
		recover_aside("pm.srm");
		std::string s = get("pm.srm");
		if (s != "old" && s != "new") { printf("FAIL: power cut after %d operations: no save\n", cut); fails++; }
		if (cut == 6 && s != "new") { printf("FAIL: the write without a cut did not land\n"); fails++; }
	}
	/* every state a cut can leave behind, then a start, then the next save, cut anywhere: a whole save each time, never one older than what was there */
	for (int st = 0; st < 8; st++)
		for (int cut = 0; cut <= 7; cut++) {
			const bool main_ = st & 1, old = st & 2, tmp = st & 4;
			unlink("pm.srm"); unlink("pm.srm.tmp"); unlink("pm.srm.old");
			if (main_) put("pm.srm", "main");
			if (old) put("pm.srm.old", "aside");
			if (tmp) put("pm.srm.tmp", "junk");        /* never taken: it may be half a file */
			g_ops_left = 1000;
			recover_aside("pm.srm");
			const std::string have = get("pm.srm");
			if (have != (main_ ? "main" : old ? "aside" : "")) { printf("FAIL: state %d recovers \"%s\"\n", st, have.c_str()); fails++; }
			put("pm.srm.tmp", "next");
			g_ops_left = cut;
			promote("pm.srm.tmp", "pm.srm");
			g_ops_left = 1000;
			recover_aside("pm.srm");
			const std::string s = get("pm.srm");
			if (s != "next" && s != have) { printf("FAIL: state %d, cut %d: \"%s\"\n", st, cut, s.c_str()); fails++; }
		}
	/* the card does not answer: nothing is touched, and nothing is "recovered" over the save */
	unlink("pm.srm.old");
	put("pm.srm", "main"); put("pm.srm.tmp", "next");
	g_stat_errno = EIO;
	if (promote("pm.srm.tmp", "pm.srm")) { puts("FAIL: a write without a card"); fails++; }
	put("pm.srm.old", "aside");
	recover_aside("pm.srm");
	g_stat_errno = 0;
	if (get("pm.srm") != "main" || get("pm.srm.tmp") != "next") { puts("FAIL: the save was touched while the card did not answer"); fails++; }
	unlink("pm.srm"); unlink("pm.srm.tmp"); unlink("pm.srm.old");
	printf("promote_test: %s\n", fails ? "FAILED" : "ok");
	return fails != 0;
}
