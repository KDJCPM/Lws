/* Canvas primitives, desktop/cursor composition, screenshots and UI timers.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Canvas pixels are RGBA in memory order (little-endian uint32 0xAABBGGRR),
 * premultiplied, exactly like the scanout buffer.  Every primitive does
 * premultiplied src-over and honours the canvas clip rectangle.
 *
 * lws_canvas_clip() intersects the current clip with the requested rectangle
 * (it never expands it); lws_canvas_unclip() restores the whole canvas.
 *
 * lws_render_frame() composes the current frame in place: overview or desktop
 * first, then the software pointer when pointer_visible and not --no-cursor.
 * lws_render_capture() always renders a fresh frame before writing the PNG, so
 * screenshots never depend on a pending repaint.
 *
 * Software cursor: a 13x20 arrow polygon scaled by max(1, width/1080) * 1.15,
 * white fill with a black outline, hotspot at its tip (lws->pointer_x/y).
 * 4x4 supersampling gives an antialiased edge.  It is drawn only after the
 * first pointer event (the seat sets pointer_visible); touches are not a
 * pointer and never show it.
 *
 * lws_ui_second() refreshes the strftime header strings on every call (so the
 * strings are valid from the first call in lws_create), but only requests a
 * repaint while recent tasks is shown and the text actually changed.  The
 * overview calls it on entry, so the first frame already has the real time.
 */
#include "lws.h"
#include "render.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- colours */

uint32_t lws_rgb(uint32_t rgb) {
  /* 0xRRGGBB -> memory order R,G,B,A = 0xAABBGGRR. */
  return 0xff000000u | ((rgb & 0x0000ffu) << 16) | (rgb & 0x00ff00u) |
         ((rgb >> 16) & 0x0000ffu);
}

uint32_t lws_rgba(uint32_t rgb, double alpha) {
  if (!(alpha > 0.0))
    return 0u;
  if (alpha > 1.0)
    alpha = 1.0;
  const double r = (double)((rgb >> 16) & 0xffu) * alpha;
  const double g = (double)((rgb >> 8) & 0xffu) * alpha;
  const double b = (double)(rgb & 0xffu) * alpha;
  const uint32_t a8 = (uint32_t)(alpha * 255.0 + 0.5);
  const uint32_t r8 = (uint32_t)(r + 0.5);
  const uint32_t g8 = (uint32_t)(g + 0.5);
  const uint32_t b8 = (uint32_t)(b + 0.5);
  return (a8 << 24) | (b8 << 16) | (g8 << 8) | r8;
}

/* Premultiplied src-over of `src` with coverage 0..255.  Rounded division
 * keeps repeated edges (text, frames, icon circles) from drifting dark. */
static inline uint32_t blend_cover(uint32_t dst, uint32_t src, unsigned cover) {
  if (cover == 0)
    return dst;
  if (cover > 255)
    cover = 255;
  const uint32_t sr = (((src) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sg = (((src >> 8) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sb = (((src >> 16) & 0xffu) * cover + 127u) / 255u;
  const uint32_t sa = (((src >> 24) & 0xffu) * cover + 127u) / 255u;
  const uint32_t inv = 255u - sa;
  const uint32_t dr = (((dst) & 0xffu) * inv + 127u) / 255u;
  const uint32_t dg = (((dst >> 8) & 0xffu) * inv + 127u) / 255u;
  const uint32_t db = (((dst >> 16) & 0xffu) * inv + 127u) / 255u;
  const uint32_t da = (((dst >> 24) & 0xffu) * inv + 127u) / 255u;
  return ((sa + da) << 24) | ((sb + db) << 16) | ((sg + dg) << 8) | (sr + dr);
}

/* ----------------------------------------------------------------- canvas */

void lws_canvas_init(struct lws_canvas *c, uint32_t *pixels, int width,
                     int height, int stride) {
  if (!c)
    return;
  c->pixels = pixels;
  c->width = width > 0 ? width : 0;
  c->height = height > 0 ? height : 0;
  c->stride = stride;
  c->clip_x1 = 0;
  c->clip_y1 = 0;
  c->clip_x2 = c->width;
  c->clip_y2 = c->height;
}

static int clamp_int(int v, int lo, int hi) {
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

void lws_canvas_clip(struct lws_canvas *c, int x1, int y1, int x2, int y2) {
  if (!c)
    return;
  if (x1 > x2) {
    const int t = x1;
    x1 = x2;
    x2 = t;
  }
  if (y1 > y2) {
    const int t = y1;
    y1 = y2;
    y2 = t;
  }
  x1 = clamp_int(x1, 0, c->width);
  x2 = clamp_int(x2, 0, c->width);
  y1 = clamp_int(y1, 0, c->height);
  y2 = clamp_int(y2, 0, c->height);
  if (x1 > c->clip_x1)
    c->clip_x1 = x1;
  if (y1 > c->clip_y1)
    c->clip_y1 = y1;
  if (x2 < c->clip_x2)
    c->clip_x2 = x2;
  if (y2 < c->clip_y2)
    c->clip_y2 = y2;
  if (c->clip_x1 > c->clip_x2)
    c->clip_x1 = c->clip_x2;
  if (c->clip_y1 > c->clip_y2)
    c->clip_y1 = c->clip_y2;
}

void lws_canvas_unclip(struct lws_canvas *c) {
  if (!c)
    return;
  c->clip_x1 = 0;
  c->clip_y1 = 0;
  c->clip_x2 = c->width;
  c->clip_y2 = c->height;
}

/* ------------------------------------------------------------- primitives */

void lws_fill_rect(struct lws_canvas *c, double x, double y, double w, double h,
                   uint32_t color) {
  if (!c || !c->pixels || !(w > 0.0) || !(h > 0.0))
    return;
  const double x1 = x + w;
  const double y1 = y + h;

  /* Fast path: opaque, pixel-aligned rectangles (background, grid rules at
   * integer scroll, outer border). */
  const bool opaque = ((color >> 24) & 0xffu) == 0xffu;
  if (opaque && x == floor(x) && y == floor(y) && w == floor(w) &&
      h == floor(h)) {
    int ix0 = (int)x;
    int iy0 = (int)y;
    int ix1 = (int)x1;
    int iy1 = (int)y1;
    if (ix0 < c->clip_x1)
      ix0 = c->clip_x1;
    if (iy0 < c->clip_y1)
      iy0 = c->clip_y1;
    if (ix1 > c->clip_x2)
      ix1 = c->clip_x2;
    if (iy1 > c->clip_y2)
      iy1 = c->clip_y2;
    if (ix0 >= ix1 || iy0 >= iy1)
      return;
    for (int py = iy0; py < iy1; py++) {
      uint32_t *row = c->pixels + (size_t)py * (size_t)c->stride;
      for (int px = ix0; px < ix1; px++)
        row[px] = color;
    }
    return;
  }

  int ix0 = (int)floor(x);
  int iy0 = (int)floor(y);
  int ix1 = (int)ceil(x1);
  int iy1 = (int)ceil(y1);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;

  for (int py = iy0; py < iy1; py++) {
    const double oy = fmin(y1, (double)py + 1.0) - fmax(y, (double)py);
    if (oy <= 0.0)
      continue;
    uint32_t *row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      const double ox = fmin(x1, (double)px + 1.0) - fmax(x, (double)px);
      if (ox <= 0.0)
        continue;
      unsigned cover = (unsigned)(ox * oy * 255.0 + 0.5);
      if (cover > 255)
        cover = 255;
      if (!cover)
        continue;
      row[px] = blend_cover(row[px], color, cover);
    }
  }
}

void lws_fill_circle(struct lws_canvas *c, double cx, double cy, double r,
                     uint32_t color) {
  if (!c || !c->pixels || !(r > 0.0))
    return;
  int ix0 = (int)floor(cx - r - 1.0);
  int iy0 = (int)floor(cy - r - 1.0);
  int ix1 = (int)ceil(cx + r + 1.0);
  int iy1 = (int)ceil(cy + r + 1.0);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;

  for (int py = iy0; py < iy1; py++) {
    const double dy = (double)py + 0.5 - cy;
    uint32_t *row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      const double dx = (double)px + 0.5 - cx;
      const double dist = sqrt(dx * dx + dy * dy);
      double cov = r + 0.5 - dist;
      if (cov <= 0.0)
        continue;
      if (cov > 1.0)
        cov = 1.0;
      unsigned cover = (unsigned)(cov * 255.0 + 0.5);
      if (!cover)
        continue;
      row[px] = blend_cover(row[px], color, cover);
    }
  }
}

/* Bilinear sample at source pixel-centre coordinate (fx, fy).  Source pixels
 * are premultiplied RGBA in memory order, so channel-wise interpolation is
 * correct and the result stays premultiplied. */
static void sample_bilinear(const uint32_t *src, int sw, int sh, double fx,
                            double fy, double out[4]) {
  if (fx < 0.0)
    fx = 0.0;
  else if (fx > (double)(sw - 1))
    fx = (double)(sw - 1);
  if (fy < 0.0)
    fy = 0.0;
  else if (fy > (double)(sh - 1))
    fy = (double)(sh - 1);
  const int x0 = (int)fx;
  const int y0 = (int)fy;
  const int x1 = x0 + 1 < sw ? x0 + 1 : x0;
  const int y1 = y0 + 1 < sh ? y0 + 1 : y0;
  const double tx = fx - (double)x0;
  const double ty = fy - (double)y0;
  const double w00 = (1.0 - tx) * (1.0 - ty);
  const double w10 = tx * (1.0 - ty);
  const double w01 = (1.0 - tx) * ty;
  const double w11 = tx * ty;
  const uint32_t p00 = src[(size_t)y0 * (size_t)sw + (size_t)x0];
  const uint32_t p10 = src[(size_t)y0 * (size_t)sw + (size_t)x1];
  const uint32_t p01 = src[(size_t)y1 * (size_t)sw + (size_t)x0];
  const uint32_t p11 = src[(size_t)y1 * (size_t)sw + (size_t)x1];
  for (int ch = 0; ch < 4; ch++) {
    const unsigned shift = (unsigned)(ch * 8);
    out[ch] = (double)((p00 >> shift) & 0xffu) * w00 +
              (double)((p10 >> shift) & 0xffu) * w10 +
              (double)((p01 >> shift) & 0xffu) * w01 +
              (double)((p11 >> shift) & 0xffu) * w11;
  }
}

static uint32_t pack_premul(const double c[4]) {
  uint32_t v[4];
  for (int i = 0; i < 4; i++) {
    double x = c[i];
    if (x < 0.0)
      x = 0.0;
    else if (x > 255.0)
      x = 255.0;
    v[i] = (uint32_t)(x + 0.5);
  }
  return (v[3] << 24) | (v[2] << 16) | (v[1] << 8) | v[0];
}

void lws_draw_image(struct lws_canvas *c, const uint32_t *src, int sw, int sh,
                    double x, double y, double w, double h) {
  if (!c || !c->pixels || !src || sw <= 0 || sh <= 0 || !(w > 0.0) ||
      !(h > 0.0))
    return;
  const double x1 = x + w;
  const double y1 = y + h;
  int ix0 = (int)floor(x);
  int iy0 = (int)floor(y);
  int ix1 = (int)ceil(x1);
  int iy1 = (int)ceil(y1);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;

  /* Fullscreen clients that honour the configure match the output 1:1; copy
   * those pixels directly instead of resampling every frame. */
  const bool aligned = (w == (double)sw && h == (double)sh &&
                        x == floor(x) && y == floor(y));
  const int src_x0 = (int)x;
  const int src_y0 = (int)y;
  const double sx_scale = (double)sw / w;
  const double sy_scale = (double)sh / h;

  for (int py = iy0; py < iy1; py++) {
    const double oy = fmin(y1, (double)py + 1.0) - fmax(y, (double)py);
    if (oy <= 0.0)
      continue;
    uint32_t *dst_row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      const double ox = fmin(x1, (double)px + 1.0) - fmax(x, (double)px);
      if (ox <= 0.0)
        continue;
      unsigned cover = (unsigned)(ox * oy * 255.0 + 0.5);
      if (cover > 255)
        cover = 255;
      if (!cover)
        continue;
      uint32_t sp;
      if (aligned) {
        const int sx = px - src_x0;
        const int sy = py - src_y0;
        sp = src[(size_t)sy * (size_t)sw + (size_t)sx];
      } else {
        const double fx = ((double)px + 0.5 - x) * sx_scale - 0.5;
        const double fy = ((double)py + 0.5 - y) * sy_scale - 0.5;
        double out[4];
        sample_bilinear(src, sw, sh, fx, fy, out);
        sp = pack_premul(out);
      }
      if (cover == 255 && (sp >> 24) == 0xffu)
        dst_row[px] = sp;
      else
        dst_row[px] = blend_cover(dst_row[px], sp, cover);
    }
  }
}

/* Draw a source rectangle (sx,sy,swc,shc) of src into output rect x,y,w,h,
 * with bilinear resampling and source-over blending. */
static void draw_image_region(struct lws_canvas *c, const uint32_t *src,
                              int sw, int sh, double sx, double sy,
                              double swc, double shc, double x, double y,
                              double w, double h) {
  if (!c || !c->pixels || !src || sw <= 0 || sh <= 0 || !(w > 0.0) ||
      !(h > 0.0) || !(swc > 0.0) || !(shc > 0.0))
    return;
  if (sx == 0.0 && sy == 0.0 && swc == (double)sw && shc == (double)sh) {
    lws_draw_image(c, src, sw, sh, x, y, w, h);
    return;
  }
  const double x1 = x + w;
  const double y1 = y + h;
  int ix0 = (int)floor(x);
  int iy0 = (int)floor(y);
  int ix1 = (int)ceil(x1);
  int iy1 = (int)ceil(y1);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;
  const double ux = swc / w;
  const double uy = shc / h;
  for (int py = iy0; py < iy1; py++) {
    const double oy = fmin(y1, (double)py + 1.0) - fmax(y, (double)py);
    if (oy <= 0.0)
      continue;
    const double fy = sy + ((double)py + 0.5 - y) * uy - 0.5;
    uint32_t *dst_row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      const double ox = fmin(x1, (double)px + 1.0) - fmax(x, (double)px);
      if (ox <= 0.0)
        continue;
      unsigned cover = (unsigned)(ox * oy * 255.0 + 0.5);
      if (cover > 255)
        cover = 255;
      if (!cover)
        continue;
      const double fx = sx + ((double)px + 0.5 - x) * ux - 0.5;
      double out[4];
      sample_bilinear(src, sw, sh, fx, fy, out);
      uint32_t sp = pack_premul(out);
      if (cover == 255 && (sp >> 24) == 0xffu)
        dst_row[px] = sp;
      else
        dst_row[px] = blend_cover(dst_row[px], sp, cover);
    }
  }
}

/* Composition entry points. Renders a surface's committed image, honouring its
 * wp_viewport source crop, then its subsurface tree in stacking order. `x,y,w,h`
 * is the destination rectangle for this surface's content; children are placed
 * relative to the parent surface origin. */
void lws_render_surface_tree(struct lws *lws, struct lws_surface *surface,
                             struct lws_canvas *canvas, double x, double y,
                             double width, double height, int depth) {
  (void)lws;
  if (!surface || !canvas || depth > 16 || !(width > 0.0) || !(height > 0.0))
    return;
  if (surface->image && surface->image_w > 0 && surface->image_h > 0) {
    double sx = 0.0, sy = 0.0, sw = surface->image_w, sh = surface->image_h;
    lws_viewport_source(surface, surface->image_w, surface->image_h, &sx, &sy,
                        &sw, &sh);
    draw_image_region(canvas, surface->image, surface->image_w,
                      surface->image_h, sx, sy, sw, sh, x, y, width, height);
  }
  struct lws_subsurface *sub;
  wl_list_for_each(sub, &surface->children, link) {
    struct lws_surface *child = sub->surface;
    if (!child)
      continue;
    if (child->image && child->image_w > 0 && child->image_h > 0) {
      int cw = child->image_w, ch = child->image_h;
      lws_viewport_size(child, child->image_w, child->image_h, &cw, &ch);
      lws_render_surface_tree(lws, child, canvas, x + (double)sub->x,
                              y + (double)sub->y, (double)cw, (double)ch,
                              depth + 1);
    } else {
      /* A child with no CPU image may still have shm grandchildren. */
      lws_render_surface_tree(lws, child, canvas, x + (double)sub->x,
                              y + (double)sub->y, 1.0, 1.0, depth + 1);
    }
  }
}

void lws_draw_icon_circle(struct lws_canvas *c, const uint32_t *src, int sw,
                          int sh, double cx, double cy, double r) {
  if (!c || !c->pixels || !src || sw <= 0 || sh <= 0 || !(r > 0.0))
    return;
  /* Fit the largest centred square of the source into the circle. */
  const double side = sw < sh ? (double)sw : (double)sh;
  const double ox = ((double)sw - side) * 0.5;
  const double oy = ((double)sh - side) * 0.5;
  const double inv = side / (2.0 * r);

  int ix0 = (int)floor(cx - r - 1.0);
  int iy0 = (int)floor(cy - r - 1.0);
  int ix1 = (int)ceil(cx + r + 1.0);
  int iy1 = (int)ceil(cy + r + 1.0);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;

  for (int py = iy0; py < iy1; py++) {
    const double dy = (double)py + 0.5 - cy;
    uint32_t *dst_row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      const double dx = (double)px + 0.5 - cx;
      const double dist = sqrt(dx * dx + dy * dy);
      double cov = r + 0.5 - dist;
      if (cov <= 0.0)
        continue;
      if (cov > 1.0)
        cov = 1.0;
      unsigned cover = (unsigned)(cov * 255.0 + 0.5);
      if (!cover)
        continue;
      const double fx = ox + (dx + r) * inv - 0.5;
      const double fy = oy + (dy + r) * inv - 0.5;
      double out[4];
      sample_bilinear(src, sw, sh, fx, fy, out);
      const uint32_t sp = pack_premul(out);
      if (cover == 255 && (sp >> 24) == 0xffu)
        dst_row[px] = sp;
      else
        dst_row[px] = blend_cover(dst_row[px], sp, cover);
    }
  }
}

/* ---------------------------------------------------------- software cursor */

/* Arrow outline: tip at (0,0), scale in pixels; hotspot is the tip. */
static const double g_cursor_poly[][2] = {
    {0.0, 0.0},   {0.0, 17.0},  {4.2, 13.0}, {7.5, 20.0},
    {10.8, 18.5}, {7.6, 12.0},  {13.0, 12.0},
};
#define CURSOR_POLY_N \
  ((int)(sizeof(g_cursor_poly) / sizeof(g_cursor_poly[0])))
#define CURSOR_SUB 4

static bool point_in_polygon(double x, double y, double pts[][2], int n) {
  bool inside = false;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    const double xi = pts[i][0], yi = pts[i][1];
    const double xj = pts[j][0], yj = pts[j][1];
    if (((yi > y) != (yj > y)) &&
        (x < (xj - xi) * (y - yi) / (yj - yi) + xi))
      inside = !inside;
  }
  return inside;
}

static double dist_to_segment(double px, double py, double ax, double ay,
                              double bx, double by) {
  const double dx = bx - ax;
  const double dy = by - ay;
  const double len2 = dx * dx + dy * dy;
  double t = 0.0;
  if (len2 > 1e-12)
    t = ((px - ax) * dx + (py - ay) * dy) / len2;
  if (t < 0.0)
    t = 0.0;
  else if (t > 1.0)
    t = 1.0;
  const double qx = ax + t * dx - px;
  const double qy = ay + t * dy - py;
  return sqrt(qx * qx + qy * qy);
}

static void draw_cursor_arrow(struct lws_canvas *c, double tip_x, double tip_y,
                              double scale) {
  double pts[CURSOR_POLY_N][2];
  double min_x = tip_x, max_x = tip_x, min_y = tip_y, max_y = tip_y;
  for (int i = 0; i < CURSOR_POLY_N; i++) {
    pts[i][0] = tip_x + g_cursor_poly[i][0] * scale;
    pts[i][1] = tip_y + g_cursor_poly[i][1] * scale;
    if (pts[i][0] < min_x)
      min_x = pts[i][0];
    if (pts[i][0] > max_x)
      max_x = pts[i][0];
    if (pts[i][1] < min_y)
      min_y = pts[i][1];
    if (pts[i][1] > max_y)
      max_y = pts[i][1];
  }
  const double stroke = 1.2 * scale;
  int ix0 = (int)floor(min_x - stroke - 1.0);
  int iy0 = (int)floor(min_y - stroke - 1.0);
  int ix1 = (int)ceil(max_x + stroke + 1.0);
  int iy1 = (int)ceil(max_y + stroke + 1.0);
  if (ix0 < c->clip_x1)
    ix0 = c->clip_x1;
  if (iy0 < c->clip_y1)
    iy0 = c->clip_y1;
  if (ix1 > c->clip_x2)
    ix1 = c->clip_x2;
  if (iy1 > c->clip_y2)
    iy1 = c->clip_y2;
  if (ix0 >= ix1 || iy0 >= iy1)
    return;

  const uint32_t white = 0xffffffffu; /* opaque premultiplied */
  const uint32_t black = 0xff000000u;
  for (int py = iy0; py < iy1; py++) {
    uint32_t *row = c->pixels + (size_t)py * (size_t)c->stride;
    for (int px = ix0; px < ix1; px++) {
      unsigned n_white = 0;
      unsigned n_black = 0;
      for (int sy = 0; sy < CURSOR_SUB; sy++) {
        const double y = (double)py + ((double)sy + 0.5) / (double)CURSOR_SUB;
        for (int sx = 0; sx < CURSOR_SUB; sx++) {
          const double x = (double)px + ((double)sx + 0.5) / (double)CURSOR_SUB;
          if (point_in_polygon(x, y, pts, CURSOR_POLY_N)) {
            n_white++;
            continue;
          }
          double best = 1e9;
          for (int i = 0, j = CURSOR_POLY_N - 1; i < CURSOR_POLY_N; j = i++) {
            const double d = dist_to_segment(x, y, pts[j][0], pts[j][1],
                                             pts[i][0], pts[i][1]);
            if (d < best)
              best = d;
          }
          if (best <= stroke)
            n_black++;
        }
      }
      if (!n_white && !n_black)
        continue;
      const unsigned total = (unsigned)(CURSOR_SUB * CURSOR_SUB);
      if (n_black) {
        const unsigned cover = (n_black * 255u + total / 2u) / total;
        row[px] = blend_cover(row[px], black, cover);
      }
      if (n_white) {
        const unsigned cover = (n_white * 255u + total / 2u) / total;
        row[px] = blend_cover(row[px], white, cover);
      }
    }
  }
}

/* ----------------------------------------------------------- composition */

void lws_render_desktop(struct lws *lws) {
  if (!lws || !lws->output.pixels || lws->output.width <= 0 ||
      lws->output.height <= 0)
    return;
  struct lws_canvas c;
  lws_canvas_init(&c, lws->output.pixels, lws->output.width, lws->output.height,
                  lws->output.stride);
  lws_fill_rect(&c, 0.0, 0.0, (double)c.width, (double)c.height,
                lws_rgb(0x000000));
  const struct lws_toplevel *t = lws->active;
  if (t && t->surface) {
    lws_render_surface_tree(lws, t->surface, &c, 0.0, 0.0, (double)c.width,
                            (double)c.height, 0);
  }
}

void lws_render_cursor(struct lws *lws) {
  if (!lws || lws->config.no_cursor || !lws->pointer_visible)
    return;
  if (lws->hw_cursor)
    return;
  if (lws_pointer_ext_locked(lws))
    return;
  if (!lws->output.pixels || lws->output.width <= 0 ||
      lws->output.height <= 0)
    return;
  struct lws_canvas c;
  lws_canvas_init(&c, lws->output.pixels, lws->output.width, lws->output.height,
                  lws->output.stride);
  double scale = (double)lws->output.width / 1080.0;
  if (scale < 1.0)
    scale = 1.0;
  scale *= 1.15;
  draw_cursor_arrow(&c, lws->pointer_x, lws->pointer_y, scale);
}

void lws_cursor_bitmap(uint32_t *pixels, int width, int height, int *hot_x,
                       int *hot_y) {
  if (!pixels || width <= 0 || height <= 0)
    return;
  memset(pixels, 0, (size_t)width * (size_t)height * sizeof(uint32_t));
  struct lws_canvas c;
  lws_canvas_init(&c, pixels, width, height, width);
  int hx = 1, hy = 1;
  double scale = 1.5;
  if ((double)hx + 13.0 * scale + 4.0 > width ||
      (double)hy + 20.0 * scale + 4.0 > height) {
    scale = 1.0;
    hx = 0;
    hy = 0;
  }
  draw_cursor_arrow(&c, (double)hx, (double)hy, scale);
  if (hot_x)
    *hot_x = hx;
  if (hot_y)
    *hot_y = hy;
}

void lws_render_frame(struct lws *lws) {
  if (!lws || !lws->output.pixels || lws->output.width <= 0 ||
      lws->output.height <= 0)
    return;
  if (lws->overview)
    lws_overview_render(lws);
  else
    lws_render_desktop(lws);
  if (!lws->config.no_cursor)
    lws_render_cursor(lws);
}

bool lws_render_capture(struct lws *lws, const char *path) {
  if (!lws || !path || !*path || !lws->output.pixels ||
      lws->output.width <= 0 || lws->output.height <= 0)
    return false;
  /* Compose from current state; screenshots cannot rely on a pending repaint. */
  lws_render_frame(lws);
  return lws_write_png(path, lws->output.width, lws->output.height,
                       lws->output.stride, lws->output.pixels);
}

/* ------------------------------------------------------------- UI updates */

void lws_ui_second(struct lws *lws) {
  if (!lws)
    return;
  const time_t now = time(NULL);
  struct tm tm;
  if (!localtime_r(&now, &tm))
    return;
  char clock_text[16] = "";
  char date_text[16] = "";
  if (strftime(clock_text, sizeof(clock_text), "%H:%M:%S", &tm) == 0)
    clock_text[0] = '\0';
  if (strftime(date_text, sizeof(date_text), "%Y-%m-%d", &tm) == 0)
    date_text[0] = '\0';

  lws->clock_second = now;
  const bool changed = strcmp(lws->clock_text, clock_text) != 0 ||
                       strcmp(lws->date_text, date_text) != 0;
  if (!changed)
    return;
  snprintf(lws->clock_text, sizeof(lws->clock_text), "%s", clock_text);
  snprintf(lws->date_text, sizeof(lws->date_text), "%s", date_text);
  if (lws->overview)
    lws_schedule_repaint(lws);
}

void lws_ui_task_changed(struct lws *lws, struct lws_toplevel *t) {
  (void)t;
  if (!lws || !lws->overview)
    return;
  /* Title/icon changes do not reorder tasks, but keep selection consistent if
   * a task disappeared without the dedicated removal hook. */
  if (lws->selected && lws_task_index(lws, lws->selected) < 0) {
    struct lws_toplevel *pick = lws->active;
    if (!pick || lws_task_index(lws, pick) < 0)
      pick = lws_task_at(lws, 0);
    lws->selected = pick;
  }
  lws_schedule_repaint(lws);
}
