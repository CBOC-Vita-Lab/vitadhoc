/* See pk_scale.h. Copyright CBOC-Vita. MIT licence (see playerkit/LICENSE).
 *
 * MMPX: Copyright 2020 Morgan McGuire and Mara Gagiu, MIT (https://casual-effects.com/research/McGuire2021PixelArt/index.html).
 * xBR lv2: Copyright (C) 2011-2016 Hyllian, MIT (libretro glsl-shaders, xbr/shaders/xbr-lv2.glsl). The permission notice of both
 * is in licenses/MMPX-MIT.txt and licenses/xBR-MIT.txt of the VitAdhoc source tree and is reproduced in THIRD_PARTY_NOTICES.md. */
#include "pk_scale.h"

#include <math.h>
#include <string.h>
#include <vector>

#if defined(__ARM_NEON) && !defined(PK_SCALE_NO_NEON)
#include <arm_neon.h>
#define PK_SCALE_NEON 1
#endif

#ifdef __vita__
#include <psp2/kernel/clib.h>
#endif

namespace pk {

#ifdef __vita__
static inline void pk_memcpy(void *dst, const void *src, size_t n) { sceClibMemcpy(dst, src, n); }
static inline void pk_memmove(void *dst, const void *src, size_t n) { sceClibMemmove(dst, src, n); }
#else
static inline void pk_memcpy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }
static inline void pk_memmove(void *dst, const void *src, size_t n) { memmove(dst, src, n); }
#endif

static void xbr_tables_init();
#ifdef PK_SCALE_NEON
static bool xbr_neon_selftest();
#endif

static volatile int g_neon_on = 1;
#ifdef PK_SCALE_NEON
static volatile int g_neon_ok = 1;        /* the start-up self check of the NEON arithmetic (xbr_neon_selftest) */
bool scale_neon_built() { return g_neon_ok != 0; }
#else
bool scale_neon_built() { return false; }
#endif
void scale_use_neon(bool on) { g_neon_on = on ? 1 : 0; }
#ifdef PK_SCALE_NEON
static inline bool use_neon() { return g_neon_on && g_neon_ok; }
#endif

const char *scaler_name(ScalerKind k)
{
	switch (k) {
	case SC_MMPX2: return "MMPX 2x";
	case SC_XBR2: return "xBR 2x";
	case SC_XBR3: return "xBR 3x";
	default: return "off";
	}
}

/* ---- tables ----------------------------------------------------------------------------------------------------- */

static uint16_t g_mm_luma[65536];     /* MMPX's order of colours: R + G + B + 1 of the 8 bit expansion, as the reference */
static float g_ur[32], g_ug[64];     /* channel / max, 0..1 */
static float g_wr[32], g_wg[64], g_wb[32];   /* xBR: rgbw = (14.352, 28.176, 5.472) times the channel in 0..1 */
static volatile int g_ready;

void scale_init()
{
	if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
	for (unsigned v = 0; v < 65536; v++) {
		const unsigned r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
		g_mm_luma[v] = (uint16_t) (((r << 3) | (r >> 2)) + ((g << 2) | (g >> 4)) + ((b << 3) | (b >> 2)) + 1);
	}
	for (int i = 0; i < 32; i++) g_ur[i] = (float) i / 31.0f;
	for (int i = 0; i < 64; i++) g_ug[i] = (float) i / 63.0f;
	for (int i = 0; i < 32; i++) { g_wr[i] = ((float) i / 31.0f) * 14.352f; g_wb[i] = ((float) i / 31.0f) * 5.472f; }
	for (int i = 0; i < 64; i++) g_wg[i] = ((float) i / 63.0f) * 28.176f;
	xbr_tables_init();
#ifdef PK_SCALE_NEON
	g_neon_ok = xbr_neon_selftest() ? 1 : 0;
#endif
	__atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
}

static inline float lum565(unsigned v) { return (g_wr[(v >> 11) & 31] + g_wg[(v >> 5) & 63]) + g_wb[v & 31]; }

/* ---- MMPX ------------------------------------------------------------------------------------------------------- */

#define MM_PAD 3
#define MM_BAND 8
#define MM_SPAN 320
#define MM_BSTRIDE ((MM_SPAN + 2 * MM_PAD + 7) & ~7)

#define MM_EQ3(B, A0, A1, A2) ((((B) ^ (A0)) | ((B) ^ (A1)) | ((B) ^ (A2))) == 0)
#define MM_EQ2(B, A0, A1) ((((B) ^ (A0)) | ((B) ^ (A1))) == 0)
#define MM_EQ4(B, A0, A1, A2, A3) ((((B) ^ (A0)) | ((B) ^ (A1)) | ((B) ^ (A2)) | ((B) ^ (A3))) == 0)
#define MM_ANY3(B, A0, A1, A2) ((B) == (A0) || (B) == (A1) || (B) == (A2))
#define MM_NONE2(B, A0, A1) ((B) != (A0) && (B) != (A1))
#define MM_NONE4(B, A0, A1, A2, A3) ((B) != (A0) && (B) != (A1) && (B) != (A2) && (B) != (A3))

/* One pixel whose neighbourhood is not flat. r[k] is the buffer row y + k - 3 (k = 0..6), r[k][x] the pixel at column x. */
static inline void mmpx_pixel(const uint16_t *const r[7], int x, uint16_t out[4])
{
	const uint16_t A = r[2][x - 1], B = r[2][x], C = r[2][x + 1];
	const uint16_t D = r[3][x - 1], E = r[3][x], F = r[3][x + 1];
	const uint16_t G = r[4][x - 1], H = r[4][x], I = r[4][x + 1];
	const uint16_t Q = r[3][x - 2], R = r[3][x + 2];
	const uint16_t P = r[1][x], S = r[5][x];
#define Bl g_mm_luma[B]
#define Dl g_mm_luma[D]
#define El g_mm_luma[E]
#define Fl g_mm_luma[F]
#define Hl g_mm_luma[H]
	uint16_t J = E, K = E, L = E, M = E;
	if ((D == B && D != H && D != F) && (El >= Dl || E == A) && MM_ANY3(E, A, C, G) && ((El < Dl) || A != D || E != P || E != Q)) J = D;
	if ((B == F && B != D && B != H) && (El >= Bl || E == C) && MM_ANY3(E, A, C, I) && ((El < Bl) || C != B || E != P || E != R)) K = B;
	if ((H == D && H != F && H != B) && (El >= Hl || E == G) && MM_ANY3(E, A, G, I) && ((El < Hl) || G != H || E != S || E != Q)) L = H;
	if ((F == H && F != B && F != D) && (El >= Fl || E == I) && MM_ANY3(E, C, G, I) && ((El < Fl) || I != H || E != R || E != S)) M = F;
	if ((E != F && MM_EQ4(E, C, I, D, Q) && MM_EQ2(F, B, H)) && (F != r[3][x + 3])) K = M = F;
	if ((E != D && MM_EQ4(E, A, G, F, R) && MM_EQ2(D, B, H)) && (D != r[3][x - 3])) J = L = D;
	if ((E != H && MM_EQ4(E, G, I, B, P) && MM_EQ2(H, D, F)) && (H != r[6][x])) L = M = H;
	if ((E != B && MM_EQ4(E, A, C, H, S) && MM_EQ2(B, D, F)) && (B != r[0][x])) J = K = B;
	if (Bl < El && MM_EQ4(E, G, H, I, S) && MM_NONE4(E, A, D, C, F)) J = K = B;
	if (Hl < El && MM_EQ4(E, A, B, C, P) && MM_NONE4(E, D, G, I, F)) L = M = H;
	if (Fl < El && MM_EQ4(E, A, D, G, Q) && MM_NONE4(E, B, C, I, H)) K = M = F;
	if (Dl < El && MM_EQ4(E, C, F, I, R) && MM_NONE4(E, B, A, G, H)) J = L = D;
	if (H != B) {
		if (H != A && H != E && H != C) {
			if (MM_EQ3(H, G, F, R) && MM_NONE2(H, D, r[2][x + 2])) L = M;
			if (MM_EQ3(H, I, D, Q) && MM_NONE2(H, F, r[2][x - 2])) M = L;
		}
		if (B != I && B != G && B != E) {
			if (MM_EQ3(B, A, F, R) && MM_NONE2(B, D, r[4][x + 2])) J = K;
			if (MM_EQ3(B, C, D, Q) && MM_NONE2(B, F, r[4][x - 2])) K = J;
		}
	}
	if (F != D) {
		if (D != I && D != E && D != C) {
			if (MM_EQ3(D, A, H, S) && MM_NONE2(D, B, r[5][x + 1])) J = L;
			if (MM_EQ3(D, G, B, P) && MM_NONE2(D, H, r[1][x + 1])) L = J;
		}
		if (F != E && F != A && F != G) {
			if (MM_EQ3(F, C, H, S) && MM_NONE2(F, B, r[5][x - 1])) K = M;
			if (MM_EQ3(F, I, B, P) && MM_NONE2(F, H, r[1][x - 1])) M = K;
		}
	}
#undef Bl
#undef Dl
#undef El
#undef Fl
#undef Hl
	out[0] = J; out[1] = K; out[2] = L; out[3] = M;
}


#ifdef PK_SCALE_NEON
/* The same rules as mmpx_pixel, for eight pixels in a row at once (lane k is the pixel at column x + k): every rule is a compare and a
 * select; a later rule overrides an earlier one in the scalar function's order, and the luma comes from the 565 value the way g_mm_luma
 * is made, so each lane's answer is the scalar one (tests/scale_neon_check.cpp). Flat pixels come out as themselves. */
#define MV(p) vld1q_u16(p)
#define MEQ(a, b) vceqq_u16((a), (b))
#define MNE(a, b) vmvnq_u16(vceqq_u16((a), (b)))
#define MAND(a, b) vandq_u16((a), (b))
#define MOR(a, b) vorrq_u16((a), (b))
#define MSEL(m, a, b) vbslq_u16((m), (a), (b))
#define MANY3(b, a0, a1, a2) MOR(MOR(MEQ(b, a0), MEQ(b, a1)), MEQ(b, a2))
#define MEQ2(b, a0, a1) MAND(MEQ(b, a0), MEQ(b, a1))
#define MEQ3(b, a0, a1, a2) MAND(MAND(MEQ(b, a0), MEQ(b, a1)), MEQ(b, a2))
#define MEQ4(b, a0, a1, a2, a3) MAND(MEQ3(b, a0, a1, a2), MEQ(b, a3))
#define MNONE2(b, a0, a1) MAND(MNE(b, a0), MNE(b, a1))
#define MNONE4(b, a0, a1, a2, a3) MAND(MNONE2(b, a0, a1), MNONE2(b, a2, a3))

static inline uint16x8_t mm_luma8(uint16x8_t v)
{
	const uint16x8_t r = vshrq_n_u16(v, 11);
	const uint16x8_t g = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63));
	const uint16x8_t b = vandq_u16(v, vdupq_n_u16(31));
	const uint16x8_t r8 = vorrq_u16(vshlq_n_u16(r, 3), vshrq_n_u16(r, 2));
	const uint16x8_t g8 = vorrq_u16(vshlq_n_u16(g, 2), vshrq_n_u16(g, 4));
	const uint16x8_t b8 = vorrq_u16(vshlq_n_u16(b, 3), vshrq_n_u16(b, 2));
	return vaddq_u16(vaddq_u16(vaddq_u16(r8, g8), b8), vdupq_n_u16(1));
}

static void mmpx_pixel8(const uint16_t *const r[7],
                        const uint16_t *l2, const uint16_t *l3, const uint16_t *l4,
                        int x, uint16x8_t out[4])
{
	uint16x8_t A, B, C, D, E, F, G, H, I, Q, R;
	{
		const uint16x8_t r2_lo = MV(r[2] + x - 3), r2_hi = MV(r[2] + x + 5);
		A = vextq_u16(r2_lo, r2_hi, 2); B = vextq_u16(r2_lo, r2_hi, 3); C = vextq_u16(r2_lo, r2_hi, 4);
	}
	{
		const uint16x8_t r3_lo = MV(r[3] + x - 3), r3_hi = MV(r[3] + x + 5);
		Q = vextq_u16(r3_lo, r3_hi, 1); D = vextq_u16(r3_lo, r3_hi, 2);
		E = vextq_u16(r3_lo, r3_hi, 3); F = vextq_u16(r3_lo, r3_hi, 4); R = vextq_u16(r3_lo, r3_hi, 5);
	}
	{
		const uint16x8_t r4_lo = MV(r[4] + x - 3), r4_hi = MV(r[4] + x + 5);
		G = vextq_u16(r4_lo, r4_hi, 2); H = vextq_u16(r4_lo, r4_hi, 3); I = vextq_u16(r4_lo, r4_hi, 4);
	}
	const uint16x8_t P = MV(r[1] + x), S = MV(r[5] + x);
	uint16x8_t Dl, El, Fl;
	{
		const uint16x8_t l3_lo = MV(l3 + x - 3), l3_hi = MV(l3 + x + 5);
		Dl = vextq_u16(l3_lo, l3_hi, 2); El = vextq_u16(l3_lo, l3_hi, 3); Fl = vextq_u16(l3_lo, l3_hi, 4);
	}
	const uint16x8_t Bl = MV(l2 + x), Hl = MV(l4 + x);
	uint16x8_t J = E, K = E, L = E, M = E, c;

	/* 1:1 slope rules */
	c = MAND(MAND(MAND(MEQ(D, B), MNE(D, H)), MNE(D, F)),
	         MAND(MAND(MOR(vcgeq_u16(El, Dl), MEQ(E, A)), MANY3(E, A, C, G)), MOR(MOR(MOR(vcltq_u16(El, Dl), MNE(A, D)), MNE(E, P)), MNE(E, Q))));
	J = MSEL(c, D, J);
	c = MAND(MAND(MAND(MEQ(B, F), MNE(B, D)), MNE(B, H)),
	         MAND(MAND(MOR(vcgeq_u16(El, Bl), MEQ(E, C)), MANY3(E, A, C, I)), MOR(MOR(MOR(vcltq_u16(El, Bl), MNE(C, B)), MNE(E, P)), MNE(E, R))));
	K = MSEL(c, B, K);
	c = MAND(MAND(MAND(MEQ(H, D), MNE(H, F)), MNE(H, B)),
	         MAND(MAND(MOR(vcgeq_u16(El, Hl), MEQ(E, G)), MANY3(E, A, G, I)), MOR(MOR(MOR(vcltq_u16(El, Hl), MNE(G, H)), MNE(E, S)), MNE(E, Q))));
	L = MSEL(c, H, L);
	c = MAND(MAND(MAND(MEQ(F, H), MNE(F, B)), MNE(F, D)),
	         MAND(MAND(MOR(vcgeq_u16(El, Fl), MEQ(E, I)), MANY3(E, C, G, I)), MOR(MOR(MOR(vcltq_u16(El, Fl), MNE(I, H)), MNE(E, R)), MNE(E, S))));
	M = MSEL(c, F, M);

	/* Intersection rules */
	c = MAND(MAND(MNE(E, F), MEQ4(E, C, I, D, Q)), MAND(MEQ2(F, B, H), MNE(F, MV(r[3] + x + 3))));
	K = MSEL(c, F, K); M = MSEL(c, F, M);
	c = MAND(MAND(MNE(E, D), MEQ4(E, A, G, F, R)), MAND(MEQ2(D, B, H), MNE(D, MV(r[3] + x - 3))));
	J = MSEL(c, D, J); L = MSEL(c, D, L);
	c = MAND(MAND(MNE(E, H), MEQ4(E, G, I, B, P)), MAND(MEQ2(H, D, F), MNE(H, MV(r[6] + x))));
	L = MSEL(c, H, L); M = MSEL(c, H, M);
	c = MAND(MAND(MNE(E, B), MEQ4(E, A, C, H, S)), MAND(MEQ2(B, D, F), MNE(B, MV(r[0] + x))));
	J = MSEL(c, B, J); K = MSEL(c, B, K);
	c = MAND(MAND(vcltq_u16(Bl, El), MEQ4(E, G, H, I, S)), MNONE4(E, A, D, C, F));
	J = MSEL(c, B, J); K = MSEL(c, B, K);
	c = MAND(MAND(vcltq_u16(Hl, El), MEQ4(E, A, B, C, P)), MNONE4(E, D, G, I, F));
	L = MSEL(c, H, L); M = MSEL(c, H, M);
	c = MAND(MAND(vcltq_u16(Fl, El), MEQ4(E, A, D, G, Q)), MNONE4(E, B, C, I, H));
	K = MSEL(c, F, K); M = MSEL(c, F, M);
	c = MAND(MAND(vcltq_u16(Dl, El), MEQ4(E, C, F, I, R)), MNONE4(E, B, A, G, H));
	J = MSEL(c, D, J); L = MSEL(c, D, L);

	/* 2:1 slope rules (each one reads the values the earlier ones left) */
	{
		const uint16x8_t hb = MNE(H, B), fd = MNE(F, D);
		uint16x8_t g1, c1;
		g1 = MAND(hb, MAND(MAND(MNE(H, A), MNE(H, E)), MNE(H, C)));
		c1 = MAND(g1, MAND(MEQ3(H, G, F, R), MNONE2(H, D, MV(r[2] + x + 2))));
		L = MSEL(c1, M, L);
		c1 = MAND(g1, MAND(MEQ3(H, I, D, Q), MNONE2(H, F, MV(r[2] + x - 2))));
		M = MSEL(c1, L, M);
		g1 = MAND(hb, MAND(MAND(MNE(B, I), MNE(B, G)), MNE(B, E)));
		c1 = MAND(g1, MAND(MEQ3(B, A, F, R), MNONE2(B, D, MV(r[4] + x + 2))));
		J = MSEL(c1, K, J);
		c1 = MAND(g1, MAND(MEQ3(B, C, D, Q), MNONE2(B, F, MV(r[4] + x - 2))));
		K = MSEL(c1, J, K);
		g1 = MAND(fd, MAND(MAND(MNE(D, I), MNE(D, E)), MNE(D, C)));
		c1 = MAND(g1, MAND(MEQ3(D, A, H, S), MNONE2(D, B, MV(r[5] + x + 1))));
		J = MSEL(c1, L, J);
		c1 = MAND(g1, MAND(MEQ3(D, G, B, P), MNONE2(D, H, MV(r[1] + x + 1))));
		L = MSEL(c1, J, L);
		g1 = MAND(fd, MAND(MAND(MNE(F, E), MNE(F, A)), MNE(F, G)));
		c1 = MAND(g1, MAND(MEQ3(F, C, H, S), MNONE2(F, B, MV(r[5] + x - 1))));
		K = MSEL(c1, M, K);
		c1 = MAND(g1, MAND(MEQ3(F, I, B, P), MNONE2(F, H, MV(r[1] + x - 1))));
		M = MSEL(c1, K, M);
	}
	out[0] = J; out[1] = K; out[2] = L; out[3] = M;
}
#undef MV
#undef MEQ
#undef MNE
#undef MAND
#undef MOR
#undef MSEL
#undef MANY3
#undef MEQ2
#undef MEQ3
#undef MEQ4
#undef MNONE2
#undef MNONE4

/* 8-bit bitmask of which of the eight lanes of a mask (0xFFFF or 0) are set (pure ARMv7 NEON, single NEON->GPR move) */
static inline unsigned mask_bits(uint16x8_t m)
{
	static const uint16_t kBits[8] = { 1, 2, 4, 8, 16, 32, 64, 128 };
	const uint16x8_t b = vandq_u16(m, vld1q_u16(kBits));
	const uint16x4_t p4 = vorr_u16(vget_low_u16(b), vget_high_u16(b));
	const uint16x4_t p2 = vpadd_u16(p4, p4);
	const uint16x4_t p1 = vpadd_u16(p2, p2);
	return (unsigned) vget_lane_u16(p1, 0);
}
#endif

static unsigned mmpx_rows(const uint16_t *src, int w, int h, int spitch, uint16_t *dst, int dpitch, int y0, int y1, int cx0, int cx1)
{
	uint16_t buf[(MM_BAND + 2 * MM_PAD) * MM_BSTRIDE];
	const uint16_t *rows[MM_BAND + 2 * MM_PAD];
#ifdef PK_SCALE_NEON
	uint16_t lbuf[3 * MM_BSTRIDE];
	int lrow_id[3];
#endif
	unsigned busy = 0;
	for (int ya = y0; ya < y1; ya += MM_BAND) {
		const int yb = ya + MM_BAND < y1 ? ya + MM_BAND : y1;
		for (int xa = cx0; xa < cx1; xa += MM_SPAN) {
			const int xb = xa + MM_SPAN < cx1 ? xa + MM_SPAN : cx1;
			const int bw = xb - xa + 2 * MM_PAD, nrows = yb - ya + 2 * MM_PAD;
			const int bstride = (bw + 7) & ~7;
			for (int i = 0; i < nrows; i++) {
				int sy = ya - MM_PAD + i;
				uint16_t *d = buf + (size_t) bstride * i;
				sy = sy < 0 ? 0 : sy > h - 1 ? h - 1 : sy;
				const uint16_t *s = src + (size_t) spitch * sy;
				const int lo = xa - MM_PAD, hi = xb + MM_PAD;
				rows[i] = d;
				for (int k = lo; k < 0; k++) d[k - lo] = s[0];
				const int in0 = lo < 0 ? 0 : lo, in1 = hi > w ? w : hi;
				if (in1 > in0) memcpy(d + (in0 - lo), s + in0, (size_t) (in1 - in0) * 2u);
				for (int k = w; k < hi; k++) d[k - lo] = s[w - 1];
				for (int k = bw; k < bstride; k++) d[k] = 0;
			}
#ifdef PK_SCALE_NEON
			lrow_id[0] = lrow_id[1] = lrow_id[2] = -1;
#endif
			for (int y = ya; y < yb; y++) {
				const int ry = y - ya;
				const uint16_t *const *r = rows + ry;
				uint16_t *o = dst + (size_t) dpitch * 2u * (size_t) y + 2u * (size_t) xa;
				const int xend = MM_PAD + (xb - xa);
				int x = MM_PAD;
#ifdef PK_SCALE_NEON
				if (use_neon() && x + 8 <= xend) {
					/* eight pixels at a time: carry 3 aligned row windows across x += 8, derive 3x3 neighbours via vextq_u16,
					 * and compute each band row's luma lazily at most once per band in a 3-row rolling buffer. */
					uint16x8_t r2_lo = vld1q_u16(r[2]);
					uint16x8_t r3_lo = vld1q_u16(r[3]);
					uint16x8_t r4_lo = vld1q_u16(r[4]);
					const uint16_t *l2 = 0, *l3 = 0, *l4 = 0;
					for (; x + 8 <= xend; x += 8, o += 16) {
						const uint16x8_t r2_hi = vld1q_u16(r[2] + x + 5);
						const uint16x8_t r3_hi = vld1q_u16(r[3] + x + 5);
						const uint16x8_t r4_hi = vld1q_u16(r[4] + x + 5);
						const uint16x8_t E = vextq_u16(r3_lo, r3_hi, 3);
						uint16x8_t f = vceqq_u16(E, vextq_u16(r2_lo, r2_hi, 2));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r2_lo, r2_hi, 3)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r2_lo, r2_hi, 4)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r3_lo, r3_hi, 2)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r3_lo, r3_hi, 4)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r4_lo, r4_hi, 2)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r4_lo, r4_hi, 3)));
						f = vandq_u16(f, vceqq_u16(E, vextq_u16(r4_lo, r4_hi, 4)));
						r2_lo = r2_hi; r3_lo = r3_hi; r4_lo = r4_hi;
						const uint64x2_t f64 = vreinterpretq_u64_u16(f);
						if ((vgetq_lane_u64(f64, 0) & vgetq_lane_u64(f64, 1)) == ~(uint64_t) 0) {
							uint16x8x2_t two; two.val[0] = E; two.val[1] = E;
							vst2q_u16(o, two);
							vst2q_u16(o + dpitch, two);
							continue;
						}
						if (!l3) {
							const int ris[3] = { ry + 2, ry + 3, ry + 4 };
							const uint16_t *ls[3];
							for (int t = 0; t < 3; t++) {
								const int ri = ris[t];
								const int slot = ri % 3;
								uint16_t *dst_l = lbuf + (size_t) slot * bstride;
								if (lrow_id[slot] != ri) {
									const uint16_t *src_r = rows[ri];
									for (int c = 0; c < bstride; c += 8)
										vst1q_u16(dst_l + c, mm_luma8(vld1q_u16(src_r + c)));
									lrow_id[slot] = ri;
								}
								ls[t] = dst_l;
							}
							l2 = ls[0]; l3 = ls[1]; l4 = ls[2];
						}
						uint16x8_t v[4];
						mmpx_pixel8(r, l2, l3, l4, x, v);
						uint16x8x2_t top, bot;
						top.val[0] = v[0]; top.val[1] = v[1]; bot.val[0] = v[2]; bot.val[1] = v[3];
						vst2q_u16(o, top);
						vst2q_u16(o + dpitch, bot);
						busy += (unsigned) (8 - __builtin_popcount(mask_bits(f)));
					}
				}
#endif
				for (; x + 8 <= xend; x += 8, o += 16) {
					/* eight pixels at once: which have all eight neighbours equal to themselves (a flat spot, copied) */
					typedef uint16_t v8h __attribute__((vector_size(16)));
					v8h Ev, n0, n1, n2, n3, n4, n5, n6, n7;
					memcpy(&Ev, &r[3][x], 16);
					memcpy(&n0, &r[2][x - 1], 16); memcpy(&n1, &r[2][x], 16); memcpy(&n2, &r[2][x + 1], 16); memcpy(&n3, &r[3][x - 1], 16);
					memcpy(&n4, &r[3][x + 1], 16); memcpy(&n5, &r[4][x - 1], 16); memcpy(&n6, &r[4][x], 16); memcpy(&n7, &r[4][x + 1], 16);
					const v8h ne = (v8h) ((n0 != Ev) | (n1 != Ev) | (n2 != Ev) | (n3 != Ev) | (n4 != Ev) | (n5 != Ev) | (n6 != Ev) | (n7 != Ev));
					uint16_t nem[8];
					memcpy(nem, &ne, 16);
					for (int k = 0; k < 8; k++) {
						uint16_t *ok = o + 2 * k;
						if (!nem[k]) { const uint16_t E = r[3][x + k]; ok[0] = ok[1] = ok[dpitch] = ok[dpitch + 1] = E; }
						else {
							uint16_t q[4];
							mmpx_pixel(r, x + k, q);
							ok[0] = q[0]; ok[1] = q[1]; ok[dpitch] = q[2]; ok[dpitch + 1] = q[3];
							busy++;
						}
					}
				}
				for (; x < xend; x++, o += 2) {
					const uint16_t E = r[3][x];
					if ((((r[2][x - 1] ^ E) | (r[2][x] ^ E) | (r[2][x + 1] ^ E) | (r[3][x - 1] ^ E) | (r[3][x + 1] ^ E) |
					      (r[4][x - 1] ^ E) | (r[4][x] ^ E) | (r[4][x + 1] ^ E)) == 0)) {
						o[0] = o[1] = o[dpitch] = o[dpitch + 1] = E;
					} else {
						uint16_t q[4];
						mmpx_pixel(r, x, q);
						o[0] = q[0]; o[1] = q[1]; o[dpitch] = q[2]; o[dpitch + 1] = q[3];
						busy++;
					}
				}
			}
		}
	}
	return busy;
}

/* ---- xBR lv2 ---------------------------------------------------------------------------------------------------- */

/* ---- xBR lv2, integer (the definition of xBR here) ---------------------------------------------------------------------------------
 * Hyllian's shader, with its arithmetic done in integers so that eight pixels can be decided at once in 16 bit vector lanes (NEON on the
 * console, SSE on a PC) and every platform makes the same picture. What differs from the shader's float arithmetic (xbr_reference): the
 * luminance is rounded to 1/64 (rgbw = 14.352, 28.176, 5.472 times the channel in 0..1, each term rounded), so "equal within 15" is
 * 960 and the shader's 0.1 bias is 6; the ramps are rounded to 1/256; a blend is done on 12 bit channels with the weight in 1/256.
 * Decisions differ from the float shader only at exact luminance ties and blends by at most one step of a 5 / 6 bit channel
 * (tests/test_scale.cpp counts both). xbr_reference_int() is the literal per output pixel transcription; scale_rows() must equal it. */

static const float kAo[4] = { 1.0f, -1.0f, -1.0f, 1.0f }, kBo[4] = { 1.0f, 1.0f, -1.0f, -1.0f }, kCo[4] = { 1.5f, 0.5f, -0.5f, 0.5f };
static const float kAx[4] = { 1.0f, -1.0f, -1.0f, 1.0f }, kBx[4] = { 0.5f, 2.0f, -0.5f, -2.0f }, kCx[4] = { 1.0f, 1.0f, -0.5f, 0.0f };
static const float kAy[4] = { 1.0f, -1.0f, -1.0f, 1.0f }, kBy[4] = { 2.0f, 0.5f, -2.0f, -0.5f }, kCy[4] = { 2.0f, 0.0f, -1.0f, 0.5f };
static const float kCi = 0.25f;

static inline float clamp01f(float x) { return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }

enum { XQ_EQ = 960, XQ_BIAS = 6 };           /* 15 and 0.1 of the shader, in 1/64 */
static uint16_t g_lq_r[32], g_lq_g[64], g_lq_b[32];     /* luminance in 1/64 */
static uint16_t g_c12_r[32], g_c12_g[64];                /* a channel as 0..4095 (blue uses the red table) */

/* The four ramps of one sub pixel (scale s, sub pixel sx, sy), per lane, in 1/256: what the shader computes from fract(texCoord * TextureSize). */
struct SubRamp { int f45i[4], f45[4], f30[4], f60[4]; };
static SubRamp g_ramps2[4], g_ramps3[9];

static void make_ramps(int s, SubRamp *out)
{
	const float S = (float) s;
	const float delta = 1.0f / S, dl[4] = { 0.5f / S, 1.0f / S, 0.5f / S, 1.0f / S }, du[4] = { 1.0f / S, 0.5f / S, 1.0f / S, 0.5f / S };
	for (int sy = 0; sy < s; sy++)
		for (int sx = 0; sx < s; sx++) {
			const float fpx = ((float) sx + 0.5f) / S, fpy = ((float) sy + 0.5f) / S;
			SubRamp &r = out[sy * s + sx];
			for (int l = 0; l < 4; l++) {
				const float fx = kAo[l] * fpy + kBo[l] * fpx, fxl = kAx[l] * fpy + kBx[l] * fpx, fxu = kAy[l] * fpy + kBy[l] * fpx;
				r.f45i[l] = (int) (clamp01f((fx + delta - kCo[l] - kCi) / (2.0f * delta)) * 256.0f + 0.5f);
				r.f45[l] = (int) (clamp01f((fx + delta - kCo[l]) / (2.0f * delta)) * 256.0f + 0.5f);
				r.f30[l] = (int) (clamp01f((fxl + dl[l] - kCx[l]) / (2.0f * dl[l])) * 256.0f + 0.5f);
				r.f60[l] = (int) (clamp01f((fxu + du[l] - kCy[l]) / (2.0f * du[l])) * 256.0f + 0.5f);
			}
		}
}

static void xbr_tables_init()
{
	for (int i = 0; i < 32; i++) { g_lq_r[i] = (uint16_t) (int) ((double) i / 31.0 * 14.352 * 64.0 + 0.5); g_lq_b[i] = (uint16_t) (int) ((double) i / 31.0 * 5.472 * 64.0 + 0.5); g_c12_r[i] = (uint16_t) ((i * 4095 + 15) / 31); }
	for (int i = 0; i < 64; i++) { g_lq_g[i] = (uint16_t) (int) ((double) i / 63.0 * 28.176 * 64.0 + 0.5); g_c12_g[i] = (uint16_t) ((i * 4095 + 31) / 63); }
	make_ramps(2, g_ramps2);
	make_ramps(3, g_ramps3);
}

static inline unsigned lumq(unsigned v) { return (unsigned) g_lq_r[(v >> 11) & 31] + g_lq_g[(v >> 5) & 63] + g_lq_b[v & 31]; }

/* the float helpers of the literal float transcription below */
static inline void unpack565(unsigned v, float c[3])
{
	c[0] = g_ur[(v >> 11) & 31];
	c[1] = g_ug[(v >> 5) & 63];
	c[2] = g_ur[v & 31];
}
static inline unsigned pack565(const float c[3])
{
	int r = (int) (c[0] * 31.0f + 0.5f), g = (int) (c[1] * 63.0f + 0.5f), b = (int) (c[2] * 31.0f + 0.5f);
	r = r < 0 ? 0 : r > 31 ? 31 : r; g = g < 0 ? 0 : g > 63 ? 63 : g; b = b < 0 ? 0 : b > 31 ? 31 : b;
	return (unsigned) ((r << 11) | (g << 5) | b);
}
static inline float cdf(const float a[3], const float b[3])
{
	const float d0 = fabsf(a[0] - b[0]), d1 = fabsf(a[1] - b[1]), d2 = fabsf(a[2] - b[2]);
	return d0 + d1 + d2;
}

/* ---- the decisions of one pixel, written once as a template over the lane type: scalar (the reference) or eight 16 bit lanes ---------- */

typedef uint16_t v8u __attribute__((vector_size(16)));
typedef int16_t v8m __attribute__((vector_size(16)));

static inline v8u vabd(v8u a, v8u b) { const v8m c = (v8m) (a > b); return (v8u) ((c & (v8m) (a - b)) | (~c & (v8m) (b - a))); }

/* Decision of one lane from the twelve luminances. Returns edr | edr_l << 1 | edr_u << 2 | edri << 3 | px << 4. */
static inline unsigned xdec_lane(int b, int c, int d, int e, int f, int g, int h, int i, int i4, int i5, int h5, int f4)
{
#define AD(a, b_) ((a) > (b_) ? (a) - (b_) : (b_) - (a))
#define EQ(a, b_) (AD(a, b_) <= XQ_EQ)
#define NEQ(a, b_) (!EQ(a, b_))
	const bool irlv0 = e != f && e != h;
	if (!irlv0) {
		/* edri, edr, edr_l and edr_u all need irlv0 or edr (which is built on irlv1 = irlv0 * ...): only px remains */
		return (unsigned) (AD(e, h) >= AD(e, f)) << 4;
	}
	const bool irlv1 = (NEQ(f, b) && NEQ(f, c)) || (NEQ(h, d) && NEQ(h, g)) ||
	                   (EQ(e, i) && ((NEQ(f, f4) && NEQ(f, i4)) || (NEQ(h, h5) && NEQ(h, i5)))) || EQ(e, g) || EQ(e, c);
	const bool irlv2l = e != g && d != g, irlv2u = e != c && b != c;
	const int wd1 = AD(e, c) + AD(e, g) + AD(i, h5) + AD(i, f4) + 4 * AD(h, f);
	const int wd2 = AD(h, d) + AD(h, i5) + AD(f, i4) + AD(f, b) + 4 * AD(e, i);
	const bool edri = wd2 >= wd1;
	const bool edr = wd2 >= wd1 + XQ_BIAS && irlv1;
	const bool edr_l = edr && irlv2l && AD(h, c) >= 2 * AD(f, g);
	const bool edr_u = edr && irlv2u && AD(f, g) >= 2 * AD(h, c);
	const bool px = AD(e, h) >= AD(e, f);
	return (unsigned) edr | (unsigned) edr_l << 1 | (unsigned) edr_u << 2 | (unsigned) edri << 3 | (unsigned) px << 4;
#undef AD
#undef EQ
#undef NEQ
}

/* Eight pixels at once: the same expressions on 16 bit lanes. Returns the five masks. */
struct XMasks { v8m edr, edl, edu, edi, px, any; };
static inline XMasks xdec_lane8(v8u b, v8u c, v8u d, v8u e, v8u f, v8u g, v8u h, v8u i, v8u i4, v8u i5, v8u h5, v8u f4)
{
	const v8u K = { XQ_EQ, XQ_EQ, XQ_EQ, XQ_EQ, XQ_EQ, XQ_EQ, XQ_EQ, XQ_EQ };
	const v8u BIAS = { XQ_BIAS, XQ_BIAS, XQ_BIAS, XQ_BIAS, XQ_BIAS, XQ_BIAS, XQ_BIAS, XQ_BIAS };
#define NEQM(a, b_) ((v8m) (vabd(a, b_) > K))
#define EQM(a, b_) ((v8m) (vabd(a, b_) <= K))
	const v8m irlv0 = (v8m) (e != f) & (v8m) (e != h);
	const v8m irlv1 = irlv0 & ((NEQM(f, b) & NEQM(f, c)) | (NEQM(h, d) & NEQM(h, g)) |
	                            (EQM(e, i) & ((NEQM(f, f4) & NEQM(f, i4)) | (NEQM(h, h5) & NEQM(h, i5)))) | EQM(e, g) | EQM(e, c));
	const v8m irlv2l = (v8m) (e != g) & (v8m) (d != g), irlv2u = (v8m) (e != c) & (v8m) (b != c);
	const v8u wd1 = vabd(e, c) + vabd(e, g) + vabd(i, h5) + vabd(i, f4) + (vabd(h, f) << 2);
	const v8u wd2 = vabd(h, d) + vabd(h, i5) + vabd(f, i4) + vabd(f, b) + (vabd(e, i) << 2);
	XMasks m;
	m.edi = (v8m) (wd2 >= wd1) & irlv0;
	m.edr = (v8m) (wd2 >= wd1 + BIAS) & irlv1;
	const v8u dhc = vabd(h, c), dfg = vabd(f, g);
	m.edl = (v8m) (dhc >= (dfg << 1)) & irlv2l & m.edr;
	m.edu = (v8m) (dfg >= (dhc << 1)) & irlv2u & m.edr;
	m.px = (v8m) (vabd(e, h) >= vabd(e, f));
	m.any = m.edr | m.edl | m.edu | m.edi;
	return m;
#undef NEQM
#undef EQM
}

/* ---- the colour of one output pixel ---------------------------------------------------------------------------------------------- */

struct Q12 { int r, g, b; };
static inline Q12 q12(unsigned v) { Q12 c = { g_c12_r[(v >> 11) & 31], g_c12_g[(v >> 5) & 63], g_c12_r[v & 31] }; return c; }
static inline Q12 qmix(Q12 x, Q12 y, int m)
{
	Q12 c = { (x.r * (256 - m) + y.r * m + 128) >> 8, (x.g * (256 - m) + y.g * m + 128) >> 8, (x.b * (256 - m) + y.b * m + 128) >> 8 };
	return c;
}
static inline int qabs(int a) { return a < 0 ? -a : a; }
static inline int qcdf(Q12 a, Q12 b) { return qabs(a.r - b.r) + qabs(a.g - b.g) + qabs(a.b - b.b); }
static inline unsigned qpack(Q12 c)
{
	return (unsigned) ((((c.r * 31 + 2047) / 4095) << 11) | (((c.g * 63 + 2047) / 4095) << 5) | ((c.b * 31 + 2047) / 4095));
}

/* from the pixel, its four neighbours' colours and the decision word: the colour of the sub pixel with ramps rp (the shader's last lines) */
static inline unsigned xbr_resolve_q(unsigned E16, Q12 E, const Q12 cand[4], const SubRamp &rp, unsigned dec)
{
	int mx[4];
	for (int l = 0; l < 4; l++) {
		int m = 0;
		if (dec >> (4 + l) & 1) { if (rp.f30[l] > m) m = rp.f30[l]; }          /* edr_l */
		if (dec >> (8 + l) & 1) { if (rp.f60[l] > m) m = rp.f60[l]; }          /* edr_u */
		if (dec >> l & 1) { if (rp.f45[l] > m) m = rp.f45[l]; }                /* edr */
		if (dec >> (12 + l) & 1) { if (rp.f45i[l] > m) m = rp.f45i[l]; }      /* edri */
		mx[l] = m;
	}
	if (!(mx[0] | mx[1] | mx[2] | mx[3])) return E16;
	Q12 res1 = E, res2 = E;
	if (mx[0] > 0) res1 = qmix(res1, cand[0], mx[0]);
	if (mx[2] > 0) res1 = qmix(res1, cand[2], mx[2]);
	if (mx[1] > 0) res2 = qmix(res2, cand[1], mx[1]);
	if (mx[3] > 0) res2 = qmix(res2, cand[3], mx[3]);
	return qpack(qcdf(E, res2) >= qcdf(E, res1) ? res2 : res1);
}

/* the decision word's layout: bit l edr, 4 + l edr_l, 8 + l edr_u, 12 + l edri, 16 + l px */
static inline unsigned xdec_word(const unsigned lane[4])
{
	unsigned w = 0;
	for (int l = 0; l < 4; l++) {
		const unsigned q = lane[l];
		w |= (q & 1u) << l | (q >> 1 & 1u) << (4 + l) | (q >> 2 & 1u) << (8 + l) | (q >> 3 & 1u) << (12 + l) | (q >> 4 & 1u) << (16 + l);
	}
	return w;
}

template <int s>
static unsigned xbr_rows(const uint16_t *src, int w, int h, int spitch, uint16_t *dst, int dpitch, int y0, int y1, int cx0, int cx1, ScaleScratch &sc)
{
	const SubRamp *ramps = (s == 2) ? g_ramps2 : g_ramps3;
	/* the luminance plane of the stripe: two rows above and below, two columns left and right, the border repeated; the stride has room for
	 * whole vectors of eight past the last pixel */
	const int nx = cx1 - cx0, lp = ((nx + 7) & ~7) + 4 + 8, lr = y1 - y0 + 4;
	if ((int) sc.lum.size() < lp * lr) sc.lum.resize((size_t) lp * lr);
	uint16_t *L = &sc.lum[0];
	for (int r = 0; r < lr; r++) {
		int sy = y0 - 2 + r;
		sy = sy < 0 ? 0 : sy > h - 1 ? h - 1 : sy;
		const uint16_t *sp = src + (size_t) spitch * sy;
		uint16_t *d = L + (size_t) lp * r;
		for (int c = 0; c < nx + 4; c++) {
			int sx = cx0 - 2 + c;
			sx = sx < 0 ? 0 : sx > w - 1 ? w - 1 : sx;
			d[c] = (uint16_t) lumq(sp[sx]);
		}
		for (int c = nx + 4; c < lp; c++) d[c] = 0;
	}
	unsigned busy = 0;
	for (int y = y0; y < y1; y++) {
		const uint16_t *lc = L + (size_t) lp * (y - y0 + 2) + 2;
		const int ym = y > 0 ? y - 1 : 0, yp = y < h - 1 ? y + 1 : h - 1;
		const uint16_t *rm = src + (size_t) spitch * ym, *r0 = src + (size_t) spitch * y, *rp = src + (size_t) spitch * yp;
		uint16_t *o = dst + (size_t) dpitch * (size_t) (y * s);
		for (int xg = 0; xg < nx; xg += 8) {
#define P(dy, dx) ({ v8u v_; memcpy(&v_, lc + (dy) * lp + xg + (dx), 16); v_; })
			const v8u A = P(-1, -1), B = P(-1, 0), C = P(-1, 1), D = P(0, -1), E = P(0, 0), F = P(0, 1), G = P(1, -1), H = P(1, 0), I = P(1, 1);
			const v8u A1 = P(-2, -1), B1 = P(-2, 0), C1 = P(-2, 1), G5 = P(2, -1), H5 = P(2, 0), I5 = P(2, 1);
			const v8u A0 = P(-1, -2), D0 = P(0, -2), G0 = P(1, -2), C4 = P(-1, 2), F4 = P(0, 2), I4 = P(1, 2);
#undef P
			/* flat: no lane has e != f and e != h; that is the same for all four rotations of the neighbours */
			const v8m act = ((v8m) (E != F) & (v8m) (E != H)) | ((v8m) (E != D) & (v8m) (E != B)) | ((v8m) (E != B) & (v8m) (E != F)) | ((v8m) (E != H) & (v8m) (E != D));
			const v8m anyact = act;
			unsigned long long a0, a1;
			memcpy(&a0, &anyact, 8); memcpy(&a1, (const char *) &anyact + 8, 8);
			const int left = nx - xg < 8 ? nx - xg : 8;
			if (!(a0 | a1)) {
				for (int k = 0; k < left; k++) {
					const uint16_t Ev = r0[cx0 + xg + k];
					uint16_t *q = o + (size_t) s * (cx0 + xg + k);
					for (int sy = 0; sy < s; sy++) for (int sx = 0; sx < s; sx++) q[(size_t) dpitch * sy + sx] = Ev;
				}
				continue;
			}
			const XMasks m0 = xdec_lane8(B, C, D, E, F, G, H, I, I4, I5, H5, F4);
			const XMasks m1 = xdec_lane8(D, A, H, E, B, I, F, C, C1, C4, F4, B1);
			const XMasks m2 = xdec_lane8(H, G, F, E, D, C, B, A, A0, A1, B1, D0);
			const XMasks m3 = xdec_lane8(F, I, B, E, H, A, D, G, G5, G0, D0, H5);
			const v8m anyd = m0.any | m1.any | m2.any | m3.any;
			int16_t ed[4][5][8], anyv[8];
			memcpy(ed[0][0], &m0.edr, 16); memcpy(ed[0][1], &m0.edl, 16); memcpy(ed[0][2], &m0.edu, 16); memcpy(ed[0][3], &m0.edi, 16); memcpy(ed[0][4], &m0.px, 16);
			memcpy(ed[1][0], &m1.edr, 16); memcpy(ed[1][1], &m1.edl, 16); memcpy(ed[1][2], &m1.edu, 16); memcpy(ed[1][3], &m1.edi, 16); memcpy(ed[1][4], &m1.px, 16);
			memcpy(ed[2][0], &m2.edr, 16); memcpy(ed[2][1], &m2.edl, 16); memcpy(ed[2][2], &m2.edu, 16); memcpy(ed[2][3], &m2.edi, 16); memcpy(ed[2][4], &m2.px, 16);
			memcpy(ed[3][0], &m3.edr, 16); memcpy(ed[3][1], &m3.edl, 16); memcpy(ed[3][2], &m3.edu, 16); memcpy(ed[3][3], &m3.edi, 16); memcpy(ed[3][4], &m3.px, 16);
			memcpy(anyv, &anyd, 16);
			for (int k = 0; k < left; k++) {
				const int x = cx0 + xg + k;
				const uint16_t E16 = r0[x];
				uint16_t *q = o + (size_t) s * x;
				if (!anyv[k]) {
					for (int sy = 0; sy < s; sy++) for (int sx = 0; sx < s; sx++) q[(size_t) dpitch * sy + sx] = E16;
					continue;
				}
				busy++;
				unsigned lane[4];
				for (int l = 0; l < 4; l++)
					lane[l] = (unsigned) (ed[l][0][k] & 1) | (unsigned) (ed[l][1][k] & 1) << 1 | (unsigned) (ed[l][2][k] & 1) << 2 | (unsigned) (ed[l][3][k] & 1) << 3 | (unsigned) (ed[l][4][k] & 1) << 4;
				const unsigned dec = xdec_word(lane);
				const int xm = x > 0 ? x - 1 : 0, xp = x < w - 1 ? x + 1 : w - 1;
				const Q12 cE = q12(E16), cB = q12(rm[x]), cD = q12(r0[xm]), cF = q12(r0[xp]), cH = q12(rp[x]);
				Q12 cand[4];
				cand[0] = (dec >> 16 & 1) ? cF : cH;
				cand[1] = (dec >> 17 & 1) ? cB : cF;
				cand[2] = (dec >> 18 & 1) ? cD : cB;
				cand[3] = (dec >> 19 & 1) ? cH : cD;
				for (int sy = 0; sy < s; sy++)
					for (int sx = 0; sx < s; sx++) q[(size_t) dpitch * sy + sx] = (uint16_t) xbr_resolve_q(E16, cE, cand, ramps[sy * s + sx], dec);
			}
		}
	}
	return busy;
}


#ifdef PK_SCALE_NEON
/* ---- xBR lv2 in NEON -------------------------------------------------------------------------------------------------------------------
 * The same arithmetic as the C loop above (and as xbr_reference_int), eight pixels at a time in 16 bit lanes, all the way to the stored
 * pixels: the luminance plane, the decisions of the four rotations (vabd, compare, select: no branch on a pixel), and the colour of every
 * output pixel (the 12 bit blends, the choice of the nearer result, the 565 rounding) for the whole group at once; a group with no edge is
 * stored as copies. Output bit for bit the C loop's (tests/scale_neon_check.cpp, and xbr_neon_selftest() at start-up for the arithmetic
 * that replaces a table: the luminance, the 565 to 12 bit expansion and the rounding back).
 *   luminance:  vqrdmulh of (channel << 4 or 5) by a 15 bit constant (the three tables are exactly that for every channel value)
 *   12 bit:     red/blue 132 i + ((13 i + 50) >> 7), green 65 i
 *   rounding:   green (8 c + 4) * 63 as vqrdmulh; red/blue vqdmulh(8 c, 3969), then a rounding shift by 7
 *   blends:     a weight is a few quarters (or 3/8) that follow from nested decisions, so it is a sum of masks: see xsub */

static inline uint16x8_t lum8(uint16x8_t v)
{
	const int16x8_t r = vreinterpretq_s16_u16(vandq_u16(vshrq_n_u16(v, 6), vdupq_n_u16(0x3E0)));
	const int16x8_t g = vreinterpretq_s16_u16(vandq_u16(v, vdupq_n_u16(0x7E0)));
	const int16x8_t b = vreinterpretq_s16_u16(vandq_u16(vshlq_n_u16(v, 4), vdupq_n_u16(0x1F0)));
	return vreinterpretq_u16_s16(vaddq_s16(vaddq_s16(vqrdmulhq_n_s16(r, 30341), vqrdmulhq_n_s16(g, 29310)), vqrdmulhq_n_s16(b, 23134)));
}

struct XM { uint16x8_t edr, edl, edu, edi, px; };      /* edl and edu imply edr, edr implies edi (so edi is "any") */

static inline XM xdec8_rot(
	uint16x8_t irlv0, uint16x8_t K, uint16x8_t BIAS,
	uint16x8_t nq_fb, uint16x8_t nq_fc, uint16x8_t nq_hd, uint16x8_t nq_hg,
	uint16x8_t d_ei, uint16x8_t eq_ei,
	uint16x8_t nq_ff4, uint16x8_t nq_hh5,
	uint16x8_t d_fi4, uint16x8_t d_hi5,
	uint16x8_t eq_ec_eg, uint16x8_t s_ec_eg, uint16x8_t s_fb_hd,
	uint16x8_t ne_eg, uint16x8_t ne_dg, uint16x8_t ne_ec, uint16x8_t ne_bc,
	uint16x8_t d_ih5, uint16x8_t d_if4, uint16x8_t d_hf,
	uint16x8_t dhc, uint16x8_t dfg, uint16x8_t px)
{
	const uint16x8_t nq_fi4 = vcgtq_u16(d_fi4, K);
	const uint16x8_t nq_hi5 = vcgtq_u16(d_hi5, K);
	const uint16x8_t irlv1 = vandq_u16(irlv0, vorrq_u16(
		vorrq_u16(
			vorrq_u16(vandq_u16(nq_fb, nq_fc), vandq_u16(nq_hd, nq_hg)),
			vandq_u16(eq_ei, vorrq_u16(vandq_u16(nq_ff4, nq_fi4), vandq_u16(nq_hh5, nq_hi5)))),
		eq_ec_eg));
	const uint16x8_t irlv2l = vandq_u16(ne_eg, ne_dg);
	const uint16x8_t irlv2u = vandq_u16(ne_ec, ne_bc);
	const uint16x8_t wd1 = vaddq_u16(vaddq_u16(s_ec_eg, vaddq_u16(d_ih5, d_if4)), vshlq_n_u16(d_hf, 2));
	const uint16x8_t wd2 = vaddq_u16(vaddq_u16(s_fb_hd, vaddq_u16(d_hi5, d_fi4)), vshlq_n_u16(d_ei, 2));
	XM m;
	m.edi = vandq_u16(vcgeq_u16(wd2, wd1), irlv0);
	m.edr = vandq_u16(vcgeq_u16(wd2, vaddq_u16(wd1, BIAS)), irlv1);
	m.edl = vandq_u16(vandq_u16(vcgeq_u16(dhc, vshlq_n_u16(dfg, 1)), irlv2l), m.edr);
	m.edu = vandq_u16(vandq_u16(vcgeq_u16(dfg, vshlq_n_u16(dhc, 1)), irlv2u), m.edr);
	m.px = px;
	return m;
}

struct C12 { int16x8_t r, g, b; };
static inline C12 c12v(uint16x8_t v)
{
	const uint16x8_t r5 = vshrq_n_u16(v, 11), g6 = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63)), b5 = vandq_u16(v, vdupq_n_u16(31));
	const uint16x8_t k50 = vdupq_n_u16(50);
	C12 c;
	c.r = vreinterpretq_s16_u16(vmlaq_n_u16(vshrq_n_u16(vmlaq_n_u16(k50, r5, 13), 7), r5, 132));
	c.g = vreinterpretq_s16_u16(vmulq_n_u16(g6, 65));
	c.b = vreinterpretq_s16_u16(vmlaq_n_u16(vshrq_n_u16(vmlaq_n_u16(k50, b5, 13), 7), b5, 132));
	return c;
}

/* x + (((y - x) * m + 128) >> 8), which is (x * (256 - m) + y * m + 128) >> 8. The weight comes as nm = -128 m (0 .. -32768: 256 fits), so the
 * product is (x - y) * nm, and the rounding doubling multiply is the same rounding: (2 * 128 d m + 2^15) >> 16. */
static inline int16x8_t mix16(int16x8_t x, int16x8_t y, int16x8_t nm) { return vaddq_s16(x, vqrdmulhq_s16(vsubq_s16(x, y), nm)); }
static inline C12 mix12(const C12 &x, const C12 &y, int16x8_t nm)
{
	C12 c = { mix16(x.r, y.r, nm), mix16(x.g, y.g, nm), mix16(x.b, y.b, nm) };
	return c;
}
/* the same for the weight 64 (a quarter) where `on`, 0 elsewhere */
static inline int16x8_t quarter16(int16x8_t x, int16x8_t y, uint16x8_t on)
{
	return vrsraq_n_s16(x, vandq_s16(vsubq_s16(y, x), vreinterpretq_s16_u16(on)), 2);
}
static inline C12 quarter12(const C12 &x, const C12 &y, uint16x8_t on)
{
	C12 c = { quarter16(x.r, y.r, on), quarter16(x.g, y.g, on), quarter16(x.b, y.b, on) };
	return c;
}

/* (c * 31 + 2047) / 4095 for c in 0..4095 */
static inline uint16x8_t pack5(int16x8_t c)
{
	return vreinterpretq_u16_s16(vrshrq_n_s16(vqdmulhq_n_s16(vshlq_n_s16(c, 3), 3969), 7));
}
/* (c * 63 + 2047) / 4095 */
static inline uint16x8_t pack6(int16x8_t c)
{
	return vreinterpretq_u16_s16(vqrdmulhq_n_s16(vaddq_s16(vshlq_n_s16(c, 3), vdupq_n_s16(4)), 63));
}
static inline uint16x8_t pack565(const C12 &c)
{
	return vsliq_n_u16(vsliq_n_u16(pack5(c.b), pack6(c.g), 5), pack5(c.r), 11);
}

/* the colours of the output pixels of eight source pixels to memory: s rows of 8 * s pixels, `left` source pixels of them */
template <int s> static inline void store_rows(uint16_t *q, size_t dpitch, const uint16x8_t *res, int left);
template <> inline void store_rows<2>(uint16_t *q, size_t dpitch, const uint16x8_t *res, int left)
{
	for (int sy = 0; sy < 2; sy++) {
		uint16x8x2_t t; t.val[0] = res[sy * 2]; t.val[1] = res[sy * 2 + 1];
		if (left == 8) vst2q_u16(q + dpitch * sy, t);
		else { uint16_t tmp[16]; vst2q_u16(tmp, t); memcpy(q + dpitch * sy, tmp, (size_t) left * 4); }
	}
}
template <> inline void store_rows<3>(uint16_t *q, size_t dpitch, const uint16x8_t *res, int left)
{
	for (int sy = 0; sy < 3; sy++) {
		uint16x8x3_t t; t.val[0] = res[sy * 3]; t.val[1] = res[sy * 3 + 1]; t.val[2] = res[sy * 3 + 2];
		if (left == 8) vst3q_u16(q + dpitch * sy, t);
		else { uint16_t tmp[24]; vst3q_u16(tmp, t); memcpy(q + dpitch * sy, tmp, (size_t) left * 6); }
	}
}

/* Where a sub pixel lies fixes its ramps (make_ramps()). A corner lies in the corner of one lane, M: there the weights are 64, 128, 192 (2x) or 96, 192,
 * 256 (3x) for edi, edr, edl or edu, and the lanes next to M only reach it with a quarter (64): the one before with its edu, the one after with its
 * edl. The middle of an edge (3x) lies between two lanes, P (64 for edr, 192 for edu) and the one after (64 for edr, 192 for edl). The centre of
 * 3x is the colour itself. As the decisions are nested, a weight is a sum of their masks. xbr_neon_selftest() checks all of this against
 * make_ramps(). Lane numbers wrap at 4; sub pixel k = sy * s + sx. */
static constexpr int xcorner(int s, int k) { return s == 2 ? (k == 0 ? 2 : k == 1 ? 1 : k == 2 ? 3 : 0) : (k == 0 ? 2 : k == 2 ? 1 : k == 6 ? 3 : k == 8 ? 0 : -1); }
static constexpr int xedge(int k) { return k == 1 ? 1 : k == 3 ? 2 : k == 5 ? 0 : 3; }

/* -128 times the weight */
template <int s> static inline int16x8_t w_corner(const XM &m)
{
	const uint16x8_t a = vaddq_u16(m.edi, m.edr), e = vorrq_u16(m.edl, m.edu);
	if (s == 2) return vreinterpretq_s16_u16(vshlq_n_u16(vaddq_u16(a, e), 13));
	return vreinterpretq_s16_u16(vshlq_n_u16(vaddq_u16(a, vshlq_n_u16(vaddq_u16(a, e), 1)), 12));
}
static inline int16x8_t w_edge(uint16x8_t edr, uint16x8_t near_) { return vreinterpretq_s16_u16(vshlq_n_u16(vaddq_u16(edr, vaddq_u16(near_, near_)), 13)); }

struct XCtx {
	const XM *m[4];
	C12 cE, cd[4];
	uint16x8_t E16;
};

/* the colour of one sub pixel: the blends of lanes 0, 2 and of lanes 1, 3 (in that order), then the one farther from the colour itself (1, 3 on a tie) */
template <int s, int k>
static inline uint16x8_t xsub(const XCtx &c)
{
	enum { M = xcorner(s, k), CORNER = M >= 0, BEFORE = (M + 3) & 3, AFTER = (M + 1) & 3, P = CORNER ? 0 : xedge(k), N = (P + 1) & 3 };
	if (s == 3 && k == 4) return c.E16;
	const uint16x8_t any = CORNER ? vorrq_u16(c.m[M & 3]->edi, vorrq_u16(c.m[BEFORE]->edu, c.m[AFTER]->edl)) : vorrq_u16(c.m[P]->edr, c.m[N]->edr);
	const uint16x4_t z4 = vorr_u16(vget_low_u16(any), vget_high_u16(any));
	if (!vget_lane_u64(vreinterpret_u64_u16(z4), 0)) return c.E16;
	C12 one, two;           /* one: lane M or P; two: the others */
	if (CORNER) {
		one = mix12(c.cE, c.cd[M & 3], w_corner<s>(*c.m[M & 3]));
		if ((int) BEFORE < (int) AFTER) two = quarter12(quarter12(c.cE, c.cd[BEFORE], c.m[BEFORE]->edu), c.cd[AFTER], c.m[AFTER]->edl);
		else two = quarter12(quarter12(c.cE, c.cd[AFTER], c.m[AFTER]->edl), c.cd[BEFORE], c.m[BEFORE]->edu);
	} else {
		one = mix12(c.cE, c.cd[P], w_edge(c.m[P]->edr, c.m[P]->edu));
		two = mix12(c.cE, c.cd[N], w_edge(c.m[N]->edr, c.m[N]->edl));
	}
	const int16x8_t d1 = vaddq_s16(vaddq_s16(vabdq_s16(c.cE.r, one.r), vabdq_s16(c.cE.g, one.g)), vabdq_s16(c.cE.b, one.b));
	const int16x8_t d2 = vaddq_s16(vaddq_s16(vabdq_s16(c.cE.r, two.r), vabdq_s16(c.cE.g, two.g)), vabdq_s16(c.cE.b, two.b));
	const uint16x8_t t = ((CORNER ? M : P) & 1) ? vcgtq_s16(d2, d1) : vcgeq_s16(d2, d1);
	C12 rr = { vbslq_s16(t, two.r, one.r), vbslq_s16(t, two.g, one.g), vbslq_s16(t, two.b, one.b) };
	return pack565(rr);     /* where no lane reaches the sub pixel this is the colour itself, there and back */
}
template <int s, int k> struct XFill { static inline void go(const XCtx &c, uint16x8_t *res) { res[k] = xsub<s, k>(c); XFill<s, k + 1>::go(c, res); } };
template <> struct XFill<2, 4> { static inline void go(const XCtx &, uint16x8_t *) {} };
template <> struct XFill<3, 9> { static inline void go(const XCtx &, uint16x8_t *) {} };

enum { XBR_VEC_MIN = 2 };     /* fewer busy pixels than this in a group of eight: the one pixel at a time resolve */

template <int s>
static unsigned xbr_rows_neon(const uint16_t *src, int w, int h, int spitch, uint16_t *dst, int dpitch, int y0, int y1, int cx0, int cx1, ScaleScratch &sc)
{
	const SubRamp *ramps = (s == 2) ? g_ramps2 : g_ramps3;
	/* the stripe's colour plane and luminance plane: two rows above and below, two columns left and right, the border repeated; the stride
	 * is a whole number of vectors with room for the loads past the last pixel */
	const int nx = cx1 - cx0, lp = ((nx + 7) & ~7) + 16, lr = y1 - y0 + 4;
	if ((int) sc.lum.size() < lp * lr) sc.lum.resize((size_t) lp * lr);
	if ((int) sc.pad.size() < lp * lr) sc.pad.resize((size_t) lp * lr);
	uint16_t *L = &sc.lum[0], *P = &sc.pad[0];
	for (int r = 0; r < lr; r++) {
		int sy = y0 - 2 + r;
		sy = sy < 0 ? 0 : sy > h - 1 ? h - 1 : sy;
		const uint16_t *sp = src + (size_t) spitch * sy;
		uint16_t *pd = P + (size_t) lp * r, *ld = L + (size_t) lp * r;
		const int sx0 = cx0 - 2, cn = nx + 4;
		int c = 0;
		for (; c < cn && sx0 + c < 0; c++) pd[c] = sp[0];
		const int in_end = cn < w - sx0 ? cn : w - sx0;
		if (in_end > c) { memcpy(pd + c, sp + sx0 + c, (size_t) (in_end - c) * 2u); c = in_end; }
		for (; c < cn; c++) pd[c] = sp[w - 1];
		for (; c < lp; c++) pd[c] = 0;
		for (c = 0; c < lp; c += 8) vst1q_u16(ld + c, lum8(vld1q_u16(pd + c)));
	}
	const uint16x8_t lane_id = { 0, 1, 2, 3, 4, 5, 6, 7 };
	const uint16x8_t K = vdupq_n_u16(XQ_EQ), BIAS = vdupq_n_u16(XQ_BIAS);
	unsigned busy = 0;
	for (int y = y0; y < y1; y++) {
		const size_t off = (size_t) lp * (y - y0 + 2) + 2;
		const uint16_t *lc = L + off, *pc = P + off;
		uint16_t *o = dst + (size_t) dpitch * (size_t) (y * s);
		uint16x8_t rm1_lo = vld1q_u16(lc - lp - 2);
		uint16x8_t r0_lo  = vld1q_u16(lc - 2);
		uint16x8_t rp1_lo = vld1q_u16(lc + lp - 2);
		for (int xg = 0; xg < nx; xg += 8) {
			const int left = nx - xg < 8 ? nx - xg : 8;
			const uint16x8_t rm1_hi = vld1q_u16(lc - lp + xg + 6);
			const uint16x8_t r0_hi  = vld1q_u16(lc + xg + 6);
			const uint16x8_t rp1_hi = vld1q_u16(lc + lp + xg + 6);
			const uint16x8_t B = vextq_u16(rm1_lo, rm1_hi, 2);
			const uint16x8_t D = vextq_u16(r0_lo,  r0_hi,  1);
			const uint16x8_t E = vextq_u16(r0_lo,  r0_hi,  2);
			const uint16x8_t F = vextq_u16(r0_lo,  r0_hi,  3);
			const uint16x8_t H = vextq_u16(rp1_lo, rp1_hi, 2);
			/* flat: no lane has e != f and e != h, which is the same for all four rotations of the neighbours */
			const uint16x8_t ne_f = vmvnq_u16(vceqq_u16(E, F)), ne_h = vmvnq_u16(vceqq_u16(E, H));
			const uint16x8_t ne_d = vmvnq_u16(vceqq_u16(E, D)), ne_b = vmvnq_u16(vceqq_u16(E, B));
			const uint16x8_t irlv0_0 = vandq_u16(ne_f, ne_h), irlv0_1 = vandq_u16(ne_b, ne_f);
			const uint16x8_t irlv0_2 = vandq_u16(ne_d, ne_b), irlv0_3 = vandq_u16(ne_h, ne_d);
			const uint16x8_t act = vorrq_u16(vorrq_u16(irlv0_0, irlv0_2), vorrq_u16(irlv0_1, irlv0_3));
			const uint16x4_t a4 = vorr_u16(vget_low_u16(act), vget_high_u16(act));
			uint16_t *q = o + (size_t) s * (cx0 + xg);
			const uint16x8_t E16 = vld1q_u16(pc + xg);
			uint16x8_t res[s * s];
			if (!vget_lane_u64(vreinterpret_u64_u16(a4), 0)) {
				for (int k = 0; k < s * s; k++) res[k] = E16;
				store_rows<s>(q, (size_t) dpitch, res, left);
				rm1_lo = rm1_hi; r0_lo = r0_hi; rp1_lo = rp1_hi;
				continue;
			}
			const uint16x8_t A0 = rm1_lo;
			const uint16x8_t A  = vextq_u16(rm1_lo, rm1_hi, 1);
			const uint16x8_t C  = vextq_u16(rm1_lo, rm1_hi, 3);
			const uint16x8_t D0 = r0_lo;
			const uint16x8_t F4 = vextq_u16(r0_lo,  r0_hi,  4);
			const uint16x8_t G  = vextq_u16(rp1_lo, rp1_hi, 1);
			const uint16x8_t I  = vextq_u16(rp1_lo, rp1_hi, 3);
			const uint16x8_t I4 = vextq_u16(rp1_lo, rp1_hi, 4);
			rm1_lo = rm1_hi; r0_lo = r0_hi; rp1_lo = rp1_hi;

			/* Deduplicate shared diffs with tight live ranges (pair m0/m2 then m1/m3 to fit 16 Q-regs on Cortex-A9). */
			uint16x8_t px0, px1, px2, px3;
			{
				const uint16x8_t dEF = vabdq_u16(E, F), dEH = vabdq_u16(E, H);
				const uint16x8_t dEB = vabdq_u16(E, B), dED = vabdq_u16(E, D);
				px0 = vcgeq_u16(dEH, dEF); px1 = vcgeq_u16(dEF, dEB);
				px2 = vcgeq_u16(dEB, dED); px3 = vcgeq_u16(dED, dEH);
			}
			const uint16x8_t dEA = vabdq_u16(E, A), dEC = vabdq_u16(E, C);
			const uint16x8_t dEG = vabdq_u16(E, G), dEI = vabdq_u16(E, I);
			const uint16x8_t dBF = vabdq_u16(B, F), dBD = vabdq_u16(B, D);
			const uint16x8_t dDH = vabdq_u16(D, H), dFH = vabdq_u16(F, H);
			const uint16x8_t B1 = vld1q_u16(lc - 2 * lp + xg), H5 = vld1q_u16(lc + 2 * lp + xg);
			const uint16x8_t nqFF4 = vcgtq_u16(vabdq_u16(F, F4), K), nqHH5 = vcgtq_u16(vabdq_u16(H, H5), K);
			const uint16x8_t nqBB1 = vcgtq_u16(vabdq_u16(B, B1), K), nqDD0 = vcgtq_u16(vabdq_u16(D, D0), K);

			XM m0, m2;
			{
				const uint16x8_t eqEC_EG = vorrq_u16(vcleq_u16(dEC, K), vcleq_u16(dEG, K));
				const uint16x8_t sEC_EG = vaddq_u16(dEC, dEG), sBF_DH = vaddq_u16(dBF, dDH);
				const uint16x8_t nqBF = vcgtq_u16(dBF, K), nqDH = vcgtq_u16(dDH, K);
				const uint16x8_t neEC = vtstq_u16(dEC, dEC), neEG = vtstq_u16(dEG, dEG);
				const uint16x8_t dFC = vabdq_u16(F, C), dHG = vabdq_u16(H, G);
				const uint16x8_t dDG = vabdq_u16(D, G), dBC = vabdq_u16(B, C);
				const uint16x8_t I5 = vld1q_u16(lc + 2 * lp + xg + 1);
				m0 = xdec8_rot(
					irlv0_0, K, BIAS,
					nqBF, vcgtq_u16(dFC, K), nqDH, vcgtq_u16(dHG, K),
					dEI, vcleq_u16(dEI, K), nqFF4, nqHH5,
					vabdq_u16(F, I4), vabdq_u16(H, I5),
					eqEC_EG, sEC_EG, sBF_DH,
					neEG, vtstq_u16(dDG, dDG), neEC, vtstq_u16(dBC, dBC),
					vabdq_u16(I, H5), vabdq_u16(I, F4), dFH,
					vabdq_u16(H, C), vabdq_u16(F, G), px0);
				const uint16x8_t A1 = vld1q_u16(lc - 2 * lp + xg - 1);
				m2 = xdec8_rot(
					irlv0_2, K, BIAS,
					nqDH, vcgtq_u16(dDG, K), nqBF, vcgtq_u16(dBC, K),
					dEA, vcleq_u16(dEA, K), nqDD0, nqBB1,
					vabdq_u16(D, A0), vabdq_u16(B, A1),
					eqEC_EG, sEC_EG, sBF_DH,
					neEC, vtstq_u16(dFC, dFC), neEG, vtstq_u16(dHG, dHG),
					vabdq_u16(A, B1), vabdq_u16(A, D0), dBD,
					vabdq_u16(B, G), vabdq_u16(D, C), px2);
			}
			XM m1, m3;
			{
				const uint16x8_t eqEA_EI = vorrq_u16(vcleq_u16(dEA, K), vcleq_u16(dEI, K));
				const uint16x8_t sEA_EI = vaddq_u16(dEA, dEI), sBD_FH = vaddq_u16(dBD, dFH);
				const uint16x8_t nqBD = vcgtq_u16(dBD, K), nqFH = vcgtq_u16(dFH, K);
				const uint16x8_t neEA = vtstq_u16(dEA, dEA), neEI = vtstq_u16(dEI, dEI);
				const uint16x8_t dBA = vabdq_u16(B, A), dFI = vabdq_u16(F, I);
				const uint16x8_t dHI = vabdq_u16(H, I), dDA = vabdq_u16(D, A);
				const uint16x8_t C1 = vld1q_u16(lc - 2 * lp + xg + 1);
				const uint16x8_t C4 = vld1q_u16(lc - lp + xg + 2);
				m1 = xdec8_rot(
					irlv0_1, K, BIAS,
					nqBD, vcgtq_u16(dBA, K), nqFH, vcgtq_u16(dFI, K),
					dEC, vcleq_u16(dEC, K), nqBB1, nqFF4,
					vabdq_u16(B, C1), vabdq_u16(F, C4),
					eqEA_EI, sEA_EI, sBD_FH,
					neEI, vtstq_u16(dHI, dHI), neEA, vtstq_u16(dDA, dDA),
					vabdq_u16(C, F4), vabdq_u16(C, B1), dBF,
					vabdq_u16(F, A), vabdq_u16(B, I), px1);
				const uint16x8_t G5 = vld1q_u16(lc + 2 * lp + xg - 1);
				const uint16x8_t G0 = vld1q_u16(lc + lp + xg - 2);
				m3 = xdec8_rot(
					irlv0_3, K, BIAS,
					nqFH, vcgtq_u16(dHI, K), nqBD, vcgtq_u16(dDA, K),
					dEG, vcleq_u16(dEG, K), nqHH5, nqDD0,
					vabdq_u16(H, G5), vabdq_u16(D, G0),
					eqEA_EI, sEA_EI, sBD_FH,
					neEA, vtstq_u16(dBA, dBA), neEI, vtstq_u16(dFI, dFI),
					vabdq_u16(G, D0), vabdq_u16(G, H5), dDH,
					vabdq_u16(D, I), vabdq_u16(H, A), px3);
			}

			const uint16x8_t anyd = vandq_u16(vorrq_u16(vorrq_u16(m0.edi, m1.edi), vorrq_u16(m2.edi, m3.edi)), vcltq_u16(lane_id, vdupq_n_u16((uint16_t) left)));
			const unsigned amask = mask_bits(anyd);
			if (!amask) {
				for (int k = 0; k < s * s; k++) res[k] = E16;
				store_rows<s>(q, (size_t) dpitch, res, left);
				continue;
			}
			if ((amask & (amask - 1u)) != 0u) {
				/* >= XBR_VEC_MIN (2) busy pixels: resolve the whole group of eight in NEON */
				busy += (unsigned) __builtin_popcount(amask);
				const uint16x8_t pB = vld1q_u16(pc + xg - lp), pD = vld1q_u16(pc + xg - 1), pF = vld1q_u16(pc + xg + 1), pH = vld1q_u16(pc + xg + lp);
				const C12 cE = c12v(E16);
				const C12 cd0 = c12v(vbslq_u16(m0.px, pF, pH)), cd1 = c12v(vbslq_u16(m1.px, pB, pF)), cd2 = c12v(vbslq_u16(m2.px, pD, pB)), cd3 = c12v(vbslq_u16(m3.px, pH, pD));
				XCtx cx = { { &m0, &m1, &m2, &m3 }, cE, { cd0, cd1, cd2, cd3 }, E16 };
				XFill<s, 0>::go(cx, res);
				store_rows<s>(q, (size_t) dpitch, res, left);
				continue;
			}
			/* Exactly 1 busy pixel (lane k): store all flat pixels via NEON, pack the 20 decision bits
			 * into 2 Q-regs (32 B instead of 22 Q-regs / 352 B), and overwrite only lane k. */
			busy++;
			for (int k = 0; k < s * s; k++) res[k] = E16;
			store_rows<s>(q, (size_t) dpitch, res, left);
			const int k = __builtin_ctz(amask);
			uint16x8_t v = m0.edr;
			v = vsriq_n_u16(m1.edr, v, 1); v = vsriq_n_u16(m2.edr, v, 1); v = vsriq_n_u16(m3.edr, v, 1);
			v = vsriq_n_u16(m0.edl, v, 1); v = vsriq_n_u16(m1.edl, v, 1); v = vsriq_n_u16(m2.edl, v, 1); v = vsriq_n_u16(m3.edl, v, 1);
			v = vsriq_n_u16(m0.edu, v, 1); v = vsriq_n_u16(m1.edu, v, 1); v = vsriq_n_u16(m2.edu, v, 1); v = vsriq_n_u16(m3.edu, v, 1);
			v = vsriq_n_u16(m0.edi, v, 1); v = vsriq_n_u16(m1.edi, v, 1); v = vsriq_n_u16(m2.edi, v, 1); v = vsriq_n_u16(m3.edi, v, 1);
			uint16x8_t p = m0.px;
			p = vsriq_n_u16(m1.px, p, 1); p = vsriq_n_u16(m2.px, p, 1); p = vsriq_n_u16(m3.px, p, 1);
			p = vshrq_n_u16(p, 12);
			uint16_t dlo[8], dhi[8];
			vst1q_u16(dlo, v);
			vst1q_u16(dhi, p);
			const unsigned dec = (unsigned) dlo[k] | ((unsigned) dhi[k] << 16);
			uint16_t *qk = q + (size_t) s * k;
			const uint16_t *pk = pc + xg + k;
			const uint16_t E16k = pk[0];
			const Q12 cE = q12(E16k), cB = q12(pk[-lp]), cD = q12(pk[-1]), cF = q12(pk[1]), cH = q12(pk[lp]);
			Q12 cand[4];
			cand[0] = (dec >> 16 & 1) ? cF : cH;
			cand[1] = (dec >> 17 & 1) ? cB : cF;
			cand[2] = (dec >> 18 & 1) ? cD : cB;
			cand[3] = (dec >> 19 & 1) ? cH : cD;
			for (int sy = 0; sy < s; sy++)
				for (int sx = 0; sx < s; sx++) qk[(size_t) dpitch * sy + sx] = (uint16_t) xbr_resolve_q(E16k, cE, cand, ramps[sy * s + sx], dec);
		}
	}
	return busy;
}

/* The arithmetic that replaces a table, against the tables, for every 565 value (and the rounding back for every 12 bit value). Any
 * difference switches the NEON paths off (the C loops make the picture): it cannot happen, and it is cheap to be sure. */
static bool xbr_neon_selftest()
{
	uint16_t in[8], lq[8], cr[8], cg[8], cb[8], pr[8], pg[8];
	for (unsigned base = 0; base < 65536; base += 8) {
		for (int k = 0; k < 8; k++) in[k] = (uint16_t) (base + k);
		const uint16x8_t v = vld1q_u16(in);
		vst1q_u16(lq, lum8(v));
		const C12 c = c12v(v);
		vst1q_s16((int16_t *) cr, c.r); vst1q_s16((int16_t *) cg, c.g); vst1q_s16((int16_t *) cb, c.b);
		for (int k = 0; k < 8; k++) {
			const unsigned x = in[k];
			if (lq[k] != lumq(x)) return false;
			const Q12 q = q12(x);
			if ((int) cr[k] != q.r || (int) cg[k] != q.g || (int) cb[k] != q.b) return false;
		}
		vst1q_u16(lq, pack565(c));
		if (memcmp(lq, in, sizeof in)) return false;
	}
	for (unsigned base = 0; base < 4096; base += 8) {
		int16_t c12[8];
		for (int k = 0; k < 8; k++) c12[k] = (int16_t) (base + k);
		const int16x8_t c = vld1q_s16(c12);
		vst1q_u16(pr, pack5(c)); vst1q_u16(pg, pack6(c));
		for (int k = 0; k < 8; k++) {
			const int v = c12[k];
			if (pr[k] != (uint16_t) ((v * 31 + 2047) / 4095) || pg[k] != (uint16_t) ((v * 63 + 2047) / 4095)) return false;
		}
	}
	/* the weights: every nested set of decisions, through the vector sums, against the largest ramp */
	for (int sc_ = 2; sc_ <= 3; sc_++) {
		SubRamp rp[9];
		make_ramps(sc_, rp);
		for (int k = 0; k < sc_ * sc_; k++)
			for (int l = 0; l < 4; l++)
				for (int d = 0; d < 6; d++) {
					const bool i = d >= 1, r = d >= 2, lo = d == 3 || d == 5, up = d == 4 || d == 5;
					XM m = { vdupq_n_u16(r ? 0xFFFF : 0), vdupq_n_u16(lo ? 0xFFFF : 0), vdupq_n_u16(up ? 0xFFFF : 0), vdupq_n_u16(i ? 0xFFFF : 0), vdupq_n_u16(0) };
					int want = 0;
					if (lo && rp[k].f30[l] > want) want = rp[k].f30[l];
					if (up && rp[k].f60[l] > want) want = rp[k].f60[l];
					if (r && rp[k].f45[l] > want) want = rp[k].f45[l];
					if (i && rp[k].f45i[l] > want) want = rp[k].f45i[l];
					const int c = xcorner(sc_, k), p = xedge(k);
					int16x8_t w = vdupq_n_s16(0);
					if (c >= 0) {
						if (l == c) w = sc_ == 2 ? w_corner<2>(m) : w_corner<3>(m);
						else if (l == ((c + 3) & 3)) w = vdupq_n_s16(up ? -64 * 128 : 0);
						else if (l == ((c + 1) & 3)) w = vdupq_n_s16(lo ? -64 * 128 : 0);
					} else if (k != 4) {
						if (l == p) w = w_edge(m.edr, m.edu);
						else if (l == ((p + 1) & 3)) w = w_edge(m.edr, m.edl);
					}
					if (vgetq_lane_s16(w, 0) != -128 * want) return false;
				}
	}
	/* the blends: every weight 0..256, and the quarter, on a spread of 12 bit pairs against the 32 bit formula */
	for (int m = 0; m <= 256; m++)
		for (int a = 0; a < 4096; a += 97)
			for (int b = 0; b < 4096 - 7 * 101; b += 8 * 101) {
				static const int16_t step[8] = { 0, 101, 202, 303, 404, 505, 606, 707 };
				const int16x8_t x = vdupq_n_s16((int16_t) a), y = vaddq_s16(vdupq_n_s16((int16_t) b), vld1q_s16(step)), d = vsubq_s16(y, x);
				const int16x4_t w = vdup_n_s16((int16_t) m);
				const int16x8_t want = vaddq_s16(x, vcombine_s16(vrshrn_n_s32(vmull_s16(vget_low_s16(d), w), 8), vrshrn_n_s32(vmull_s16(vget_high_s16(d), w), 8)));
				uint16x8_t bad = vmvnq_u16(vceqq_s16(mix16(x, y, vdupq_n_s16((int16_t) (-128 * m))), want));
				if (m == 64) bad = vorrq_u16(bad, vmvnq_u16(vandq_u16(vceqq_s16(quarter16(x, y, vdupq_n_u16(0xFFFF)), want), vceqq_s16(quarter16(x, y, vdupq_n_u16(0)), x))));
				if (mask_bits(bad)) return false;
			}
	return true;
}
#endif

unsigned scale_rect(ScalerKind k, const uint16_t *src, int w, int h, int spitch, uint16_t *dst, int dpitch, int y0, int y1, int x0, int x1,
                    ScaleScratch &sc)
{
	if (!src || !dst || w < 1 || h < 1) return 0;
	if (y0 < 0) y0 = 0;
	if (y1 > h) y1 = h;
	if (x0 < 0) x0 = 0;
	if (x1 > w) x1 = w;
	if (y1 <= y0 || x1 <= x0) return 0;
	scale_init();
	switch (k) {
	case SC_MMPX2: return mmpx_rows(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1);
#ifdef PK_SCALE_NEON
	case SC_XBR2: if (use_neon()) return xbr_rows_neon<2>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc); return xbr_rows<2>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc);
	case SC_XBR3: if (use_neon()) return xbr_rows_neon<3>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc); return xbr_rows<3>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc);
#else
	case SC_XBR2: return xbr_rows<2>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc);
	case SC_XBR3: return xbr_rows<3>(src, w, h, spitch, dst, dpitch, y0, y1, x0, x1, sc);
#endif
	default: return 0;
	}
}

unsigned scale_rows(ScalerKind k, const uint16_t *src, int w, int h, int spitch, uint16_t *dst, int dpitch, int y0, int y1, ScaleScratch &sc)
{
	return scale_rect(k, src, w, h, spitch, dst, dpitch, y0, y1, 0, w, sc);
}

/* ---- the literal transcription of the fragment program ------------------------------------------------------- */

namespace {
struct Vec4 { float v[4]; };
Vec4 mk(float a, float b, float c, float d) { Vec4 r = { { a, b, c, d } }; return r; }
Vec4 spl(float a) { return mk(a, a, a, a); }
Vec4 add(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] + b.v[i]; return r; }
Vec4 sub(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] - b.v[i]; return r; }
Vec4 mul(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i]; return r; }
Vec4 divv(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] / b.v[i]; return r; }
Vec4 df(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = fabsf(a.v[i] - b.v[i]); return r; }
Vec4 diff(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] != b.v[i] ? 1.0f : 0.0f; return r; }
Vec4 step(Vec4 edge, Vec4 x) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = x.v[i] < edge.v[i] ? 0.0f : 1.0f; return r; }
Vec4 eq(Vec4 a, Vec4 b) { return step(df(a, b), spl(15.0f)); }
Vec4 neq(Vec4 a, Vec4 b) { return sub(spl(1.0f), eq(a, b)); }
Vec4 wd(Vec4 a, Vec4 b, Vec4 c, Vec4 d, Vec4 e, Vec4 f, Vec4 g, Vec4 h)
{
	return add(add(add(add(df(a, b), df(a, c)), df(d, e)), df(d, f)), mul(spl(4.0f), df(g, h)));
}
Vec4 vclamp(Vec4 a) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] < 0.0f ? 0.0f : a.v[i] > 1.0f ? 1.0f : a.v[i]; return r; }
Vec4 vmaxx(Vec4 a, Vec4 b) { Vec4 r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] > b.v[i] ? a.v[i] : b.v[i]; return r; }
Vec4 rot(Vec4 a, int x, int y, int z, int w) { return mk(a.v[x], a.v[y], a.v[z], a.v[w]); }   /* swizzle */
struct Rgb { float c[3]; };
}  // namespace

void xbr_reference(const uint16_t *src, int w, int h, int spitch, int scale, uint16_t *dst, int dpitch)
{
	scale_init();
	const float XS = (float) scale;
	const Vec4 delta = spl(1.0f / XS), delta_l = mk(0.5f / XS, 1.0f / XS, 0.5f / XS, 1.0f / XS), delta_u = rot(delta_l, 1, 0, 3, 2);
	const Vec4 Ao = mk(1, -1, -1, 1), Bo = mk(1, 1, -1, -1), Co = mk(1.5f, 0.5f, -0.5f, 0.5f);
	const Vec4 Ax = mk(1, -1, -1, 1), Bx = mk(0.5f, 2, -0.5f, -2), Cx = mk(1, 1, -0.5f, 0);
	const Vec4 Ay = mk(1, -1, -1, 1), By = mk(2, 0.5f, -2, -0.5f), Cy = mk(2, 0, -1, 0.5f);
	const Vec4 Ci = spl(0.25f);
	for (int oy = 0; oy < h * scale; oy++)
		for (int ox = 0; ox < w * scale; ox++) {
			const int px_ = ox / scale, py_ = oy / scale;
			const float fpx = ((float) (ox % scale) + 0.5f) / XS, fpy = ((float) (oy % scale) + 0.5f) / XS;
			auto at = [&](int dx, int dy) {
				int xx = px_ + dx, yy = py_ + dy;
				xx = xx < 0 ? 0 : xx > w - 1 ? w - 1 : xx; yy = yy < 0 ? 0 : yy > h - 1 ? h - 1 : yy;
				return (unsigned) src[(size_t) spitch * yy + xx];
			};
			auto col = [&](unsigned v) { Rgb r; unpack565(v, r.c); return r; };
			auto dotw = [&](unsigned v) { Rgb r = col(v); return r.c[0] * 14.352f + r.c[1] * 28.176f + r.c[2] * 5.472f; };
			const unsigned uA1 = at(-1, -2), uB1 = at(0, -2), uC1 = at(1, -2), uA = at(-1, -1), uB = at(0, -1), uC = at(1, -1);
			const unsigned uD = at(-1, 0), uE = at(0, 0), uF = at(1, 0), uG = at(-1, 1), uH = at(0, 1), uI = at(1, 1);
			const unsigned uG5 = at(-1, 2), uH5 = at(0, 2), uI5 = at(1, 2), uA0 = at(-2, -1), uD0 = at(-2, 0), uG0 = at(-2, 1);
			const unsigned uC4 = at(2, -1), uF4 = at(2, 0), uI4 = at(2, 1);
			const Vec4 b = mk(dotw(uB), dotw(uD), dotw(uH), dotw(uF));
			const Vec4 c = mk(dotw(uC), dotw(uA), dotw(uG), dotw(uI));
			const Vec4 d = rot(b, 1, 2, 3, 0), e = spl(dotw(uE)), f = rot(b, 3, 0, 1, 2), g = rot(c, 2, 3, 0, 1), hh = rot(b, 2, 3, 0, 1), i = rot(c, 3, 0, 1, 2);
			const Vec4 i4 = mk(dotw(uI4), dotw(uC1), dotw(uA0), dotw(uG5));
			const Vec4 i5 = mk(dotw(uI5), dotw(uC4), dotw(uA1), dotw(uG0));
			const Vec4 h5 = mk(dotw(uH5), dotw(uF4), dotw(uB1), dotw(uD0));
			const Vec4 f4 = rot(h5, 1, 2, 3, 0);
			const Vec4 fx = add(mul(Ao, spl(fpy)), mul(Bo, spl(fpx)));
			const Vec4 fx_l = add(mul(Ax, spl(fpy)), mul(Bx, spl(fpx)));
			const Vec4 fx_u = add(mul(Ay, spl(fpy)), mul(By, spl(fpx)));
			const Vec4 irlv0 = mul(diff(e, f), diff(e, hh));
			Vec4 irlv1 = mul(irlv0, add(add(add(mul(neq(f, b), neq(f, c)), mul(neq(hh, d), neq(hh, g))),
			                     mul(eq(e, i), add(mul(neq(f, f4), neq(f, i4)), mul(neq(hh, h5), neq(hh, i5))))), add(eq(e, g), eq(e, c))));
			const Vec4 irlv2l = mul(diff(e, g), diff(d, g)), irlv2u = mul(diff(e, c), diff(b, c));
			const Vec4 two_d = mul(spl(2.0f), delta), two_dl = mul(spl(2.0f), delta_l), two_du = mul(spl(2.0f), delta_u);
			Vec4 fx45i = vclamp(divv(sub(sub(add(fx, delta), Co), Ci), two_d));
			Vec4 fx45 = vclamp(divv(sub(add(fx, delta), Co), two_d));
			Vec4 fx30 = vclamp(divv(sub(add(fx_l, delta_l), Cx), two_dl));
			Vec4 fx60 = vclamp(divv(sub(add(fx_u, delta_u), Cy), two_du));
			const Vec4 wd1 = wd(e, c, g, i, h5, f4, hh, f), wd2 = wd(hh, d, i5, f, i4, b, e, i);
			const Vec4 edri = mul(step(wd1, wd2), irlv0);
			const Vec4 edr = mul(step(add(wd1, spl(0.1f)), wd2), step(spl(0.5f), irlv1));
			const Vec4 edr_l = mul(mul(step(mul(spl(2.0f), df(f, g)), df(hh, c)), irlv2l), edr);
			const Vec4 edr_u = mul(mul(step(mul(spl(2.0f), df(hh, c)), df(f, g)), irlv2u), edr);
			fx45 = mul(edr, fx45); fx30 = mul(edr_l, fx30); fx60 = mul(edr_u, fx60); fx45i = mul(edri, fx45i);
			const Vec4 pxv = step(df(e, f), df(e, hh));
			const Vec4 maximos = vmaxx(vmaxx(fx30, fx60), vmaxx(fx45, fx45i));
			const Rgb E = col(uE), Bc = col(uB), Dc = col(uD), Fc = col(uF), Hc = col(uH);
			auto mixc = [&](Rgb x, Rgb y, float a) { Rgb r; for (int k = 0; k < 3; k++) r.c[k] = x.c[k] * (1.0f - a) + y.c[k] * a; return r; };
			Rgb res1 = E;
			res1 = mixc(res1, mixc(Hc, Fc, pxv.v[0]), maximos.v[0]);
			res1 = mixc(res1, mixc(Bc, Dc, pxv.v[2]), maximos.v[2]);
			Rgb res2 = E;
			res2 = mixc(res2, mixc(Fc, Bc, pxv.v[1]), maximos.v[1]);
			res2 = mixc(res2, mixc(Dc, Hc, pxv.v[3]), maximos.v[3]);
			const float s1 = cdf(E.c, res1.c), s2 = cdf(E.c, res2.c);
			const Rgb res = s2 < s1 ? res1 : res2;     /* mix(res1, res2, step(c_df(E, res1), c_df(E, res2))) */
			dst[(size_t) dpitch * oy + ox] = (uint16_t) pack565(res.c);
		}
}


/* ---- the incremental scaler ---------------------------------------------------------------------------------------------------- */

bool rows_equal_scalar(const uint16_t *a, const uint16_t *b, int n)
{
	for (int i = 0; i < n; i++) if (a[i] != b[i]) return false;
	return true;
}

bool rows_equal(const uint16_t *a, const uint16_t *b, int n)
{
#ifdef PK_SCALE_NEON
	int i = 0;
	for (; i + 32 <= n; i += 32) {
		const uint16x8_t x0 = veorq_u16(vld1q_u16(a + i), vld1q_u16(b + i)), x1 = veorq_u16(vld1q_u16(a + i + 8), vld1q_u16(b + i + 8));
		const uint16x8_t x2 = veorq_u16(vld1q_u16(a + i + 16), vld1q_u16(b + i + 16)), x3 = veorq_u16(vld1q_u16(a + i + 24), vld1q_u16(b + i + 24));
		const uint64x2_t q = vreinterpretq_u64_u16(vorrq_u16(vorrq_u16(x0, x1), vorrq_u16(x2, x3)));
		if (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) return false;
	}
	for (; i + 8 <= n; i += 8) {
		const uint64x2_t q = vreinterpretq_u64_u16(veorq_u16(vld1q_u16(a + i), vld1q_u16(b + i)));
		if (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) return false;
	}
	for (; i < n; i++) if (a[i] != b[i]) return false;
	return true;
#else
	return memcmp(a, b, (size_t) n * 2u) == 0;
#endif
}

/* The picture is cut into blocks of 8 columns; a row's blocks are one 64 bit mask (pictures up to 512 columns wide; wider ones are
 * scaled in full every time). `eq` = the block's pixels equal the kept picture's (at the shift in question). An output block can be
 * taken from the kept scaled picture when every block its footprint touches is equal: the blocks to its left and right in the rows
 * y - F .. y + F (F = 3 source pixels / rows at most, so one block of margin is enough). */
typedef uint64_t u64;
enum { BLK = 8, MAXB = 64 };

struct ScaleCache::Impl {
	struct Chunk { int y0, y1, x0, x1; };
	ScalerKind kind;
	int w, h, f, ow, nb;
	bool valid, out_valid, direct;
	uint32_t frame, gen;
	std::vector<uint16_t> prev, out;
	std::vector<uint32_t> ver;
	std::vector<u64> m0, ms, keep, mv, tmp;       /* per row: equal blocks unshifted, equal blocks at the shift, reusable blocks (kept, shifted) */
	std::vector<int16_t> dxr, pdx;                /* per row: the horizontal shift in use, and last picture's */
	std::vector<Chunk> chunks;
	const uint16_t *src;
	int spitch;
	uint16_t *direct_dst;
	int direct_pitch;
	int fail, skip;          /* the shift search found nothing this many times in a row; pictures to go before it looks again */
	int last_shape, last_kk; /* previous frame's winning shift for fast-check short-circuit */
	ScaleStats st;
	Impl() : kind(SC_NONE), w(0), h(0), f(1), ow(0), nb(0), valid(false), out_valid(false), direct(false), frame(0), gen(0), src(0), spitch(0), direct_dst(0), direct_pitch(0), fail(0), skip(0), last_shape(0), last_kk(0) { memset(&st, 0, sizeof st); }
};

ScaleCache::ScaleCache() : p_(new Impl) {}
ScaleCache::~ScaleCache() { delete p_; }
void ScaleCache::reset() { p_->valid = false; p_->out_valid = false; p_->direct = false; p_->last_shape = 0; p_->last_kk = 0; p_->chunks.clear(); }
int ScaleCache::chunks() const { return (int) p_->chunks.size(); }
const uint16_t *ScaleCache::out() const { return p_->out.empty() ? 0 : &p_->out[0]; }
int ScaleCache::out_pitch() const { return p_->ow; }
const uint16_t *ScaleCache::prev() const { return (p_->valid && !p_->prev.empty()) ? &p_->prev[0] : 0; }
int ScaleCache::prev_width() const { return p_->valid ? p_->w : 0; }
int ScaleCache::prev_height() const { return p_->valid ? p_->h : 0; }
const ScaleStats &ScaleCache::stats() const { return p_->st; }

static inline int pop64(u64 v) { return __builtin_popcountll(v); }

/* eight pixels (one block) equal */
static inline bool eq8(const uint16_t *a, const uint16_t *b)
{
#ifdef PK_SCALE_NEON
	const uint64x2_t q = vreinterpretq_u64_u16(veorq_u16(vld1q_u16(a), vld1q_u16(b)));
	return (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) == 0;
#else
	uint64_t a0, a1, b0, b1;
	memcpy(&a0, a, 8); memcpy(&a1, a + 4, 8); memcpy(&b0, b, 8); memcpy(&b1, b + 4, 8);
	return ((a0 ^ b0) | (a1 ^ b1)) == 0;
#endif
}

/* Equal blocks of the row `c` against the row `p` shifted: c[x] == p[x + dx]. A block whose shifted pixels leave the picture is not equal. */
static u64 eq_blocks(const uint16_t *c, const uint16_t *p, int w, int nb, int dx)
{
	u64 m = 0;
	for (int b = 0; b < nb; b++) {
		const int x0 = b * BLK;
		if (x0 + dx < 0) continue;
		if (x0 + BLK <= w) {
			if (x0 + BLK + dx > w) continue;
			if (eq8(c + x0, p + x0 + dx)) m |= (u64) 1 << b;
		} else {
			if (w + dx > w || x0 + dx < 0) continue;       /* the last, short block: the shifted pixels must stay inside */
			if (rows_equal(c + x0, p + x0 + dx, w - x0)) m |= (u64) 1 << b;
		}
	}
	return m;
}

/* The blocks of output row y that can be reused: all blocks of the window of rows y - F .. y + F equal (and next to equal blocks left and
 * right). `shifted` rows (a shift of the whole picture) need the window and its source inside the picture; the unshifted picture clamps
 * at its edge on both sides alike, so there the edge counts as equal. `dyk` the rows' source offset, `dxs` per row (or null). */
static u64 reusable(const u64 *m, const int16_t *dxs, int y, int h, int nb, int F, int dyk, bool edge_ok)
{
	int lo = y - F, hi = y + F;
	if (dyk) { if (lo < 0 || hi >= h || lo + dyk < 0 || hi + dyk >= h) return 0; }
	else { if (lo < 0) lo = 0; if (hi > h - 1) hi = h - 1; }
	u64 a = nb >= 64 ? ~(u64) 0 : (((u64) 1 << nb) - 1);
	const u64 all = a;
	for (int j = lo; j <= hi; j++) {
		if (dxs && dxs[j] != dxs[y]) return 0;
		a &= m[j];
	}
	u64 l = a << 1, r = a >> 1;
	if (edge_ok) { l |= 1; r |= (u64) 1 << (nb - 1); }
	return a & l & r & all;
}

/* Samples some changed rows for the best shift: the score of a shift is the equal blocks over the sample. `horizontal`: dx in [-D, D]. */
static void shift_scores(const uint16_t *cur, int cp, const uint16_t *prev, int w, int h, int nb, const u64 *m0, bool horizontal, int range, int *score)
{
	const int n = 2 * range + 1;
	for (int i = 0; i < n; i++) score[i] = 0;
	const u64 full = nb >= 64 ? ~(u64) 0 : (((u64) 1 << nb) - 1);
	int nc = 0;
	for (int y = 0; y < h; y++) nc += m0[y] != full;
	if (!nc) return;
	const int take = nc < 8 ? nc : 8;
	int idx = 0, next = 0;
	for (int y = 0; y < h && next < take; y++) {
		if (m0[y] == full) continue;
		if (idx++ != (next * nc) / take + nc / (2 * take)) continue;       /* the middle of each eighth of the changed rows */
		next++;
		for (int k = -range; k <= range; k++) {
			if (k == 0) continue;
			/* every third block is enough to rank the shifts (the real gain is counted afterwards) */
			int sc_ = 0;
			for (int b = 1; b < nb - 1; b += 3) {
				const int x0 = b * BLK;
				const int sy = horizontal ? y : y + k, sx = horizontal ? x0 + k : x0;
				if (sy < 0 || sy >= h || sx < 0 || sx + BLK > w || x0 + BLK > w) continue;
				sc_ += eq8(cur + (size_t) cp * y + x0, prev + (size_t) w * sy + sx);
			}
			score[k + range] += sc_;
		}
	}
}

int ScaleCache::plan(ScalerKind k, const uint16_t *src, int w, int h, int spitch, bool allow_shift)
{
	return plan_into(k, src, w, h, spitch, 0, 0, allow_shift);
}

int ScaleCache::plan_into(ScalerKind k, const uint16_t *src, int w, int h, int spitch, uint16_t *direct_dst, int direct_pitch, bool allow_shift)
{
	Impl &d = *p_;
	d.chunks.clear();
	d.direct = false;
	d.direct_dst = 0;
	d.direct_pitch = 0;
	memset(&d.st, 0, sizeof d.st);
	if (!src || k == SC_NONE || w < 1 || h < 1 || w > 4096 || h > 4096) { d.valid = false; d.out_valid = false; return 0; }
	scale_init();
	const int f = scaler_factor(k), F = k == SC_MMPX2 ? 3 : 2;
	const int nb = (w + BLK - 1) / BLK;
	const bool restart = !d.valid || d.kind != k || d.w != w || d.h != h;
	if (restart) {
		d.kind = k; d.w = w; d.h = h; d.f = f; d.ow = w * f; d.nb = nb;
		d.prev.assign((size_t) w * h, 0);
		d.out.assign((size_t) d.ow * (size_t) (h * f), 0);
		d.ver.assign((size_t) h, 0);
		d.m0.assign((size_t) h, 0); d.ms.assign((size_t) h, 0); d.keep.assign((size_t) h, 0); d.mv.assign((size_t) h, 0); d.tmp.assign((size_t) h, 0);
		d.dxr.assign((size_t) h, 0); d.pdx.assign((size_t) h, 0);
		d.gen++;
		d.fail = d.skip = 0;
		d.last_shape = d.last_kk = 0;
		d.valid = true;
		d.out_valid = false;
	}
	d.src = src; d.spitch = spitch;
	d.frame++;
	const uint32_t frame = d.frame;
	d.st.rows = h; d.st.restarted = restart; d.st.blocks = h * nb;
	const u64 full = nb >= 64 ? ~(u64) 0 : (((u64) 1 << nb) - 1);
	const bool can_cmp = nb <= MAXB && !restart;
	const bool can_reuse = can_cmp && d.out_valid;
	u64 *m0 = &d.m0[0], *keep = &d.keep[0], *mv = &d.mv[0];
	for (int y = 0; y < h; y++) mv[y] = 0;
	int shape = 0;               /* 0 none, 1 vertical, 2 horizontal */
	int kk = 0;
	int kept_est = 0;
	if (can_cmp) {
		for (int y = 0; y < h; y++) m0[y] = eq_blocks(src + (size_t) spitch * y, &d.prev[(size_t) w * y], w, nb, 0);
		for (int y = 0; y < h; y++) { keep[y] = reusable(m0, 0, y, h, nb, F, 0, true); kept_est += pop64(keep[y]); }
	} else {
		for (int y = 0; y < h; y++) { m0[y] = 0; keep[y] = 0; }
	}
	if (can_reuse) {
		int best = kept_est;
		const bool want_search = allow_shift && kept_est * 10 < h * nb * 7 && h >= 16 && nb >= 4;
		if (want_search && d.skip > 0) d.skip--;
		else if (want_search) {
			/* Fast-check previous frame's winning shift first; short-circuit if reuse >= 75%. */
			bool fast_hit = false;
			const int K = h / 4 < 24 ? h / 4 : 24;
			if (d.last_shape == 1 && d.last_kk != 0 && d.last_kk >= -K && d.last_kk <= K) {
				const int bk = d.last_kk;
				for (int y = 0; y < h; y++) d.ms[y] = (y + bk >= 0 && y + bk < h) ? eq_blocks(src + (size_t) spitch * y, &d.prev[(size_t) w * (y + bk)], w, nb, 0) : 0;
				int tot = 0;
				for (int y = 0; y < h; y++) { d.tmp[y] = reusable(&d.ms[0], 0, y, h, nb, F, bk, false) & ~keep[y]; tot += pop64(keep[y] | d.tmp[y]); }
				if (tot > best && tot * 4 >= h * nb * 3) {
					best = tot; shape = 1; kk = bk;
					for (int y = 0; y < h; y++) mv[y] = d.tmp[y];
					fast_hit = true;
				}
			} else if (d.last_shape == 2) {
				std::vector<int16_t> &dx = d.dxr;
				std::vector<u64> &msh = d.ms;
				for (int y = 0; y < h; y++) {
					if (m0[y] == full) { dx[y] = 0; msh[y] = 0; continue; }
					int cand = d.pdx[y];
					if (!cand && y > 0) cand = dx[y - 1];
					if (cand) {
						dx[y] = (int16_t) cand;
						msh[y] = eq_blocks(src + (size_t) spitch * y, &d.prev[(size_t) w * y], w, nb, cand);
					} else {
						dx[y] = 0; msh[y] = 0;
					}
				}
				int tot = 0;
				for (int y = 0; y < h; y++) { d.tmp[y] = dx[y] ? (reusable(&msh[0], &dx[0], y, h, nb, F, 0, false) & ~keep[y]) : 0; tot += pop64(keep[y] | d.tmp[y]); }
				if (tot > best && tot * 4 >= h * nb * 3) {
					best = tot; shape = 2;
					for (int y = 0; y < h; y++) mv[y] = d.tmp[y];
					fast_hit = true;
				}
			}
			if (fast_hit) {
				d.fail = 0;
			} else {
				/* a vertical shift of the whole picture */
				{
					int sc_[49];
					shift_scores(src, spitch, &d.prev[0], w, h, nb, m0, false, K, sc_);
					int bk = 0, bs = 0;
					for (int q = -K; q <= K; q++) if (sc_[q + K] > bs) { bs = sc_[q + K]; bk = q; }
					if (bk) {
						for (int y = 0; y < h; y++) d.ms[y] = (y + bk >= 0 && y + bk < h) ? eq_blocks(src + (size_t) spitch * y, &d.prev[(size_t) w * (y + bk)], w, nb, 0) : 0;
						int tot = 0;
						for (int y = 0; y < h; y++) { d.tmp[y] = reusable(&d.ms[0], 0, y, h, nb, F, bk, false) & ~keep[y]; tot += pop64(keep[y] | d.tmp[y]); }
						if (tot > best) { best = tot; shape = 1; kk = bk; for (int y = 0; y < h; y++) mv[y] = d.tmp[y]; }
					}
				}
				/* a horizontal shift, per row (parallax layers scroll at their own speeds) */
				{
					const int D = 16;
					int sc_[2 * D + 1];
					shift_scores(src, spitch, &d.prev[0], w, h, nb, m0, true, D, sc_);
					int top[3] = { 0, 0, 0 }, nt = 0;
					for (int t = 0; t < 3; t++) {
						int bk = 0, bs = 0;
						for (int q = -D; q <= D; q++) { if (!q) continue; bool used = false; for (int u = 0; u < nt; u++) used |= top[u] == q; if (!used && sc_[q + D] > bs) { bs = sc_[q + D]; bk = q; } }
						if (bk && bs > 0) top[nt++] = bk;
					}
					if (nt) {
						std::vector<int16_t> &dx = d.dxr;
						std::vector<u64> &msh = d.ms;
						for (int y = 0; y < h; y++) {
							if (m0[y] == full) { dx[y] = 0; msh[y] = 0; continue; }       /* unchanged: kept as it is */
							int cands[6], nc = 0;
							if (y > 0 && dx[y - 1]) cands[nc++] = dx[y - 1];
							if (d.pdx[y]) cands[nc++] = d.pdx[y];
							for (int t = 0; t < nt; t++) cands[nc++] = top[t];
							int bd = 0, bp = -1;
							u64 bm = 0;
							for (int c = 0; c < nc; c++) {
								bool dup = false;
								for (int e = 0; e < c; e++) dup |= cands[e] == cands[c];
								if (dup) continue;
								const u64 mm = eq_blocks(src + (size_t) spitch * y, &d.prev[(size_t) w * y], w, nb, cands[c]);
								const int pc = pop64(mm);
								if (pc > bp) { bp = pc; bd = cands[c]; bm = mm; }
							}
							dx[y] = (int16_t) bd; msh[y] = bm;
						}
						int tot = 0;
						for (int y = 0; y < h; y++) { d.tmp[y] = dx[y] ? (reusable(&msh[0], &dx[0], y, h, nb, F, 0, false) & ~keep[y]) : 0; tot += pop64(keep[y] | d.tmp[y]); }
						if (tot > best) { best = tot; shape = 2; for (int y = 0; y < h; y++) mv[y] = d.tmp[y]; }
					}
				}
				/* a picture that changes all over and moves nowhere (a fade, a video) does not pay the search every time */
				if (best * 100 < kept_est * 100 + 5 * h * nb) { if (d.fail < 3) d.fail++; d.skip = (1 << d.fail) - 1; } else d.fail = 0;
			}
		}
	} else {
		for (int y = 0; y < h; y++) { keep[y] = 0; mv[y] = 0; }
	}
	if (shape != 2) for (int y = 0; y < h; y++) d.dxr[y] = 0;
	const int CH = 8;
	/* Direct-to-texture bypass: when no shift helped and most of the picture must be computed anyway (fades, Mode 7, diagonal scroll,
	 * full-screen effects, or a restart), scale directly into the GPU texture and skip both d.out and the subsequent blit() copy.
	 * Keep d.prev up to date so once motion settles (<65% dirty) the cache populates d.out and resumes incremental scaling. */
	const int dirty_est = (shape == 0 && can_cmp) ? (h * nb - kept_est) : h * nb;
	const bool want_direct = direct_dst && direct_pitch >= d.ow && shape == 0 && (restart || (dirty_est * 100 >= h * nb * 65));
	if (want_direct) {
		d.direct = true;
		d.direct_dst = direct_dst;
		d.direct_pitch = direct_pitch;
		d.out_valid = false;
		d.gen++;
		d.last_shape = 0;
		d.last_kk = 0;
		d.st.shift_k = 0;
		d.st.shape = 0;
		d.st.computed = h * nb;
		d.st.shifted = 0;
		d.st.same = 0;
		for (int y0 = 0; y0 < h; y0 += CH) {
			Impl::Chunk c; c.y0 = y0; c.y1 = y0 + CH < h ? y0 + CH : h; c.x0 = 0; c.x1 = w;
			d.chunks.push_back(c);
		}
		for (int y = 0; y < h; y++)
			if (!can_cmp || m0[y] != full) pk_memcpy(&d.prev[(size_t) w * y], src + (size_t) spitch * y, (size_t) w * 2u);
		for (int y = 0; y < h; y++) d.pdx[y] = 0;
		d.st.chunks = (int) d.chunks.size();
		return (int) d.chunks.size();
	}
	if (!d.out_valid) {
		/* re-entering cached mode after direct bypass: every texture must sync from d.out once */
		d.gen++;
		d.out_valid = true;
	}
	d.st.shift_k = shape == 1 ? kk : shape == 2 ? 1 : 0;
	d.st.shape = shape;
	d.last_shape = shape;
	d.last_kk = shape == 1 ? kk : 0;
	/* the moves: whole runs of blocks, in an order that never reads what a move has already written */
	const size_t orow = (size_t) d.ow;
	int moved = 0, kept_blocks = 0;
	for (int y = 0; y < h; y++) kept_blocks += pop64(keep[y]);
	if (shape == 1) {
		for (int yy = 0; yy < h; yy++) {
			const int y = kk > 0 ? yy : h - 1 - yy;
			u64 r = mv[y];
			if (!r) continue;
			if (r == full) {
				/* non-overlapping vertical shift (|kk| >= 1 -> >= f output rows apart): coalesce all f sub-rows */
				pk_memcpy(&d.out[(size_t) (y * f) * orow], &d.out[(size_t) ((y + kk) * f) * orow], (size_t) f * orow * 2u);
				moved += nb;
			} else {
				while (r) {
					const int a = __builtin_ctzll(r);
					int e = a;
					while (e < nb && (r >> e & 1)) e++;
					const int span = e - a;
					r &= ~(span >= 64 ? ~(u64) 0 : ((((u64) 1 << span) - 1) << a));
					const int px0 = a * BLK, px1 = e * BLK < w ? e * BLK : w;
					if (px0 == 0 && px1 == w) {
						pk_memcpy(&d.out[(size_t) (y * f) * orow], &d.out[(size_t) ((y + kk) * f) * orow], (size_t) f * orow * 2u);
					} else {
						for (int sb = 0; sb < f; sb++)
							pk_memcpy(&d.out[(size_t) (y * f + sb) * orow + (size_t) px0 * f], &d.out[(size_t) ((y + kk) * f + sb) * orow + (size_t) px0 * f], (size_t) (px1 - px0) * f * 2u);
					}
					moved += span;
				}
			}
			d.ver[y] = frame;
		}
	} else if (shape == 2) {
		for (int y = 0; y < h; y++) {
			u64 r = mv[y];
			if (!r) continue;
			const int dx = d.dxr[y];
			/* runs, ascending for a source on the right, descending for one on the left */
			int runs_a[33], runs_e[33], nr = 0;
			while (r && nr < 33) {
				const int a = __builtin_ctzll(r);
				int e = a;
				while (e < nb && (r >> e & 1)) e++;
				const int span = e - a;
				r &= ~(span >= 64 ? ~(u64) 0 : ((((u64) 1 << span) - 1) << a));
				runs_a[nr] = a; runs_e[nr] = e; nr++;
			}
			for (int q = 0; q < nr; q++) {
				const int qi = dx > 0 ? q : nr - 1 - q;
				const int a = runs_a[qi], e = runs_e[qi];
				const int px0 = a * BLK, px1 = e * BLK < w ? e * BLK : w;
				for (int sb = 0; sb < f; sb++)
					pk_memmove(&d.out[(size_t) (y * f + sb) * orow + (size_t) px0 * f], &d.out[(size_t) (y * f + sb) * orow + (size_t) (px0 + dx) * f], (size_t) (px1 - px0) * f * 2u);
				moved += e - a;
			}
			d.ver[y] = frame;
		}
	}
	/* what is left is computed: per stripe of 8 rows, emit disjoint [x0, x1) spans split across clean gaps of >= 2 blocks so that
	 * horizontal scrolling (where both edges are dirty and the middle is reused) does not collapse into one full-width recompute. */
	int computed_blocks = 0;
	for (int y0 = 0; y0 < h; y0 += CH) {
		const int y1 = y0 + CH < h ? y0 + CH : h;
		u64 need = 0;
		for (int y = y0; y < y1; y++) { const u64 n = ~(keep[y] | mv[y]) & full; need |= n; computed_blocks += pop64(n); }
		if (!need) continue;
		if (nb <= MAXB) {
			u64 rem = need;
			while (rem) {
				const int bl = __builtin_ctzll(rem);
				int bh = bl;
				while (bh + 1 < nb) {
					if (rem & ((u64) 1 << (bh + 1))) bh++;
					else if (bh + 2 < nb && (rem & ((u64) 1 << (bh + 2)))) bh += 2;
					else break;
				}
				const int span = bh - bl + 1;
				rem &= ~(span >= 64 ? ~(u64) 0 : ((((u64) 1 << span) - 1) << bl));
				Impl::Chunk c; c.y0 = y0; c.y1 = y1;
				c.x0 = bl * BLK;
				c.x1 = (bh + 1) * BLK < w ? (bh + 1) * BLK : w;
				d.chunks.push_back(c);
			}
		} else {
			Impl::Chunk c; c.y0 = y0; c.y1 = y1; c.x0 = 0; c.x1 = w;
			d.chunks.push_back(c);
		}
		for (int y = y0; y < y1; y++) if (~(keep[y] | mv[y]) & full) d.ver[y] = frame;
	}
	d.st.computed = computed_blocks; d.st.shifted = moved; d.st.same = kept_blocks;
	/* the kept picture is now this one; the shift of each row is the next picture's first guess */
	for (int y = 0; y < h; y++)
		if (!can_cmp || m0[y] != full) pk_memcpy(&d.prev[(size_t) w * y], src + (size_t) spitch * y, (size_t) w * 2u);
	for (int y = 0; y < h; y++) d.pdx[y] = d.dxr[y];
	d.st.chunks = (int) d.chunks.size();
	return (int) d.chunks.size();
}

unsigned ScaleCache::run_chunk(int i, ScaleScratch &sc)
{
	Impl &d = *p_;
	if (i < 0 || i >= (int) d.chunks.size()) return 0;
	const Impl::Chunk &c = d.chunks[i];
	uint16_t *dst = d.direct ? d.direct_dst : &d.out[0];
	const int dp = d.direct ? d.direct_pitch : d.ow;
	return scale_rect(d.kind, d.src, d.w, d.h, d.spitch, dst, dp, c.y0, c.y1, c.x0, c.x1, sc);
}

int ScaleCache::blit(uint16_t *dst, int dpitch, TexSync &t)
{
	Impl &d = *p_;
	if (!d.valid || !dst || dpitch < d.ow) return 0;
	if (d.direct) {
		t.epoch = 0; t.gen = 0;   /* written directly into dst; not synced with d.out */
		return d.h;
	}
	const bool all = t.gen != d.gen;
	int rows = 0, y = 0;
	while (y < d.h) {
		if (!all && d.ver[y] <= t.epoch) { y++; continue; }
		int e = y + 1;
		while (e < d.h && (all || d.ver[e] > t.epoch)) e++;
		const size_t r0 = (size_t) y * d.f, r1 = (size_t) e * d.f;
		if (dpitch == d.ow) pk_memcpy(dst + r0 * (size_t) dpitch, &d.out[r0 * (size_t) d.ow], (r1 - r0) * (size_t) d.ow * 2u);
		else for (size_t r = r0; r < r1; r++) pk_memcpy(dst + r * (size_t) dpitch, &d.out[r * (size_t) d.ow], (size_t) d.ow * 2u);
		rows += e - y;
		y = e;
	}
	t.epoch = d.frame; t.gen = d.gen;
	return rows;
}


void xbr_reference_int(const uint16_t *src, int w, int h, int spitch, int scale, uint16_t *dst, int dpitch)
{
	scale_init();
	const SubRamp *ramps = (scale == 2) ? g_ramps2 : g_ramps3;
	for (int oy = 0; oy < h * scale; oy++)
		for (int ox = 0; ox < w * scale; ox++) {
			const int px_ = ox / scale, py_ = oy / scale;
			auto at = [&](int dx, int dy) {
				int xx = px_ + dx, yy = py_ + dy;
				xx = xx < 0 ? 0 : xx > w - 1 ? w - 1 : xx; yy = yy < 0 ? 0 : yy > h - 1 ? h - 1 : yy;
				return (unsigned) src[(size_t) spitch * yy + xx];
			};
			auto L = [&](int dx, int dy) { return (int) lumq(at(dx, dy)); };
			const int A1 = L(-1, -2), B1 = L(0, -2), C1 = L(1, -2), A = L(-1, -1), B = L(0, -1), C = L(1, -1), D = L(-1, 0), E = L(0, 0), F = L(1, 0);
			const int G = L(-1, 1), H = L(0, 1), I = L(1, 1), G5 = L(-1, 2), H5 = L(0, 2), I5 = L(1, 2), A0 = L(-2, -1), D0 = L(-2, 0), G0 = L(-2, 1);
			const int C4 = L(2, -1), F4 = L(2, 0), I4 = L(2, 1);
			unsigned lane[4];
			lane[0] = xdec_lane(B, C, D, E, F, G, H, I, I4, I5, H5, F4);
			lane[1] = xdec_lane(D, A, H, E, B, I, F, C, C1, C4, F4, B1);
			lane[2] = xdec_lane(H, G, F, E, D, C, B, A, A0, A1, B1, D0);
			lane[3] = xdec_lane(F, I, B, E, H, A, D, G, G5, G0, D0, H5);
			const unsigned dec = xdec_word(lane);
			const Q12 cE = q12(at(0, 0)), cB = q12(at(0, -1)), cD = q12(at(-1, 0)), cF = q12(at(1, 0)), cH = q12(at(0, 1));
			Q12 cand[4];
			cand[0] = (dec >> 16 & 1) ? cF : cH;
			cand[1] = (dec >> 17 & 1) ? cB : cF;
			cand[2] = (dec >> 18 & 1) ? cD : cB;
			cand[3] = (dec >> 19 & 1) ? cH : cD;
			dst[(size_t) dpitch * oy + ox] = (uint16_t) xbr_resolve_q(at(0, 0), cE, cand, ramps[(oy % scale) * scale + ox % scale], dec);
		}
}

}  // namespace pk
