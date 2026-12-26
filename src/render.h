/* Drawing and text primitives for Lws. Canvas pixels are RGBA in memory order
 * (little-endian uint32 0xAABBGGRR), premultiplied, the same as the output. */
#ifndef LWS_RENDER_H
#define LWS_RENDER_H

#include <stdbool.h>
#include <stdint.h>

struct lws_canvas {
  uint32_t *pixels;
  int width, height, stride;
  int clip_x1, clip_y1, clip_x2, clip_y2; /* x2/y2 exclusive */
};

enum lws_font {
  LWS_FONT_TITLE,       /* Noto Sans SC: window titles and CJK */
  LWS_FONT_SANS_BOLD,   /* DejaVu Sans Bold, Noto for CJK: icon initials, close */
  LWS_FONT_MONO_BOLD,   /* DejaVu Sans Mono Bold: clock */
  LWS_FONT_MONO,        /* DejaVu Sans Mono: date */
};

void lws_canvas_init(struct lws_canvas *c, uint32_t *pixels, int width,
                     int height, int stride);
void lws_canvas_clip(struct lws_canvas *c, int x1, int y1, int x2, int y2);
void lws_canvas_unclip(struct lws_canvas *c);

/* 0xRRGGBB, opaque. */
uint32_t lws_rgb(uint32_t rgb);
/* 0xRRGGBB at alpha 0..1, premultiplied. */
uint32_t lws_rgba(uint32_t rgb, double alpha);

void lws_fill_rect(struct lws_canvas *c, double x, double y, double w, double h,
                   uint32_t color);
void lws_fill_circle(struct lws_canvas *c, double cx, double cy, double r,
                     uint32_t color);
/* Source-over an image whose pixels are premultiplied RGBA, scaled to the
 * destination rectangle. */
void lws_draw_image(struct lws_canvas *c, const uint32_t *src, int sw, int sh,
                    double x, double y, double w, double h);
/* The same, clipped to a circle at cx,cy with radius r (the source is fitted
 * square and centre-cropped). */
void lws_draw_icon_circle(struct lws_canvas *c, const uint32_t *src, int sw,
                          int sh, double cx, double cy, double r);

double lws_text_width(enum lws_font font, int px, const char *utf8);
/* Left-aligned at x, with the baseline at baseline. Returns the advance. */
double lws_text_draw(struct lws_canvas *c, enum lws_font font, int px, double x,
                     double baseline, uint32_t color, const char *utf8);
/* Centred on cx, baseline at baseline, shrunk with an ellipsis to max_width. */
double lws_text_draw_centered(struct lws_canvas *c, enum lws_font font, int px,
                              double cx, double baseline, uint32_t color,
                              double max_width, const char *utf8);
/* Right-aligned at x. */
double lws_text_draw_right(struct lws_canvas *c, enum lws_font font, int px,
                           double x, double baseline, uint32_t color,
                           const char *utf8);
/* Baseline needed to centre the glyphs of one character on cy. */
double lws_text_center_baseline(enum lws_font font, int px, double cy,
                                const char *utf8);

bool lws_write_png(const char *path, int width, int height, int stride,
                   const uint32_t *pixels);

#endif
