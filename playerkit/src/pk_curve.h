/*
 * CRT curve (0 off, 1..10): the geometry, for the app (C) and the players (C++). No drawing here and no shader:
 * the finished picture is drawn as a triangle strip whose vertices are bent, with rounded corners and a dark rim.
 *
 * The FRAME is the rectangle the flat picture would fill. A point (s, t) of it, -1..1 from the middle, is shown
 * at (s (1 - a t^2), t (1 - b s^2)): the middle of each edge stays where it was and the corners come in by the
 * same number of pixels both ways, so nothing is cropped and nothing is drawn outside the frame. pkc_unmap is
 * the inverse (the Zapper aims through it). Coordinates in and out are screen pixels.
 *
 * Copyright CBOC-Vita. MIT licence (see playerkit/LICENSE).
 */
#ifndef PK_CURVE_H
#define PK_CURVE_H

#include <math.h>
#include <stdint.h>
#include <string.h>

enum {
	PKC_COLS = 32,      /* columns of the mesh */
	PKC_ROWS = 20,      /* rows between the two rounded ends */
	PKC_ARC = 4,        /* extra rows in each rounded end */
	PKC_LINES = PKC_ROWS + 2 * PKC_ARC + 1,
	/* a whole frame: one band per row, 2 vertices per column line, 2 more to join the bands */
	PKC_MESH_MAX = (PKC_LINES + 1) * (2 * (PKC_COLS + 3) + 2),
	PKC_SHADE_MAX = 4 * (PKC_LINES + PKC_COLS + 8),
	PKC_BAND_SEGS = 8    /* a thin band (a scanline): this many pieces along it (under 0.4 px off the curve) */
};

typedef struct { float x, y, w, h; int level; } pkc_frame;
typedef struct { float x, y, u, v; } pkc_vert;
typedef struct { float x, y; uint32_t c; } pkc_cvert;   /* c: 0xAABBGGRR */

static inline float pkc_min_side(const pkc_frame *f) { return f->w < f->h ? f->w : f->h; }
/* how far each corner comes in, in pixels (24 at 10 on a full height picture) */
static inline float pkc_inset(const pkc_frame *f) { return f->level > 0 ? (float) (f->level > 10 ? 10 : f->level) * 0.0045f * pkc_min_side(f) : 0.0f; }
/* the radius of the rounded corners, before bending */
static inline float pkc_radius(const pkc_frame *f) { return f->level > 0 ? (float) (f->level > 10 ? 10 : f->level) * 0.0055f * pkc_min_side(f) : 0.0f; }

static inline void pkc_map(const pkc_frame *f, float *px, float *py)
{
	const float hw = f->w * 0.5f, hh = f->h * 0.5f, d = pkc_inset(f);
	if (d <= 0.0f || hw <= 0.0f || hh <= 0.0f) return;
	{
		const float cx = f->x + hw, cy = f->y + hh, s = (*px - cx) / hw, t = (*py - cy) / hh;
		*px = cx + hw * s * (1.0f - d / hw * t * t);
		*py = cy + hh * t * (1.0f - d / hh * s * s);
	}
}

/* how far the rounded outline cuts into the row y (from either side) */
static inline float pkc_cut(const pkc_frame *f, float y)
{
	const float r = pkc_radius(f);
	float dy = y - f->y, k;
	if (f->y + f->h - y < dy) dy = f->y + f->h - y;
	if (r <= 0.0f || dy >= r) return 0.0f;
	k = r - (dy < 0.0f ? 0.0f : dy);
	return r - sqrtf(r * r - k * k);
}

/* screen -> the flat picture. Returns 1 when the point is on the shown picture (inside the rounded, bent outline). */
static inline int pkc_unmap(const pkc_frame *f, float *px, float *py)
{
	const float hw = f->w * 0.5f, hh = f->h * 0.5f, d = pkc_inset(f);
	float cx, cy, x, y, s, t, cut;
	int i;
	if (hw <= 0.0f || hh <= 0.0f) return 0;
	cx = f->x + hw; cy = f->y + hh;
	x = (*px - cx) / hw; y = (*py - cy) / hh;
	s = x; t = y;
	if (d > 0.0f)
		for (i = 0; i < 6; i++) {
			s = x / (1.0f - d / hw * t * t);
			t = y / (1.0f - d / hh * s * s);
		}
	*px = cx + hw * s;
	*py = cy + hh * t;
	if (s < -1.0f || s > 1.0f || t < -1.0f || t > 1.0f) return 0;
	cut = pkc_cut(f, *py);
	return *px >= f->x + cut && *px <= f->x + f->w - cut;
}

/* the rows' y positions of the whole frame: close together where the corner is round. Returns how many. */
static inline int pkc_lines(const pkc_frame *f, float *ys)
{
	const float r = pkc_radius(f);
	int i, n = 0;
	for (i = 0; i <= PKC_ARC; i++) ys[n++] = f->y + r * (1.0f - cosf((float) i * 1.5707963f / PKC_ARC));
	for (i = 1; i < PKC_ROWS; i++) ys[n++] = f->y + r + (f->h - 2.0f * r) * (float) i / PKC_ROWS;
	for (i = PKC_ARC; i >= 0; i--) ys[n++] = f->y + f->h - r * (1.0f - cosf((float) i * 1.5707963f / PKC_ARC));
	return n;
}

static inline float pkc_clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The part (x0,y0)-(x1,y1) of the flat picture, textured (u0,v0)-(u1,v1), as one TRIANGLE STRIP bent with the frame.
 * Every part of one frame is cut on the same grid, so parts that touch meet without a seam.
 * flat_uv: the texture stays where it is on the screen and only the outline bends (the CRT mask's columns).
 * Returns the vertex count (0 when nothing is left), at most PKC_MESH_MAX. */
static inline int pkc_mesh(const pkc_frame *f, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                           int flat_uv, pkc_vert *out)
{
	float ys[PKC_LINES + 2], xs[PKC_COLS + 3], lines[PKC_LINES];
	int ny = 0, nx = 0, nl, i, j, n = 0;
	if (!(x1 > x0) || !(y1 > y0) || !(f->w > 0.0f) || !(f->h > 0.0f)) return 0;
	nl = pkc_lines(f, lines);
	ys[ny++] = y0;
	for (i = 0; i < nl; i++)
		if (lines[i] > ys[ny - 1] + 0.01f && lines[i] < y1 - 0.01f) ys[ny++] = lines[i];
	ys[ny++] = y1;
	xs[nx++] = x0;
	for (i = 1; i < PKC_COLS; i++) {
		const float x = f->x + f->w * (float) i / PKC_COLS;
		if (x > x0 + 0.01f && x < x1 - 0.01f) xs[nx++] = x;
	}
	xs[nx++] = x1;
	for (j = 0; j + 1 < ny; j++)
		for (i = 0; i < nx; i++) {
			int k;
			for (k = 0; k < 2; k++) {
				const float y = ys[j + k], cut = pkc_cut(f, y);
				float x = pkc_clampf(xs[i], f->x + cut, f->x + f->w - cut), mx, my = y;
				pkc_vert p;
				x = pkc_clampf(x, x0, x1);
				mx = x;
				pkc_map(f, &mx, &my);
				p.x = mx; p.y = my;
				p.u = u0 + ((flat_uv ? mx : x) - x0) / (x1 - x0) * (u1 - u0);
				p.v = v0 + ((flat_uv ? my : y) - y0) / (y1 - y0) * (v1 - v0);
				if (i == 0 && k == 0 && n) { out[n] = out[n - 1]; n++; out[n++] = p; }   /* join the bands */
				out[n++] = p;
			}
		}
	return n;
}

/* pkc_mesh, kept: from one frame to the next a part is nearly always the same, and working one out takes a Vita core
 * about half a millisecond. `kept` is the caller's (zeroed) store; the part used longest ago makes room. */
typedef struct { pkc_frame f; float a[8]; int flat_uv; } pkc_key;
typedef struct {
	pkc_key key;
	unsigned used;
	int n;
	pkc_vert v[PKC_MESH_MAX];
} pkc_part;
static inline const pkc_part *pkc_kept(pkc_part *kept, int slots, const pkc_frame *f, float x0, float y0, float x1, float y1,
                                       float u0, float v0, float u1, float v1, int flat_uv)
{
	pkc_part *p = kept;
	pkc_key k;
	int i;
	unsigned now = 0;
	memset(&k, 0, sizeof k);
	k.f = *f; k.flat_uv = flat_uv;
	k.a[0] = x0; k.a[1] = y0; k.a[2] = x1; k.a[3] = y1;
	k.a[4] = u0; k.a[5] = v0; k.a[6] = u1; k.a[7] = v1;
	for (i = 0; i < slots; i++) if (kept[i].used > now) now = kept[i].used;
	for (i = 0; i < slots; i++) {
		if (kept[i].used && !memcmp(&kept[i].key, &k, sizeof k)) { kept[i].used = now + 1; return &kept[i]; }
		if (kept[i].used < p->used) p = &kept[i];
	}
	p->key = k;
	p->n = pkc_mesh(f, x0, y0, x1, y1, u0, v0, u1, v1, flat_uv, p->v);
	p->used = now + 1;
	return p;
}

/* A thin band of one colour (a scanline, a grid line) bent with the frame, as TRIANGLES: at most 6 * PKC_BAND_SEGS
 * vertices. The long side is cut into PKC_BAND_SEGS pieces. */
static inline int pkc_band(const pkc_frame *f, float x0, float y0, float x1, float y1, uint32_t c, pkc_cvert *out)
{
	const int along_x = x1 - x0 >= y1 - y0;
	int i, k, n = 0;
	for (i = 0; i < PKC_BAND_SEGS; i++) {
		const float a = (float) i / PKC_BAND_SEGS, b = (float) (i + 1) / PKC_BAND_SEGS;
		float px[4], py[4];
		static const int order[6] = { 0, 1, 2, 2, 1, 3 };
		for (k = 0; k < 4; k++) {
			const float e = (k & 1) ? b : a;
			px[k] = along_x ? x0 + (x1 - x0) * e : ((k & 2) ? x1 : x0);
			py[k] = along_x ? ((k & 2) ? y1 : y0) : y0 + (y1 - y0) * e;
			{
				const float cut = pkc_cut(f, py[k]);
				px[k] = pkc_clampf(px[k], f->x + cut, f->x + f->w - cut);
			}
			pkc_map(f, &px[k], &py[k]);
		}
		for (k = 0; k < 6; k++) { out[n].x = px[order[k]]; out[n].y = py[order[k]]; out[n].c = c; n++; }
	}
	return n;
}

/* The dark rim along the bent outline, deeper in the corners: one TRIANGLE STRIP of black with alpha, to draw over
 * everything that was drawn on the picture. At most PKC_SHADE_MAX vertices. */
static inline int pkc_shade(const pkc_frame *f, pkc_cvert *out)
{
	float ys[PKC_LINES], ox[2 * (PKC_LINES + PKC_COLS)], oy[2 * (PKC_LINES + PKC_COLS)];
	int m = 0, i, n = 0, nl;
	const int lv = f->level > 10 ? 10 : f->level;
	const float band = 3.0f + (float) lv * 0.0022f * pkc_min_side(f);
	const uint32_t dark = (uint32_t) (100 + 14 * lv) << 24;
	if (lv <= 0 || !(f->w > 0.0f) || !(f->h > 0.0f)) return 0;
	nl = pkc_lines(f, ys);
	/* clockwise: top left to right, right side down, bottom right to left, left side up */
	for (i = 1; i < PKC_COLS; i++) {
		const float x = f->x + f->w * (float) i / PKC_COLS, cut = pkc_cut(f, f->y);
		if (x > f->x + cut && x < f->x + f->w - cut) { ox[m] = x; oy[m++] = f->y; }
	}
	for (i = 0; i < nl; i++) { ox[m] = f->x + f->w - pkc_cut(f, ys[i]); oy[m++] = ys[i]; }
	for (i = PKC_COLS - 1; i >= 1; i--) {
		const float x = f->x + f->w * (float) i / PKC_COLS, cut = pkc_cut(f, f->y + f->h);
		if (x > f->x + cut && x < f->x + f->w - cut) { ox[m] = x; oy[m++] = f->y + f->h; }
	}
	for (i = nl - 1; i >= 0; i--) { ox[m] = f->x + pkc_cut(f, ys[i]); oy[m++] = ys[i]; }
	for (i = 0; i <= m; i++) {
		const float x = ox[i % m], y = oy[i % m];
		/* one inner point for each whole corner, so the strip never folds over itself (it would darken twice) */
		const float corner = pkc_clampf(band * 3.5f, 0.0f, pkc_min_side(f) * 0.5f);
		const float dx = x - f->x < f->x + f->w - x ? x - f->x : f->x + f->w - x;
		const float dy = y - f->y < f->y + f->h - y ? y - f->y : f->y + f->h - y;
		const int in_corner = dx < corner && dy < corner, flat = in_corner || dy <= dx;
		float ix = x, iy = y, mx = x, my = y;
		if (in_corner) {
			ix = x < f->x + f->w * 0.5f ? f->x + corner : f->x + f->w - corner;
			iy = y < f->y + f->h * 0.5f ? f->y + corner : f->y + f->h - corner;
		}
		{
			/* how deep the rim is at this place along its side */
			const float s = (ix - f->x) / f->w * 2.0f - 1.0f, t = (iy - f->y) / f->h * 2.0f - 1.0f;
			const float dh = band * (1.0f + 2.5f * s * s * s * s), dv = band * (1.0f + 2.5f * t * t * t * t);
			const float down = y < f->y + f->h * 0.5f ? 1.0f : -1.0f, right = x < f->x + f->w * 0.5f ? 1.0f : -1.0f;
			if (in_corner) {
				ix = (right > 0.0f ? f->x : f->x + f->w) + right * dv;
				iy = (down > 0.0f ? f->y : f->y + f->h) + down * dh;
			} else if (flat) {
				iy = (down > 0.0f ? f->y : f->y + f->h) + down * dh;
			} else {
				ix = (right > 0.0f ? f->x : f->x + f->w) + right * dv;
			}
		}
		pkc_map(f, &mx, &my);
		pkc_map(f, &ix, &iy);
		out[n].x = mx; out[n].y = my; out[n++].c = dark;
		out[n].x = ix; out[n].y = iy; out[n++].c = 0;
	}
	return n;
}

#endif
