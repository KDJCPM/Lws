/* Embedded fonts, glyph cache, UTF-8 text layout/drawing, and PNG output.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The four vendored fonts are embedded with .incbin; the paths are relative
 * to the repository root because the build runs from there.  Text sizes follow
 * SVG `font-size` semantics: the size is the em size, so stb_truetype's
 * ScaleForMappingEmToPixels() is used (not ScaleForPixelHeight, which would
 * shrink glyphs by ~30% compared to the SVG).  That makes the 56 px bold
 * monospace clock in a.svg 269.7 px wide, exactly as laid out by the SVG.
 *
 * Per-glyph fallback:
 *   TITLE      Noto Sans SC          -> DejaVu Sans Bold
 *   SANS_BOLD  DejaVu Sans Bold      -> Noto Sans SC (synthetic bold)
 *   MONO_BOLD  DejaVu Sans Mono Bold -> Noto Sans SC (synthetic bold)
 *   MONO       DejaVu Sans Mono      -> Noto Sans SC
 * Synthetic bold draws the Noto glyph twice, one pixel (scaled) apart, and
 * adds that emboldening to the advance so measurement and drawing agree.
 * No kerning is applied (SVG anchors are computed from the advance sum).
 * Missing glyphs in every face are skipped rather than drawn as tofu.
 *
 * Glyph coverage is blended with premultiplied src-over into the canvas, whose
 * pixels are RGBA in memory order (little-endian 0xAABBGGRR).  PNG output uses
 * stb_image_write with 4 channels; the raw bytes are already R,G,B,A.
 */
#include "render.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* stb is vendored third-party code; keep its warnings out of our -Wall -Wextra
 * build without weakening warnings for this file. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-const-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb/stb_truetype.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb/stb_image_write.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* ------------------------------------------------------------------ fonts */

#define LWS_EMBED_FONT(sym, path)                                              \
  __asm__(".section .rodata\n"                                                 \
          ".balign 16\n"                                                       \
          "lws_font_" #sym "_start:\n"                                        \
          ".incbin \"" path "\"\n"                                            \
          "lws_font_" #sym "_end:\n"                                          \
          ".previous\n");                                                      \
  extern const unsigned char lws_font_##sym##_start[];                         \
  extern const unsigned char lws_font_##sym##_end[]

LWS_EMBED_FONT(noto, "third_party/fonts/NotoSansSC-Regular.otf");
LWS_EMBED_FONT(sans_bold, "third_party/fonts/DejaVuSans-Bold.ttf");
LWS_EMBED_FONT(mono_bold, "third_party/fonts/DejaVuSansMono-Bold.ttf");
LWS_EMBED_FONT(mono, "third_party/fonts/DejaVuSansMono.ttf");

enum {
  FACE_TITLE = 0, /* Noto Sans SC */
  FACE_SANS_BOLD, /* DejaVu Sans Bold */
  FACE_MONO_BOLD, /* DejaVu Sans Mono Bold */
  FACE_MONO,      /* DejaVu Sans Mono */
  FACE_COUNT
};

struct font_face {
  stbtt_fontinfo info;
  bool ready;
};

static struct font_face g_faces[FACE_COUNT];
static bool g_fonts_initialized;

static const unsigned char *face_blob(int face) {
  switch (face) {
  case FACE_TITLE:
    return lws_font_noto_start;
  case FACE_SANS_BOLD:
    return lws_font_sans_bold_start;
  case FACE_MONO_BOLD:
    return lws_font_mono_bold_start;
  case FACE_MONO:
    return lws_font_mono_start;
  default:
    return NULL;
  }
}

static void fonts_init(void) {
  if (g_fonts_initialized)
    return;
  g_fonts_initialized = true;
  for (int i = 0; i < FACE_COUNT; i++) {
    const unsigned char *blob = face_blob(i);
    if (!blob)
      continue;
    int offset = stbtt_GetFontOffsetForIndex(blob, 0);
    if (offset < 0)
      offset = 0;
    g_faces[i].ready = stbtt_InitFont(&g_faces[i].info, blob, offset) != 0;
  }
}

/* ---------------------------------------------------------- glyph mapping */

struct glyph_choice {
  int face;             /* FACE_*, or -1 when no face has the glyph */
  bool synthetic_bold;  /* bold requested but the chosen face is regular */
};

static bool face_has_cp(int face, uint32_t cp) {
  if (face < 0 || face >= FACE_COUNT || !g_faces[face].ready)
    return false;
  return stbtt_FindGlyphIndex(&g_faces[face].info, (int)cp) != 0;
}

static bool font_is_bold(enum lws_font font) {
  return font == LWS_FONT_SANS_BOLD || font == LWS_FONT_MONO_BOLD;
}

static int primary_face(enum lws_font font) {
  switch (font) {
  case LWS_FONT_TITLE:
    return FACE_TITLE;
  case LWS_FONT_SANS_BOLD:
    return FACE_SANS_BOLD;
  case LWS_FONT_MONO_BOLD:
    return FACE_MONO_BOLD;
  case LWS_FONT_MONO:
    return FACE_MONO;
  }
  return FACE_TITLE;
}

static int fallback_face(enum lws_font font) {
  switch (font) {
  case LWS_FONT_TITLE:
    return FACE_SANS_BOLD;
  case LWS_FONT_SANS_BOLD:
  case LWS_FONT_MONO_BOLD:
  case LWS_FONT_MONO:
    return FACE_TITLE;
  }
  return FACE_TITLE;
}

static struct glyph_choice choose_face(enum lws_font font, uint32_t cp) {
  struct glyph_choice out;
  out.face = -1;
  out.synthetic_bold = false;
  fonts_init();
  int chosen = -1;
  const int primary = primary_face(font);
  if (face_has_cp(primary, cp)) {
    chosen = primary;
  } else {
    const int fallback = fallback_face(font);
    if (face_has_cp(fallback, cp))
      chosen = fallback;
  }
  if (chosen < 0) {
    /* Last resort: any face that knows the codepoint (e.g. a symbol that only
     * DejaVu Sans Mono ships). */
    for (int i = 0; i < FACE_COUNT; i++) {
      if (face_has_cp(i, cp)) {
        chosen = i;
        break;
      }
    }
  }
  if (chosen < 0)
    return out;
  out.face = chosen;
  out.synthetic_bold =
      font_is_bold(font) && chosen != FACE_SANS_BOLD && chosen != FACE_MONO_BOLD;
  return out;
}

/* Extra pixels of synthetic bold: about 1/22 em, at least one pixel. */
static int synthetic_bold_px(int px) {
  int e = (int)floor((double)px * 0.045 + 0.5);
  return e < 1 ? 1 : e;
}

/* -------------------------------------------------------------- glyph cache */

#define GLYPH_CACHE_BUCKETS 1024u

struct glyph {
  int face;
  int px;
  uint32_t cp;
  int w, h;
  int xoff, yoff; /* bitmap top-left relative to (pen, baseline) */
  double advance; /* unscaled-by-synthetic-bold advance in pixels */
  unsigned char *bitmap; /* w*h alpha coverage, or NULL for empty glyphs */
  struct glyph *next;
};

static struct glyph *g_glyphs[GLYPH_CACHE_BUCKETS];

static uint32_t glyph_hash(int face, int px, uint32_t cp) {
  uint32_t h = cp * 2654435761u;
  h ^= (uint32_t)face * 97u;
  h ^= (uint32_t)px * 31u;
  h ^= h >> 15;
  return h % GLYPH_CACHE_BUCKETS;
}

static struct glyph *glyph_get(int face, int px, uint32_t cp) {
  if (face < 0 || face >= FACE_COUNT || !g_faces[face].ready)
    return NULL;
  const uint32_t hash = glyph_hash(face, px, cp);
  for (struct glyph *g = g_glyphs[hash]; g; g = g->next) {
    if (g->face == face && g->px == px && g->cp == cp)
      return g;
  }

  struct glyph *g = calloc(1, sizeof(*g));
  if (!g)
    return NULL;
  g->face = face;
  g->px = px;
  g->cp = cp;

  const stbtt_fontinfo *info = &g_faces[face].info;
  const float scale = stbtt_ScaleForMappingEmToPixels(info, (float)px);
  int advance = 0, lsb = 0;
  stbtt_GetCodepointHMetrics(info, (int)cp, &advance, &lsb);
  (void)lsb;
  g->advance = (double)advance * (double)scale;

  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  stbtt_GetCodepointBitmapBox(info, (int)cp, scale, scale, &x0, &y0, &x1, &y1);
  g->xoff = x0;
  g->yoff = y0;
  g->w = x1 - x0;
  g->h = y1 - y0;
  if (g->w > 0 && g->h > 0) {
    const size_t bytes = (size_t)g->w * (size_t)g->h;
    g->bitmap = malloc(bytes);
    if (g->bitmap) {
      stbtt_MakeCodepointBitmap(info, g->bitmap, g->w, g->h, g->w, scale, scale,
                                (int)cp);
    } else {
      g->w = 0;
      g->h = 0;
    }
  } else {
    g->w = 0;
    g->h = 0;
  }

  g->next = g_glyphs[hash];
  g_glyphs[hash] = g;
  return g;
}

/* -------------------------------------------------------------- UTF-8 input */

/* Decode one codepoint, replacing malformed sequences with U+FFFD. */
static uint32_t decode_utf8(const unsigned char **cursor) {
  const unsigned char *s = *cursor;
  uint32_t c = *s++;
  if (c < 0x80u) {
    *cursor = s;
    return c;
  }
  int extra;
  uint32_t cp;
  if ((c & 0xE0u) == 0xC0u) {
    extra = 1;
    cp = c & 0x1Fu;
  } else if ((c & 0xF0u) == 0xE0u) {
    extra = 2;
    cp = c & 0x0Fu;
  } else if ((c & 0xF8u) == 0xF0u) {
    extra = 3;
    cp = c & 0x07u;
  } else {
    *cursor = s;
    return 0xFFFDu;
  }
  for (int i = 0; i < extra; i++) {
    if ((s[i] & 0xC0u) != 0x80u) {
      *cursor = s;
      return 0xFFFDu;
    }
    cp = (cp << 6) | (s[i] & 0x3Fu);
  }
  *cursor = s + extra;
  if ((extra == 1 && cp < 0x80u) || (extra == 2 && cp < 0x800u) ||
      (extra == 3 && cp < 0x10000u) || cp > 0x10FFFFu ||
      (cp >= 0xD800u && cp <= 0xDFFFu))
    return 0xFFFDu;
  return cp;
}

/* Decode the whole string.  Returns a malloc'd array (NULL on OOM) and sets
 * *count_out; the caller frees it. */
static uint32_t *decode_all(const char *utf8, int *count_out) {
  *count_out = 0;
  if (!utf8)
    return NULL;
  int cap = 32;
  int n = 0;
  uint32_t *cps = malloc(sizeof(uint32_t) * (size_t)cap);
  if (!cps)
    return NULL;
  const unsigned char *p = (const unsigned char *)utf8;
  while (*p) {
    const uint32_t cp = decode_utf8(&p);
    if (cp == 0)
      break;
    if (n == cap) {
      const int grown_cap = cap * 2;
      uint32_t *grown =
          realloc(cps, sizeof(uint32_t) * (size_t)grown_cap);
      if (!grown) {
        free(cps);
        return NULL;
      }
      cps = grown;
      cap = grown_cap;
    }
    cps[n++] = cp;
  }
  *count_out = n;
  return cps;
}

/* --------------------------------------------------------- drawing helpers */

static int round_i(double v) { return (int)floor(v + 0.5); }

/* Premultiplied src-over of `color` with coverage 0..255. */
static uint32_t blend_cover(uint32_t dst, uint32_t color, unsigned cover) {
  if (cover == 0)
    return dst;
  if (cover > 255)
    cover = 255;
  const uint32_t sr = (((color) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sg = (((color >> 8) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sb = (((color >> 16) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sa = (((color >> 24) & 0xffu) * cover + 127u) / 255u;
  const uint32_t inv = 255u - sa;
  const uint32_t dr = (((dst) & 0xffu) * inv + 127u) / 255u;
  const uint32_t dg = (((dst >> 8) & 0xffu) * inv + 127u) / 255u;
  const uint32_t db = (((dst >> 16) & 0xffu) * inv + 127u) / 255u;
  const uint32_t da = (((dst >> 24) & 0xffu) * inv + 127u) / 255u;
  return ((sa + da) << 24) | ((sb + db) << 16) | ((sg + dg) << 8) | (sr + dr);
}

/* Draw one glyph bitmap at integer top-left (dx, dy), honouring canvas clip.
 * The bitmap is drawn twice (shifted by `synth` pixels) for synthetic bold. */
static void blit_glyph(struct lws_canvas *c, const struct glyph *g, int dx,
                       int dy, int synth, uint32_t color) {
  if (!g->bitmap || g->w <= 0 || g->h <= 0)
    return;
  for (int pass = 0; pass <= (synth > 0 ? 1 : 0); pass++) {
    const int shift = pass ? synth : 0;
    for (int gy = 0; gy < g->h; gy++) {
      const int py = dy + gy;
      if (py < c->clip_y1 || py >= c->clip_y2)
        continue;
      const unsigned char *row = g->bitmap + (size_t)gy * (size_t)g->w;
      uint32_t *dst = c->pixels + (size_t)py * (size_t)c->stride;
      for (int gx = 0; gx < g->w; gx++) {
        const unsigned cover = row[gx];
        if (!cover)
          continue;
        const int px = dx + shift + gx;
        if (px < c->clip_x1 || px >= c->clip_x2)
          continue;
        dst[px] = blend_cover(dst[px], color, cover);
      }
    }
  }
}

/* Draw codepoints at pen_x with the baseline at `baseline`.  Returns the
 * advance (including synthetic-bold pixels). */
static double draw_cps(struct lws_canvas *c, enum lws_font font, int px,
                       double pen_x, double baseline, uint32_t color,
                       const uint32_t *cps, int n) {
  double x = pen_x;
  for (int i = 0; i < n; i++) {
    const struct glyph_choice ch = choose_face(font, cps[i]);
    if (ch.face < 0)
      continue;
    const struct glyph *g = glyph_get(ch.face, px, cps[i]);
    if (!g)
      continue;
    const int synth = ch.synthetic_bold ? synthetic_bold_px(px) : 0;
    if (g->bitmap && g->w > 0 && g->h > 0 && c && c->pixels) {
      const int dx = round_i(x + (double)g->xoff);
      const int dy = round_i(baseline + (double)g->yoff);
      blit_glyph(c, g, dx, dy, synth, color);
    }
    x += g->advance + (double)synth;
  }
  return x - pen_x;
}

/* Advance of one codepoint under the fallback rules, including synthetic bold. */
static double cp_advance(enum lws_font font, int px, uint32_t cp) {
  const struct glyph_choice ch = choose_face(font, cp);
  if (ch.face < 0)
    return 0.0;
  const struct glyph *g = glyph_get(ch.face, px, cp);
  if (!g)
    return 0.0;
  double adv = g->advance;
  if (ch.synthetic_bold)
    adv += (double)synthetic_bold_px(px);
  return adv;
}

static double cps_advance(enum lws_font font, int px, const uint32_t *cps,
                          int n) {
  double w = 0.0;
  for (int i = 0; i < n; i++)
    w += cp_advance(font, px, cps[i]);
  return w;
}

/* ------------------------------------------------------------- public API */

double lws_text_width(enum lws_font font, int px, const char *utf8) {
  if (!utf8 || !*utf8 || px <= 0)
    return 0.0;
  int n = 0;
  uint32_t *cps = decode_all(utf8, &n);
  if (!cps || n <= 0) {
    free(cps);
    return 0.0;
  }
  const double w = cps_advance(font, px, cps, n);
  free(cps);
  return w;
}

double lws_text_draw(struct lws_canvas *c, enum lws_font font, int px, double x,
                     double baseline, uint32_t color, const char *utf8) {
  if (!c || !c->pixels || !utf8 || !*utf8 || px <= 0)
    return 0.0;
  int n = 0;
  uint32_t *cps = decode_all(utf8, &n);
  if (!cps || n <= 0) {
    free(cps);
    return 0.0;
  }
  const double adv = draw_cps(c, font, px, x, baseline, color, cps, n);
  free(cps);
  return adv;
}

double lws_text_draw_right(struct lws_canvas *c, enum lws_font font, int px,
                           double x, double baseline, uint32_t color,
                           const char *utf8) {
  if (!c || !c->pixels || !utf8 || !*utf8 || px <= 0)
    return 0.0;
  int n = 0;
  uint32_t *cps = decode_all(utf8, &n);
  if (!cps || n <= 0) {
    free(cps);
    return 0.0;
  }
  const double w = cps_advance(font, px, cps, n);
  draw_cps(c, font, px, x - w, baseline, color, cps, n);
  free(cps);
  return w;
}

double lws_text_draw_centered(struct lws_canvas *c, enum lws_font font, int px,
                              double cx, double baseline, uint32_t color,
                              double max_width, const char *utf8) {
  if (!utf8 || !*utf8 || px <= 0)
    return 0.0;
  int n = 0;
  uint32_t *cps = decode_all(utf8, &n);
  if (!cps || n <= 0) {
    free(cps);
    return 0.0;
  }

  /* Prefix advances let ellipsis truncation pick a codepoint boundary. */
  double *prefix = malloc(sizeof(double) * (size_t)(n + 1));
  if (!prefix) {
    free(cps);
    return 0.0;
  }
  prefix[0] = 0.0;
  for (int i = 0; i < n; i++)
    prefix[i + 1] = prefix[i] + cp_advance(font, px, cps[i]);
  const double total = prefix[n];

  if (max_width <= 0.0) {
    free(prefix);
    free(cps);
    return 0.0;
  }
  if (total <= max_width) {
    if (c && c->pixels)
      draw_cps(c, font, px, cx - total * 0.5, baseline, color, cps, n);
    free(prefix);
    free(cps);
    return total;
  }

  /* Too wide: keep the longest prefix that leaves room for U+2026. */
  const uint32_t ellipsis = 0x2026u;
  const double ew = cp_advance(font, px, ellipsis);
  int keep = n - 1;
  while (keep > 0 && prefix[keep] + ew > max_width)
    keep--;
  if (prefix[keep] + ew > max_width) {
    free(prefix);
    free(cps);
    return 0.0;
  }
  const double width = prefix[keep] + ew;
  if (c && c->pixels) {
    const double pen = cx - width * 0.5;
    draw_cps(c, font, px, pen, baseline, color, cps, keep);
    draw_cps(c, font, px, pen + prefix[keep], baseline, color, &ellipsis, 1);
  }
  free(prefix);
  free(cps);
  return width;
}

double lws_text_center_baseline(enum lws_font font, int px, double cy,
                                const char *utf8) {
  if (px <= 0 || !utf8 || !*utf8)
    return cy;
  const unsigned char *p = (const unsigned char *)utf8;
  const uint32_t cp = decode_utf8(&p);
  if (cp == 0)
    return cy;
  const struct glyph_choice ch = choose_face(font, cp);
  if (ch.face < 0)
    return cy;
  const struct glyph *g = glyph_get(ch.face, px, cp);
  if (g && g->h > 0)
    return cy - ((double)g->yoff + (double)g->h * 0.5);
  /* Whitespace/empty glyph: centre the font's ascent..descent box instead. */
  int ascent = 0, descent = 0, gap = 0;
  stbtt_GetFontVMetrics(&g_faces[ch.face].info, &ascent, &descent, &gap);
  (void)gap;
  const double scale =
      (double)stbtt_ScaleForMappingEmToPixels(&g_faces[ch.face].info, (float)px);
  return cy + ((double)ascent + (double)descent) * scale * 0.5;
}

bool lws_write_png(const char *path, int width, int height, int stride,
                   const uint32_t *pixels) {
  if (!path || !*path || !pixels || width <= 0 || height <= 0 ||
      stride < width)
    return false;
  /* Canvas bytes are RGBA in memory order, which is what PNG wants. */
  return stbi_write_png(path, width, height, 4, pixels,
                        (ptrdiff_t)stride * 4) != 0;
}
