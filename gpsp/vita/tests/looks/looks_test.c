/* looks_test.c -- the CRT curve's geometry (playerkit/src/pk_curve.h) and the
 * bezel files (pk_bezel.h), on a host.  Run: make  (ASan + UBSan). */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "stb_image.h"
#include "stb_image_write.h"
#include "pk_curve.h"
#include "pk_bezel.h"
#include "vback.h"

static int g_fail, g_n;
#define CHECK(c, ...) do { g_n++; if (!(c)) { g_fail++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int plat_host_flip_state(void) { return 0; }   /* (vback_soft.c) */

/* ---- the curve ---------------------------------------------------------- */

static void curve_maths(void)
{
   static const int sizes[][4] = { { 72, 0, 816, 544 }, { 240, 32, 480, 480 }, { 0, 0, 960, 544 }, { 368, 0, 224, 544 } };
   static pkc_vert m[PKC_MESH_MAX];
   static pkc_cvert s[PKC_SHADE_MAX];
   int k, lv, i, x, y;
   for (k = 0; k < 4; k++)
      for (lv = 0; lv <= 10; lv++)
      {
         pkc_frame f = { (float)sizes[k][0], (float)sizes[k][1], (float)sizes[k][2], (float)sizes[k][3], lv };
         float px, py, worst = 0;
         int n;
         /* the middle of each edge stays; a corner comes in by the same pixels both ways, never out */
         px = f.x + f.w / 2; py = f.y; pkc_map(&f, &px, &py);
         CHECK(fabsf(py - f.y) < 0.01f, "top middle moved: %f", py);
         px = f.x + f.w; py = f.y + f.h; pkc_map(&f, &px, &py);
         CHECK(fabsf((f.x + f.w - px) - pkc_inset(&f)) < 0.01f && fabsf((f.y + f.h - py) - pkc_inset(&f)) < 0.01f,
               "corner inset %f %f want %f", f.x + f.w - px, f.y + f.h - py, pkc_inset(&f));
         /* there and back (the Zapper) */
         for (y = 1; y < 20; y++)
            for (x = 1; x < 20; x++)
            {
               float ox = f.x + f.w * x / 20.0f, oy = f.y + f.h * y / 20.0f, e;
               px = ox; py = oy;
               pkc_map(&f, &px, &py);
               CHECK(px >= f.x - .01f && px <= f.x + f.w + .01f && py >= f.y - .01f && py <= f.y + f.h + .01f, "left the frame");
               pkc_unmap(&f, &px, &py);
               e = fabsf(px - ox) + fabsf(py - oy);
               if (e > worst) worst = e;
            }
         CHECK(worst < 0.05f, "unmap error %f at level %d", worst, lv);
         /* the very corner is not on the picture once it is round */
         if (lv >= 2)
         {
            px = f.x + 0.5f; py = f.y + 0.5f;
            CHECK(!pkc_unmap(&f, &px, &py), "corner counts as picture, level %d", lv);
         }
         /* sizes: the cost of a layer */
         n = pkc_mesh(&f, f.x, f.y, f.x + f.w, f.y + f.h, 0, 0, 240, 160, 0, m);
         CHECK(n > 0 && n <= PKC_MESH_MAX, "mesh %d", n);
         for (i = 0; i < n; i++)
         {
            CHECK(m[i].x >= f.x - .01f && m[i].x <= f.x + f.w + .01f && m[i].y >= f.y - .01f && m[i].y <= f.y + f.h + .01f, "vertex outside");
            CHECK(m[i].u >= -.01f && m[i].u <= 240.01f && m[i].v >= -.01f && m[i].v <= 160.01f, "uv outside %f %f", m[i].u, m[i].v);
         }
         n = pkc_shade(&f, s);
         CHECK(lv ? n > 0 && n <= PKC_SHADE_MAX : n == 0, "shade %d", n);
         if (k == 0 && lv == 10)
            printf("cost at 816x544: mesh %d vertices a layer, rim %d\n",
                   pkc_mesh(&f, f.x, f.y, f.x + f.w, f.y + f.h, 0, 0, 1, 1, 0, m), n);
      }
}

/* The mesh rasterised: no pixel painted twice (no overdraw, no dark seams
 * under alpha), none missed inside, and two halves of a picture meet. */
static void curve_coverage(void)
{
   static uint32_t fb[VB_W * VB_H];
   static pkc_vert m[PKC_MESH_MAX];
   pkc_frame f = { 72, 0, 816, 544, 10 };
   vb_tex *t = vb_tex_create(2, 2, VB_FMT_RGBA8, 0);
   uint32_t half[4] = { 0x80FFFFFFu, 0x80FFFFFFu, 0x80FFFFFFu, 0x80FFFFFFu };
   int split, x, y;
   vb_init();
   vb_tex_update(t, 0, 0, 2, 2, half, 8);
   for (split = 0; split < 2; split++)
   {
      long twice = 0, holes = 0, outside = 0;
      int part;
      vb_frame_begin(1);
      for (part = 0; part < (split ? 4 : 1); part++)
      {
         /* (the upscaler's ring draws the picture in up to four pieces) */
         float cx = f.x + 301, cy = f.y + 99;
         float x0 = split && (part & 1) ? cx : f.x, x1 = split && !(part & 1) ? cx : f.x + f.w;
         float y0 = split && (part & 2) ? cy : f.y, y1 = split && !(part & 2) ? cy : f.y + f.h;
         int n = pkc_mesh(&f, x0, y0, x1, y1, 0, 0, 2, 2, 0, m);
         vb_tmesh(t, m, n, 0xFFFFFFFFu, VB_NEAREST, 0);
      }
      vb_readback(fb);
      for (y = 0; y < VB_H; y++)
         for (x = 0; x < VB_W; x++)
         {
            unsigned v = fb[y * VB_W + x] & 0xFF;
            float px = x + 0.5f, py = y + 0.5f, qx, qy;
            int in = pkc_unmap(&f, &px, &py);
            /* "well inside": the four neighbours are on the picture too */
            if (v > 0x81) twice++;
            qx = x + 0.5f; qy = y + 0.5f;
            if (in && !v)
            {
               int k, all = 1;
               for (k = 0; k < 4; k++)
               {
                  float ax = qx + (k == 0 ? 2 : k == 1 ? -2 : 0), ay = qy + (k == 2 ? 2 : k == 3 ? -2 : 0);
                  all &= pkc_unmap(&f, &ax, &ay);
               }
               holes += all;
            }
            if (v && (x < f.x || x >= f.x + f.w)) outside++;
         }
      CHECK(!twice, "%ld pixels painted twice (split %d)", twice, split);
      CHECK(!holes, "%ld holes (split %d)", holes, split);
      CHECK(!outside, "%ld outside the frame", outside);
   }
   vb_tex_destroy(t);
}

/* The rim is one strip with alpha: a fold would darken its pixels twice. */
static void curve_rim(void)
{
   static uint32_t fb[VB_W * VB_H];
   static pkc_cvert s[PKC_SHADE_MAX];
   static const int sizes[][4] = { { 72, 0, 816, 544 }, { 240, 32, 480, 480 }, { 0, 0, 960, 544 }, { 368, 0, 224, 544 } };
   int k, lv, i, n;
   vb_tex *t = vb_tex_create(1, 1, VB_FMT_RGBA8, 0);
   uint32_t white = 0xFFFFFFFFu;
   vb_tex_update(t, 0, 0, 1, 1, &white, 4);
   for (k = 0; k < 4; k++)
      for (lv = 1; lv <= 10; lv++)
      {
         pkc_frame f = { (float)sizes[k][0], (float)sizes[k][1], (float)sizes[k][2], (float)sizes[k][3], lv };
         static pkc_vert q[4] = { { 0, 0, 0, 0 }, { VB_W, 0, 1, 0 }, { 0, VB_H, 0, 1 }, { VB_W, VB_H, 1, 1 } };
         long twice = 0;
         n = pkc_shade(&f, s);
         for (i = 0; i < n; i++)
            s[i].c = 0x80000000u;
         vb_frame_begin(1);
         vb_tmesh(t, q, 4, 0xFFFFFFFFu, VB_NEAREST, 0);
         vb_cmesh(s, n, 0);
         vb_readback(fb);
         for (i = 0; i < VB_W * VB_H; i++)
            twice += (fb[i] & 0xFF) < 0x70;
         CHECK(!twice, "rim: %ld pixels darkened twice (size %d level %d)", twice, k, lv);
      }
   vb_tex_destroy(t);
}

/* parts that are kept are the parts that would be worked out: two that stay, four that move with a scrolling
 * picture, the curve and the place changed now and then */
static void curve_kept(void)
{
   static pkc_part kept[8];
   static pkc_vert want[PKC_MESH_MAX];
   int i, k, bad = 0, same = 0;
   const pkc_vert *still = NULL;
   for (i = 0; i < 300; i++)
   {
      const pkc_frame f = { i / 100 == 1 ? 120.0f : 72.0f, 0, 816, 544, 1 + i / 60 };
      const float cu = 100.0f + (float)i, cv = 90.0f + (float)(i % 50);
      for (k = 0; k < 6; k++)
      {
         const float x0 = k < 2 || !(k & 1) ? f.x : f.x + cu, x1 = k < 2 || (k & 1) ? f.x + f.w : f.x + cu;
         const float y0 = k < 2 || k < 4 ? 0 : cv, y1 = k < 2 || k >= 4 ? 544 : cv;
         const pkc_part *p = pkc_kept(kept, 8, &f, x0, y0, x1, y1, 0, 0, x1 - x0, y1 - y0, k == 1);
         const int n = pkc_mesh(&f, x0, y0, x1, y1, 0, 0, x1 - x0, y1 - y0, k == 1, want);
         bad += n != p->n || memcmp(want, p->v, (size_t)n * sizeof *want);
         if (k == 0) { same += p->v == still; still = p->v; }
      }
   }
   CHECK(!bad, "%d kept parts differ", bad);
   CHECK(same > 280, "the parts that stay were thrown out: %d", same);
}

/* ---- bezels ------------------------------------------------------------- */

static char g_root[256];

static const char *file_in(const char *name)
{
   static char p[400];
   snprintf(p, sizeof p, "%s/overlays/%s", g_root, name);
   return p;
}

/* w x h, opaque, with a see-through hole (hw 0: none) with corners of radius r */
static void bezel_png(const char *name, int w, int h, int hx, int hy, int hw, int hh, int r, int alpha_in)
{
   unsigned char *px = malloc((size_t)w * h * 4);
   int x, y;
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
      {
         unsigned char *d = px + ((size_t)y * w + x) * 4;
         int in = hw && x >= hx && x < hx + hw && y >= hy && y < hy + hh;
         if (in && r)
         {
            int dx = x < hx + r ? hx + r - x : x >= hx + hw - r ? x - (hx + hw - r - 1) : 0;
            int dy = y < hy + r ? hy + r - y : y >= hy + hh - r ? y - (hy + hh - r - 1) : 0;
            in = dx * dx + dy * dy <= r * r;
         }
         d[0] = 40; d[1] = 60; d[2] = 90;
         d[3] = in ? (unsigned char)alpha_in : 255;
      }
   assert(stbi_write_png(file_in(name), w, h, 4, px, w * 4));
   free(px);
}

static void put_bytes(const char *name, const void *p, size_t n)
{
   FILE *f = fopen(file_in(name), "wb");
   assert(f);
   fwrite(p, 1, n, f);
   fclose(f);
}

static void window_is(const char *name, int x, int y, int w, int h, int slack)
{
   pkb_img b;
   int rc = pkb_load(file_in(name), &b);
   CHECK(rc == PKB_OK, "%s rc %d", name, rc);
   if (rc != PKB_OK) return;
   CHECK(abs(b.wx - x) <= slack && abs(b.wy - y) <= slack && abs(b.ww - w) <= 2 * slack && abs(b.wh - h) <= 2 * slack,
         "%s window %d,%d %dx%d want %d,%d %dx%d", name, b.wx, b.wy, b.ww, b.wh, x, y, w, h);
   pkb_free(&b);
}

/* a soft shade: clear in the middle, darker towards the edges, `most` at the very edge */
static void shade_png(const char *name, int most)
{
   unsigned char *px = malloc((size_t)960 * 544 * 4);
   int x, y;
   for (y = 0; y < 544; y++)
      for (x = 0; x < 960; x++)
      {
         int dx = abs(2 * x - 959), dy = abs(2 * y - 543) * 959 / 543, d = dx > dy ? dx : dy;
         memset(px + ((size_t)y * 960 + x) * 4, 0, 4);
         px[((size_t)y * 960 + x) * 4 + 3] = (unsigned char)(d < 400 ? 0 : (d - 400) * most / 559);
      }
   assert(stbi_write_png(file_in(name), 960, 544, 4, px, 960 * 4));
   free(px);
}

static unsigned crc_of(const unsigned char *d, size_t n)
{
   unsigned c = ~0u;
   int k;
   while (n--)
      for (c ^= *d++, k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
   return ~c;
}
static size_t chunk(unsigned char *o, const char *tag, const unsigned char *d, size_t n)
{
   unsigned c;
   int k;
   for (k = 0; k < 4; k++) o[k] = (unsigned char)(n >> (24 - 8 * k));
   memcpy(o + 4, tag, 4);
   memcpy(o + 8, d, n);
   c = crc_of(o + 4, n + 4);
   for (k = 0; k < 4; k++) o[8 + n + k] = (unsigned char)(c >> (24 - 8 * k));
   return n + 12;
}
/* w x h RGBA of `bits` a channel whose data is one run of zeros: `runs` blocks of 258 bytes, 2 bits each */
static void zeros_png(const char *name, int w, int h, int bits, size_t runs)
{
   static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
   unsigned char ihdr[13] = { (unsigned char)(w >> 24), (unsigned char)(w >> 16), (unsigned char)(w >> 8), (unsigned char)w,
      (unsigned char)(h >> 24), (unsigned char)(h >> 16), (unsigned char)(h >> 8), (unsigned char)h, (unsigned char)bits, 6, 0, 0, 0 };
   /* fixed codes: literal 0 (8 bits), then length 258 (8 bits: 11000101) with distance 1 (5 bits: 0) */
   const size_t cap = runs * 13 / 8 + 64;
   unsigned char *z = calloc(1, cap), *f = malloc(cap + 100);
   size_t bit = 16, i, n;
   int k;
#define BIT(v) do { if (v) z[bit >> 3] |= (unsigned char)(1u << (bit & 7)); bit++; } while (0)
   z[0] = 0x78; z[1] = 0x01;
   BIT(1); BIT(1); BIT(0);
   for (k = 7; k >= 0; k--) BIT(0x30 >> k & 1);
   for (i = 0; i < runs; i++)
   {
      for (k = 7; k >= 0; k--) BIT(0xC5 >> k & 1);
      bit += 5;
   }
   bit += 7;
   memcpy(f, sig, 8);
   n = 8 + chunk(f + 8, "IHDR", ihdr, 13);
   n += chunk(f + n, "IDAT", z, (bit + 7) / 8 + 4);
   n += chunk(f + n, "IEND", z, 0);
   put_bytes(name, f, n);
   free(z); free(f);
}

static void hard_cases(void)
{
   pkb_img b;
   char p[PKB_PATH], q[PKB_PATH], n[PKB_NAME], key[PKB_KEY], v[PKB_NAME], game[300];
   FILE *f;
   int rc, i;

   /* a vignette or a reflection shuts no window, however dark its edge; a thin frame with nothing outside it does */
   shade_png("vignette.png", 200);
   window_is("vignette.png", 0, 0, 0, 0, 0);
   shade_png("vignette.png", 120);
   window_is("vignette.png", 0, 0, 0, 0, 0);
   {
      unsigned char *px = calloc(960 * 544, 4);
      int x, y;
      for (y = 40; y < 504; y++)
         for (x = 130; x < 830; x++)
            if (x < 138 || x >= 822 || y < 48 || y >= 496) px[((size_t)y * 960 + x) * 4 + 3] = 255;
      assert(stbi_write_png(file_in("thin.png"), 960, 544, 4, px, 960 * 4));
      free(px);
   }
   window_is("thin.png", 138, 48, 684, 448, 1);

   /* 16 bits a channel take twice the memory: half the pixels */
   zeros_png("deep.png", 960, 544, 16, (size_t)544 * (960 * 8 + 1) / 258 + 1);
   rc = pkb_load(file_in("deep.png"), &b);
   CHECK(rc == PKB_OK, "16 bit 960x544: rc %d", rc);
   pkb_free(&b);
   zeros_png("deep.png", 1920, 1080, 16, 1000);
   rc = pkb_load(file_in("deep.png"), &b);
   CHECK(rc == PKB_TOO_BIG && !b.px, "16 bit 1920x1080: rc %d", rc);
   /* a file that unpacks to 200 MB where its size says 2 MB */
   zeros_png("bomb.png", 960, 544, 8, (size_t)200 * 1024 * 1024 / 258);
   rc = pkb_load(file_in("bomb.png"), &b);
   CHECK(rc < 0 && !b.px, "a bomb: rc %d", rc);

   /* names: longer than the list's 63, and not cut inside a letter */
   game[0] = 0;
   for (i = 0; i < 24; i++) strcat(game, "\xE3\x83\x9D\xE3\x82\xB1");   /* 144 bytes of kana */
   snprintf(p, sizeof p, "%s.png", game);
   bezel_png(p, 96, 54, 0, 0, 0, 0, 0, 0);
   CHECK(pkb_resolve(g_root, game, "gba", p, sizeof p, n, sizeof n) && strstr(p, game), "a long name: %s", p);
   CHECK(strlen(n) % 3 == 1 && !strcmp(n + strlen(n) - 4, ".png"), "cut inside a letter: %s", n);
   pkb_key(g_root, game, "gba", 0, key, sizeof key);
   pkb_set(g_root, key, "tv.png");
   CHECK(pkb_resolve(g_root, game, "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "tv.png"), "its choice: %s", n);
   for (i = 48; i < 85; i++) strcat(game, "\xE3\x83\x9D");                /* 255 bytes: the longest a card holds */
   pkb_key(g_root, game, "gba", 1, key, sizeof key);
   pkb_set(g_root, key, "tv.png");
   CHECK(pkb_get(g_root, key, v, sizeof v) && !strcmp(v, "tv.png"), "255 bytes: %s", v);
   game[252] = 0;
   pkb_key(g_root, game, "gba", 1, key, sizeof key);
   CHECK(!pkb_get(g_root, key, v, sizeof v), "one letter less is another game");

   /* the choices: the power goes between the last two steps of a write */
   snprintf(p, sizeof p, "%s", file_in("choice.ini"));
   snprintf(q, sizeof q, "%s", file_in("choice.tmp"));
   pkb_set(g_root, "console.nes", "tv.png");
   CHECK(rename(p, q) == 0, "rename");
   CHECK(pkb_get(g_root, "console.nes", v, sizeof v) && !strcmp(v, "tv.png"), "read from the finished copy");
   pkb_set(g_root, "console.md", "off");
   CHECK(pkb_get(g_root, "console.nes", v, sizeof v) && !strcmp(v, "tv.png"), "...and kept by the next change");
   /* the card does not give the list: it is not written over */
   CHECK(rename(p, q) == 0 && symlink(p, p) == 0, "a loop");
   CHECK(pkb_set(g_root, "console.md", NULL) != 0, "written over a list that could not be read");
   unlink(p);
   f = fopen(q, "rb");
   CHECK(f != NULL, "the other copy is gone");
   if (f) fclose(f);
   rename(q, p);
   CHECK(pkb_get(g_root, "console.nes", v, sizeof v) && !strcmp(v, "tv.png"), "all still there");
}

static void bezels(void)
{
   static const unsigned char png_sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
   /* a PNG header that claims 60000 x 60000 */
   unsigned char huge[] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                            0, 0, 0xEA, 0x60, 0, 0, 0xEA, 0x60, 8, 6, 0, 0, 0, 0, 0, 0, 0 };
   pkb_img b;
   char p[PKB_PATH], n[PKB_NAME], key[PKB_KEY];
   static char names[PKB_LIST_MAX][PKB_NAME];
   int rc, i;

   bezel_png("tv.png", 960, 544, 120, 16, 720, 512, 0, 0);
   window_is("tv.png", 120, 16, 720, 512, 1);
   bezel_png("round.png", 960, 544, 120, 16, 720, 512, 24, 0);
   window_is("round.png", 120, 16, 720, 512, 3);
   bezel_png("pillars.png", 960, 544, 117, 0, 726, 544, 0, 0);       /* 4:3 side art */
   window_is("pillars.png", 117, 0, 726, 544, 1);
   bezel_png("hd.png", 1920, 1080, 240, 0, 1440, 1080, 0, 10);       /* any size; faint glass counts */
   window_is("hd.png", 120, 0, 720, 544, 2);
   bezel_png("small.png", 480, 272, 100, 36, 280, 200, 0, 0);
   window_is("small.png", 200, 72, 560, 400, 2);
   bezel_png("gameboy.png", 960, 544, 280, 40, 400, 360, 0, 0);      /* a screen off the middle */
   window_is("gameboy.png", 280, 40, 400, 360, 1);
   bezel_png("film.png", 960, 544, 0, 0, 960, 544, 0, 40);           /* a full screen filter */
   window_is("film.png", 0, 0, 0, 0, 0);
   bezel_png("logo.png", 960, 544, 0, 80, 960, 464, 0, 0);           /* art on one side only */
   window_is("logo.png", 0, 0, 0, 0, 0);
   bezel_png("solid.png", 960, 544, 0, 0, 0, 0, 0, 0);
   window_is("solid.png", 0, 0, 0, 0, 0);

   /* broken and hostile files: refused, never a crash or a huge allocation */
   put_bytes("empty.png", "", 0);
   put_bytes("text.png", "not a png at all", 16);
   put_bytes("sig.png", png_sig, 8);
   put_bytes("huge.png", huge, sizeof huge);
   for (i = 0; i < 4; i++)
   {
      static const char *const bad[4] = { "empty.png", "text.png", "sig.png", "huge.png" };
      rc = pkb_load(file_in(bad[i]), &b);
      CHECK(rc < 0 && !b.px, "%s rc %d", bad[i], rc);
   }
   bezel_png("big.png", 2400, 1300, 0, 0, 0, 0, 0, 0);
   rc = pkb_load(file_in("big.png"), &b);
   CHECK(rc == PKB_TOO_BIG && !b.px && b.src_w == 2400, "too many pixels: rc %d", rc);
   CHECK(truncate(file_in("big.png"), 9 * 1024 * 1024) == 0, "truncate");
   CHECK(pkb_load(file_in("big.png"), &b) == PKB_TOO_BIG, "file over 8 MB");
   {
      /* a good file cut short, and one with its data scrambled */
      FILE *f = fopen(file_in("tv.png"), "rb");
      static unsigned char d[1 << 20];
      size_t len = fread(d, 1, sizeof d, f);
      fclose(f);
      put_bytes("cut.png", d, len / 2);
      CHECK(pkb_load(file_in("cut.png"), &b) < 0, "cut file accepted");
      for (i = 40; i < 200 && i < (int)len; i++) d[i] ^= 0x5A;
      put_bytes("bad.png", d, len);
      rc = pkb_load(file_in("bad.png"), &b);
      pkb_free(&b);
   }
   CHECK(pkb_load(file_in("missing.png"), &b) == PKB_NO_FILE, "missing");

   /* the loader thread */
   {
      static pkb_job j;
      CHECK(pkb_start(&j, file_in("hd.png")) == 0, "start");
      CHECK(pkb_start(&j, file_in("tv.png")) == -1, "busy");
      CHECK(pkb_poll(&j, 1) == 1 && j.rc == PKB_OK && j.img.ww > 0, "thread load rc %d", j.rc);
      pkb_free(&j.img);
      CHECK(pkb_poll(&j, 0) == 0, "nothing more");
   }

   /* which one is used */
   CHECK(!pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n), "nothing yet, got %s", n);
   bezel_png("gba.png", 96, 54, 0, 0, 0, 0, 0, 0);
   CHECK(pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "gba.png"), "console png: %s", n);
   pkb_set(g_root, "console.gba", "tv.png");
   CHECK(pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "tv.png"), "console choice: %s", n);
   bezel_png("Game (E).png", 96, 54, 0, 0, 0, 0, 0, 0);
   CHECK(pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "Game (E).png"), "game png: %s", n);
   pkb_key(g_root, "Game (E)", "gba", 0, key, sizeof key);
   CHECK(!strcmp(key, "game.Game (E)"), "a game with its own PNG chooses for itself: %s", key);
   pkb_key(g_root, "Other", "gba", 0, key, sizeof key);
   CHECK(!strcmp(key, "console.gba"), "%s", key);
   pkb_set(g_root, "game.Game (E)", "round.png");
   CHECK(pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "round.png"), "game choice: %s", n);
   pkb_set(g_root, "game.Game (E)", "off");
   CHECK(!pkb_resolve(g_root, "Game (E)", "gba", p, sizeof p, n, sizeof n), "off: %s", n);
   CHECK(pkb_resolve(g_root, "Other", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "tv.png"), "others keep theirs: %s", n);
   pkb_set(g_root, "console.gba", "../evil.png");
   CHECK(pkb_resolve(g_root, "Other", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "gba.png"), "a path is not a name: %s", n);
   pkb_set(g_root, "console.gba", "gone.png");
   CHECK(pkb_resolve(g_root, "Other", "gba", p, sizeof p, n, sizeof n) && !strcmp(n, "gba.png"), "a deleted file falls back: %s", n);
   CHECK(pkb_fit(g_root), "fit by default");
   pkb_set(g_root, "fit", "0");
   CHECK(!pkb_fit(g_root), "fit off");
   pkb_set(g_root, "fit", NULL);
   CHECK(pkb_fit(g_root), "fit on again");
   {
      const int cnt = pkb_list(g_root, names);
      CHECK(cnt > 10 && !strcmp(names[0], "bad.png"), "list %d %s", cnt, names[0]);
      CHECK(pkb_index("off", names, cnt) == cnt + 1 && pkb_index("", names, cnt) == 0 && pkb_index("bad.png", names, cnt) == 1, "index");
   }
}

int main(void)
{
   char cmd[400];
   snprintf(g_root, sizeof g_root, "/tmp/looks-XXXXXX");
   assert(mkdtemp(g_root));
   snprintf(cmd, sizeof cmd, "%s/overlays", g_root);
   mkdir(cmd, 0777);
   curve_maths();
   curve_coverage();
   curve_rim();
   curve_kept();
   bezels();
   hard_cases();
   snprintf(cmd, sizeof cmd, "rm -rf %s", g_root);
   if (system(cmd)) return 2;
   printf("looks_test: %d checks, %d failed\n", g_n, g_fail);
   return g_fail ? 1 : 0;
}
