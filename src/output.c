/* Output canvas and backend presentation.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"

#include <stdlib.h>
#include <string.h>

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

bool lws_output_init(struct lws *lws) {
  if (!lws)
    return false;

  struct lws_output *out = &lws->output;
  memset(out, 0, sizeof(*out));

  int width = lws->config.width;
  int height = lws->config.height;
  if (width <= 0 || height <= 0) {
    width = 1080;
    height = 570;
  }
  return output_alloc_canvas(lws, width, height);
}

bool lws_output_present(struct lws *lws) {
  if (!lws)
    return false;
  struct lws_output *out = &lws->output;
  if (!out->pixels || out->width <= 0 || out->height <= 0 || out->stride <= 0)
    return false;

  /* Headless has no backend; the canvas is the output. */
  if (!lws->backend || !lws->backend->present)
    return true;
  return lws->backend->present(lws->backend, out->pixels, out->width,
                               out->height, out->stride);
}

void lws_output_destroy(struct lws *lws) {
  if (!lws)
    return;
  struct lws_output *out = &lws->output;
  free(out->pixels);
  memset(out, 0, sizeof(*out));
}
