/* Recent-tasks UI: layout, rendering, selection, close boxes and input.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Reference geometry is a.svg at 1080x570.  Everything horizontal scales by
 * width/1080; the header is round(150*scale) high, the nominal row height is
 * round(140*scale), the visible row count is max(1, floor(grid_h/nominal)),
 * and the actual row height stretches to fill the remaining height.  At
 * 1080x570 this gives exactly 3 rows of 140 px and the SVG coordinates:
 *   header divider y=150, rows at y=150/290/430, columns x=270/540/810,
 *   circle centre (cell_x+135, cell_y+55) radius 38,
 *   icon letter 28 px bold, title 18 px at baseline cell_y+115,
 *   close "x" 20 px at right edge cell_x+258, baseline cell_y+22,
 *   clock 56 px bold centred x=540 baseline 105,
 *   date 18 px right edge x=690 baseline 130.
 * The 48x48 close hit box occupies the top-right corner of each occupied cell.
 *
 * Documented deviations from a.svg:
 *  - a.svg also draws close "x" glyphs in the two empty cells of row 3 (the
 *    SVG comment says so); DESIGN.md and the task require them only on
 *    occupied cells, and empty cells have no close hit box.
 *  - Titles are centred and ellipsized to cell width - 28*scale (so a long
 *    title never leaves its cell), instead of the SVG's separate right-edge
 *    "..." glyph.  "Android Tool" fits at 18 px and is drawn in full.
 *  - Selection is not in the SVG.  It is an inset rounded ring: 3*scale px
 *    #5dade2, inset 6*scale, corner radius 10*scale, over an opaque faint fill
 *    #2a2a2a (= white 7% over #1a1a1a).  It is drawn before the cell contents
 *    so the close "x" stays legible where it overlaps the top-right corner.
 *  - Grid content (cells and horizontal row rules) scrolls and is clipped to
 *    the grid area; the header divider, vertical rules and outer border stay
 *    fixed.
 *  - Initial letter: the first ASCII letter or known Han character in the
 *    effective title is used (leading spaces/punctuation/digits are skipped);
 *    Han uses the pinyin initial from cjk_initial.h.  A title with neither
 *    falls back to "A" (the A-Z palette has no entry for digits/kana/etc.).
 *  - Palette entries not shown in a.svg were chosen close to the colours in
 *    A~Z颜色对照.txt; entries used by a.svg are exact.
 *
 * A single compositor instance exists per process, so the one-touch drag state
 * and last pointer position seen by the overview live at file scope; they are
 * reset on enter/leave and on touch up.
 */
#include "lws.h"
#include "render.h"
#include "cjk_initial.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-util.h>

/* ---------------------------------------------------------------- constants */

#define REF_WIDTH 1080.0
#define REF_HEADER 150.0
#define REF_ROW 140.0
#define REF_CIRCLE_Y 55.0
#define REF_CIRCLE_R 38.0
#define REF_ICON_PX 28.0
#define REF_TITLE_PX 18.0
#define REF_TITLE_Y 115.0
#define REF_CLOSE_PX 20.0
#define REF_CLOSE_Y 22.0
#define REF_CLOSE_INSET 12.0
#define REF_CLOSE_BOX 48.0
#define REF_CLOCK_PX 56.0
#define REF_CLOCK_Y 105.0
#define REF_DATE_PX 18.0
#define REF_DATE_Y 130.0
#define REF_DATE_RIGHT 690.0
#define REF_TITLE_MARGIN 28.0

#define COLOR_BG 0x1a1a1a
#define COLOR_RULE 0xb0b0b0
#define COLOR_CLOCK 0xf0f0f0
#define COLOR_DATE 0xb0b0b0
#define COLOR_TITLE 0xe0e0e0
#define COLOR_CLOSE 0xb0b0b0
#define COLOR_ICON_TEXT 0x222222
#define COLOR_ICON_TEXT_DARK 0xe0e0e0
#define COLOR_ACCENT 0x5dade2
#define COLOR_SEL_FILL 0x2a2a2a /* white 7% over #1a1a1a */

/* A-Z circle palette from A~Z颜色对照.txt.  Exact SVG values for A, B, D, F,
 * H, M, N, X, Y, Z; the rest follow the colour names in the table. */
static const uint32_t k_palette[26] = {
    0xc0392b, /* A red    */ 0x5dade2, /* B blue   */ 0xe67e22, /* C orange */
    0x27ae60, /* D green  */ 0xf1c40f, /* E yellow */ 0x9b59b6, /* F purple */
    0x95a5a6, /* G gray   */ 0x8b5a2b, /* H brown  */ 0xecf0f1, /* I white  */
    0xe84393, /* J pink   */ 0x2c2c2c, /* K black  */ 0xd4af37, /* L gold   */
    0xe74c3c, /* M red    */ 0x2980b9, /* N blue   */ 0xd35400, /* O orange */
    0x2ecc71, /* P green  */ 0x8e44ad, /* Q purple */ 0xe74c3c, /* R red    */
    0xbdc3c7, /* S silver */ 0xa0522d, /* T brown  */ 0x3498db, /* U blue   */
    0xf1c40f, /* V yellow */ 0x2ecc71, /* W green  */ 0x2c2c2c, /* X black  */
    0xd4af37, /* Y gold   */ 0x3498db, /* Z blue   */};

/* ------------------------------------------------------------- touch state */

struct overview_touch {
  int id; /* -1 when no touch is active */
  double start_x, start_y;
  double start_scroll;
  bool dragging;
};

static struct overview_touch g_touch = {-1, 0.0, 0.0, 0.0, false};
static double g_pointer_x, g_pointer_y;
static bool g_pointer_valid;

static void reset_touch(void) {
  g_touch.id = -1;
  g_touch.start_x = 0.0;
  g_touch.start_y = 0.0;
  g_touch.start_scroll = 0.0;
  g_touch.dragging = false;
}

/* ----------------------------------------------------------- small helpers */

static double clampd(double v, double lo, double hi) {
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

/* Decode one UTF-8 codepoint for the title initial.  Malformed bytes become
 * U+FFFD and are skipped by the caller. */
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

/* Binary search in the generated pinyin table; returns 0..25 or -1. */
static int cjk_initial_index(uint32_t cp) {
  size_t lo = 0;
  size_t hi = CJK_INITIAL_COUNT;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (cjk_initial_cp[mid] < cp)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo < CJK_INITIAL_COUNT && cjk_initial_cp[lo] == cp) {
    const char c = cjk_initial_letter[lo];
    if (c >= 'A' && c <= 'Z')
      return c - 'A';
    if (c >= 'a' && c <= 'z')
      return c - 'a';
  }
  return -1;
}

/* Returns the palette index and writes the upper-case letter to *letter. */
static int initial_index_for_title(const char *title, char *letter) {
  char out = 'A';
  int result = 0;
  if (title) {
    const unsigned char *p = (const unsigned char *)title;
    while (*p) {
      const uint32_t cp = decode_utf8(&p);
      if (cp >= 'A' && cp <= 'Z') {
        out = (char)cp;
        result = (int)(cp - 'A');
        break;
      }
      if (cp >= 'a' && cp <= 'z') {
        out = (char)(cp - 'a' + 'A');
        result = (int)(cp - 'a');
        break;
      }
      if (cp >= 0x80u) {
        const int idx = cjk_initial_index(cp);
        if (idx >= 0) {
          out = (char)('A' + idx);
          result = idx;
          break;
        }
      }
    }
  }
  if (letter)
    *letter = out;
  return result;
}

static bool initial_is_dark(int idx) {
  return idx == ('K' - 'A') || idx == ('X' - 'A');
}

static const char *task_title(const struct lws_toplevel *t) {
  if (t) {
    if (t->title && *t->title)
      return t->title;
    if (t->app_id && *t->app_id)
      return t->app_id;
  }
  return "Untitled";
}

/* Pick the icon buffer whose pixel size is closest to the target diameter. */
static const struct lws_icon_entry *pick_icon_entry(
    const struct lws_toplevel *t, double target) {
  if (!t || !t->icon)
    return NULL;
  struct lws_icon *icon = t->icon;
  if (wl_list_empty(&icon->entries))
    return NULL;
  const struct lws_icon_entry *best = NULL;
  double best_diff = 0.0;
  struct lws_icon_entry *entry;
  wl_list_for_each(entry, &icon->entries, link) {
    if (!entry->pixels || entry->width <= 0 || entry->height <= 0)
      continue;
    const double diff = fabs((double)entry->width - target);
    if (!best || diff < best_diff) {
      best = entry;
      best_diff = diff;
    }
  }
  return best;
}

/* Rounded rectangle filled with one colour: two bars plus four corner
 * circles.  Used for the selection fill and its accent ring. */
static void fill_round_rect(struct lws_canvas *c, double x, double y, double w,
                            double h, double r, uint32_t color) {
  if (!c || !(w > 0.0) || !(h > 0.0))
    return;
  if (r < 0.0)
    r = 0.0;
  if (r > w * 0.5)
    r = w * 0.5;
  if (r > h * 0.5)
    r = h * 0.5;
  if (r <= 0.0) {
    lws_fill_rect(c, x, y, w, h, color);
    return;
  }
  lws_fill_rect(c, x + r, y, w - 2.0 * r, h, color);
  lws_fill_rect(c, x, y + r, w, h - 2.0 * r, color);
  lws_fill_circle(c, x + r, y + r, r, color);
  lws_fill_circle(c, x + w - r, y + r, r, color);
  lws_fill_circle(c, x + r, y + h - r, r, color);
  lws_fill_circle(c, x + w - r, y + h - r, r, color);
}

/* ----------------------------------------------------------------- layout */

void lws_overview_layout(struct lws *lws, struct lws_layout *layout) {
  if (!layout)
    return;
  int width = 1080;
  int height = 570;
  if (lws) {
    width = lws->output.width > 0 ? lws->output.width : lws->config.width;
    height = lws->output.height > 0 ? lws->output.height : lws->config.height;
  }
  if (width <= 0)
    width = 1080;
  if (height <= 0)
    height = 570;

  memset(layout, 0, sizeof(*layout));
  layout->width = width;
  layout->height = height;
  const double scale = (double)width / REF_WIDTH;
  layout->scale = scale;
  layout->cols = LWS_COLS;

  int header_h = (int)(REF_HEADER * scale + 0.5);
  if (header_h < 1)
    header_h = 1;
  if (height > 1 && header_h > height - 1)
    header_h = height / 2; /* keep at least a sliver of grid on tiny outputs */
  layout->header_h = header_h;
  layout->grid_h = (double)(height - header_h);

  int nominal_row_h = (int)(REF_ROW * scale + 0.5);
  if (nominal_row_h < 1)
    nominal_row_h = 1;
  int rows = (int)floor(layout->grid_h / (double)nominal_row_h);
  if (rows < 1)
    rows = 1;
  layout->rows_visible = rows;
  layout->row_h = layout->grid_h / (double)rows;
  layout->close_box = REF_CLOSE_BOX * scale;
  if (layout->close_box < 1.0)
    layout->close_box = 1.0;
}

static double grid_col_width(const struct lws_layout *layout) {
  if (layout->cols <= 0)
    return 0.0;
  return (double)layout->width / (double)layout->cols;
}

/* Number of grid rows that hold tasks (0 with no tasks). */
static int grid_task_rows(struct lws *lws, const struct lws_layout *layout) {
  const int count = lws_task_count(lws);
  if (count <= 0 || layout->cols <= 0)
    return 0;
  return (count + layout->cols - 1) / layout->cols;
}

static double grid_max_scroll(struct lws *lws,
                              const struct lws_layout *layout) {
  const double content = (double)grid_task_rows(lws, layout) * layout->row_h;
  const double max = content - layout->grid_h;
  return max > 0.0 ? max : 0.0;
}

static void clamp_scroll(struct lws *lws, const struct lws_layout *layout) {
  lws->scroll = clampd(lws->scroll, 0.0, grid_max_scroll(lws, layout));
}

/* Active window when it is still in the list, else the first task. */
static struct lws_toplevel *default_selection(struct lws *lws) {
  if (!lws || lws_task_count(lws) <= 0)
    return NULL;
  if (lws->active && lws_task_index(lws, lws->active) >= 0)
    return lws->active;
  return lws_task_at(lws, 0);
}

/* Return the index of a valid selection, repairing stale pointers. */
static int ensure_selection(struct lws *lws) {
  if (!lws)
    return -1;
  if (lws_task_count(lws) <= 0) {
    lws->selected = NULL;
    return -1;
  }
  int idx = -1;
  if (lws->selected)
    idx = lws_task_index(lws, lws->selected);
  if (idx < 0) {
    lws->selected = default_selection(lws);
    idx = lws->selected ? lws_task_index(lws, lws->selected) : -1;
  }
  return idx;
}

/* Scroll the minimum amount that makes the selected row fully visible; works
 * for rows above the viewport as well as rows below it. */
static void ensure_visible(struct lws *lws, const struct lws_layout *layout,
                           int index) {
  if (!lws || !layout || index < 0 || layout->cols <= 0)
    return;
  const int row = index / layout->cols;
  const double top = (double)row * layout->row_h;
  const double bottom = top + layout->row_h;
  const double view = layout->grid_h;
  if (top < lws->scroll)
    lws->scroll = top;
  else if (bottom > lws->scroll + view)
    lws->scroll = bottom - view;
  clamp_scroll(lws, layout);
}

/* Hit-test a point in output pixels against the visible grid.  On success
 * *index_out is the MRU index and *close_out says whether the point is inside
 * the occupied cell's top-right close box.  Points in the header, outside the
 * output, or in empty cells miss. */
static bool hit_test(struct lws *lws, const struct lws_layout *layout, double x,
                     double y, int *index_out, bool *close_out) {
  if (index_out)
    *index_out = -1;
  if (close_out)
    *close_out = false;
  if (!lws || !layout)
    return false;
  const int count = lws_task_count(lws);
  if (count <= 0 || layout->cols <= 0 || layout->row_h <= 0.0)
    return false;
  if (x < 0.0 || y < (double)layout->header_h || x >= (double)layout->width ||
      y >= (double)layout->height)
    return false;

  const double col_w = grid_col_width(layout);
  if (col_w <= 0.0)
    return false;
  const double gx = x;
  const double gy = y + lws->scroll - (double)layout->header_h;
  if (gx < 0.0 || gy < 0.0)
    return false;
  const int col = (int)floor(gx / col_w);
  const int row = (int)floor(gy / layout->row_h);
  if (col < 0 || col >= layout->cols || row < 0)
    return false;
  const int index = row * layout->cols + col;
  if (index >= count)
    return false;

  const double rel_x = gx - (double)col * col_w;
  const double rel_y = gy - (double)row * layout->row_h;
  if (index_out)
    *index_out = index;
  if (close_out && rel_x >= col_w - layout->close_box &&
      rel_y < layout->close_box)
    *close_out = true;
  return true;
}

/* Activate or close the task under (x, y); empty areas are ignored. */
static void handle_tap(struct lws *lws, double x, double y) {
  if (!lws || !lws->overview)
    return;
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  int index = -1;
  bool on_close = false;
  if (!hit_test(lws, &layout, x, y, &index, &on_close))
    return;
  struct lws_toplevel *t = lws_task_at(lws, index);
  if (!t)
    return;
  if (on_close) {
    /* The close request is asynchronous (xdg_toplevel.close + 500 ms
     * fallback); core calls lws_overview_task_removed on the actual removal. */
    lws_close_toplevel(lws, t, true);
    lws_schedule_repaint(lws);
    return;
  }
  lws->selected = t;
  lws_overview_leave(lws, true);
}

/* -------------------------------------------------------------- rendering */

static void draw_cell(struct lws_canvas *c, const struct lws_layout *layout,
                      const struct lws_toplevel *t, bool selected,
                      double cell_x, double cell_y, double col_w,
                      double row_h) {
  const double s = layout->scale;
  const double cx = cell_x + col_w * 0.5;
  const double cy = cell_y + REF_CIRCLE_Y * s;
  double radius = REF_CIRCLE_R * s;
  if (radius < 1.0)
    radius = 1.0;

  if (selected) {
    const double inset = 6.0 * s;
    const double thick = 3.0 * s;
    const double corner = 10.0 * s;
    const double w = col_w - 2.0 * inset;
    const double h = row_h - 2.0 * inset;
    if (w > 2.0 * thick && h > 2.0 * thick) {
      /* Outer accent rounded rect, then the inner fill (same corner centres,
       * smaller radius) leaves an even ring.  Content is drawn afterwards. */
      fill_round_rect(c, cell_x + inset, cell_y + inset, w, h, corner,
                      lws_rgb(COLOR_ACCENT));
      fill_round_rect(c, cell_x + inset + thick, cell_y + inset + thick,
                      w - 2.0 * thick, h - 2.0 * thick,
                      corner > thick ? corner - thick : 0.0,
                      lws_rgb(COLOR_SEL_FILL));
    } else if (w > 0.0 && h > 0.0) {
      lws_fill_rect(c, cell_x + inset, cell_y + inset, w, h,
                    lws_rgb(COLOR_ACCENT));
    }
  }

  const char *title = task_title(t);
  const struct lws_icon_entry *icon = pick_icon_entry(t, 2.0 * radius);
  if (icon) {
    lws_draw_icon_circle(c, icon->pixels, icon->width, icon->height, cx, cy,
                         radius);
  } else {
    char letter = 'A';
    const int pidx = initial_index_for_title(title, &letter);
    lws_fill_circle(c, cx, cy, radius, lws_rgb(k_palette[pidx]));
    int px = (int)(REF_ICON_PX * s + 0.5);
    if (px < 1)
      px = 1;
    char text[2];
    text[0] = letter;
    text[1] = '\0';
    const double baseline =
        lws_text_center_baseline(LWS_FONT_SANS_BOLD, px, cy, text);
    const uint32_t fg = initial_is_dark(pidx) ? lws_rgb(COLOR_ICON_TEXT_DARK)
                                              : lws_rgb(COLOR_ICON_TEXT);
    (void)lws_text_draw_centered(c, LWS_FONT_SANS_BOLD, px, cx, baseline, fg,
                                 radius * 2.0, text);
  }

  int title_px = (int)(REF_TITLE_PX * s + 0.5);
  if (title_px < 1)
    title_px = 1;
  double title_max = col_w - REF_TITLE_MARGIN * s;
  if (title_max < 0.0)
    title_max = 0.0;
  (void)lws_text_draw_centered(c, LWS_FONT_TITLE, title_px, cx,
                               cell_y + REF_TITLE_Y * s, lws_rgb(COLOR_TITLE),
                               title_max, title);

  int close_px = (int)(REF_CLOSE_PX * s + 0.5);
  if (close_px < 1)
    close_px = 1;
  (void)lws_text_draw_right(c, LWS_FONT_SANS_BOLD, close_px,
                            cell_x + col_w - REF_CLOSE_INSET * s,
                            cell_y + REF_CLOSE_Y * s, lws_rgb(COLOR_CLOSE),
                            "\xC3\x97");
}

void lws_overview_render(struct lws *lws) {
  if (!lws)
    return;
  struct lws_output *out = &lws->output;
  if (!out->pixels || out->width <= 0 || out->height <= 0)
    return;
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  struct lws_canvas c;
  lws_canvas_init(&c, out->pixels, out->width, out->height, out->stride);

  const double s = layout.scale;
  double rule = 2.0 * s;
  if (rule < 1.0)
    rule = 1.0;
  const double col_w = grid_col_width(&layout);
  const uint32_t bg = lws_rgb(COLOR_BG);
  const uint32_t rule_color = lws_rgb(COLOR_RULE);

  /* Background first; the SDL/Android scanout buffer is opaque. */
  lws_fill_rect(&c, 0.0, 0.0, (double)layout.width, (double)layout.height, bg);

  /* Header text cache is normally filled by enter/enter's ui_second call;
   * make sure the very first rendered frame already has a real clock. */
  if (lws->clock_text[0] == '\0' || lws->date_text[0] == '\0')
    lws_ui_second(lws);

  /* ---- scrolling grid content, clipped to the grid area ---- */
  lws_canvas_clip(&c, 0, layout.header_h, layout.width, layout.height);

  /* Horizontal rules at row boundaries move with the scrolled content. */
  if (layout.row_h > 0.0) {
    int k = (int)floor(lws->scroll / layout.row_h);
    if (k < 1)
      k = 1;
    for (int guard = 0; guard < 4096; guard++, k++) {
      const double y = (double)layout.header_h + (double)k * layout.row_h -
                       lws->scroll;
      if (y >= (double)layout.height)
        break;
      if (y + rule * 0.5 <= (double)layout.header_h)
        continue;
      lws_fill_rect(&c, 0.0, y - rule * 0.5, (double)layout.width, rule,
                    rule_color);
    }
  }

  /* Cells in MRU order.  The active window is index 0 and its selected frame
   * is shown whenever the selection is valid. */
  const int count = lws_task_count(lws);
  const int selected = ensure_selection(lws);
  for (int i = 0; i < count; i++) {
    const int row = i / layout.cols;
    const int col = i % layout.cols;
    const double cell_x = (double)col * col_w;
    const double cell_y =
        (double)layout.header_h + (double)row * layout.row_h - lws->scroll;
    if (cell_y + layout.row_h <= (double)layout.header_h ||
        cell_y >= (double)layout.height)
      continue;
    struct lws_toplevel *t = lws_task_at(lws, i);
    if (!t)
      continue;
    draw_cell(&c, &layout, t, i == selected, cell_x, cell_y, col_w,
              layout.row_h);
  }
  lws_canvas_unclip(&c);

  /* ---- fixed chrome: vertical rules, header divider, outer border ---- */
  for (int col = 1; col < layout.cols; col++) {
    const double x = (double)col * col_w;
    lws_fill_rect(&c, x - rule * 0.5, (double)layout.header_h, rule,
                  (double)(layout.height - layout.header_h), rule_color);
  }
  lws_fill_rect(&c, 0.0, (double)layout.header_h - rule * 0.5,
                (double)layout.width, rule, rule_color);
  lws_fill_rect(&c, 0.0, 0.0, (double)layout.width, rule, rule_color);
  lws_fill_rect(&c, 0.0, (double)layout.height - rule, (double)layout.width,
                rule, rule_color);
  lws_fill_rect(&c, 0.0, 0.0, rule, (double)layout.height, rule_color);
  lws_fill_rect(&c, (double)layout.width - rule, 0.0, rule,
                (double)layout.height, rule_color);

  /* ---- header clock and date ---- */
  int clock_px = (int)(REF_CLOCK_PX * s + 0.5);
  if (clock_px < 1)
    clock_px = 1;
  int date_px = (int)(REF_DATE_PX * s + 0.5);
  if (date_px < 1)
    date_px = 1;
  double clock_max = (double)layout.width - 16.0 * s;
  if (clock_max < 0.0)
    clock_max = 0.0;
  if (lws->clock_text[0])
    (void)lws_text_draw_centered(&c, LWS_FONT_MONO_BOLD, clock_px,
                                 (double)layout.width * 0.5,
                                 REF_CLOCK_Y * s, lws_rgb(COLOR_CLOCK),
                                 clock_max, lws->clock_text);
  if (lws->date_text[0])
    (void)lws_text_draw_right(&c, LWS_FONT_MONO, date_px,
                              REF_DATE_RIGHT * s, REF_DATE_Y * s,
                              lws_rgb(COLOR_DATE), lws->date_text);
}

/* ----------------------------------------------------------- state changes */

void lws_overview_enter(struct lws *lws) {
  if (!lws)
    return;
  reset_touch();
  g_pointer_valid = false;
  lws->overview = true;
  lws->scroll = 0.0;
  lws->selected = default_selection(lws);
  lws_ui_second(lws); /* fill clock_text/date_text before the first frame */
  lws_focus_refresh(lws);
  lws_schedule_repaint(lws);
}

void lws_overview_leave(struct lws *lws, bool activate_selected) {
  if (!lws)
    return;
  reset_touch();
  g_pointer_valid = false;

  if (activate_selected) {
    struct lws_toplevel *target = NULL;
    if (lws_task_count(lws) > 0) {
      target = lws->selected;
      if (!target || lws_task_index(lws, target) < 0)
        target = default_selection(lws);
    }
    if (target) {
      /* core's lws_activate_toplevel clears overview/selected/scroll, moves the
       * target to the MRU head, sends configures, refreshes focus and repaints.
       * It is called with the overview state still intact so core owns that
       * transition. */
      lws_activate_toplevel(lws, target);
      if (!lws->overview) {
        return;
      }
      /* Activation was refused (e.g. the task just vanished): leave anyway
       * instead of stranding the user in the overview. */
    }
  }

  const bool was_overview = lws->overview;
  lws->overview = false;
  lws->selected = NULL;
  lws->scroll = 0.0;
  if (was_overview) {
    lws_focus_refresh(lws);
    lws_schedule_repaint(lws);
  }
}

void lws_overview_task_removed(struct lws *lws, struct lws_toplevel *t) {
  /* t is only compared against the list by core before this call; never
   * dereference it here, it may be mid-teardown. */
  (void)t;
  if (!lws || !lws->overview)
    return;
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  /* Re-select the active window (or the first task); this also handles the
   * case where the removed task was the selected one. */
  lws->selected = default_selection(lws);
  const int idx = lws->selected ? lws_task_index(lws, lws->selected) : -1;
  clamp_scroll(lws, &layout);
  ensure_visible(lws, &layout, idx);
  lws_schedule_repaint(lws);
}

/* ------------------------------------------------------------------ input */

void lws_overview_key(struct lws *lws, uint32_t code, bool pressed) {
  if (!lws || !lws->overview || !pressed)
    return; /* releases (and repeats arriving as releases) never act */
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  int idx = ensure_selection(lws);

  switch (code) {
  case KEY_LEFT:
  case KEY_RIGHT:
  case KEY_UP:
  case KEY_DOWN: {
    if (idx < 0)
      return;
    const int count = lws_task_count(lws);
    const int cols = layout.cols;
    const int col = idx % cols;
    const int row = idx / cols;
    int next = idx;
    switch (code) {
    case KEY_LEFT:
      if (col > 0)
        next = idx - 1;
      break;
    case KEY_RIGHT:
      if (col + 1 < cols && idx + 1 < count)
        next = idx + 1;
      break;
    case KEY_UP:
      if (row > 0)
        next = idx - cols;
      break;
    case KEY_DOWN:
      if (idx + cols < count)
        next = idx + cols;
      break;
    default:
      break;
    }
    struct lws_toplevel *t = lws_task_at(lws, next);
    if (t) {
      lws->selected = t;
      ensure_visible(lws, &layout, next);
    }
    lws_schedule_repaint(lws);
    break;
  }
  case KEY_ENTER:
  case KEY_KPENTER:
    lws_overview_leave(lws, true);
    break;
  case KEY_ESC:
  case KEY_BACK:
    lws_overview_leave(lws, false);
    break;
  default:
    /* Ctrl+End/KEY_END, modifiers and everything else are ignored here. */
    break;
  }
}

void lws_overview_pointer_motion(struct lws *lws, double x, double y) {
  if (!lws || !lws->overview)
    return;
  const bool changed = !g_pointer_valid || x != g_pointer_x || y != g_pointer_y;
  g_pointer_x = x;
  g_pointer_y = y;
  g_pointer_valid = true;
  if (changed)
    lws_schedule_repaint(lws);
}

void lws_overview_pointer_button(struct lws *lws, uint32_t button, bool pressed) {
  if (!lws || !lws->overview)
    return;
  if (!pressed || button != BTN_LEFT)
    return; /* mouse clicks act on press */
  double x, y;
  if (lws->pointer_visible) {
    /* seat updates pointer_x/y before forwarding pointer events */
    x = lws->pointer_x;
    y = lws->pointer_y;
  } else if (g_pointer_valid) {
    x = g_pointer_x;
    y = g_pointer_y;
  } else {
    x = lws->pointer_x;
    y = lws->pointer_y;
  }
  handle_tap(lws, x, y);
}

void lws_overview_pointer_axis(struct lws *lws, double delta) {
  if (!lws || !lws->overview || delta == 0.0)
    return;
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  const double before = lws->scroll;
  /* seat reports delta in pixels (15 per wheel notch), positive down. */
  lws->scroll += delta * 4.0 * layout.scale;
  clamp_scroll(lws, &layout);
  if (lws->scroll != before)
    lws_schedule_repaint(lws);
}

void lws_overview_touch_down(struct lws *lws, int32_t id, double x, double y) {
  if (!lws || !lws->overview)
    return;
  if (g_touch.id != -1)
    return; /* one active touch only; additional fingers are ignored */
  g_touch.id = id;
  g_touch.start_x = x;
  g_touch.start_y = y;
  g_touch.start_scroll = lws->scroll;
  g_touch.dragging = false;
}

void lws_overview_touch_motion(struct lws *lws, int32_t id, double x,
                               double y) {
  if (!lws || !lws->overview || g_touch.id != id)
    return;
  struct lws_layout layout;
  lws_overview_layout(lws, &layout);
  if (!g_touch.dragging) {
    const double dx = x - g_touch.start_x;
    const double dy = y - g_touch.start_y;
    const double threshold = 12.0 * layout.scale;
    if (dx * dx + dy * dy > threshold * threshold)
      g_touch.dragging = true;
  }
  if (g_touch.dragging) {
    const double before = lws->scroll;
    const double wanted =
        g_touch.start_scroll - (y - g_touch.start_y);
    lws->scroll = clampd(wanted, 0.0, grid_max_scroll(lws, &layout));
    if (lws->scroll != before)
      lws_schedule_repaint(lws);
  }
}

void lws_overview_touch_up(struct lws *lws, int32_t id) {
  if (!lws || !lws->overview || g_touch.id != id)
    return;
  const bool was_drag = g_touch.dragging;
  const double start_x = g_touch.start_x;
  const double start_y = g_touch.start_y;
  g_touch.id = -1;
  g_touch.dragging = false;

  if (was_drag) {
    /* A drag is a scroll, never a tap; just make sure the offset is legal. */
    struct lws_layout layout;
    lws_overview_layout(lws, &layout);
    clamp_scroll(lws, &layout);
    lws_schedule_repaint(lws);
    return;
  }
  /* A tap acts where the finger went down (close box or cell). */
  handle_tap(lws, start_x, start_y);
}
