/* wl_surface, wl_region and the wl_compositor global.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"
#include "dmabuf.h"
#include "extra_protocols.h"
#include "syncobj.h"

#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* Internal hook implemented in xdg.c; called after wl_surface state has been
 * applied by a commit. */
void lws_xdg_surface_commit(struct lws_surface *surface);

#define LWS_MAX_SURFACE_SIDE 8192
#define LWS_MAX_SURFACE_PIXELS 16777216ULL

static const struct wl_surface_interface surface_implementation;
static const struct wl_region_interface region_implementation;
static void surface_resource_destroy(struct wl_resource *resource);

/* ---- pending wl_buffer lifetime guard ------------------------------------ */

/* attach stores a wl_buffer until the next commit. A client is allowed to
 * destroy a buffer (even a pending one, though the result is unspecified); a
 * destroy listener keeps pending_buffer from ever dangling. */
struct pending_guard {
  struct wl_listener listener;
  struct lws_surface *surface;
  struct wl_resource *buffer;
  struct wl_list link;
};

static struct wl_list pending_guards;
static bool pending_guards_ready;

static void pending_guards_init(void) {
  if (!pending_guards_ready) {
    wl_list_init(&pending_guards);
    pending_guards_ready = true;
  }
}

static void pending_guard_buffer_gone(struct wl_listener *listener,
                                      void *data) {
  (void)data;
  struct pending_guard *guard =
      wl_container_of(listener, guard, listener);
  if (guard->surface) {
    if (guard->surface->pending_buffer == guard->buffer) {
      guard->surface->pending_buffer = NULL;
      guard->surface->pending_attach = false;
    }
  }
  wl_list_remove(&guard->listener.link);
  guard->listener.link.next = NULL;
  guard->listener.link.prev = NULL;
  wl_list_remove(&guard->link);
  free(guard);
}

static void pending_guard_remove_for_surface(struct lws_surface *surface) {
  if (!surface || !pending_guards_ready)
    return;
  struct pending_guard *guard, *next;
  wl_list_for_each_safe(guard, next, &pending_guards, link) {
    if (guard->surface != surface)
      continue;
    wl_list_remove(&guard->listener.link);
    guard->listener.link.next = NULL;
    guard->listener.link.prev = NULL;
    wl_list_remove(&guard->link);
    free(guard);
  }
}

static void pending_guard_add(struct lws_surface *surface,
                              struct wl_resource *buffer) {
  if (!surface || !buffer)
    return;
  pending_guards_init();
  struct pending_guard *guard = calloc(1, sizeof(*guard));
  if (!guard)
    return;
  guard->surface = surface;
  guard->buffer = buffer;
  guard->listener.notify = pending_guard_buffer_gone;
  wl_list_insert(&pending_guards, &guard->link);
  wl_resource_add_destroy_listener(buffer, &guard->listener);
}

/* ---- frame callback wrappers --------------------------------------------- */

/* lws_frame_callback in lws.h has no surface/commit state; wrap it. */
struct callback_wrap {
  struct lws_frame_callback cb;
  struct lws_surface *surface;
  bool committed; /* becomes true on the wl_surface.commit after frame() */
};

static void callback_resource_destroy(struct wl_resource *resource) {
  struct callback_wrap *wrap = wl_resource_get_user_data(resource);
  if (!wrap)
    return;
  wrap->cb.resource = NULL;
  if (wrap->cb.link.next)
    wl_list_remove(&wrap->cb.link);
  wrap->cb.link.next = NULL;
  wrap->cb.link.prev = NULL;
  free(wrap);
}

/* ---- pixel conversion / transforms --------------------------------------- */

static uint32_t shm_pixel_to_rgba(uint32_t pixel, uint32_t format) {
  uint32_t a;
  if (format == WL_SHM_FORMAT_XRGB8888)
    a = 0xFF;
  else
    a = (pixel >> 24) & 0xFFu;
  uint32_t r = (pixel >> 16) & 0xFFu;
  uint32_t g = (pixel >> 8) & 0xFFu;
  uint32_t b = pixel & 0xFFu;
  if (a == 0) {
    r = g = b = 0;
  } else if (a < 0xFF) {
    /* wl_shm alpha is premultiplied; clamp so source-over blending stays
     * well-formed even if a client sent slightly out-of-range premultiplied
     * values. */
    if (r > a)
      r = a;
    if (g > a)
      g = a;
    if (b > a)
      b = a;
  }
  return (a << 24) | (b << 16) | (g << 8) | r;
}

/* Apply the compositor-side inverse of a wl_output transform to an image.
 * The caller's buffer transform says how the client rotated the buffer; the
 * compositor rotates it back for display. */
static bool image_apply_transform(uint32_t **pixels, int *width, int *height,
                                  uint32_t transform) {
  if (!pixels || !*pixels || !width || !height || *width <= 0 || *height <= 0)
    return false;
  if (transform == WL_OUTPUT_TRANSFORM_NORMAL)
    return true;

  const int sw = *width;
  const int sh = *height;
  int dw, dh;
  switch (transform) {
  case WL_OUTPUT_TRANSFORM_90:
  case WL_OUTPUT_TRANSFORM_270:
  case WL_OUTPUT_TRANSFORM_FLIPPED_90:
  case WL_OUTPUT_TRANSFORM_FLIPPED_270:
    dw = sh;
    dh = sw;
    break;
  default:
    dw = sw;
    dh = sh;
    break;
  }
  if (dw <= 0 || dh <= 0 ||
      (int64_t)dw * (int64_t)dh > (int64_t)LWS_MAX_SURFACE_PIXELS)
    return false;

  uint32_t *dst = malloc((size_t)dw * (size_t)dh * sizeof(uint32_t));
  if (!dst)
    return false;
  const uint32_t *src = *pixels;
  for (int sy = 0; sy < sh; sy++) {
    for (int sx = 0; sx < sw; sx++) {
      int dx, dy;
      switch (transform) {
      case WL_OUTPUT_TRANSFORM_90:
        dx = sh - 1 - sy;
        dy = sx;
        break;
      case WL_OUTPUT_TRANSFORM_180:
        dx = sw - 1 - sx;
        dy = sh - 1 - sy;
        break;
      case WL_OUTPUT_TRANSFORM_270:
        dx = sy;
        dy = sw - 1 - sx;
        break;
      case WL_OUTPUT_TRANSFORM_FLIPPED:
        dx = sw - 1 - sx;
        dy = sy;
        break;
      case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        dx = sy;
        dy = sx;
        break;
      case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        dx = sx;
        dy = sh - 1 - sy;
        break;
      case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        dx = sh - 1 - sy;
        dy = sw - 1 - sx;
        break;
      default:
        dx = sx;
        dy = sy;
        break;
      }
      dst[(size_t)dy * (size_t)dw + (size_t)dx] =
          src[(size_t)sy * (size_t)sw + (size_t)sx];
    }
  }
  free(*pixels);
  *pixels = dst;
  *width = dw;
  *height = dh;
  return true;
}

static uint32_t transform_inverse_for_compositor(uint32_t transform) {
  /* inverse of the inverse-rotation applied by image_apply_transform; the
   * flipped variants are involutions in that representation. */
  switch (transform) {
  case WL_OUTPUT_TRANSFORM_90:
    return WL_OUTPUT_TRANSFORM_270;
  case WL_OUTPUT_TRANSFORM_270:
    return WL_OUTPUT_TRANSFORM_90;
  default:
    return transform;
  }
}

/* Import a linear single-plane dmabuf into the CPU image. Used when the
 * display backend cannot forward dmabufs to a parent (DRM/headless, or nested
 * on a parent without dmabuf support). Linear 32-bit RGB formats are converted
 * to Lws's 0xAABBGGRR memory order; tiled/compressed/YUV dmabufs are rejected
 * (the software feedback advertises only linear RGB). */
static bool surface_import_dmabuf_software(struct lws_surface *surface,
                                           struct lws_dmabuf_buffer *buf) {
  if (!surface || !buf || buf->nplanes != 1 || buf->fds[0] < 0)
    return false;
  if (buf->width <= 0 || buf->height <= 0 ||
      buf->width > LWS_MAX_SURFACE_SIDE || buf->height > LWS_MAX_SURFACE_SIDE)
    return false;
  if ((uint64_t)buf->width * (uint64_t)buf->height > LWS_MAX_SURFACE_PIXELS)
    return false;
  /* Explicit LINEAR is guaranteed row-major. Legacy clients often send the
   * implicit modifier even when only LINEAR was advertised; try those too,
   * which works when the exporter allocated a linear buffer. */
  if (buf->modifier != (uint64_t)DRM_FORMAT_MOD_LINEAR &&
      buf->modifier != (uint64_t)DRM_FORMAT_MOD_INVALID)
    return false;
  const size_t stride = buf->planes[0].stride;
  if (stride < (size_t)buf->width * 4u ||
      stride > (size_t)buf->width * 16u + 4096u)
    return false;
  const size_t offset = buf->planes[0].offset;
  if (offset > 16u * 1024u * 1024u)
    return false;
  const size_t map_len = offset + stride * (size_t)buf->height;
  if (map_len == 0 || map_len > 512u * 1024u * 1024u)
    return false;
  void *map = mmap(NULL, map_len, PROT_READ, MAP_SHARED, buf->fds[0], 0);
  if (map == MAP_FAILED)
    return false;
  const uint8_t *base = (const uint8_t *)map + offset;
  uint32_t *out = malloc((size_t)buf->width * (size_t)buf->height *
                         sizeof(uint32_t));
  if (!out) {
    munmap(map, map_len);
    return false;
  }
  for (int y = 0; y < buf->height; y++) {
    const uint32_t *src =
        (const uint32_t *)(const void *)(base + (size_t)y * stride);
    uint32_t *dst = out + (size_t)y * (size_t)buf->width;
    for (int x = 0; x < buf->width; x++) {
      const uint32_t p = src[x];
      uint32_t q;
      switch (buf->format) {
      case DRM_FORMAT_ARGB8888:
        q = (p & 0xff00ff00u) | ((p & 0x000000ffu) << 16) |
            ((p & 0x00ff0000u) >> 16);
        break;
      case DRM_FORMAT_XRGB8888:
        q = 0xff000000u | (p & 0x0000ff00u) | ((p & 0x000000ffu) << 16) |
            ((p & 0x00ff0000u) >> 16);
        break;
      case DRM_FORMAT_ABGR8888:
        q = p;
        break;
      case DRM_FORMAT_XBGR8888:
        q = p | 0xff000000u;
        break;
      default:
        free(out);
        munmap(map, map_len);
        return false;
      }
      dst[x] = q;
    }
  }
  munmap(map, map_len);
  int out_w = buf->width, out_h = buf->height;
  if (surface->buffer_transform != WL_OUTPUT_TRANSFORM_NORMAL &&
      !image_apply_transform(&out, &out_w, &out_h,
                             surface->buffer_transform)) {
    free(out);
    return false;
  }
  free(surface->image);
  surface->image = out;
  surface->image_w = out_w;
  surface->image_h = out_h;
  surface->image_serial++;
  return true;
}

/* ---- public surface API --------------------------------------------------- */

bool lws_surface_fallback_software(struct lws_surface *surface) {
  if (!surface || surface->destroyed || !surface->dmabuf)
    return false;
  struct lws_dmabuf_buffer *dmabuf = surface->dmabuf;
  struct lws_sync_commit *sc = lws_syncobj_surface_commit_ref(surface);
  if (sc)
    (void)lws_sync_commit_wait_acquire(sc, 2000000000LL);
  bool ok = surface_import_dmabuf_software(surface, dmabuf);
  if (sc) {
    (void)lws_sync_commit_signal_release(sc);
    lws_sync_commit_unref(sc);
  }
  lws_dmabuf_surface_clear(surface);
  if (ok)
    surface->has_content = true;
  return ok;
}

bool lws_surface_copy_buffer(struct lws_surface *surface,
                             struct wl_resource *buffer) {
  if (!surface || surface->destroyed || !buffer)
    return false;
  uint32_t solid = 0;
  if (lws_single_pixel_buffer_color(buffer, &solid)) {
    uint32_t *one = malloc(sizeof(uint32_t));
    if (!one)
      return false;
    one[0] = solid;
    free(surface->image);
    surface->image = one;
    surface->image_w = 1;
    surface->image_h = 1;
    surface->image_serial++;
    return true;
  }
  struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
  if (!shm)
    return false;

  const int width = wl_shm_buffer_get_width(shm);
  const int height = wl_shm_buffer_get_height(shm);
  const int stride = wl_shm_buffer_get_stride(shm);
  const uint32_t format = wl_shm_buffer_get_format(shm);

  if (width <= 0 || height <= 0 || width > LWS_MAX_SURFACE_SIDE ||
      height > LWS_MAX_SURFACE_SIDE)
    return false;
  if ((uint64_t)width * (uint64_t)height > LWS_MAX_SURFACE_PIXELS)
    return false;
  if ((int64_t)stride < (int64_t)width * 4)
    return false;
  if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)
    return false;

  uint32_t *pixels = malloc((size_t)width * (size_t)height * sizeof(uint32_t));
  if (!pixels)
    return false;

  wl_shm_buffer_begin_access(shm);
  const uint8_t *data = wl_shm_buffer_get_data(shm);
  if (!data) {
    wl_shm_buffer_end_access(shm);
    free(pixels);
    return false;
  }
  for (int y = 0; y < height; y++) {
    const uint32_t *src =
        (const uint32_t *)(const void *)(data + (size_t)y * (size_t)stride);
    uint32_t *dst = pixels + (size_t)y * (size_t)width;
    for (int x = 0; x < width; x++)
      dst[x] = shm_pixel_to_rgba(src[x], format);
  }
  wl_shm_buffer_end_access(shm);

  int out_w = width;
  int out_h = height;
  uint32_t *out = pixels;
  if (surface->buffer_transform != WL_OUTPUT_TRANSFORM_NORMAL) {
    if (!image_apply_transform(&out, &out_w, &out_h,
                               surface->buffer_transform)) {
      free(out);
      return false;
    }
  }

  free(surface->image);
  surface->image = out;
  surface->image_w = out_w;
  surface->image_h = out_h;
  surface->image_serial++;
  return true;
}

void lws_surface_clear_image(struct lws_surface *surface) {
  if (!surface)
    return;
  free(surface->image);
  surface->image = NULL;
  surface->image_w = 0;
  surface->image_h = 0;
  surface->image_serial++;
}

bool lws_surface_visible(const struct lws_surface *surface) {
  if (!surface || surface->destroyed || !surface->lws)
    return false;
  const struct lws *lws = surface->lws;
  if (lws->overview || !lws->active)
    return false;
  const struct lws_toplevel *t = lws->active;
  if (!t->mapped || t->dead || !t->surface)
    return false;
  /* The active window tree includes its subsurface descendants. */
  for (const struct lws_surface *s = surface; s; s = s->parent)
    if (s == t->surface)
      return true;
  return false;
}

void lws_surface_send_frame_callbacks(struct lws_surface *surface) {
  if (!surface || surface->destroyed)
    return;
  if (!lws_surface_visible(surface))
    return;

  struct callback_wrap *wrap, *next;
  wl_list_for_each_safe(wrap, next, &surface->callbacks, cb.link) {
    if (!wrap->committed)
      continue;
    wl_list_remove(&wrap->cb.link);
    wrap->cb.link.next = NULL;
    wrap->cb.link.prev = NULL;
    struct wl_resource *resource = wrap->cb.resource;
    wrap->cb.resource = NULL;
    if (resource) {
      wl_callback_send_done(resource, (uint32_t)lws_now_ms());
      /* done is a destructor event; destroy the callback object. */
      wl_resource_destroy(resource);
    } else {
      free(wrap);
    }
  }
}

void lws_surface_set_buffer(struct lws_surface *surface,
                            struct wl_resource *buffer) {
  if (!surface || surface->destroyed)
    return;
  pending_guard_remove_for_surface(surface);
  surface->pending_buffer = buffer;
  surface->pending_attach = true;
  if (buffer)
    pending_guard_add(surface, buffer);
}

void lws_surface_commit(struct lws_surface *surface) {
  if (!surface || surface->destroyed || !surface->lws)
    return;
  struct lws *lws = surface->lws;

  /* Validate pending explicit-sync points against the pending buffer and
   * record the committed sync state. On a protocol error the commit is
   * rejected (the client connection will be closed). */
  if (!lws_syncobj_commit(surface))
    return;

  /* Frame callbacks requested before this commit become eligible on it. */
  struct callback_wrap *wrap;
  wl_list_for_each(wrap, &surface->callbacks, cb.link) wrap->committed = true;

  const uint32_t old_transform = surface->buffer_transform;
  if (surface->pending_transform_set) {
    surface->buffer_transform = surface->pending_transform;
    surface->pending_transform_set = false;
  }
  surface->pending_transform = surface->buffer_transform;

  if (surface->pending_scale_set) {
    surface->buffer_scale = surface->pending_scale;
    surface->pending_scale_set = false;
  }
  surface->pending_scale = surface->buffer_scale;

  bool attached = false;
  if (surface->pending_attach) {
    struct wl_resource *buffer = surface->pending_buffer;
    surface->pending_buffer = NULL;
    surface->pending_attach = false;
    pending_guard_remove_for_surface(surface);
    attached = true;
    struct lws_dmabuf_buffer *dmabuf =
        buffer ? lws_dmabuf_from_resource(buffer) : NULL;
    if (dmabuf) {
      if (lws->backend &&
          (lws->backend->sync_dmabufs || lws->backend->scanout_dmabufs)) {
        /* GPU memory: forward it to the display backend (nested parent GPU
         * subsurface or DRM direct scanout); no CPU copy and no immediate
         * release. A DRM backend that cannot scan out falls back to
         * lws_surface_fallback_software() during repaint. */
        lws_dmabuf_surface_set(surface, dmabuf);
        lws_surface_clear_image(surface);
      } else {
        /* No dmabuf-capable parent: import linear RGB into the CPU canvas and
         * release the client buffer immediately after the copy. Explicit sync
         * points are bridged on the CPU: wait acquire before reading, signal
         * release after the copy (bounded so a broken fence cannot wedge the
         * event loop). */
        struct lws_sync_commit *sc =
            lws_syncobj_surface_commit_ref(surface);
        if (sc)
          (void)lws_sync_commit_wait_acquire(sc, 2000000000LL);
        lws_dmabuf_surface_clear(surface);
        lws_surface_clear_image(surface);
        (void)surface_import_dmabuf_software(surface, dmabuf);
        lws_dmabuf_surface_set(surface, dmabuf);
        lws_dmabuf_surface_clear(surface);
        if (sc) {
          (void)lws_sync_commit_signal_release(sc);
          lws_sync_commit_unref(sc);
        }
      }
      surface->has_content = true;
    } else {
      lws_dmabuf_surface_clear(surface);
      if (!buffer) {
        /* attach(NULL) + commit unmaps the surface. */
        lws_surface_clear_image(surface);
        surface->has_content = false;
      } else {
        (void)lws_surface_copy_buffer(surface, buffer);
        surface->has_content = (surface->image != NULL);
        wl_buffer_send_release(buffer);
      }
    }
  }

  /* A buffer transform change without a new buffer re-transforms the last
   * committed image instead of leaving it stale. */
  if (!attached && surface->image &&
      surface->buffer_transform != old_transform) {
    const uint32_t old_inverse =
        transform_inverse_for_compositor(old_transform);
    if (old_inverse != WL_OUTPUT_TRANSFORM_NORMAL)
      (void)image_apply_transform(&surface->image, &surface->image_w,
                                  &surface->image_h, old_inverse);
    if (surface->buffer_transform != WL_OUTPUT_TRANSFORM_NORMAL)
      (void)image_apply_transform(&surface->image, &surface->image_w,
                                  &surface->image_h,
                                  surface->buffer_transform);
  }

  lws_viewport_commit(surface);
  lws_subsurface_commit(surface);
  if (surface->subsurface)
    lws_subsurface_child_commit(surface);

  /* xdg.c applies title/app_id/icon state, sends initial configure and
   * maps/unmaps the toplevel. */
  lws_xdg_surface_commit(surface);

  if (lws_surface_visible(surface))
    lws_schedule_repaint(lws);
}

void lws_surface_destroy(struct lws_surface *surface) {
  if (!surface || surface->destroyed)
    return;
  struct lws *lws = surface->lws;
  surface->destroyed = true;

  struct lws_toplevel *t = surface->toplevel;
  surface->toplevel = NULL;
  if (t) {
    if (t->surface == surface)
      t->surface = NULL;
    t->dead = true;
    t->mapped = false;
    if (t->lws)
      lws_xdg_toplevel_unmapped(t);
  }

  if (lws && surface->resource)
    lws_seat_surface_gone(lws, surface);

  pending_guard_remove_for_surface(surface);
  lws_syncobj_surface_destroyed(surface);
  lws_dmabuf_surface_destroyed(surface);
  if (lws && lws->backend && lws->backend->dmabuf_surface_gone)
    lws->backend->dmabuf_surface_gone(lws->backend, surface);
  lws_viewport_surface_destroyed(surface);
  lws_subsurface_surface_destroyed(surface);
  lws_extra_surface_gone(surface);

  struct callback_wrap *wrap, *next;
  wl_list_for_each_safe(wrap, next, &surface->callbacks, cb.link) {
    wl_list_remove(&wrap->cb.link);
    wrap->cb.link.next = NULL;
    wrap->cb.link.prev = NULL;
    struct wl_resource *resource = wrap->cb.resource;
    wrap->cb.resource = NULL;
    if (resource)
      wl_resource_destroy(resource);
    else
      free(wrap);
  }

  if (surface->link.next)
    wl_list_remove(&surface->link);
  free(surface->image);
  surface->image = NULL;
  surface->image_w = 0;
  surface->image_h = 0;
  surface->resource = NULL;
  free(surface);
}

struct lws_surface *lws_surface_create(struct lws *lws,
                                       struct wl_resource *resource) {
  if (!lws || !resource)
    return NULL;
  struct lws_surface *surface = calloc(1, sizeof(*surface));
  if (!surface)
    return NULL;
  surface->lws = lws;
  surface->resource = resource;
  surface->buffer_scale = 1;
  surface->buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;
  wl_list_init(&surface->callbacks);
  wl_list_init(&surface->children);
  wl_list_init(&surface->presentation_feedbacks);
  wl_list_insert(&lws->surfaces, &surface->link);
  wl_resource_set_implementation(resource, &surface_implementation, surface,
                                 surface_resource_destroy);
  return surface;
}

/* ---- wl_surface requests -------------------------------------------------- */

static void surface_resource_destroy(struct wl_resource *resource);
static void surface_destroy(struct wl_client *client,
                            struct wl_resource *resource);
static void surface_attach(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y);
static void surface_damage(struct wl_client *client,
                           struct wl_resource *resource, int32_t x, int32_t y,
                           int32_t width, int32_t height);
static void surface_frame(struct wl_client *client,
                          struct wl_resource *resource, uint32_t callback);
static void surface_set_opaque_region(struct wl_client *client,
                                      struct wl_resource *resource,
                                      struct wl_resource *region);
static void surface_set_input_region(struct wl_client *client,
                                     struct wl_resource *resource,
                                     struct wl_resource *region);
static void surface_commit(struct wl_client *client,
                           struct wl_resource *resource);
static void surface_set_buffer_transform(struct wl_client *client,
                                         struct wl_resource *resource,
                                         int32_t transform);
static void surface_set_buffer_scale(struct wl_client *client,
                                     struct wl_resource *resource,
                                     int32_t scale);
static void surface_damage_buffer(struct wl_client *client,
                                  struct wl_resource *resource, int32_t x,
                                  int32_t y, int32_t width, int32_t height);
static void surface_offset(struct wl_client *client,
                           struct wl_resource *resource, int32_t x,
                           int32_t y);

static const struct wl_surface_interface surface_implementation = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

static void surface_resource_destroy(struct wl_resource *resource) {
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (surface)
    lws_surface_destroy(surface);
}

static void surface_destroy(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y) {
  (void)client;
  (void)x;
  (void)y;
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (surface)
    lws_surface_set_buffer(surface, buffer);
}

static void surface_damage(struct wl_client *client,
                           struct wl_resource *resource, int32_t x, int32_t y,
                           int32_t width, int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
  /* Full-surface composition; damage is advisory only. */
}

static void surface_frame(struct wl_client *client,
                          struct wl_resource *resource, uint32_t callback) {
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (!surface || surface->destroyed) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                           "frame request on a destroyed surface");
    return;
  }
  struct callback_wrap *wrap = calloc(1, sizeof(*wrap));
  if (!wrap) {
    wl_client_post_no_memory(client);
    return;
  }
  struct wl_resource *cres =
      wl_resource_create(client, &wl_callback_interface, 1, callback);
  if (!cres) {
    wl_client_post_no_memory(client);
    free(wrap);
    return;
  }
  wrap->surface = surface;
  wrap->committed = false;
  wrap->cb.resource = cres;
  wl_resource_set_implementation(cres, NULL, wrap, callback_resource_destroy);
  /* Callbacks are delivered in request order. */
  wl_list_insert(surface->callbacks.prev, &wrap->cb.link);
}

static void surface_set_opaque_region(struct wl_client *client,
                                      struct wl_resource *resource,
                                      struct wl_resource *region) {
  (void)client;
  (void)resource;
  (void)region;
}

static void surface_set_input_region(struct wl_client *client,
                                     struct wl_resource *resource,
                                     struct wl_resource *region) {
  (void)client;
  (void)resource;
  (void)region;
}

static void surface_commit(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (surface)
    lws_surface_commit(surface);
}

static void surface_set_buffer_transform(struct wl_client *client,
                                         struct wl_resource *resource,
                                         int32_t transform) {
  (void)client;
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (!surface)
    return;
  if (transform < 0 || transform > 7) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM,
                           "invalid buffer transform %d", transform);
    return;
  }
  surface->pending_transform = (uint32_t)transform;
  surface->pending_transform_set = true;
}

static void surface_set_buffer_scale(struct wl_client *client,
                                     struct wl_resource *resource,
                                     int32_t scale) {
  (void)client;
  struct lws_surface *surface = wl_resource_get_user_data(resource);
  if (!surface)
    return;
  if (scale <= 0 || scale > 64) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE,
                           "invalid buffer scale %d", scale);
    return;
  }
  surface->pending_scale = scale;
  surface->pending_scale_set = true;
}

static void surface_damage_buffer(struct wl_client *client,
                                  struct wl_resource *resource, int32_t x,
                                  int32_t y, int32_t width, int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static void surface_offset(struct wl_client *client,
                           struct wl_resource *resource, int32_t x,
                           int32_t y) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
}

/* ---- wl_region requests --------------------------------------------------- */

static void region_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void region_add(struct wl_client *client, struct wl_resource *resource,
                       int32_t x, int32_t y, int32_t width, int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static void region_subtract(struct wl_client *client,
                            struct wl_resource *resource, int32_t x,
                            int32_t y, int32_t width, int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static const struct wl_region_interface region_implementation = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

/* ---- wl_compositor requests and global ------------------------------------ */

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  int version = wl_resource_get_version(resource);
  if (version < 1)
    version = 1;
  if (version > 4)
    version = 4;
  struct wl_resource *sres =
      wl_resource_create(client, &wl_surface_interface, version, id);
  if (!sres) {
    wl_client_post_no_memory(client);
    return;
  }
  if (!lws_surface_create(lws, sres)) {
    wl_resource_destroy(sres);
    wl_client_post_no_memory(client);
  }
}

static void compositor_create_region(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t id) {
  (void)resource;
  /* wl_region is frozen at version 1; wl_compositor itself is v4 here. */
  const int version = 1;
  struct wl_resource *rres =
      wl_resource_create(client, &wl_region_interface, version, id);
  if (!rres) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(rres, &region_implementation, NULL, NULL);
}

static const struct wl_compositor_interface compositor_implementation = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void compositor_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  struct lws *lws = data;
  if (!lws || !lws->display)
    return;
  int v = (int)version;
  if (v > 4)
    v = 4;
  if (v < 1)
    v = 1;
  struct wl_resource *res =
      wl_resource_create(client, &wl_compositor_interface, v, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &compositor_implementation, lws, NULL);
}

void lws_compositor_global_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  lws->wl_compositor = wl_global_create(lws->display, &wl_compositor_interface,
                                        4, lws, compositor_bind);
}
