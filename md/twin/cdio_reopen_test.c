/* cd_hw/cdio.c after the system took the disc's descriptors away (a Vita after sleep): the reads still return the file's bytes.
 * Linux only: the descriptors are broken by putting a write-only /dev/null on their numbers, so pread fails with EBADF.
 *   cc -O1 -I../core -I../core/cd_hw ... cdio_reopen_test.c ../core/cd_hw/cdio.c -lpthread   (see selftest.sh) */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "thread_ops.h"
#include "cdio.h"
#include "libchdr/chd.h"
#include "zlib.h"

/* the CHD half of cdio.c is not used here */
chd_error chd_open_core_file(core_file *f, int mode, chd_file *parent, chd_file **chd) { (void)f; (void)mode; (void)parent; *chd = NULL; return CHDERR_INVALID_FILE; }
void chd_close(chd_file *chd) { (void)chd; }
chd_error chd_read(chd_file *chd, uint32_t hunk, void *buf) { (void)chd; (void)hunk; (void)buf; return CHDERR_READ_ERROR; }
const chd_header *chd_get_header(chd_file *chd) { (void)chd; return NULL; }
int inflateInit_(z_streamp s, const char *v, int n) { (void)s; (void)v; (void)n; return -1; }
int inflateInit2_(z_streamp s, int w, const char *v, int n) { (void)s; (void)w; (void)v; (void)n; return -1; }
int inflate(z_streamp s, int f) { (void)s; (void)f; return -1; }
int inflateEnd(z_streamp s) { (void)s; return 0; }
uLong crc32(uLong c, const Bytef *p, uInt n) { (void)p; (void)n; return c; }

static void *s_new(void *u) { (void)u; sem_t *s = malloc(sizeof *s); sem_init(s, 0, 0); return s; }
static void s_del(void *u, void *s) { (void)u; sem_destroy(s); free(s); }
static void s_post(void *u, void *s) { (void)u; sem_post(s); }
static void s_wait(void *u, void *s) { (void)u; sem_wait(s); }
static pthread_t th;
static void (*thfn)(void *);
static void *tramp(void *a) { thfn(a); return NULL; }
static int t_spawn(void *u, int id, void (*fn)(void *), void *arg) { (void)u; (void)id; thfn = fn; return pthread_create(&th, NULL, tramp, arg); }
static void t_end(void *u, int id) { (void)u; (void)id; pthread_join(th, NULL); }
static void t_yield(void *u) { (void)u; sched_yield(); }

static const char *PATH = "cdio_reopen.bin", *AWAY = "cdio_reopen.away";
static void break_fds(void)
{
	char link[64], to[4096], want[4096];
	int fd, null_fd = open("/dev/null", O_WRONLY), n = 0;
	if (!realpath(PATH, want)) exit(2);
	for (fd = 3; fd < 64; fd++) {
		snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
		ssize_t len = readlink(link, to, sizeof to - 1);
		if (len <= 0 || fd == null_fd) continue;
		to[len] = 0;
		if (!strcmp(to, want)) { dup2(null_fd, fd); n++; }
	}
	close(null_fd);
	{ static int any; any |= n; if (!any) { puts("cdio_reopen_test: nothing to break"); exit(2); } }
}

#define SIZE (64 * 2352)
static unsigned char want[SIZE], got[SIZE];
static int fails;
static void check(cdio_file *f, long off, const char *what)
{
	memset(got, 0, 2352);
	cdio_seek(f, off, SEEK_SET);
	size_t n = cdio_read(got, 1, 2352, f);
	if (n != 2352 || memcmp(got, want + off, 2352)) { printf("FAIL %s: read %zu\n", what, n); fails++; }
}

/* the card itself is gone (no open works) and comes back after a while */
static void *card_back(void *a) { usleep(*(unsigned *)a); rename(AWAY, PATH); return NULL; }
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(void)
{
	static md_thread_ops ops = { NULL, s_new, s_del, s_post, s_wait, t_spawn, t_end, t_yield, NULL, NULL };
	int i, threaded;
	FILE *w = fopen(PATH, "wb");
	for (i = 0; i < SIZE; i++) want[i] = (unsigned char)(i * 7 + (i >> 9));
	fwrite(want, 1, SIZE, w);
	fclose(w);
	for (threaded = 0; threaded <= 1; threaded++) {
		cdio_file *f = cdio_open(PATH);
		cdio_stream(f);
		cdio_set_ops(&ops, threaded);
		cdio_begin();
		check(f, 0, "before");
		if (threaded) usleep(50000);
		break_fds();
		check(f, 40 * 2352, threaded ? "after (read-ahead thread)" : "after");
		if (threaded) usleep(50000);
		check(f, 41 * 2352, "next sector");
		{   /* back after 900 ms: the read waits for it */
			pthread_t t;
			unsigned us = 900000;
			break_fds(); rename(PATH, AWAY);
			pthread_create(&t, NULL, card_back, &us);
			check(f, 0, "card away for 900 ms");
			pthread_join(t, NULL);
		}
		{   /* back too late: that read fails, the next ones fail at once, and once the card is there the same sector reads whole again */
			double t0;
			if (threaded) usleep(50000);
			break_fds(); rename(PATH, AWAY);
			cdio_seek(f, 40 * 2352, SEEK_SET);
			if (cdio_read(got, 1, 2352, f)) { puts("FAIL: a read without a card"); fails++; }
			t0 = now_ms();
			for (i = 0; i < 5; i++) { cdio_seek(f, 40 * 2352, SEEK_SET); cdio_read(got, 1, 2352, f); }
			if (now_ms() - t0 > 200) { printf("FAIL: reads of a dead file wait (%.0f ms)\n", now_ms() - t0); fails++; }
			rename(AWAY, PATH);
			check(f, 40 * 2352, "the same sector once the card is back");
		}
		cdio_end();
		cdio_close(f);
	}
	unlink(PATH);
	printf("cdio_reopen_test: %s\n", fails ? "FAILED" : "ok");
	return fails != 0;
}
