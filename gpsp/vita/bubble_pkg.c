/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* bubble_pkg.c -- see bubble_pkg.h. */
#include "bubble_pkg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../playerkit/src/pk_utf8.h"

/* stb_image_write's deflate (third_party/stb/stb_impl_vita.c) */
extern unsigned char *stbi_zlib_compress(unsigned char *data, int data_len,
                                         int *out_len, int quality);

static void le16(uint8_t *o, unsigned v) { o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *o, uint32_t v)
{
   o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8);
   o[2] = (uint8_t)(v >> 16); o[3] = (uint8_t)(v >> 24);
}
static uint32_t rd32(const uint8_t *p)
{
   return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
          (uint32_t)p[3] << 24;
}
static void be32(uint8_t *o, uint32_t v)
{
   o[0] = (uint8_t)(v >> 24); o[1] = (uint8_t)(v >> 16);
   o[2] = (uint8_t)(v >> 8); o[3] = (uint8_t)v;
}

/* ---- ids ------------------------------------------------------------------ */

int bub_id_make(unsigned n, char out[BUB_ID_CAP])
{
   if (n < 1 || n > 99999)
   {
      out[0] = '\0';
      return -1;
   }
   snprintf(out, BUB_ID_CAP, BUB_PREFIX "%05u", n);
   return 0;
}

unsigned bub_id_num(const char *id)
{
   unsigned n = 0;
   int i;
   if (!id || strlen(id) != BUB_ID_LEN || memcmp(id, BUB_PREFIX, 4) != 0)
      return 0;
   for (i = 4; i < BUB_ID_LEN; i++)
   {
      if (id[i] < '0' || id[i] > '9')
         return 0;
      n = n * 10 + (unsigned)(id[i] - '0');
   }
   return n;
}

/* ---- names ---------------------------------------------------------------- */

void bub_title(const char *name, char *out, size_t cap)
{
   size_t n = 0;
   int space = 1;               /* no space at the start, no two in a row */
   while (name && *name)
   {
      int len;
      uint32_t c = pk_u8_next(name, &len);
      if (c >= PK_U8_RAW || c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0) ||
          c == ' ')
      {
         if (!space && n + 1 < cap)
            out[n++] = ' ';
         space = 1;
      }
      else
      {
         if (n + (size_t)len >= cap)
            break;
         memcpy(out + n, name, (size_t)len);
         n += (size_t)len;
         space = 0;
      }
      name += len;
   }
   while (n && out[n - 1] == ' ')
      n--;
   out[n] = '\0';
   if (!n)
      snprintf(out, cap, "VitAdhoc");
}

/* ---- param.sfo ------------------------------------------------------------ */

/* The keys in the order the file has them (sorted), as vita-mksfoex's own
 * defaults: str with a size of its own (0 = the text's, rounded up to 4) or
 * a number. */
static const struct { const char *key, *str; uint32_t val; } k_sfo[] = {
   { "APP_VER",           "01.00",  0 },
   { "ATTRIBUTE",         NULL,     0x8000 },
   { "ATTRIBUTE2",        NULL,     0 },          /* the standard memory budget */
   { "ATTRIBUTE_MINOR",   NULL,     0x10 },
   { "CATEGORY",          "gd",     0 },
   { "CONTENT_ID",        "",       48 },
   { "GC_RO_SIZE",        NULL,     0 },
   { "GC_RW_SIZE",        NULL,     0 },
   { "PARENTAL_LEVEL",    NULL,     0 },
   { "PSP2_DISP_VER",     "00.000", 0 },
   { "PSP2_SYSTEM_VER",   NULL,     0 },
   { "REGION_DENY",       NULL,     0 },
   { "SAVEDATA_MAX_SIZE", NULL,     1048576 },
   { "STITLE",            "",       BUB_STITLE_CAP },
   { "TITLE",             "",       BUB_TITLE_CAP },
   { "TITLE_ID",          "",       0 },
   { "VERSION",           "01.00",  0 },
};
#define SFO_N ((int)(sizeof(k_sfo) / sizeof(k_sfo[0])))

size_t bub_sfo(const char *id, const char *title, uint8_t *out, size_t cap)
{
   char cid[48], stitle[BUB_STITLE_CAP], full[BUB_TITLE_CAP];
   size_t keys = 20 + (size_t)SFO_N * 16, k = 0, d = 0, klen = 0, vals;
   int i;

   if (!bub_id_num(id))
      return 0;
   bub_title(title, full, sizeof(full));
   bub_title(title, stitle, sizeof(stitle));
   snprintf(cid, sizeof(cid), "HB0001-%s_00-0000000000000000", id);
   for (i = 0; i < SFO_N; i++)
      klen += strlen(k_sfo[i].key) + 1;
   vals = keys + ((klen + 3) & ~(size_t)3);
   if (cap < vals)
      return 0;
   memset(out, 0, cap);
   memcpy(out, "\0PSF", 4);
   le32(out + 4, 0x101);
   le32(out + 8, (uint32_t)keys);
   le32(out + 12, (uint32_t)vals);
   le32(out + 16, (uint32_t)SFO_N);
   for (i = 0; i < SFO_N; i++)
   {
      uint8_t *e = out + 20 + i * 16;
      const char *s = !strcmp(k_sfo[i].key, "CONTENT_ID") ? cid
                      : !strcmp(k_sfo[i].key, "STITLE")   ? stitle
                      : !strcmp(k_sfo[i].key, "TITLE")    ? full
                      : !strcmp(k_sfo[i].key, "TITLE_ID") ? id : k_sfo[i].str;
      size_t len = s ? strlen(s) + 1 : 4;
      size_t total = !s ? 4 : k_sfo[i].val ? k_sfo[i].val
                                           : (len + 3) & ~(size_t)3;
      if (vals + d + total > cap)
         return 0;
      le16(e, (unsigned)k);
      e[2] = 4;
      e[3] = s ? 2 : 4;
      le32(e + 4, (uint32_t)len);
      le32(e + 8, (uint32_t)total);
      le32(e + 12, (uint32_t)d);
      strcpy((char *)out + keys + k, k_sfo[i].key);
      if (s)
         memcpy(out + vals + d, s, len);
      else
         le32(out + vals + d, k_sfo[i].val);
      k += strlen(k_sfo[i].key) + 1;
      d += total;
   }
   return vals + d;
}

int bub_sfo_get(const uint8_t *s, size_t len, const char *key, char *out,
                size_t cap)
{
   uint32_t keys, vals, n, i;
   if (cap)
      out[0] = '\0';
   if (!s || len < 20 || memcmp(s, "\0PSF", 4) != 0)
      return -1;
   keys = rd32(s + 8);
   vals = rd32(s + 12);
   n = rd32(s + 16);
   if (n > 256 || 20 + (size_t)n * 16 > len || keys >= len || vals > len)
      return -1;
   for (i = 0; i < n; i++)
   {
      const uint8_t *e = s + 20 + i * 16;
      size_t ko = keys + (size_t)(e[0] | e[1] << 8);
      size_t vl = rd32(e + 4), vo = rd32(e + 12), m;
      if (ko >= len || !memchr(s + ko, 0, len - ko) ||
          strcmp((const char *)s + ko, key) != 0)
         continue;
      if (e[3] != 2 || vo > len - vals || vl > len - vals - vo || !cap)
         return -1;
      m = strnlen((const char *)s + vals + vo, vl);
      if (m >= cap)
         return -1;
      memcpy(out, s + vals + vo, m);
      out[m] = '\0';
      return 0;
   }
   return -1;
}

/* ---- pictures ------------------------------------------------------------- */

typedef struct { uint8_t c[3]; uint8_t pad; uint32_t n; } q_ent;   /* a colour and how often */
typedef struct { int a, b, axis; double gain; } q_box;
static int g_q_axis;

static int q_cmp(const void *x, const void *y)
{
   return (int)((const q_ent *)x)->c[g_q_axis] -
          (int)((const q_ent *)y)->c[g_q_axis];
}

/* The axis a box varies along the most, and by how much. */
static void q_measure(const q_ent *e, q_box *b)
{
   double s[3] = { 0 }, q[3] = { 0 }, n = 0;
   int i, k;
   for (i = b->a; i < b->b; i++)
   {
      n += e[i].n;
      for (k = 0; k < 3; k++)
      {
         s[k] += (double)e[i].c[k] * e[i].n;
         q[k] += (double)e[i].c[k] * e[i].c[k] * e[i].n;
      }
   }
   b->gain = 0;
   b->axis = 0;
   for (k = 0; k < 3 && n > 0; k++)
   {
      double v = q[k] - s[k] * s[k] / n;
      if (v > b->gain)
      {
         b->gain = v;
         b->axis = k;
      }
   }
   if (b->b - b->a < 2)
      b->gain = 0;
}

static int q_nearest(const uint8_t *pal, int n, int r, int g, int b)
{
   int i, best = 0;
   long bd = 0x7FFFFFFF;
   for (i = 0; i < n; i++)
   {
      long dr = r - pal[i * 3], dg = g - pal[i * 3 + 1], db = b - pal[i * 3 + 2];
      long d = 3 * dr * dr + 6 * dg * dg + db * db;
      if (d < bd)
      {
         bd = d;
         best = i;
      }
   }
   return best;
}

static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

int bub_quant(const uint8_t *rgb, int w, int h, int dither, uint8_t *idx,
              uint8_t pal[768])
{
   const size_t px = (size_t)w * (size_t)h;
   uint32_t (*sum)[4] = (uint32_t (*)[4])calloc(32768, sizeof(*sum));
   q_ent *ent = (q_ent *)malloc(32768 * sizeof(*ent));
   int16_t *near_ = (int16_t *)malloc(32768 * sizeof(*near_));
   int16_t *err = (int16_t *)calloc((size_t)(w + 2) * 6, sizeof(*err));
   q_box box[256];
   int n = 0, nb = 1, i, x, y, k;
   size_t p;

   memset(pal, 0, 768);
   if (!sum || !ent || !near_ || !err || w < 1 || h < 1)
   {
      nb = 0;
      goto done;
   }
   for (p = 0; p < px; p++)
   {
      const uint8_t *c = rgb + p * 3;
      uint32_t *s = sum[(c[0] >> 3) << 10 | (c[1] >> 3) << 5 | c[2] >> 3];
      s[0] += c[0]; s[1] += c[1]; s[2] += c[2]; s[3]++;
   }
   for (i = 0; i < 32768; i++)
      if (sum[i][3])
      {
         for (k = 0; k < 3; k++)
            ent[n].c[k] = (uint8_t)((sum[i][k] + sum[i][3] / 2) / sum[i][3]);
         ent[n].pad = 0;
         ent[n++].n = sum[i][3];
      }
   box[0].a = 0;
   box[0].b = n;
   q_measure(ent, &box[0]);
   while (nb < 256)
   {
      int bi = 0, at;
      double half = 0, run = 0;
      q_box *b;
      for (i = 1; i < nb; i++)
         if (box[i].gain > box[bi].gain)
            bi = i;
      b = &box[bi];
      if (b->gain <= 0)
         break;
      g_q_axis = b->axis;
      qsort(ent + b->a, (size_t)(b->b - b->a), sizeof(*ent), q_cmp);
      /* cut at the mean: a small bright spot keeps colours of its own */
      for (i = b->a; i < b->b; i++)
      {
         half += (double)ent[i].c[b->axis] * ent[i].n;
         run += ent[i].n;
      }
      half /= run;
      for (at = b->a + 1; at < b->b - 1 && ent[at].c[b->axis] <= half; at++)
         ;
      box[nb].a = at;
      box[nb].b = b->b;
      b->b = at;
      q_measure(ent, b);
      q_measure(ent, &box[nb]);
      nb++;
   }
   for (i = 0; i < nb; i++)
   {
      double s[3] = { 0 }, c = 0;
      int j;
      for (j = box[i].a; j < box[i].b; j++)
      {
         c += ent[j].n;
         for (k = 0; k < 3; k++)
            s[k] += (double)ent[j].c[k] * ent[j].n;
      }
      for (k = 0; k < 3; k++)
         pal[i * 3 + k] = (uint8_t)(c > 0 ? s[k] / c + 0.5 : 0);
   }

   for (i = 0; i < 32768; i++)
      near_[i] = -1;
   for (y = 0; y < h; y++)
   {
      /* Floyd-Steinberg, a line left to right, the next right to left */
      int16_t *cur = err + (y & 1) * (w + 2) * 3 + 3;
      int16_t *nxt = err + (~y & 1) * (w + 2) * 3 + 3;
      const int dir = y & 1 ? -1 : 1;
      memset(nxt - 3, 0, (size_t)(w + 2) * 3 * sizeof(*nxt));
      for (x = y & 1 ? w - 1 : 0; x >= 0 && x < w; x += dir)
      {
         const uint8_t *c = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
         int v[3], key, q;
         for (k = 0; k < 3; k++)
            v[k] = clamp8(c[k] + (dither ? (cur[x * 3 + k] + 8) >> 4 : 0));
         key = (v[0] >> 3) << 10 | (v[1] >> 3) << 5 | v[2] >> 3;
         if (near_[key] < 0)
            near_[key] = (int16_t)q_nearest(pal, nb, v[0], v[1], v[2]);
         q = near_[key];
         idx[(size_t)y * (size_t)w + (size_t)x] = (uint8_t)q;
         for (k = 0; dither && k < 3; k++)
         {
            int e = v[k] - pal[q * 3 + k];
            cur[(x + dir) * 3 + k] = (int16_t)(cur[(x + dir) * 3 + k] + e * 7);
            nxt[(x - dir) * 3 + k] = (int16_t)(nxt[(x - dir) * 3 + k] + e * 3);
            nxt[x * 3 + k] = (int16_t)(nxt[x * 3 + k] + e * 5);
            nxt[(x + dir) * 3 + k] = (int16_t)(nxt[(x + dir) * 3 + k] + e);
         }
      }
   }
done:
   free(sum);
   free(ent);
   free(near_);
   free(err);
   return nb;
}

static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n)
{
   int k;
   c = ~c;
   while (n--)
   {
      c ^= *p++;
      for (k = 0; k < 8; k++)
         c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
   }
   return ~c;
}

static size_t png_chunk(uint8_t *o, const char *type, const uint8_t *d,
                        size_t n)
{
   be32(o, (uint32_t)n);
   memcpy(o + 4, type, 4);
   if (n)
      memcpy(o + 8, d, n);
   be32(o + 8 + n, png_crc(0, o + 4, n + 4));
   return n + 12;
}

uint8_t *bub_png8(const uint8_t *idx, int w, int h, const uint8_t *pal,
                  int colours, size_t *len)
{
   static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
   uint8_t head[13], *raw, *out = NULL, *z;
   int zl = 0, y;
   size_t n;

   *len = 0;
   if (colours < 1 || colours > 256 || w < 1 || h < 1)
      return NULL;
   raw = (uint8_t *)malloc((size_t)(w + 1) * (size_t)h);
   if (!raw)
      return NULL;
   for (y = 0; y < h; y++)      /* filter 0: a palette's numbers are not levels */
   {
      raw[(size_t)y * (size_t)(w + 1)] = 0;
      memcpy(raw + (size_t)y * (size_t)(w + 1) + 1, idx + (size_t)y * (size_t)w,
             (size_t)w);
   }
   z = stbi_zlib_compress(raw, (w + 1) * h, &zl, 8);
   free(raw);
   if (!z)
      return NULL;
   out = (uint8_t *)malloc(8 + 25 + (size_t)colours * 3 + 12 + (size_t)zl + 12 + 12);
   if (out)
   {
      be32(head, (uint32_t)w);
      be32(head + 4, (uint32_t)h);
      head[8] = 8;              /* bits */
      head[9] = 3;              /* palette */
      head[10] = head[11] = head[12] = 0;
      memcpy(out, sig, 8);
      n = 8;
      n += png_chunk(out + n, "IHDR", head, 13);
      n += png_chunk(out + n, "PLTE", pal, (size_t)colours * 3);
      n += png_chunk(out + n, "IDAT", z, (size_t)zl);
      n += png_chunk(out + n, "IEND", NULL, 0);
      *len = n;
   }
   free(z);
   return out;
}

uint8_t *bub_png_from_rgb(const uint8_t *rgb, int w, int h, int dither,
                          size_t *len)
{
   uint8_t pal[768], *idx = (uint8_t *)malloc((size_t)w * (size_t)h), *png = NULL;
   int n;
   *len = 0;
   if (idx && (n = bub_quant(rgb, w, h, dither, idx, pal)) > 0)
      png = bub_png8(idx, w, h, pal, n, len);
   free(idx);
   return png;
}

int bub_png_ok(const uint8_t *p, size_t len, int w, int h)
{
   uint8_t want[21] = { 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 0, 0, 0, 0, 0,
                        8, 3, 0, 0, 0 };
   be32(want + 8, (uint32_t)w);
   be32(want + 12, (uint32_t)h);
   return p && len > 57 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8) &&
          !memcmp(p + 8, want, sizeof(want));
}

size_t bub_a2_size(int w, int h)
{
   return BUB_A2_HEAD + (size_t)((w + 3) / 4) * (size_t)h;
}

void bub_a2_pack(const uint8_t *a8, int w, int h, uint8_t *out)
{
   int x, y;
   memset(out, 0, bub_a2_size(w, h));
   memcpy(out, "A2M1", 4);
   le16(out + 4, (unsigned)w);
   le16(out + 6, (unsigned)h);
   out += BUB_A2_HEAD;
   for (y = 0; y < h; y++, out += (w + 3) / 4, a8 += w)
      for (x = 0; x < w; x++)
         out[x >> 2] |= (uint8_t)(((a8[x] + 42) / 85) << ((x & 3) * 2));
}

const char *bub_template_xml(void)
{
   return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
          "<livearea style=\"a1\" format-ver=\"01.00\" content-rev=\"1\">\n"
          "\t<livearea-background>\n"
          "\t\t<image>bg.png</image>\n"
          "\t</livearea-background>\n"
          "\n"
          "\t<gate>\n"
          "\t\t<startup-image>startup.png</startup-image>\n"
          "\t</gate>\n"
          "</livearea>\n";
}

/* ---- the marker ----------------------------------------------------------- */

size_t bub_marker(const bub_row *r, char *out, size_t cap)
{
   int n = snprintf(out, cap, BUB_MARKER_ID " 1\nid=%s\ntitle=%s\npath=%s\n",
                    r->id, r->title, r->path);
   if (n < 0 || (size_t)n >= cap || strpbrk(r->path, "\r\n") ||
       strpbrk(r->title, "\r\n"))
      return 0;
   return (size_t)n;
}

void bub_line_value(const char *text, const char *key, char *out, size_t cap)
{
   const size_t kl = strlen(key);
   out[0] = '\0';
   while (text && *text)
   {
      size_t l = strcspn(text, "\r\n");
      if (l > kl && !strncmp(text, key, kl) && text[kl] == '=')
      {
         if (l - kl - 1 < cap)
         {
            memcpy(out, text + kl + 1, l - kl - 1);
            out[l - kl - 1] = '\0';
         }
         return;
      }
      text += l;
      text += strspn(text, "\r\n");
   }
}

int bub_marker_read(const char *text, bub_row *r)
{
   memset(r, 0, sizeof(*r));
   if (!text || strncmp(text, BUB_MARKER_ID " ", sizeof(BUB_MARKER_ID)) != 0)
      return -1;
   bub_line_value(text, "id", r->id, sizeof(r->id));
   bub_line_value(text, "title", r->title, sizeof(r->title));
   bub_line_value(text, "path", r->path, sizeof(r->path));
   r->state = 'k';
   return bub_id_num(r->id) && r->path[0] ? 0 : -1;
}

/* ---- the dry run ----------------------------------------------------------- */

int bub_check_read(const char *root, bub_check *c)
{
   char p[BUB_PATH_CAP], v[24], *text;
   size_t len;
   int there;
   memset(c, 0, sizeof(*c));
   if (snprintf(p, sizeof(p), "%s/" BUB_CHECK_FILE, root) >= (int)sizeof(p) ||
       (there = bub_there(p)) < 0)
      return -1;
   if (!there)
      return 1;
   if (!(text = (char *)bub_file_get(p, 4096, &len)))
      return -1;
   bub_line_value(text, "app", c->app, sizeof(c->app));
   bub_line_value(text, "state", c->state, sizeof(c->state));
   bub_line_value(text, "tries", v, sizeof(v));
   c->tries = atoi(v);
   bub_line_value(text, "code", v, sizeof(v));
   c->code = (unsigned)strtoul(v, NULL, 16);
   free(text);
   return 0;
}

int bub_check_write(const char *root, const bub_check *c)
{
   char p[BUB_PATH_CAP], text[160];
   int n = snprintf(text, sizeof(text), "app=%s\nstate=%s\ntries=%d\ncode=0x%08x\n",
                    c->app, c->state, c->tries, c->code);
   if (snprintf(p, sizeof(p), "%s/" BUB_CHECK_FILE, root) >= (int)sizeof(p))
      return -1;
   return bub_file_put(p, text, (size_t)n);
}

/* ---- files ---------------------------------------------------------------- */

int bub_there(const char *path)
{
   struct stat st;
   if (stat(path, &st) == 0)
      return 1;
   return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
}

int bub_file_put(const char *path, const void *data, size_t len)
{
   char tmp[BUB_PATH_CAP + 8], old[BUB_PATH_CAP + 8];
   struct stat st;
   uint8_t *back;
   size_t got = 0;
   FILE *f;
   int ok, had;
   if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp) ||
       snprintf(old, sizeof(old), "%s.old", path) >= (int)sizeof(old) ||
       !(f = fopen(tmp, "wb")))
      return -1;
   ok = fwrite(data, 1, len, f) == len;
   ok &= fclose(f) == 0;
   back = ok ? bub_file_get(tmp, len + 1, &got) : NULL;
   ok = back && got == len && !memcmp(back, data, len);
   free(back);
   if (!ok)
   {
      remove(tmp);
      return -1;
   }
   /* the card refuses a rename over a file: the old one steps aside */
   had = stat(path, &st) == 0;
   if (had)
   {
      remove(old);
      if (rename(path, old) != 0)
      {
         remove(tmp);
         return -1;
      }
   }
   if (rename(tmp, path) != 0)
   {
      if (had)
         rename(old, path);
      remove(tmp);
      return -1;
   }
   if (had)
      remove(old);
   return 0;
}

uint8_t *bub_file_get(const char *path, size_t max, size_t *len)
{
   FILE *f = fopen(path, "rb");
   uint8_t *b = NULL;
   struct stat st;
   *len = 0;
   if (!f)
      return NULL;
   if (stat(path, &st) == 0 && st.st_size >= 0 && (size_t)st.st_size <= max &&
       (b = (uint8_t *)malloc((size_t)st.st_size + 1)) != NULL)
   {
      *len = fread(b, 1, (size_t)st.st_size, f);
      if (*len != (size_t)st.st_size)
      {
         free(b);
         b = NULL;
         *len = 0;
      }
      else
         b[*len] = 0;
   }
   fclose(f);
   return b;
}

/* everything a package of ours can hold, then its folders from the inside out */
static const char *const k_pkg_files[] = {
   "eboot.bin", BUB_MARKER, "message.a2", "sce_sys/param.sfo",
   "sce_sys/icon0.png", "sce_sys/livearea/contents/bg.png",
   "sce_sys/livearea/contents/startup.png",
   "sce_sys/livearea/contents/template.xml", "sce_sys/package/head.bin" };
static const char *const k_pkg_dirs[] = {
   "", "/sce_sys", "/sce_sys/livearea", "/sce_sys/livearea/contents",
   "/sce_sys/package" };
#define N_OF(a) ((int)(sizeof(a) / sizeof((a)[0])))

void bub_stage_clean(const char *pkg)
{
   char p[BUB_PATH_CAP + 64];
   int i;
   for (i = 0; i < N_OF(k_pkg_files); i++)
   {
      snprintf(p, sizeof(p), "%s/%s", pkg, k_pkg_files[i]);
      remove(p);
      snprintf(p, sizeof(p), "%s/%s.tmp", pkg, k_pkg_files[i]);
      remove(p);
   }
   for (i = N_OF(k_pkg_dirs) - 1; i >= 0; i--)
   {
      snprintf(p, sizeof(p), "%s%s", pkg, k_pkg_dirs[i]);
      rmdir(p);                 /* only an empty one goes */
   }
}

int bub_stage_dirs(const char *pkg)
{
   char p[BUB_PATH_CAP + 64];
   struct stat st;
   int i;
   for (i = 0; i < N_OF(k_pkg_dirs) - 1; i++)      /* package/ is bubble.bin's */
   {
      snprintf(p, sizeof(p), "%s%s", pkg, k_pkg_dirs[i]);
      mkdir(p, 0777);
      if (stat(p, &st) != 0 || !S_ISDIR(st.st_mode))
         return -1;
   }
   return 0;
}

/* ---- the list ------------------------------------------------------------- */

int bub_table_load(bub_table *t, const char *file)
{
   char alt[BUB_PATH_CAP + 8];
   struct stat st;
   uint8_t *text;
   char *p;
   size_t len;
   int i;

   if (!t->row && !(t->row = (bub_row *)calloc(BUB_MAX, sizeof(*t->row))))
      return -1;
   t->n = 0;
   t->next = 1;
   /* a write cut short between its two renames left the old one aside */
   snprintf(alt, sizeof(alt), "%s.old", file);
   for (i = 0, text = NULL; i < 2 && !text; i++)
   {
      const char *f = i ? alt : file;
      text = bub_file_get(f, 1u << 20, &len);
      if (!text && bub_there(f) != 0 && !(stat(f, &st) == 0 && st.st_size > 1 << 20))
         return -1;                    /* it is there: not an empty list */
   }
   if (!text)
      return 0;
   for (p = strtok((char *)text, "\r\n"); p; p = strtok(NULL, "\r\n"))
   {
      bub_row r;
      char *state, *path, *title;
      if (!strncmp(p, "next=", 5))
      {
         unsigned v = (unsigned)strtoul(p + 5, NULL, 10);
         if (v > t->next && v <= 99999)
            t->next = v;
         continue;
      }
      /* id TAB state TAB path TAB name */
      if (!(state = strchr(p, '\t')) || !(path = strchr(state + 1, '\t')) ||
          !(title = strchr(path + 1, '\t')))
         continue;
      *state++ = *path++ = *title++ = '\0';
      if (!bub_id_num(p) || !path[0] || strlen(path) >= sizeof(r.path))
         continue;
      memset(&r, 0, sizeof(r));
      snprintf(r.id, sizeof(r.id), "%s", p);
      r.state = state[0] == 'n' ? 'n' : 'k';
      snprintf(r.path, sizeof(r.path), "%s", path);
      bub_title(title, r.title, sizeof(r.title));
      (void)bub_table_put(t, &r);
   }
   free(text);
   return 0;
}

int bub_table_save(const bub_table *t, const char *file)
{
   size_t cap = 256 + (size_t)t->n * (BUB_PATH_CAP + BUB_TITLE_CAP + 32), n;
   char *text = (char *)malloc(cap);
   int i, rc;
   if (!text)
      return -1;
   n = (size_t)snprintf(text, cap, "# The games VitAdhoc put on the home "
                        "screen (kept by VitAdhoc).\nnext=%u\n", t->next);
   for (i = 0; i < t->n; i++)
      n += (size_t)snprintf(text + n, cap - n, "%s\t%s\t%s\t%s\n",
                            t->row[i].id, t->row[i].state == 'n' ? "new" : "ok",
                            t->row[i].path, t->row[i].title);
   rc = bub_file_put(file, text, n);
   free(text);
   return rc;
}

void bub_table_free(bub_table *t)
{
   free(t->row);
   memset(t, 0, sizeof(*t));
}

int bub_table_find(const bub_table *t, const char *id)
{
   int i;
   for (i = 0; i < t->n; i++)
      if (!strcmp(t->row[i].id, id))
         return i;
   return -1;
}

int bub_table_find_path(const bub_table *t, const char *path)
{
   int i;
   for (i = 0; i < t->n; i++)
      if (!strcasecmp(t->row[i].path, path))    /* the card ignores case */
         return i;
   return -1;
}

int bub_table_put(bub_table *t, const bub_row *r)
{
   const unsigned num = bub_id_num(r->id);
   int i = bub_table_find(t, r->id);
   if (!num || !t->row || strpbrk(r->path, "\t\r\n") || strpbrk(r->title, "\t\r\n"))
      return -1;
   if (i < 0)
   {
      if (t->n >= BUB_MAX)
         return -1;
      i = t->n++;
   }
   t->row[i] = *r;
   if (num >= t->next)
      t->next = num + 1;
   return i;
}

void bub_table_drop(bub_table *t, int i)
{
   if (i < 0 || i >= t->n)
      return;
   memmove(&t->row[i], &t->row[i + 1], (size_t)(t->n - i - 1) * sizeof(*t->row));
   t->n--;
}
