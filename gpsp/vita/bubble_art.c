/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_art.c -- see bubble_art.h. */
#include "bubble_art.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bubble_pkg.h"
#include "pk_glyphs.h"
#include "pk_utf8.h"

extern const unsigned char vv_font_semibold[];   /* video_vita_fonts.S */

#define ICON 128
#define BG_W 840
#define BG_H 500
#define GATE_W 280
#define GATE_H 158

typedef struct { uint8_t *p; int w, h; } pic;

/* ---- text into memory ------------------------------------------------------- */

typedef struct { pk_gcache *gc; uint8_t *at; int aw, ah, px; } font;

static void font_up(void *user, int x, int y, int w, int h, const uint8_t *s, int pitch)
{
   font *f = (font *)user;
   int i;
   for (i = 0; f->at && i < h && y + i < f->ah; i++)
      memcpy(f->at + (size_t)(y + i) * (size_t)f->aw + x, s + i * pitch, (size_t)w);
}

static int font_open(font *f, int px)
{
   pk_gc_spec sp;
   memset(f, 0, sizeof(*f));
   memset(&sp, 0, sizeof(sp));
   f->px = px;
   sp.px = px;
   sp.ascent = px;
   sp.embolden = (px * 100 + 20) / 40;     /* as vglyph.c does */
   sp.chain[0] = (const pk_gfont *)pk_gfont_mem(vv_font_semibold);
   sp.cjk_fallback = 1;
   sp.budget_bytes = 256 * 1024;
   sp.min_slots = 130;                     /* a whole name, every letter its own */
   if (!(f->gc = pk_gc_new(&sp, font_up, f)))
      return -1;
   pk_gc_atlas_size(f->gc, &f->aw, &f->ah);
   f->at = (uint8_t *)calloc((size_t)f->aw, (size_t)f->ah);
   return f->at ? 0 : -1;
}

static void font_close(font *f)
{
   pk_gc_free(f->gc);
   free(f->at);
   memset(f, 0, sizeof(*f));
}

static float text_w(font *f, const char *s, const char *end)
{
   float w = 0, a;
   while (*s && (!end || s < end))
   {
      int len;
      uint32_t cp = pk_u8_next(s, &len);
      if (!pk_glyph_invisible(cp) &&
          (pk_gc_adv(f->gc, cp, &a) || pk_gc_adv(f->gc, '?', &a)))
         w += a;
      s += len;
   }
   return w;
}

/* onto an RGB picture (ch 3) or an A8 one (ch 1) */
static void text_draw(font *f, pic *d, int ch, float x, int y, const char *s,
                      const char *end, uint32_t rgb)
{
   const int c[3] = { (int)(rgb >> 16) & 255, (int)(rgb >> 8) & 255, (int)rgb & 255 };
   while (*s && (!end || s < end))
   {
      int len, i, k, j;
      uint32_t cp = pk_u8_next(s, &len);
      pk_gglyph g;
      s += len;
      if (pk_glyph_invisible(cp) ||
          (!pk_gc_get(f->gc, cp, &g) && !pk_gc_get(f->gc, '?', &g)))
         continue;
      for (k = 0; k < g.h; k++)
         for (i = 0; i < g.w; i++)
         {
            const int a = f->at[(g.y + k) * f->aw + g.x + i];
            const int px = (int)(x + 0.5f) + g.ox + i, py = y + g.oy + k;
            uint8_t *o;
            if (!a || px < 0 || py < 0 || px >= d->w || py >= d->h)
               continue;
            o = d->p + ((size_t)py * (size_t)d->w + (size_t)px) * (size_t)ch;
            if (ch == 1)
               *o = (uint8_t)(a > *o ? a : *o);
            else
               for (j = 0; j < 3; j++)
                  o[j] = (uint8_t)((o[j] * (255 - a) + c[j] * a + 127) / 255);
         }
      x += g.adv;
   }
}

/* Cut to `max` pixels, with "..." when it was. */
static void text_fit(font *f, char *s, float max)
{
   size_t n = strlen(s);
   if (text_w(f, s, NULL) <= max)
      return;
   max -= text_w(f, "...", NULL);
   while (n && text_w(f, s, s + n) > max)
      n = pk_u8_floor(s, n - 1);
   while (n && s[n - 1] == ' ')
      n--;
   strcpy(s + n, "...");
}

/* ---- the pictures ------------------------------------------------------------ */

/* red in the high bits; a UI texture has the two ends the other way round */
static void from565(uint16_t v, int c[3])
{
   c[0] = (v >> 11) * 255 / 31;
   c[1] = (v >> 5 & 63) * 255 / 63;
   c[2] = (v & 31) * 255 / 31;
}
static void from_tex(uint16_t v, int c[3])
{
   from565(v, c);
   v = (uint16_t)c[0];
   c[0] = c[2];
   c[2] = v;
}

/* The source rectangle sx,sy,sw,sh of the cover onto x,y,w,h: each pixel the
 * mean of the ones it covers, or between its neighbours when enlarged. */
static void art_draw(const bub_art_in *in, float sx, float sy, float sw,
                     float sh, pic *d, int x, int y, int w, int h)
{
   const float ax = sw / (float)w, ay = sh / (float)h;
   int i, k, j;
   for (k = 0; k < h; k++)
      for (i = 0; i < w; i++)
      {
         float x0 = sx + ax * (float)i, x1 = x0 + ax;
         float y0 = sy + ay * (float)k, y1 = y0 + ay;
         float s[3] = { 0, 0, 0 }, n = 0;
         int u, v, u1, v1;
         if (ax < 1) { x0 = (x0 + x1) / 2 - 0.5f; x1 = x0 + 1; }
         if (ay < 1) { y0 = (y0 + y1) / 2 - 0.5f; y1 = y0 + 1; }
         u1 = (int)(x1 + 1) - 1;
         v1 = (int)(y1 + 1) - 1;
         for (v = (int)(y0 + 1) - 1; v <= v1; v++)
            for (u = (int)(x0 + 1) - 1; u <= u1; u++)
            {
               const float cw = (x1 < (float)u + 1 ? x1 : (float)u + 1) - (x0 > (float)u ? x0 : (float)u);
               const float chh = (y1 < (float)v + 1 ? y1 : (float)v + 1) - (y0 > (float)v ? y0 : (float)v);
               const int uu = u < 0 ? 0 : u >= in->w ? in->w - 1 : u;
               const int vv = v < 0 ? 0 : v >= in->h ? in->h - 1 : v;
               int c[3];
               if (cw <= 0 || chh <= 0)
                  continue;
               from_tex(in->art[vv * in->stride + uu], c);
               for (j = 0; j < 3; j++)
                  s[j] += (float)c[j] * cw * chh;
               n += cw * chh;
            }
         for (j = 0; j < 3 && n > 0; j++)
            d->p[((size_t)(y + k) * (size_t)d->w + (size_t)(x + i)) * 3 + (size_t)j] =
               (uint8_t)(s[j] / n + 0.5f);
      }
}

/* The largest rectangle of the cover with the shape w:h, its upper part when
 * the cover is the taller one (that is where the name is). */
static void art_crop(const bub_art_in *in, int w, int h, float r[4])
{
   r[2] = (float)in->w;
   r[3] = r[2] * (float)h / (float)w;
   if (r[3] > (float)in->h)
   {
      r[3] = (float)in->h;
      r[2] = r[3] * (float)w / (float)h;
   }
   r[0] = ((float)in->w - r[2]) / 2;
   r[1] = ((float)in->h - r[3]) * 0.3f;
}

/* The console's colours, light at the top. */
static void tile(const bub_art_in *in, pic *d)
{
   int top[3], low[3], x, y, j;
   from565(in->pal[1], top);
   from565(in->pal[0], low);
   for (y = 0; y < d->h; y++)
      for (x = 0; x < d->w; x++)
         for (j = 0; j < 3; j++)
            d->p[((size_t)y * (size_t)d->w + (size_t)x) * 3 + (size_t)j] =
               (uint8_t)(top[j] + (low[j] - top[j]) * y / d->h);
}

/* The cartridge of a game without a cover, `size` px, white. */
static void cart(const bub_art_in *in, pic *d, int x, int y, int size)
{
   int i, k, j;
   for (k = 0; in->glyph && k < size; k++)
      for (i = 0; i < size; i++)
      {
         /* between the four neighbours, in 1/256 */
         const int u = i * 63 * 256 / (size - 1), v = k * 63 * 256 / (size - 1);
         const int u0 = u >> 8, v0 = v >> 8, fu = u & 255, fv = v & 255;
         const int u1 = u0 < 63 ? u0 + 1 : 63, v1 = v0 < 63 ? v0 + 1 : 63;
         const uint8_t *g = in->glyph;
         const int st = in->glyph_stride;
         const int a = ((g[v0 * st + u0] * (256 - fu) + g[v0 * st + u1] * fu) * (256 - fv) +
                        (g[v1 * st + u0] * (256 - fu) + g[v1 * st + u1] * fu) * fv) >> 16;
         uint8_t *o = d->p + ((size_t)(y + k) * (size_t)d->w + (size_t)(x + i)) * 3;
         for (j = 0; j < 3; j++)
            o[j] = (uint8_t)((o[j] * (255 - a) + 245 * a) / 255);
      }
}

void bub_art_icon(const bub_art_in *in, uint8_t rgb[ICON * ICON * 3])
{
   pic d = { rgb, ICON, ICON };
   font f;
   if (in->art && in->w > 0 && in->h > 0)
   {
      float r[4];
      art_crop(in, 1, 1, r);
      art_draw(in, r[0], r[1], r[2], r[3], &d, 0, 0, ICON, ICON);
      return;
   }
   tile(in, &d);
   cart(in, &d, 32, 14, 64);
   if (font_open(&f, 26) == 0)
      text_draw(&f, &d, 3, (ICON - text_w(&f, in->badge, NULL)) / 2, 78,
                in->badge, NULL, 0xF5F7FC);
   font_close(&f);
}

/* The page behind: the cover far out of focus and darkened, or the console's
 * colours. */
static int backdrop(const bub_art_in *in, pic *d, int num, int den)
{
   enum { SW = 56, SH = 34 };
   uint8_t *small = (uint8_t *)malloc(SW * SH * 3 * 2), *a, *b;
   pic s = { small, SW, SH };
   int x, y, j, pass;
   if (!small)
      return -1;
   if (in->art && in->w > 0 && in->h > 0)
   {
      float r[4];
      art_crop(in, d->w, d->h, r);
      art_draw(in, r[0], r[1], r[2], r[3], &s, 0, 0, SW, SH);
   }
   else
      tile(in, &s);
   a = small;
   b = small + SW * SH * 3;
   for (pass = 0; pass < 10; pass++)
   {
      uint8_t *t;
      for (y = 0; y < SH; y++)
         for (x = 0; x < SW; x++)
            for (j = 0; j < 3; j++)
            {
               const int xl = x ? x - 1 : 0, xr = x < SW - 1 ? x + 1 : x;
               const int yu = (y ? y - 1 : 0) * SW, yd = (y < SH - 1 ? y + 1 : y) * SW;
               b[(y * SW + x) * 3 + j] = (uint8_t)((a[(y * SW + x) * 3 + j] * 4 +
                  2 * (a[(y * SW + xl) * 3 + j] + a[(y * SW + xr) * 3 + j] +
                       a[(yu + x) * 3 + j] + a[(yd + x) * 3 + j]) +
                  a[(yu + xl) * 3 + j] + a[(yu + xr) * 3 + j] +
                  a[(yd + xl) * 3 + j] + a[(yd + xr) * 3 + j] + 8) >> 4);
            }
      t = a;
      a = b;
      b = t;
   }
   for (y = 0; y < d->h; y++)
      for (x = 0; x < d->w; x++)
      {
         const int u = x * (SW - 1) * 256 / (d->w - 1), v = y * (SH - 1) * 256 / (d->h - 1);
         const int u0 = u >> 8, v0 = v >> 8, fu = u & 255, fv = v & 255;
         const int u1 = u0 < SW - 1 ? u0 + 1 : u0, v1 = v0 < SH - 1 ? v0 + 1 : v0;
         for (j = 0; j < 3; j++)
         {
            const int c = (a[(v0 * SW + u0) * 3 + j] * (256 - fu) + a[(v0 * SW + u1) * 3 + j] * fu) * (256 - fv) +
                          (a[(v1 * SW + u0) * 3 + j] * (256 - fu) + a[(v1 * SW + u1) * 3 + j] * fu) * fv;
            d->p[((size_t)y * (size_t)d->w + (size_t)x) * 3 + (size_t)j] =
               (uint8_t)((c / den * num + 32768) >> 16);
         }
      }
   free(small);
   return 0;
}

static int png_out(const pic *d, const char *pkg, const char *name)
{
   char path[BUB_PATH_CAP + 64];
   size_t len;
   uint8_t *png = bub_png_from_rgb(d->p, d->w, d->h, 1, &len);
   int rc = -1;
   snprintf(path, sizeof(path), "%s/sce_sys/%s", pkg, name);
   if (png)
      rc = bub_file_put(path, png, len);
   free(png);
   return rc;
}

int bub_art_write(const bub_art_in *in, const char *pkg)
{
   uint8_t *mem = (uint8_t *)malloc(BG_W * BG_H * 3);
   char t[BUB_TITLE_CAP + 4];
   pic d = { mem, ICON, ICON };
   font f;
   int rc;

   if (!mem)
      return -1;
   bub_art_icon(in, mem);
   rc = png_out(&d, pkg, "icon0.png");

   /* the gate: the whole cover over its own colours; the LiveArea draws the
    * Start button across the bottom */
   if (rc == 0)
   {
      d.w = GATE_W;
      d.h = GATE_H;
      rc = backdrop(in, &d, 7, 10);
      if (rc == 0 && in->art && in->w > 0 && in->h > 0)
      {
         int h = 110, w = h * in->w / in->h;
         if (w > 260)
         {
            w = 260;
            h = w * in->h / in->w;
         }
         art_draw(in, 0, 0, (float)in->w, (float)in->h, &d, (GATE_W - w) / 2,
                  6 + (110 - h) / 2, w, h);
      }
      else if (rc == 0)
      {
         cart(in, &d, (GATE_W - 72) / 2, 8, 72);
         if (font_open(&f, 26) == 0)
            text_draw(&f, &d, 3, (GATE_W - text_w(&f, in->badge, NULL)) / 2, 80,
                      in->badge, NULL, 0xF5F7FC);
         font_close(&f);
      }
      if (rc == 0)
         rc = png_out(&d, pkg, "livearea/contents/startup.png");
   }

   /* the page: the name above the gate, VitAdhoc below it */
   if (rc == 0)
   {
      d.w = BG_W;
      d.h = BG_H;
      rc = backdrop(in, &d, 4, 10);
      if (rc == 0 && font_open(&f, 40) == 0)
      {
         snprintf(t, sizeof(t), "%s", in->title);
         text_fit(&f, t, BG_W - 80);
         text_draw(&f, &d, 3, 40, 34, t, NULL, 0xF5F7FC);
      }
      font_close(&f);
      if (rc == 0 && font_open(&f, 22) == 0)
      {
         text_draw(&f, &d, 3, 41, 86, in->console, NULL, 0xC9CFE0);
         text_draw(&f, &d, 3, BG_W - 40 - text_w(&f, "VitAdhoc", NULL), 446,
                   "VitAdhoc", NULL, 0x71F4EF);
      }
      font_close(&f);
      if (rc == 0)
         rc = png_out(&d, pkg, "livearea/contents/bg.png");
   }
   free(mem);
   return rc;
}

int bub_art_message(const char *text, const char *path)
{
   enum { W = 880, H = 84, PX = 28 };
   pic d = { (uint8_t *)calloc(W, H), W, H };
   uint8_t *out = (uint8_t *)malloc(bub_a2_size(W, H));
   const char *cut = NULL, *p;
   font f;
   int rc = -1;

   if (font_open(&f, PX) == 0 && d.p && out)
   {
      if (text_w(&f, text, NULL) > W - 8)
      {
         /* the break nearest the middle: a space, or between two characters
          * of a script that has none */
         const float half = text_w(&f, text, NULL) / 2;
         float best = 1e9f;
         int len;
         for (p = text; *p; p += len)
         {
            const uint32_t cp = pk_u8_next(p, &len);
            float at = text_w(&f, text, p) - half;
            if (at < 0)
               at = -at;
            if (p != text && (cp == ' ' || (cp >= 0x3040 && cp < 0xFF00)) && at < best)
            {
               best = at;
               cut = p;
            }
         }
      }
      text_draw(&f, &d, 1, (W - text_w(&f, text, cut)) / 2, cut ? 2 : 22, text, cut, 0);
      if (cut)
      {
         cut += *cut == ' ';
         text_draw(&f, &d, 1, (W - text_w(&f, cut, NULL)) / 2, 42, cut, NULL, 0);
      }
      bub_a2_pack(d.p, W, H, out);
      rc = bub_file_put(path, out, bub_a2_size(W, H));
   }
   font_close(&f);
   free(d.p);
   free(out);
   return rc;
}
