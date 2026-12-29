/*
 * Bezels: the player's own PNGs in <root>/overlays/, drawn over the whole screen. Shared by the app (C) and the
 * players (C++): loading (any size, made 960 x 544), the see-through window the picture can fit into, the list,
 * the choice per console and per game, and a loader thread so a big PNG never stalls a frame.
 *
 * Include stb_image.h before this header. Nothing here draws.
 *
 * Which one is used (the first that exists):
 *   1. the game's choice           (overlays/choice.ini)
 *   2. overlays/<game>.png
 *   3. the console's choice        (overlays/choice.ini)
 *   4. overlays/<console>.png      (gba, gb, gbc, nes, snes, ws, md, sms, gg, sg, scd)
 * A choice of "off" shows none.
 *
 * Copyright CBOC-Vita. MIT licence (see playerkit/LICENSE).
 */
#ifndef PK_BEZEL_H
#define PK_BEZEL_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#else
#include <pthread.h>
#endif

enum {
	PKB_W = 960, PKB_H = 544,
	PKB_FILE_MAX = 8 * 1024 * 1024,     /* a larger file is refused unread */
	PKB_SIDE_MAX = 4096,
	PKB_PIXELS_MAX = 2048 * 1200,       /* decoding takes 8 bytes a pixel for a moment, 20 MB, and the file; half of
	                                     * these pixels for a PNG of 16 bits a channel (stb decodes 16 bytes a pixel) */
	PKB_NAME = 64,                      /* a file name of the list, with .png */
	PKB_KEY = 320,                      /* a key of choice.ini: "game." and the game's name */
	PKB_LIST_MAX = 64,
	PKB_PATH = 900
};
enum { PKB_OK = 0, PKB_NO_FILE = -1, PKB_BROKEN = -2, PKB_TOO_BIG = -3, PKB_NO_MEMORY = -4 };

typedef struct {
	uint8_t *px;                /* PKB_W x PKB_H, bytes R,G,B,A (straight alpha); free with pkb_free */
	int src_w, src_h;           /* the file's own size */
	int wx, wy, ww, wh;         /* the see-through window in screen pixels; ww = 0: none */
} pkb_img;

static inline void pkb_free(pkb_img *b) { free(b->px); b->px = NULL; b->ww = b->wh = 0; }

/* ---- the window --------------------------------------------------------- */

#define PKB_CLEAR(px, x, y) ((px)[((size_t) (y) * PKB_W + (x)) * 4 + 3] < 64)

/* how many of the n pixels from (x, y), stepping (dx, dy), are see-through */
static inline int pkb_clear_run(const uint8_t *px, int x, int y, int dx, int dy, int n)
{
	int i, c = 0;
	for (i = 0; i < n; i++) c += PKB_CLEAR(px, x + i * dx, y + i * dy) ? 1 : 0;
	return c;
}

/* 1 when the art shuts the window's side there: one of the 24 lines of n pixels beyond it (room: how many there are up
 * to the screen's edge) is mostly solid. A soft shade that only grows darker (a vignette, a reflection) shuts nothing. */
static inline int pkb_shut(const uint8_t *px, int x, int y, int ox, int oy, int dx, int dy, int n, int room)
{
	int i, k, c;
	for (k = 0; k < room && k < 24; k++, x += ox, y += oy) {
		for (c = i = 0; i < n; i++) c += px[((size_t) (y + i * dy) * PKB_W + (x + i * dx)) * 4 + 3] >= 192 ? 1 : 0;
		if (c * 2 > n) return 1;
	}
	return 0;
}

/* The picture's window: the largest see-through rectangle, grown over rounded corners. It counts only when the art
 * shuts it on two facing sides at least (so a full screen filter, or a logo in one corner, moves no picture). */
static inline int pkb_window(const uint8_t *px, int *wx, int *wy, int *ww, int *wh)
{
	int *h = (int *) calloc(2 * (PKB_W + 1), sizeof(int)), *stack = h ? h + PKB_W + 1 : NULL;
	int x, y, top, bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, best = 0, grew = 1;
	*wx = *wy = *ww = *wh = 0;
	if (!h) return 0;
	for (y = 0; y < PKB_H; y++) {
		for (x = 0; x < PKB_W; x++) h[x] = PKB_CLEAR(px, x, y) ? h[x] + 1 : 0;
		top = 0;
		for (x = 0; x <= PKB_W; x++) {
			const int cur = x < PKB_W ? h[x] : 0;
			while (top && h[stack[top - 1]] >= cur) {
				const int ht = h[stack[--top]], left = top ? stack[top - 1] + 1 : 0, area = ht * (x - left);
				if (area > best) { best = area; bx0 = left; bx1 = x; by0 = y + 1 - ht; by1 = y + 1; }
			}
			stack[top++] = x;
		}
	}
	free(h);
	if (!best) return 0;
	while (grew) {
		grew = 0;
		if (bx0 > 0 && pkb_clear_run(px, bx0 - 1, by0, 0, 1, by1 - by0) * 10 >= (by1 - by0) * 9) { bx0--; grew = 1; }
		if (bx1 < PKB_W && pkb_clear_run(px, bx1, by0, 0, 1, by1 - by0) * 10 >= (by1 - by0) * 9) { bx1++; grew = 1; }
		if (by0 > 0 && pkb_clear_run(px, bx0, by0 - 1, 1, 0, bx1 - bx0) * 10 >= (bx1 - bx0) * 9) { by0--; grew = 1; }
		if (by1 < PKB_H && pkb_clear_run(px, bx0, by1, 1, 0, bx1 - bx0) * 10 >= (bx1 - bx0) * 9) { by1++; grew = 1; }
	}
	if (bx1 - bx0 < 200 || by1 - by0 < 140) return 0;
	{
		const int l = pkb_shut(px, bx0 - 1, by0, -1, 0, 0, 1, by1 - by0, bx0);
		const int r = pkb_shut(px, bx1, by0, 1, 0, 0, 1, by1 - by0, PKB_W - bx1);
		const int t = pkb_shut(px, bx0, by0 - 1, 0, -1, 1, 0, bx1 - bx0, by0);
		const int b = pkb_shut(px, bx0, by1, 0, 1, 1, 0, bx1 - bx0, PKB_H - by1);
		if (!((l && r) || (t && b))) return 0;
	}
	*wx = bx0; *wy = by0; *ww = bx1 - bx0; *wh = by1 - by0;
	return 1;
}

/* ---- loading ------------------------------------------------------------ */

/* src (w x h RGBA) into dst (960 x 544): the mean of the covered pixels when shrinking, bilinear otherwise; colours
 * are weighed by their alpha, so the edge of a window never picks up the colour hidden in see-through pixels. */
static inline void pkb_scale(const uint8_t *src, int w, int h, uint8_t *dst)
{
	const int shrink = w >= PKB_W && h >= PKB_H;
	int x, y;
	for (y = 0; y < PKB_H; y++)
		for (x = 0; x < PKB_W; x++) {
			uint32_t r = 0, g = 0, b = 0, a = 0, n = 0;
			uint8_t *d = dst + ((size_t) y * PKB_W + x) * 4;
			if (shrink) {
				const int x0 = x * w / PKB_W, x1 = (x + 1) * w / PKB_W, y0 = y * h / PKB_H, y1 = (y + 1) * h / PKB_H;
				int i, j;
				for (j = y0; j < y1; j++)
					for (i = x0; i < x1; i++) {
						const uint8_t *s = src + ((size_t) j * w + i) * 4;
						r += (uint32_t) s[0] * s[3]; g += (uint32_t) s[1] * s[3]; b += (uint32_t) s[2] * s[3];
						a += s[3]; n++;
					}
			} else {
				/* 8.8 fixed point, texel centres */
				int fx = (int) ((int64_t) (2 * x + 1) * w * 128 / PKB_W) - 128, fy = (int) ((int64_t) (2 * y + 1) * h * 128 / PKB_H) - 128;
				int ix, iy, k;
				if (fx < 0) fx = 0;
				if (fy < 0) fy = 0;
				ix = fx >> 8; iy = fy >> 8; fx &= 255; fy &= 255;
				for (k = 0; k < 4; k++) {
					const int i = ix + (k & 1) < w ? ix + (k & 1) : w - 1, j = iy + (k >> 1) < h ? iy + (k >> 1) : h - 1;
					const uint32_t wt = (uint32_t) (((k & 1) ? fx : 256 - fx) * ((k >> 1) ? fy : 256 - fy)) >> 8;
					const uint8_t *s = src + ((size_t) j * w + i) * 4;
					const uint32_t aw = (uint32_t) s[3] * wt;
					r += (s[0] * aw) >> 8; g += (s[1] * aw) >> 8; b += (s[2] * aw) >> 8;
					a += aw >> 8; n += wt;
				}
			}
			d[0] = (uint8_t) (a ? (r + a / 2) / a > 255 ? 255 : (r + a / 2) / a : 0);
			d[1] = (uint8_t) (a ? (g + a / 2) / a > 255 ? 255 : (g + a / 2) / a : 0);
			d[2] = (uint8_t) (a ? (b + a / 2) / a > 255 ? 255 : (b + a / 2) / a : 0);
			d[3] = (uint8_t) (shrink ? (n ? (a + n / 2) / n : 0) : (a * 256 + n / 2) / (n ? n : 1) > 255 ? 255 : (a * 256 + n / 2) / (n ? n : 1));
		}
}

static inline int pkb_load(const char *path, pkb_img *out)
{
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
	unsigned char *file = NULL, *px;
	long n = 0;
	int w = 0, h = 0, ch = 0;
	FILE *f;
	memset(out, 0, sizeof *out);
	f = fopen(path, "rb");
	if (!f) return PKB_NO_FILE;
	if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return PKB_BROKEN; }
	if (n > PKB_FILE_MAX) { fclose(f); return PKB_TOO_BIG; }
	file = (unsigned char *) malloc((size_t) n);
	if (!file) { fclose(f); return PKB_NO_MEMORY; }
	if (fread(file, 1, (size_t) n, f) != (size_t) n) { fclose(f); free(file); return PKB_BROKEN; }
	fclose(f);
	/* the size first: a small file may claim a huge picture */
	if (n < 8 || memcmp(file, sig, 8) || !stbi_info_from_memory(file, (int) n, &w, &h, &ch) || w <= 0 || h <= 0) { free(file); return PKB_BROKEN; }
	if (w > PKB_SIDE_MAX || h > PKB_SIDE_MAX ||
	    (int64_t) w * h > PKB_PIXELS_MAX / (stbi_is_16_bit_from_memory(file, (int) n) ? 2 : 1)) { out->src_w = w; out->src_h = h; free(file); return PKB_TOO_BIG; }
	px = stbi_load_from_memory(file, (int) n, &w, &h, &ch, 4);
	free(file);
	if (!px) return PKB_BROKEN;
	out->src_w = w; out->src_h = h;
	out->px = (uint8_t *) malloc((size_t) PKB_W * PKB_H * 4);
	if (!out->px) { stbi_image_free(px); return PKB_NO_MEMORY; }
	if (w == PKB_W && h == PKB_H) memcpy(out->px, px, (size_t) PKB_W * PKB_H * 4);
	else pkb_scale(px, w, h, out->px);
	stbi_image_free(px);
	pkb_window(out->px, &out->wx, &out->wy, &out->ww, &out->wh);
	return PKB_OK;
}

/* ---- the loader thread: one load at a time, the owner polls ------------- */
typedef struct {
	char path[PKB_PATH];
	pkb_img img;
	int rc, done, busy;
#ifdef __vita__
	SceUID th;
#else
	pthread_t th;
#endif
} pkb_job;

static inline void pkb_work(pkb_job *j)
{
	j->rc = pkb_load(j->path, &j->img);
	__atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
}
#ifdef __vita__
static int pkb_entry(SceSize n, void *arg) { (void) n; pkb_work(*(pkb_job **) arg); return sceKernelExitThread(0); }
#else
static void *pkb_entry(void *arg) { pkb_work((pkb_job *) arg); return NULL; }
#endif

/* 0 = the thread runs; -1 = busy; with no thread the load is done here and now (still 0). */
static inline int pkb_start(pkb_job *j, const char *path)
{
	if (j->busy) return -1;
	snprintf(j->path, sizeof j->path, "%s", path);
	j->done = 0;
	j->busy = 1;
#ifdef __vita__
	j->th = sceKernelCreateThread("pk_bezel", pkb_entry, 0x10000100, 0x10000, 0, 0, NULL);
	if (j->th >= 0) {
		pkb_job *p = j;
		if (sceKernelStartThread(j->th, sizeof p, &p) >= 0) return 0;
		sceKernelDeleteThread(j->th);
	}
	j->th = -1;
#else
	if (pthread_create(&j->th, NULL, pkb_entry, j) == 0) return 0;
	j->th = (pthread_t) 0;
#endif
	pkb_work(j);
	return 0;
}

/* 1 = finished: j->rc and j->img are the answer (the caller owns img). wait != 0: block until it is. */
static inline int pkb_poll(pkb_job *j, int wait)
{
	if (!j->busy || (!wait && !__atomic_load_n(&j->done, __ATOMIC_ACQUIRE))) return 0;
#ifdef __vita__
	if (j->th >= 0) { sceKernelWaitThreadEnd(j->th, NULL, NULL); sceKernelDeleteThread(j->th); }
#else
	if (j->th != (pthread_t) 0) pthread_join(j->th, NULL);
#endif
	j->busy = 0;
	return 1;
}

/* ---- the list and the choice -------------------------------------------- */

static inline int pkb_is_png(const char *n)
{
	const size_t l = strlen(n);
	return l > 4 && n[l - 4] == '.' && (n[l - 3] | 32) == 'p' && (n[l - 2] | 32) == 'n' && (n[l - 1] | 32) == 'g';
}

static inline int pkb_name_cmp(const void *a, const void *b)
{
	const unsigned char *x = (const unsigned char *) a, *y = (const unsigned char *) b;
	for (;; x++, y++) {
		const int cx = *x >= 'A' && *x <= 'Z' ? *x + 32 : *x, cy = *y >= 'A' && *y <= 'Z' ? *y + 32 : *y;
		if (cx != cy || !cx) return cx - cy;
	}
}

/* the PNGs in <root>/overlays, sorted; at most PKB_LIST_MAX (longer names are left out) */
static inline int pkb_list(const char *root, char names[][PKB_NAME])
{
	char dir[PKB_PATH];
	struct dirent *e;
	DIR *d;
	int n = 0;
	snprintf(dir, sizeof dir, "%.480s/overlays", root);
	d = opendir(dir);
	if (!d) return 0;
	while (n < PKB_LIST_MAX && (e = readdir(d)) != NULL)
		if (e->d_name[0] != '.' && pkb_is_png(e->d_name) && strlen(e->d_name) < PKB_NAME) snprintf(names[n++], PKB_NAME, "%.63s", e->d_name);
	closedir(d);
	qsort(names, (size_t) n, PKB_NAME, pkb_name_cmp);
	return n;
}

static inline int pkb_exists(const char *path) { struct stat st; return stat(path, &st) == 0 && S_ISREG(st.st_mode); }

static inline void pkb_choice_paths(const char *root, char path[PKB_PATH], char tmp[PKB_PATH])
{
	snprintf(path, PKB_PATH, "%.480s/overlays/choice.ini", root);
	snprintf(tmp, PKB_PATH, "%.480s/overlays/choice.tmp", root);
}

/* choice.ini: lines "key<TAB>value". Keys: console.<tag>, game.<name>, fit. Returns 1 and the value when set. */
static inline int pkb_get(const char *root, const char *key, char *out, size_t cap)
{
	char path[PKB_PATH], tmp[PKB_PATH], line[400];
	const size_t kl = strlen(key);
	int found = 0;
	FILE *f;
	if (cap) out[0] = 0;
	pkb_choice_paths(root, path, tmp);
	f = fopen(path, "rb");
	if (!f && errno == ENOENT) f = fopen(tmp, "rb");   /* a write cut between its last two steps (pkb_set) */
	if (!f) return 0;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, key, kl) && line[kl] == '\t') {
			size_t len = strcspn(line + kl + 1, "\r\n");
			if (cap <= 0) continue;
			if (len >= (size_t) cap) len = (size_t) cap - 1;
			memcpy(out, line + kl + 1, len);
			out[len] = 0;
			found = out[0] != 0;
		}
	fclose(f);
	return found;
}

/* value NULL or "" removes the key. 0 = written. A list the card does not give is never written over. */
static inline int pkb_set(const char *root, const char *key, const char *value)
{
	char path[PKB_PATH], tmp[PKB_PATH], line[400];
	const size_t kl = strlen(key);
	FILE *in, *out;
	int ok;
	snprintf(path, sizeof path, "%.480s/overlays", root);
	mkdir(path, 0777);
	pkb_choice_paths(root, path, tmp);
	in = fopen(path, "rb");
	if (!in && errno == ENOENT && pkb_exists(tmp) && rename(tmp, path) == 0) in = fopen(path, "rb");
	if (!in && errno != ENOENT) return -1;
	out = fopen(tmp, "wb");
	if (!out) { if (in) fclose(in); return -1; }
	if (in) {
		while (fgets(line, sizeof line, in))
			if (strncmp(line, key, kl) || line[kl] != '\t') fputs(line, out);
		if (ferror(in)) { fclose(in); fclose(out); remove(tmp); return -1; }
		fclose(in);
	}
	if (value && value[0]) fprintf(out, "%s\t%s\n", key, value);
	ok = !ferror(out);
	if (fclose(out) != 0 || !ok) { remove(tmp); return -1; }
	remove(path);
	return rename(tmp, path) == 0 ? 0 : -1;
}

/* s cut to n bytes, never inside a letter */
static inline int pkb_cut(const char *s, int n)
{
	int l = (int) strlen(s);
	if (l > n) for (l = n; l > 0 && ((unsigned char) s[l] & 0xC0) == 0x80; l--) ;
	return l;
}

/* The bezel of `game` (file name without extension; NULL or "": none yet) on console `tag`: its path and file name.
 * 0 = none. */
static inline int pkb_resolve(const char *root, const char *game, const char *tag, char *path, size_t cap, char *name, size_t ncap)
{
	char key[PKB_KEY], v[PKB_NAME];
	int step;
	if (cap) path[0] = 0;
	if (ncap) name[0] = 0;
	for (step = 0; step < 4; step++) {
		v[0] = 0;
		if (step < 2 && (!game || !game[0])) continue;
		if (step == 0 || step == 2) {
			snprintf(key, sizeof key, "%s.%.300s", step == 0 ? "game" : "console", step == 0 ? game : tag);
			if (!pkb_get(root, key, v, sizeof v)) continue;
			if (!strcmp(v, "off")) return 0;
			if (strchr(v, '/') || strchr(v, '\\')) continue;
			snprintf(path, cap, "%.400s/overlays/%s", root, v);
		} else {
			const char *stem = step == 1 ? game : tag;
			if (snprintf(path, cap, "%.400s/overlays/%s.png", root, stem) >= (int) cap) continue;
			snprintf(v, sizeof v, "%.*s.png", pkb_cut(stem, PKB_NAME - 5), stem);
		}
		if (pkb_exists(path)) { snprintf(name, ncap, "%s", v); return 1; }
	}
	if (cap) path[0] = 0;
	return 0;
}

/* The choice.ini key a menu's row reads and writes: the game's when it has its own picture settings (own), its own
 * PNG or a choice already; else the console's. */
static inline void pkb_key(const char *root, const char *game, const char *tag, int own, char *key, size_t cap)
{
	char path[PKB_PATH], v[PKB_NAME];
	if (game && game[0]) {
		snprintf(key, cap, "game.%.300s", game);
		if (own || pkb_get(root, key, v, sizeof v)) return;
		if (snprintf(path, sizeof path, "%.400s/overlays/%s.png", root, game) < (int) sizeof path && pkb_exists(path)) return;
	}
	snprintf(key, cap, "console.%s", tag);
}

/* The row's position for a choice: 0 Auto, 1..n the n files of the list, n + 1 Off (a file that is gone: Auto). */
static inline int pkb_index(const char *choice, char names[][PKB_NAME], int n)
{
	int k;
	if (!strcmp(choice, "off")) return n + 1;
	for (k = 0; k < n; k++)
		if (!strcmp(choice, names[k])) return k + 1;
	return 0;
}

/* stores position `at` under key */
static inline int pkb_set_index(const char *root, const char *key, int at, char names[][PKB_NAME], int n)
{
	return pkb_set(root, key, at >= 1 && at <= n ? names[at - 1] : at == n + 1 ? "off" : NULL);
}

static inline int pkb_fit(const char *root)
{
	char v[8];
	return !pkb_get(root, "fit", v, sizeof v) || v[0] != '0';
}

#endif
