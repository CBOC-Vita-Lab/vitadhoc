/*
 * The players' drawing of the CRT curve (pk_curve.h) with vita2d: the same precompiled programs as the flat
 * picture, triangle strips from the frame's vertex pool. A full pool draws nothing, like vita2d's own calls.
 * Call inside the frame's scene.
 *
 * Copyright CBOC-Vita. MIT licence (see playerkit/LICENSE).
 */
#ifndef PK_CURVE_VITA_H
#define PK_CURVE_VITA_H

#include <vita2d.h>
#include "pk_curve.h"

/* mesh vertices (u, v in texels of t) as one textured strip */
static inline void pkcv_strip(const vita2d_texture *t, const pkc_vert *m, int n, uint32_t tint)
{
	if (!t || n < 3) return;
	vita2d_texture_vertex *v = (vita2d_texture_vertex *) vita2d_pool_memalign((unsigned) n * sizeof(vita2d_texture_vertex), sizeof(vita2d_texture_vertex));
	if (!v) return;
	const float iw = 1.0f / (float) vita2d_texture_get_width(t), ih = 1.0f / (float) vita2d_texture_get_height(t);
	for (int i = 0; i < n; i++) { v[i].x = m[i].x; v[i].y = m[i].y; v[i].z = 0.5f; v[i].u = m[i].u * iw; v[i].v = m[i].v * ih; }
	vita2d_draw_array_textured(t, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, v, (size_t) n, tint);
}

/* the part (sx,sy,sw,sh) of t into (dx,dy,dw,dh), bent with the frame */
static inline void pkcv_part(const vita2d_texture *t, const pkc_frame *f, float dx, float dy, float dw, float dh,
                             float sx, float sy, float sw, float sh)
{
	static pkc_part kept[2];
	const pkc_part *p = pkc_kept(kept, 2, f, dx, dy, dx + dw, dy + dh, sx, sy, sx + sw, sy + sh, 0);
	pkcv_strip(t, p->v, p->n, 0xFFFFFFFFu);
}

static inline void pkcv_shade(const pkc_frame *f)
{
	pkc_cvert s[PKC_SHADE_MAX];
	const int n = pkc_shade(f, s);
	if (n < 3) return;
	vita2d_color_vertex *v = (vita2d_color_vertex *) vita2d_pool_memalign((unsigned) n * sizeof(vita2d_color_vertex), sizeof(vita2d_color_vertex));
	if (!v) return;
	for (int i = 0; i < n; i++) { v[i].x = s[i].x; v[i].y = s[i].y; v[i].z = 0.5f; v[i].color = s[i].c; }
	vita2d_draw_array(SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, v, (size_t) n);
}

#endif
