/* Output backend: a headless composition canvas and the Android
 * ANativeWindow scanout path.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <stdlib.h>
#include <string.h>

#ifdef __ANDROID__
#include "android_display.h"
#endif

#define LWS_MAX_OUTPUT_PIXELS (8192LL * 8192LL)

static bool output_alloc_canvas(struct lws *lws, int width, int height) {
  struct lws_output *out = &lws->output;
  if (width <= 0 || height <= 0)
    return false;
  if (width > 16384 || height > 16384)
    return false;
  if ((int64_t)width * (int64_t)height > LWS_MAX_OUTPUT_PIXELS)
    return false;

  uint32_t *pixels =
      calloc((size_t)width * (size_t)height, sizeof(uint32_t));
  if (!pixels)
    return false;

  out->width = width;
  out->height = height;
  out->stride = width;
  out->pixels = pixels;
  return true;
}

bool lws_output_init(struct lws *lws, void *native_window) {
  if (!lws)
    return false;

  struct lws_output *out = &lws->output;
  memset(out, 0, sizeof(*out));

  int width = lws->config.width;
  int height = lws->config.height;

#ifdef __ANDROID__
  if (native_window) {
    const struct lws_android_display *display = native_window;
    out->native_window = native_window;
    out->android = true;
    if (width <= 0 || height <= 0) {
      width = display->width;
      height = display->height;
    }
    if (width <= 0 || height <= 0) {
      width = 1080;
      height = 2400;
    }
  }
#else
  (void)native_window;
#endif

  if (width <= 0 || height <= 0) {
    width = 1080;
    height = 570;
  }
  if (!output_alloc_canvas(lws, width, height)) {
    out->native_window = NULL;
    out->android = false;
    return false;
  }

  /* On Android the layer was created with the composition size and
   * RGBA_8888 already; do not call ANativeWindow_setBuffersGeometry here,
   * which is known to upset some vendor window implementations. */
  return true;
}

bool lws_output_present(struct lws *lws) {
  if (!lws)
    return false;
  struct lws_output *out = &lws->output;
  if (!out->pixels || out->width <= 0 || out->height <= 0 || out->stride <= 0)
    return false;

#ifdef __ANDROID__
  if (out->android && out->native_window) {
    return lws_android_display_present(
        (struct lws_android_display *)out->native_window, out->pixels,
        out->width, out->height, out->stride);
  }
#endif

  /* Headless: the canvas is the output; nothing to scan out. */
  return true;
}

void lws_output_destroy(struct lws *lws) {
  if (!lws)
    return;
  struct lws_output *out = &lws->output;
  free(out->pixels);
  /* native_window is borrowed from main.c's lws_android_display; it is closed
   * after lws_destroy(). Never release it here. */
  memset(out, 0, sizeof(*out));
}
