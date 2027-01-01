/* wlr-screencopy-unstable-v1: capture the Lws CPU canvas into wl_shm buffers.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"
#include "lws.h"

#include <wlr-screencopy-unstable-v1-server-protocol.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

struct screen_frame {
  struct lws *lws;
  struct wl_resource *resource;
  int x, y, width, height; /* region in output coordinates (clipped) */
  bool overlay_cursor;
  bool used;
  bool with_damage;
  struct wl_list link;
};

struct lws_screencopy_state {
  struct lws *lws;
  struct wl_list frames;
};

static struct lws_screencopy_state *state_of(struct lws *lws) {
  return lws ? (struct lws_screencopy_state *)lws->screencopy_state : NULL;
}

static void frame_resource_destroy(struct wl_resource *resource) {
  struct screen_frame *f = wl_resource_get_user_data(resource);
  if (!f)
    return;
  if (f->link.next) {
    wl_list_remove(&f->link);
    f->link.next = NULL;
    f->link.prev = NULL;
  }
  free(f);
}

static void frame_destroy_request(struct wl_client *client,
                                  struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static bool copy_frame(struct screen_frame *f, struct wl_resource *buffer) {
  struct lws *lws = f->lws;
  if (!buffer || !lws || !lws->output.pixels)
    return false;
  struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
  if (!shm)
    return false;
  const int bw = wl_shm_buffer_get_width(shm);
  const int bh = wl_shm_buffer_get_height(shm);
  const int bs = wl_shm_buffer_get_stride(shm);
  const uint32_t format = wl_shm_buffer_get_format(shm);
  if (bw != f->width || bh != f->height || bs < f->width * 4)
    return false;
  if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)
    return false;

  /* A DRM direct-scanout buffer is materialized into the surface image so the
   * captured frame matches the visible output; parent-displayed GPU content
   * remains outside the CPU canvas. */
  if (lws->backend && lws->backend->capture_prepare)
    lws->backend->capture_prepare(lws->backend);
  const bool old_no_cursor = lws->config.no_cursor;
  if (!f->overlay_cursor)
    lws->config.no_cursor = true;
  lws_render_frame(lws);
  lws->config.no_cursor = old_no_cursor;

  wl_shm_buffer_begin_access(shm);
  uint8_t *dst = wl_shm_buffer_get_data(shm);
  if (!dst) {
    wl_shm_buffer_end_access(shm);
    return false;
  }
  const uint32_t *src = lws->output.pixels;
  const int sstride = lws->output.stride;
  for (int y = 0; y < f->height; y++) {
    const uint32_t *srow =
        src + (size_t)(f->y + y) * (size_t)sstride + (size_t)f->x;
    uint32_t *drow = (uint32_t *)(void *)(dst + (size_t)y * (size_t)bs);
    for (int x = 0; x < f->width; x++) {
      const uint32_t p = srow[x]; /* memory order 0xAABBGGRR */
      uint32_t q = ((p & 0x000000ffu) << 16) | (p & 0x0000ff00u) |
                   ((p & 0x00ff0000u) >> 16);
      q |= (format == WL_SHM_FORMAT_XRGB8888) ? 0xff000000u
                                              : (p & 0xff000000u);
      drow[x] = q;
    }
  }
  wl_shm_buffer_end_access(shm);
  return true;
}

static void frame_send_ready(struct screen_frame *f) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  zwlr_screencopy_frame_v1_send_flags(f->resource, 0);
  if (f->with_damage)
    zwlr_screencopy_frame_v1_send_damage(f->resource, 0, 0,
                                         (uint32_t)f->width,
                                         (uint32_t)f->height);
  zwlr_screencopy_frame_v1_send_ready(
      f->resource, (uint32_t)((uint64_t)ts.tv_sec >> 32),
      (uint32_t)((uint64_t)ts.tv_sec & 0xffffffffu), (uint32_t)ts.tv_nsec);
}

static void frame_copy_common(struct wl_client *client,
                              struct wl_resource *resource,
                              struct wl_resource *buffer, bool with_damage) {
  (void)client;
  struct screen_frame *f = wl_resource_get_user_data(resource);
  if (!f)
    return;
  if (f->used) {
    wl_resource_post_error(resource,
                           ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED,
                           "frame already used for a copy");
    return;
  }
  f->used = true;
  f->with_damage = with_damage;
  if (!copy_frame(f, buffer)) {
    zwlr_screencopy_frame_v1_send_failed(resource);
    return;
  }
  frame_send_ready(f);
}

static void frame_copy(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *buffer) {
  frame_copy_common(client, resource, buffer, false);
}

static void frame_copy_with_damage(struct wl_client *client,
                                   struct wl_resource *resource,
                                   struct wl_resource *buffer) {
  frame_copy_common(client, resource, buffer, true);
}

static const struct zwlr_screencopy_frame_v1_interface frame_impl = {
    .copy = frame_copy,
    .destroy = frame_destroy_request,
    .copy_with_damage = frame_copy_with_damage,
};

static struct screen_frame *frame_create(struct lws *lws,
                                         struct wl_client *client,
                                         uint32_t id, int32_t x, int32_t y,
                                         int32_t width, int32_t height,
                                         bool overlay_cursor, int version) {
  struct lws_screencopy_state *st = state_of(lws);
  if (!st)
    return NULL;
  int ox = 0, oy = 0;
  int ow = lws->output.width, oh = lws->output.height;
  if (x > ox)
    ox = x;
  if (y > oy)
    oy = y;
  int x2 = x + width, y2 = y + height;
  if (x2 > ow)
    x2 = ow;
  if (y2 > oh)
    y2 = oh;
  if (x2 < ox)
    x2 = ox;
  if (y2 < oy)
    y2 = oy;
  struct screen_frame *f = calloc(1, sizeof(*f));
  if (!f)
    return NULL;
  f->lws = lws;
  f->x = ox;
  f->y = oy;
  f->width = x2 - ox;
  f->height = y2 - oy;
  f->overlay_cursor = overlay_cursor;
  f->resource = wl_resource_create(
      client, &zwlr_screencopy_frame_v1_interface, version, id);
  if (!f->resource) {
    free(f);
    return NULL;
  }
  wl_list_insert(st->frames.prev, &f->link);
  wl_resource_set_implementation(f->resource, &frame_impl, f,
                                 frame_resource_destroy);
  if (f->width <= 0 || f->height <= 0) {
    zwlr_screencopy_frame_v1_send_failed(f->resource);
    return f;
  }
  const uint32_t stride = (uint32_t)f->width * 4;
  zwlr_screencopy_frame_v1_send_buffer(f->resource, WL_SHM_FORMAT_XRGB8888,
                                       (uint32_t)f->width,
                                       (uint32_t)f->height, stride);
  if (version >= 3)
    zwlr_screencopy_frame_v1_send_buffer_done(f->resource);
  return f;
}

static void manager_capture_output(struct wl_client *client,
                                   struct wl_resource *resource, uint32_t frame,
                                   int32_t overlay_cursor,
                                   struct wl_resource *output) {
  (void)output;
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  if (!frame_create(lws, client, frame, 0, 0, lws->output.width,
                    lws->output.height, overlay_cursor != 0,
                    wl_resource_get_version(resource)))
    wl_client_post_no_memory(client);
}

static void manager_capture_output_region(
    struct wl_client *client, struct wl_resource *resource, uint32_t frame,
    int32_t overlay_cursor, struct wl_resource *output, int32_t x, int32_t y,
    int32_t width, int32_t height) {
  (void)output;
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  if (!frame_create(lws, client, frame, x, y, width, height,
                    overlay_cursor != 0, wl_resource_get_version(resource)))
    wl_client_post_no_memory(client);
}

static void manager_destroy(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwlr_screencopy_manager_v1_interface manager_impl = {
    .capture_output = manager_capture_output,
    .capture_output_region = manager_capture_output_region,
    .destroy = manager_destroy,
};

static void manager_bind(struct wl_client *client, void *data,
                         uint32_t version, uint32_t id) {
  uint32_t v = version < 3 ? version : 3;
  struct wl_resource *resource = wl_resource_create(
      client, &zwlr_screencopy_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &manager_impl, data, NULL);
}

void lws_screencopy_init(struct lws *lws) {
  if (!lws || !lws->display || lws->screencopy_state)
    return;
  struct lws_screencopy_state *st = calloc(1, sizeof(*st));
  if (!st)
    return;
  st->lws = lws;
  wl_list_init(&st->frames);
  lws->screencopy_state = (void *)st;
  if (!wl_global_create(lws->display, &zwlr_screencopy_manager_v1_interface, 3,
                        lws, manager_bind))
    lws_log(lws, "screencopy: could not create wlr-screencopy manager");
}

void lws_screencopy_destroy(struct lws *lws) {
  if (!lws || !lws->screencopy_state)
    return;
  struct lws_screencopy_state *st =
      (struct lws_screencopy_state *)lws->screencopy_state;
  struct screen_frame *f, *tmp;
  wl_list_for_each_safe(f, tmp, &st->frames, link) {
    wl_list_remove(&f->link);
    free(f);
  }
  lws->screencopy_state = NULL;
  free(st);
}
