/* Output backend: a headless composition canvas and the Android
 * ANativeWindow scanout path.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <stdlib.h>
#include <string.h>

#ifdef __ANDROID__
#include <android/native_window.h>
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
    out->native_window = native_window;
    out->android = true;
    if (width <= 0 || height <= 0) {
      const int nw = ANativeWindow_getWidth((ANativeWindow *)native_window);
      const int nh = ANativeWindow_getHeight((ANativeWindow *)native_window);
      if (nw > 0 && nh > 0) {
        width = nw;
        height = nh;
      }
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

#ifdef __ANDROID__
  if (out->android && out->native_window) {
    /* The helper layer is created RGBA_8888; make the buffer geometry match
     * the composition size so the lock below has the dimensions we expect. */
    if (ANativeWindow_setBuffersGeometry((ANativeWindow *)out->native_window,
                                         out->width, out->height,
                                         WINDOW_FORMAT_RGBA_8888) != 0) {
      lws_log(lws,
              "output: ANativeWindow_setBuffersGeometry(%dx%d) failed; "
              "continuing with the surface's current geometry",
              out->width, out->height);
    }
  }
#endif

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
    ANativeWindow *window = (ANativeWindow *)out->native_window;
    ANativeWindow_Buffer buffer;
    memset(&buffer, 0, sizeof(buffer));
    if (ANativeWindow_lock(window, &buffer, NULL) != 0) {
      lws_log(lws, "output: ANativeWindow_lock failed");
      return false;
    }

    if (buffer.bits && buffer.width > 0 && buffer.height > 0 &&
        buffer.stride >= buffer.width) {
      int copy_w = out->width < buffer.width ? out->width : buffer.width;
      int copy_h = out->height < buffer.height ? out->height : buffer.height;
      if (copy_w > buffer.stride)
        copy_w = buffer.stride;
      if (copy_w < 0)
        copy_w = 0;
      if (copy_h < 0)
        copy_h = 0;
      for (int y = 0; y < copy_h; y++) {
        uint32_t *dst = (uint32_t *)buffer.bits +
                        (size_t)y * (size_t)buffer.stride;
        const uint32_t *src =
            out->pixels + (size_t)y * (size_t)out->stride;
        memcpy(dst, src, (size_t)copy_w * sizeof(uint32_t));
      }
    }

    if (ANativeWindow_unlockAndPost(window) != 0) {
      lws_log(lws, "output: ANativeWindow_unlockAndPost failed");
      return false;
    }
    return true;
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
  /* native_window is borrowed from android.c, which releases it after
   * lws_destroy(). Never release it here. */
  memset(out, 0, sizeof(*out));
}
