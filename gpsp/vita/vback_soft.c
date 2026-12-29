/* vback_soft.c -- the software backend of vback.h.
 *
 * Plain C, no dependencies: a 960x544 RGBA frame in memory and a rectangle
 * rasteriser that holds exactly the semantics vback.h states (pixel centres,
 * texel-space coordinates, clamp addressing, nearest / bilinear, src-over
 * blending, tint, scissor, render targets).  It is the REFERENCE for those
 * semantics and the way the Vita UI is verified off the console: the host
 * twin (gpsp/vita/host) links ui_psp.c + video_vita.c + this file and writes
 * PNGs of every screen.
 *
 * Every texture is kept as 0xAABBGGRR words whatever format it was created
 * in (565 expands by bit replication, as a GPU does; A8 becomes white with
 * the byte as alpha), so one sampler serves all four formats.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "vback.h"

struct vb_tex
{
   int       w, h, fmt, rt;
   uint32_t *px;
};

static uint32_t  g_fb[VB_W * VB_H];
static uint32_t *g_tgt = g_fb;         /* current target                   */
static int       g_tw = VB_W, g_th = VB_H;
static int       g_open;               /* a frame is open                  */
static int       g_rt_on;
/* Scissor: one for the frame, none inside a render target (video_vita.c
 * never clips a prescale pass). */
static int g_sc_on, g_sc_x0, g_sc_y0, g_sc_x1, g_sc_y1;

const char *vb_name(void) { return "soft"; }

int vb_init(void)
{
   memset(g_fb, 0, sizeof(g_fb));
   g_tgt = g_fb; g_tw = VB_W; g_th = VB_H;
   g_open = g_rt_on = g_sc_on = 0;
   return 0;
}

void vb_term(void) { }

/* ---- textures ---------------------------------------------------------- */

vb_tex *vb_tex_create(int w, int h, int fmt, int rt)
{
   vb_tex *t;
   if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
      return NULL;
   t = (vb_tex *)calloc(1, sizeof(*t));
   if (!t)
      return NULL;
   t->px = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
   if (!t->px)
   {
      free(t);
      return NULL;
   }
   t->w = w; t->h = h; t->fmt = fmt; t->rt = rt;
   return t;
}

void vb_tex_destroy(vb_tex *t)
{
   if (!t)
      return;
   free(t->px);
   free(t);
}

int vb_tex_w(const vb_tex *t) { return t ? t->w : 0; }
int vb_tex_h(const vb_tex *t) { return t ? t->h : 0; }
int vb_tex_writable(const vb_tex *t) { return t != NULL; }
void vb_ownership_get(vb_ownership_diag *out)
{
   if (out) { memset(out, 0, sizeof(*out)); out->pool_bank = ~0u; }
}

static uint32_t from565(unsigned c, int bgr)
{
   unsigned hi = (c >> 11) & 31, g = (c >> 5) & 63, lo = c & 31;
   unsigned r = bgr ? lo : hi, b = bgr ? hi : lo;
   r = (r << 3) | (r >> 2);
   g = (g << 2) | (g >> 4);
   b = (b << 3) | (b >> 2);
   return VB_RGBA(r, g, b, 255);
}

void *vb_tex_lock(vb_tex *t, size_t *pitch_bytes)
{
   /* Every format is kept as RGBA8 words here; only an RGBA8 texture's
    * storage IS its format. */
   if (!t || t->fmt != VB_FMT_RGBA8)
      return NULL;
   if (pitch_bytes)
      *pitch_bytes = (size_t)t->w * 4;
   return t->px;
}

int vb_tex_read(vb_tex *t, uint32_t *dst)
{
   if (!t || !dst || t->fmt != VB_FMT_RGBA8)
      return -1;
   memcpy(dst, t->px, (size_t)t->w * t->h * 4);
   return 0;
}

void vb_tex_update(vb_tex *t, int x, int y, int w, int h,
                   const void *pix, size_t pitch_bytes)
{
   int i, j;
   if (!t || !pix || x < 0 || y < 0 || x + w > t->w || y + h > t->h)
      return;
   for (j = 0; j < h; j++)
   {
      const uint8_t *s = (const uint8_t *)pix + (size_t)j * pitch_bytes;
      uint32_t *d = t->px + (size_t)(y + j) * t->w + x;
      switch (t->fmt)
      {
      case VB_FMT_RGB565:
      case VB_FMT_BGR565:
         for (i = 0; i < w; i++)
         {
            unsigned c = s[i * 2] | ((unsigned)s[i * 2 + 1] << 8);
            d[i] = from565(c, t->fmt == VB_FMT_BGR565);
         }
         break;
      case VB_FMT_A8:
         for (i = 0; i < w; i++)
            d[i] = VB_RGBA(255, 255, 255, s[i]);
         break;
      default:
         for (i = 0; i < w; i++)
            d[i] = VB_RGBA(s[i * 4], s[i * 4 + 1], s[i * 4 + 2], s[i * 4 + 3]);
         break;
      }
   }
}

/* ---- frame / targets --------------------------------------------------- */

/* GBADHOC_SOFT_NORASTER=1: draw nothing (profiling the app's own work under
 * valgrind: the software rasteriser is the twin's stand-in for the GPU and
 * would drown it).  Pictures are then not meaningful. */
static int noraster(void)
{
   static int v = -1;
   if (v < 0)
      v = getenv("GBADHOC_SOFT_NORASTER") != NULL;
   return v;
}

/* GBADHOC_TEXT_BOXES=file (the tests' text-fit audit, app_tests.py
 * t_text_large): every draw from a coverage (A8) texture -- a string from a
 * glyph atlas, an icon, a rounded corner -- of the frame a screenshot is
 * taken of, one line each: the union of its quads, the scissor in force
 * and the texture's size.  Nothing is kept or written without the
 * variable. */
typedef struct { float x0, y0, x1, y1; int sc[4], tw, th, n; unsigned tint; int sid; } tb_rec;
static int     g_tb_sid;              /* vb_text_mark: which string a draw belongs to */
static tb_rec *g_tb;
static int     g_tb_n, g_tb_cap;
const char    *vb_soft_shot_tag;      /* plat_host.c: the screenshot being written */

static const char *tb_path(void)
{
   static int v = -1;
   static const char *p;
   if (v < 0)
   {
      p = getenv("GBADHOC_TEXT_BOXES");
      v = p && *p;
   }
   return v ? p : NULL;
}

static void tb_note(const vb_tex *t, const vb_tquad *q, int n, unsigned tint)
{
   tb_rec *r;
   int i, k = 0;
   if (g_tb_n == g_tb_cap)
   {
      int cap = g_tb_cap ? g_tb_cap * 2 : 256;
      tb_rec *nb = (tb_rec *)realloc(g_tb, (size_t)cap * sizeof(*nb));
      if (!nb)
         return;
      g_tb = nb; g_tb_cap = cap;
   }
   r = &g_tb[g_tb_n];
   for (i = 0; i < n; i++)
   {
      if (!(q[i].x1 > q[i].x0) || !(q[i].y1 > q[i].y0))
         continue;
      if (!k++)
      {
         r->x0 = q[i].x0; r->y0 = q[i].y0; r->x1 = q[i].x1; r->y1 = q[i].y1;
         continue;
      }
      if (q[i].x0 < r->x0) r->x0 = q[i].x0;
      if (q[i].y0 < r->y0) r->y0 = q[i].y0;
      if (q[i].x1 > r->x1) r->x1 = q[i].x1;
      if (q[i].y1 > r->y1) r->y1 = q[i].y1;
   }
   if (!k)
      return;
   r->sc[0] = g_sc_on ? g_sc_x0 : 0;  r->sc[1] = g_sc_on ? g_sc_y0 : 0;
   r->sc[2] = g_sc_on ? g_sc_x1 : VB_W; r->sc[3] = g_sc_on ? g_sc_y1 : VB_H;
   r->tw = t->w; r->th = t->h; r->n = k; r->tint = tint; r->sid = g_tb_sid;
   g_tb_n++;
}

static void tb_dump(void)
{
   FILE *f = vb_soft_shot_tag ? fopen(tb_path(), "a") : NULL;
   int i;
   if (!f)
      return;
   fprintf(f, "SHOT %s\n", vb_soft_shot_tag);
   for (i = 0; i < g_tb_n; i++)
      fprintf(f, "B %.1f %.1f %.1f %.1f %d %d %d %d %d %d %d %08X %d\n",
              g_tb[i].x0, g_tb[i].y0, g_tb[i].x1, g_tb[i].y1,
              g_tb[i].sc[0], g_tb[i].sc[1], g_tb[i].sc[2], g_tb[i].sc[3],
              g_tb[i].tw, g_tb[i].th, g_tb[i].n, g_tb[i].tint, g_tb[i].sid);
   fclose(f);
}

void vb_text_mark(void) { g_tb_sid++; }

void vb_frame_begin(int clear)
{
   g_tb_n = 0;
   if (clear && !noraster())
   {
      int i;
      for (i = 0; i < VB_W * VB_H; i++)
         g_fb[i] = 0xFF000000u;
   }
   g_open = 1;
}

void vb_frame_end(void)  { g_open = 0; }
int  vb_frame_open(void) { return g_open; }
static void gpu_timed_present(void);
/* GBADHOC_FRAME_HASH=file: one FNV-1a line per presented picture (the
 * composed frame), for before/after comparisons of an optimisation. */
static void frame_hash_dump(void)
{
   static FILE *f;
   static int tried;
   uint64_t h = 1469598103934665603ull;
   int i;
   if (!tried)
   {
      const char *e = getenv("GBADHOC_FRAME_HASH");
      tried = 1;
      if (e && *e)
         f = fopen(e, "w");
   }
   if (!f)
      return;
   for (i = 0; i < VB_W * VB_H; i++)
      h = (h ^ g_fb[i]) * 1099511628211ull;
   fprintf(f, "%016llx\n", (unsigned long long)h);
   fflush(f);
}
void vb_present(void)    { g_open = 0; g_sc_on = 0; frame_hash_dump(); gpu_timed_present(); }
void vb_set_vsync(int on) { (void)on; }
void vb_set_common_dialog(int on) { (void)on; }

void vb_tex_mem(int cpu_written) { (void)cpu_written; }

/* The twin's display queue is plat_host.c's (--flip-queue). */
int plat_host_flip_state(void);
int vb_present_state(void) { return plat_host_flip_state(); }

const char *vb_tex_where(const vb_tex *t) { return t ? "ram" : "?"; }

void vb_rt_begin(vb_tex *rt)
{
   if (!rt || !rt->rt)
      return;
   g_tgt = rt->px; g_tw = rt->w; g_th = rt->h;
   g_rt_on = 1;
}

void vb_rt_end(void)
{
   g_tgt = g_fb; g_tw = VB_W; g_th = VB_H;
   g_rt_on = 0;
}

void vb_scissor(int on, int x, int y, int w, int h)
{
   g_sc_on = on;
   g_sc_x0 = x; g_sc_y0 = y; g_sc_x1 = x + w; g_sc_y1 = y + h;
}

/* The integer pixel range a float rect covers (centre rule), clipped. */
static int span(float a, float b, int lim, int sc0, int sc1, int *i0, int *i1)
{
   int lo = (int)ceilf(a - 0.5f), hi = (int)ceilf(b - 0.5f);
   if (lo < 0) lo = 0;
   if (hi > lim) hi = lim;
   if (g_sc_on && !g_rt_on)
   {
      if (lo < sc0) lo = sc0;
      if (hi > sc1) hi = sc1;
   }
   *i0 = lo; *i1 = hi;
   return hi > lo;
}

static inline uint32_t blend(uint32_t dst, unsigned r, unsigned g, unsigned b,
                             unsigned a)
{
   unsigned dr, dg, db, ia;
   if (a >= 255)
      return VB_RGBA(r, g, b, 255);
   if (!a)
      return dst;
   ia = 255 - a;
   dr = dst & 0xFF; dg = (dst >> 8) & 0xFF; db = (dst >> 16) & 0xFF;
   r = (r * a + dr * ia + 127) / 255;
   g = (g * a + dg * ia + 127) / 255;
   b = (b * a + db * ia + 127) / 255;
   return VB_RGBA(r, g, b, 255);
}

/* vb_tquads_mul: the texel's colour multiplies what is there (dst * texel / 255), alpha ignored */
static int g_mul;

static inline uint32_t blend_mul(uint32_t dst, unsigned r, unsigned g, unsigned b)
{
   unsigned dr = dst & 0xFF, dg = (dst >> 8) & 0xFF, db = (dst >> 16) & 0xFF;
   return VB_RGBA((dr * r + 127) / 255, (dg * g + 127) / 255,
                  (db * b + 127) / 255, 255);
}

void vb_cquads(const vb_cquad *q, int n)
{
   int i;
   for (i = 0; q && i < n; i++)
      vb_quad(q[i].x0, q[i].y0, q[i].x1, q[i].y1,
              q[i].c_tl, q[i].c_tr, q[i].c_bl, q[i].c_br);
}

void vb_quad(float x0, float y0, float x1, float y1,
             uint32_t c_tl, uint32_t c_tr, uint32_t c_bl, uint32_t c_br)
{
   int ix0, ix1, iy0, iy1, x, y, k;
   int flat = (c_tl == c_tr && c_tl == c_bl && c_tl == c_br);
   if (noraster())
      return;
   if (!(x1 > x0) || !(y1 > y0))
      return;
   if (!span(x0, x1, g_tw, g_sc_x0, g_sc_x1, &ix0, &ix1) ||
       !span(y0, y1, g_th, g_sc_y0, g_sc_y1, &iy0, &iy1))
      return;
   for (y = iy0; y < iy1; y++)
   {
      uint32_t *d = g_tgt + (size_t)y * g_tw;
      float ty = ((float)y + 0.5f - y0) / (y1 - y0);
      for (x = ix0; x < ix1; x++)
      {
         unsigned c[4];
         if (flat)
         {
            for (k = 0; k < 4; k++)
               c[k] = (c_tl >> (8 * k)) & 0xFF;
         }
         else
         {
            float tx = ((float)x + 0.5f - x0) / (x1 - x0);
            for (k = 0; k < 4; k++)
            {
               float a = (float)((c_tl >> (8 * k)) & 0xFF);
               float b = (float)((c_tr >> (8 * k)) & 0xFF);
               float e = (float)((c_bl >> (8 * k)) & 0xFF);
               float f = (float)((c_br >> (8 * k)) & 0xFF);
               float top = a + (b - a) * tx, bot = e + (f - e) * tx;
               c[k] = (unsigned)(top + (bot - top) * ty + 0.5f);
            }
         }
         d[x] = blend(d[x], c[0], c[1], c[2], c[3]);
      }
   }
}

static inline int clampi(int v, int lo, int hi)
{
   return v < lo ? lo : (v > hi ? hi : v);
}

/* The texel (channels r, g, b, a) at (u, v) texels of `t`. */
static void sample(const vb_tex *t, float u, float v, int filter, unsigned c[4])
{
   int k;
   if (filter == VB_NEAREST)
   {
      uint32_t p = t->px[(size_t)clampi((int)floorf(v), 0, t->h - 1) * t->w +
                         clampi((int)floorf(u), 0, t->w - 1)];
      for (k = 0; k < 4; k++)
         c[k] = (p >> (8 * k)) & 0xFF;
   }
   else
   {
      float fu = u - 0.5f, fv = v - 0.5f;
      int u0 = (int)floorf(fu), v0 = (int)floorf(fv);
      float wx = fu - (float)u0, wy = fv - (float)v0;
      int ua = clampi(u0, 0, t->w - 1), ub = clampi(u0 + 1, 0, t->w - 1);
      int va = clampi(v0, 0, t->h - 1), vb = clampi(v0 + 1, 0, t->h - 1);
      uint32_t c00 = t->px[(size_t)va * t->w + ua];
      uint32_t c10 = t->px[(size_t)va * t->w + ub];
      uint32_t c01 = t->px[(size_t)vb * t->w + ua];
      uint32_t c11 = t->px[(size_t)vb * t->w + ub];
      for (k = 0; k < 4; k++)
      {
         float p00 = (float)((c00 >> (8 * k)) & 0xFF);
         float p10 = (float)((c10 >> (8 * k)) & 0xFF);
         float p01 = (float)((c01 >> (8 * k)) & 0xFF);
         float p11 = (float)((c11 >> (8 * k)) & 0xFF);
         float top = p00 + (p10 - p00) * wx;
         float bot = p01 + (p11 - p01) * wx;
         c[k] = (unsigned)(top + (bot - top) * wy + 0.5f);
      }
   }
}

/* One triangle, the GPU's way: pixel centres, 1/256 pixel positions and the
 * top-left rule, so triangles that share an edge never paint a pixel twice
 * (nor miss one).  a[k][0..5]: u, v, then r, g, b, a of corner k. */
static void triangle(const vb_tex *t, const float x[3], const float y[3],
                     float a[3][6], const unsigned tint[4], int filter)
{
   long long X[3], Y[3], area, w0[3], dx[3], dy[3];
   int i, k, ix0, ix1, iy0, iy1, px, py, o[3] = { 0, 1, 2 };
   for (i = 0; i < 3; i++)
   {
      X[i] = (long long)floorf(x[i] * 256.0f + 0.5f);
      Y[i] = (long long)floorf(y[i] * 256.0f + 0.5f);
   }
   area = (X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]);
   if (!area)
      return;
   if (area < 0)
   {
      o[1] = 2; o[2] = 1; area = -area;
   }
   {
      float lx = x[0], hx = x[0], ly = y[0], hy = y[0];
      for (i = 1; i < 3; i++)
      {
         if (x[i] < lx) lx = x[i];
         if (x[i] > hx) hx = x[i];
         if (y[i] < ly) ly = y[i];
         if (y[i] > hy) hy = y[i];
      }
      ix0 = clampi((int)floorf(lx), 0, g_tw);
      ix1 = clampi((int)ceilf(hx) + 1, 0, g_tw);
      iy0 = clampi((int)floorf(ly), 0, g_th);
      iy1 = clampi((int)ceilf(hy) + 1, 0, g_th);
   }
   for (i = 0; i < 3; i++)
   {
      /* the edge opposite corner i, going from corner p to corner q */
      int p = o[(i + 1) % 3], q = o[(i + 2) % 3];
      long long ex = X[q] - X[p], ey = Y[q] - Y[p];
      int topleft = ey < 0 || (ey == 0 && ex > 0);
      dx[i] = -ey * 256;
      dy[i] = ex * 256;
      w0[i] = ex * (((long long)iy0 << 8) + 128 - Y[p]) -
              ey * (((long long)ix0 << 8) + 128 - X[p]) - (topleft ? 0 : 1);
   }
   for (py = iy0; py < iy1; py++)
   {
      uint32_t *d = g_tgt + (size_t)py * g_tw;
      long long w[3];
      for (i = 0; i < 3; i++)
         w[i] = w0[i] + dy[i] * (py - iy0);
      for (px = ix0; px < ix1; px++)
      {
         if ((w[0] | w[1] | w[2]) >= 0)
         {
            float b1 = (float)w[1] / (float)area, b2 = (float)w[2] / (float)area;
            float b0 = 1.0f - b1 - b2, at[6];
            unsigned c[4];
            for (k = 0; k < 6; k++)
               at[k] = b0 * a[o[0]][k] + b1 * a[o[1]][k] + b2 * a[o[2]][k];
            if (t)
               sample(t, at[0], at[1], filter, c);
            else
               for (k = 0; k < 4; k++)
                  c[k] = (unsigned)clampi((int)(at[2 + k] + 0.5f), 0, 255);
            if (t)
               for (k = 0; k < 4; k++)
                  c[k] = (c[k] * tint[k] + 127) / 255;
            d[px] = g_mul ? blend_mul(d[px], c[0], c[1], c[2])
                          : blend(d[px], c[0], c[1], c[2], c[3]);
         }
         for (i = 0; i < 3; i++)
            w[i] += dx[i];
      }
   }
}

void vb_tmesh(vb_tex *t, const pkc_vert *v, int n, uint32_t tint, int filter,
              int mul)
{
   unsigned tn[4];
   int i, k;
   if (!t || !v || n < 3 || noraster() || t->px == g_tgt)
      return;
   for (k = 0; k < 4; k++)
      tn[k] = (tint >> (8 * k)) & 0xFF;
   g_mul = mul;
   for (i = 0; i + 2 < n; i++)
   {
      float x[3], y[3], a[3][6];
      memset(a, 0, sizeof(a));
      for (k = 0; k < 3; k++)
      {
         x[k] = v[i + k].x; y[k] = v[i + k].y;
         a[k][0] = v[i + k].u; a[k][1] = v[i + k].v;
      }
      triangle(t, x, y, a, tn, filter);
   }
   g_mul = 0;
}

void vb_cmesh(const pkc_cvert *v, int n, int list)
{
   static const unsigned white[4] = { 255, 255, 255, 255 };
   int i, k, c;
   if (!v || n < 3 || noraster())
      return;
   for (i = 0; i + 2 < n; i += list ? 3 : 1)
   {
      float x[3], y[3], a[3][6];
      for (k = 0; k < 3; k++)
      {
         x[k] = v[i + k].x; y[k] = v[i + k].y;
         a[k][0] = a[k][1] = 0.0f;
         for (c = 0; c < 4; c++)
            a[k][2 + c] = (float)((v[i + k].c >> (8 * c)) & 0xFF);
      }
      triangle(NULL, x, y, a, white, VB_NEAREST);
   }
}

void vb_tquads(vb_tex *t, const vb_tquad *q, int n, uint32_t tint, int filter)
{
   unsigned tr = tint & 0xFF, tg = (tint >> 8) & 0xFF;
   unsigned tb = (tint >> 16) & 0xFF, ta = (tint >> 24) & 0xFF;
   int i;
   if (!t || !q || n <= 0 || noraster())
      return;
   /* A target cannot sample itself. */
   if (t->px == g_tgt)
      return;
   if (t->fmt == VB_FMT_A8 && !g_rt_on && ta && tb_path())
      tb_note(t, q, n, tint);
   for (i = 0; i < n; i++)
   {
      float x0 = q[i].x0, y0 = q[i].y0, x1 = q[i].x1, y1 = q[i].y1;
      float du, dv;
      int ix0, ix1, iy0, iy1, x, y;
      if (!(x1 > x0) || !(y1 > y0))
         continue;
      if (!span(x0, x1, g_tw, g_sc_x0, g_sc_x1, &ix0, &ix1) ||
          !span(y0, y1, g_th, g_sc_y0, g_sc_y1, &iy0, &iy1))
         continue;
      du = (q[i].u1 - q[i].u0) / (x1 - x0);
      dv = (q[i].v1 - q[i].v0) / (y1 - y0);
      for (y = iy0; y < iy1; y++)
      {
         uint32_t *d = g_tgt + (size_t)y * g_tw;
         float v = q[i].v0 + ((float)y + 0.5f - y0) * dv;
         for (x = ix0; x < ix1; x++)
         {
            float u = q[i].u0 + ((float)x + 0.5f - x0) * du;
            unsigned r, g, b, a;
            if (filter == VB_NEAREST)
            {
               uint32_t c = t->px[(size_t)clampi((int)floorf(v), 0, t->h - 1) *
                                  t->w + clampi((int)floorf(u), 0, t->w - 1)];
               r = c & 0xFF; g = (c >> 8) & 0xFF;
               b = (c >> 16) & 0xFF; a = c >> 24;
            }
            else
            {
               float fu = u - 0.5f, fv = v - 0.5f;
               int u0 = (int)floorf(fu), v0 = (int)floorf(fv);
               float wx = fu - (float)u0, wy = fv - (float)v0;
               int ua = clampi(u0, 0, t->w - 1), ub = clampi(u0 + 1, 0, t->w - 1);
               int va = clampi(v0, 0, t->h - 1), vb = clampi(v0 + 1, 0, t->h - 1);
               uint32_t c00 = t->px[(size_t)va * t->w + ua];
               uint32_t c10 = t->px[(size_t)va * t->w + ub];
               uint32_t c01 = t->px[(size_t)vb * t->w + ua];
               uint32_t c11 = t->px[(size_t)vb * t->w + ub];
               float ch[4];
               int k;
               for (k = 0; k < 4; k++)
               {
                  float p00 = (float)((c00 >> (8 * k)) & 0xFF);
                  float p10 = (float)((c10 >> (8 * k)) & 0xFF);
                  float p01 = (float)((c01 >> (8 * k)) & 0xFF);
                  float p11 = (float)((c11 >> (8 * k)) & 0xFF);
                  float top = p00 + (p10 - p00) * wx;
                  float bot = p01 + (p11 - p01) * wx;
                  ch[k] = top + (bot - top) * wy;
               }
               r = (unsigned)(ch[0] + 0.5f); g = (unsigned)(ch[1] + 0.5f);
               b = (unsigned)(ch[2] + 0.5f); a = (unsigned)(ch[3] + 0.5f);
            }
            r = (r * tr + 127) / 255; g = (g * tg + 127) / 255;
            b = (b * tb + 127) / 255; a = (a * ta + 127) / 255;
            d[x] = g_mul ? blend_mul(d[x], r, g, b) : blend(d[x], r, g, b, a);
         }
      }
   }
}

void vb_tquads_mul(vb_tex *t, const vb_tquad *q, int n, int filter)
{
   g_mul = 1;
   vb_tquads(t, q, n, 0xFFFFFFFFu, filter);
   g_mul = 0;
}

int vb_readback(uint32_t *dst)
{
   if (!dst)
      return -1;
   memcpy(dst, g_fb, sizeof(g_fb));
   g_open = 0;
   if (tb_path())
      tb_dump();
   return 0;
}

/* ---- GPU timing (vback.h vb_gpu_time) ----------------------------------
 * No GPU here: a timed present takes GBADHOC_SOFT_GPU_US (--gpu-us). */
static int g_gpu_time;
static unsigned g_gpu_n;

void vb_gpu_time(int frames) { g_gpu_time = frames < 0 ? -1 : frames; }
int  vb_gpu_timing(void)     { return g_gpu_time; }

static void gpu_timed_present(void)
{
   if (!g_gpu_time)
      return;
   if (g_gpu_time > 0)
      g_gpu_time--;
   g_gpu_n++;
}

void vb_gpu_stats(unsigned *frames, unsigned *avg_us, unsigned *max_us)
{
   const char *e = getenv("GBADHOC_SOFT_GPU_US");
   unsigned us = e ? (unsigned)atoi(e) : 0;
   if (frames) *frames = g_gpu_n;
   if (avg_us) *avg_us = g_gpu_n ? us : 0;
   if (max_us) *max_us = g_gpu_n ? us : 0;
   g_gpu_n = 0;
}
