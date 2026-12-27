/* zwp_linux_dmabuf_v1 (v3) server objects and GPU buffer ownership.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"
#include "dmabuf.h"
#include "linux-dmabuf-v1-server-protocol.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LWS_DMABUF_MAX_SIDE 8192
#define LWS_DMABUF_MAX_PIXELS 16777216ULL
#define LWS_DMABUF_MAX_PLANES 4

static struct wl_list g_buffers; /* lws_dmabuf_buffer.link */
static bool g_buffers_ready;

static void ensure_buffers_list(void) {
  if (!g_buffers_ready) {
    wl_list_init(&g_buffers);
    g_buffers_ready = true;
  }
}

static const struct wl_buffer_interface dmabuf_wl_buffer_impl;

/* ---- buffer reference / release management ------------------------------- */

static bool format_supported(struct lws *lws, uint32_t format,
                             uint64_t modifier) {
  if (!lws || !lws->backend || !lws->backend->dmabuf_formats)
    return false;
  for (size_t i = 0; i < lws->backend->dmabuf_format_count; i++) {
    const struct lws_dmabuf_format *f = &lws->backend->dmabuf_formats[i];
    if (f->format == format && f->modifier == modifier)
      return true;
  }
  return false;
}

static void dmabuf_maybe_free(struct lws_dmabuf_buffer *buf) {
  if (!buf)
    return;
  if (buf->refs > 0 || buf->backend_uses > 0 || buf->current_for ||
      buf->resource)
    return;
  wl_list_remove(&buf->link);
  buf->link.next = NULL;
  buf->link.prev = NULL;
  if (buf->fd >= 0)
    close(buf->fd);
  buf->fd = -1;
  free(buf);
}

static void dmabuf_maybe_release(struct lws_dmabuf_buffer *buf) {
  if (!buf || buf->release_sent || buf->resource_gone || !buf->resource)
    return;
  /* Held while the surface still considers this its current GPU image so the
   * backend can re-show it after overview/minimize without the client
   * overwriting it; released once replaced/hidden or after the backend has
   * finished with it. */
  if (buf->current_for || buf->backend_uses > 0)
    return;
  buf->release_sent = true;
  wl_buffer_send_release(buf->resource);
}

void lws_dmabuf_backend_acquired(struct lws_dmabuf_buffer *buf) {
  if (!buf)
    return;
  buf->refs++;
  buf->backend_uses++;
}

void lws_dmabuf_parent_released(struct lws_dmabuf_buffer *buf) {
  if (!buf)
    return;
  if (buf->backend_uses > 0)
    buf->backend_uses--;
  if (buf->refs > 0)
    buf->refs--;
  dmabuf_maybe_release(buf);
  dmabuf_maybe_free(buf);
}

struct lws_dmabuf_buffer *lws_dmabuf_from_resource(struct wl_resource *buffer) {
  if (!buffer || !g_buffers_ready)
    return NULL;
  struct lws_dmabuf_buffer *buf;
  wl_list_for_each(buf, &g_buffers, link) {
    if (buf->resource == buffer)
      return buf;
  }
  return NULL;
}

void lws_dmabuf_surface_set(struct lws_surface *surface,
                            struct lws_dmabuf_buffer *buf) {
  if (!surface || !buf)
    return;
  if (surface->dmabuf == buf)
    return;
  struct lws_dmabuf_buffer *old = surface->dmabuf;
  /* A client may re-attach a wl_buffer after it was released. Treat this as
   * a fresh presentation of the same buffer: its next release must be sent
   * again once it is replaced and the backend is done with it. */
  if (buf->release_sent)
    buf->release_sent = false;
  buf->refs++;
  buf->current_for = surface;
  surface->dmabuf = buf;
  if (old) {
    old->current_for = NULL;
    if (old->refs > 0)
      old->refs--;
    dmabuf_maybe_release(old);
    dmabuf_maybe_free(old);
  }
}

void lws_dmabuf_surface_clear(struct lws_surface *surface) {
  if (!surface || !surface->dmabuf)
    return;
  struct lws_dmabuf_buffer *old = surface->dmabuf;
  surface->dmabuf = NULL;
  old->current_for = NULL;
  if (old->refs > 0)
    old->refs--;
  dmabuf_maybe_release(old);
  dmabuf_maybe_free(old);
}

void lws_dmabuf_surface_destroyed(struct lws_surface *surface) {
  lws_dmabuf_surface_clear(surface);
}

/* ---- client wl_buffer ---------------------------------------------------- */

static void dmabuf_buffer_destroy_request(struct wl_client *client,
                                          struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_buffer_interface dmabuf_wl_buffer_impl = {
    .destroy = dmabuf_buffer_destroy_request,
};

static void dmabuf_buffer_resource_destroy(struct wl_resource *resource) {
  struct lws_dmabuf_buffer *buf = wl_resource_get_user_data(resource);
  if (!buf)
    return;
  buf->resource = NULL;
  buf->resource_gone = true;
  if (buf->refs > 0)
    buf->refs--;
  dmabuf_maybe_release(buf);
  dmabuf_maybe_free(buf);
}

/* ---- zwp_linux_buffer_params_v1 ------------------------------------------ */

struct dmabuf_params {
  struct lws *lws;
  struct wl_resource *resource;
  int fd;
  int nplanes;
  struct {
    bool set;
    uint32_t offset;
    uint32_t stride;
  } planes[LWS_DMABUF_MAX_PLANES];
  uint64_t modifier;
  bool used;
};

static void params_close_fd(struct dmabuf_params *p) {
  if (p && p->fd >= 0) {
    close(p->fd);
    p->fd = -1;
  }
}

static void params_resource_destroy(struct wl_resource *resource) {
  struct dmabuf_params *p = wl_resource_get_user_data(resource);
  if (!p)
    return;
  p->resource = NULL;
  params_close_fd(p);
  free(p);
}

static void params_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void params_add(struct wl_client *client, struct wl_resource *resource,
                       int32_t fd, uint32_t plane_idx, uint32_t offset,
                       uint32_t stride, uint32_t modifier_hi,
                       uint32_t modifier_lo) {
  (void)client;
  struct dmabuf_params *p = wl_resource_get_user_data(resource);
  if (!p) {
    if (fd >= 0)
      close(fd);
    return;
  }
  if (p->used) {
    if (fd >= 0)
      close(fd);
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params already used");
    return;
  }
  if (plane_idx >= LWS_DMABUF_MAX_PLANES) {
    if (fd >= 0)
      close(fd);
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                           "plane index too large");
    return;
  }
  if (p->planes[plane_idx].set) {
    if (fd >= 0)
      close(fd);
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                           "plane already set");
    return;
  }
  if (fd < 0) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                           "invalid dmabuf fd");
    return;
  }
  if (plane_idx == 0) {
    params_close_fd(p);
    p->fd = fd;
  } else {
    /* Lws preserves one fd for all planes; the advertised single-plane and
     * shared-fd multi-plane layouts are what GPU clients (Mesa WSI) use. */
    close(fd);
  }
  p->planes[plane_idx].set = true;
  p->planes[plane_idx].offset = offset;
  p->planes[plane_idx].stride = stride;
  if ((int)plane_idx + 1 > p->nplanes)
    p->nplanes = (int)plane_idx + 1;
  p->modifier = ((uint64_t)modifier_hi << 32) | (uint64_t)modifier_lo;
}

static struct lws_dmabuf_buffer *
create_dmabuf_buffer(struct dmabuf_params *p, struct wl_client *client,
                     uint32_t buffer_id, int32_t width, int32_t height,
                     uint32_t format, uint32_t flags, bool *ok) {
  *ok = false;
  if (p->used)
    return NULL;
  p->used = true;
  if (width <= 0 || height <= 0 || width > LWS_DMABUF_MAX_SIDE ||
      height > LWS_DMABUF_MAX_SIDE ||
      (uint64_t)width * (uint64_t)height > LWS_DMABUF_MAX_PIXELS)
    return NULL;
  if (p->nplanes <= 0 || p->nplanes > LWS_DMABUF_MAX_PLANES || p->fd < 0)
    return NULL;
  for (int i = 0; i < p->nplanes; i++)
    if (!p->planes[i].set)
      return NULL;
  if (flags != 0)
    return NULL;
  if (!format_supported(p->lws, format, p->modifier))
    return NULL;
  struct lws_dmabuf_buffer *buf = calloc(1, sizeof(*buf));
  if (!buf)
    return NULL;
  buf->lws = p->lws;
  buf->fd = p->fd;
  p->fd = -1; /* ownership transferred */
  buf->format = format;
  buf->modifier = p->modifier;
  buf->width = width;
  buf->height = height;
  buf->nplanes = p->nplanes;
  for (int i = 0; i < p->nplanes; i++) {
    buf->planes[i].offset = p->planes[i].offset;
    buf->planes[i].stride = p->planes[i].stride;
  }
  buf->refs = 1;
  ensure_buffers_list();
  wl_list_insert(&g_buffers, &buf->link);
  buf->resource = wl_resource_create(client, &wl_buffer_interface, 1,
                                     buffer_id);
  if (!buf->resource) {
    buf->refs = 0;
    dmabuf_maybe_free(buf);
    return NULL;
  }
  wl_resource_set_implementation(buf->resource, &dmabuf_wl_buffer_impl, buf,
                                 dmabuf_buffer_resource_destroy);
  *ok = true;
  return buf;
}

static void finish_params(struct dmabuf_params *p, bool destroy) {
  /* A successfully used params object cannot be reused; keep its fd ownership
   * transferred to the buffer (or close it). */
  if (destroy && p->resource) {
    struct wl_resource *res = p->resource;
    p->resource = NULL;
    p->used = true;
    wl_resource_set_user_data(res, NULL);
    wl_resource_destroy(res);
    params_close_fd(p);
    free(p);
  }
}

static void params_create(struct wl_client *client,
                          struct wl_resource *resource, int32_t width,
                          int32_t height, uint32_t format, uint32_t flags) {
  struct dmabuf_params *p = wl_resource_get_user_data(resource);
  if (!p)
    return;
  if (p->used) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params already used");
    return;
  }
  bool ok = false;
  struct lws_dmabuf_buffer *buf = create_dmabuf_buffer(
      p, client, 0 /* server-allocated wl_buffer id */, width, height, format,
      flags, &ok);
  if (!ok || !buf || !buf->resource) {
    p->used = true;
    zwp_linux_buffer_params_v1_send_failed(resource);
    return;
  }
  zwp_linux_buffer_params_v1_send_created(resource, buf->resource);
}

static void params_create_immed(struct wl_client *client,
                                struct wl_resource *resource,
                                uint32_t buffer_id, int32_t width,
                                int32_t height, uint32_t format,
                                uint32_t flags) {
  struct dmabuf_params *p = wl_resource_get_user_data(resource);
  if (!p)
    return;
  if (p->used) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params already used");
    return;
  }
  bool ok = false;
  struct lws_dmabuf_buffer *buf =
      create_dmabuf_buffer(p, client, buffer_id, width, height, format, flags,
                           &ok);
  if (!ok || !buf) {
    /* The params object is destroyed after create_immed; report a protocol
     * error on the params resource before teardown. */
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                           "could not create dmabuf wl_buffer");
    finish_params(p, true);
    return;
  }
  finish_params(p, true);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = params_destroy,
    .add = params_add,
    .create = params_create,
    .create_immed = params_create_immed,
};

static void params_resource_destroy_cb(struct wl_resource *resource) {
  params_resource_destroy(resource);
}

static void dmabuf_create_params(struct wl_client *client,
                                 struct wl_resource *resource,
                                 uint32_t params_id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  struct dmabuf_params *p = calloc(1, sizeof(*p));
  if (!p) {
    wl_client_post_no_memory(client);
    return;
  }
  p->lws = lws;
  p->fd = -1;
  p->resource = wl_resource_create(client,
                                   &zwp_linux_buffer_params_v1_interface, 3,
                                   params_id);
  if (!p->resource) {
    free(p);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(p->resource, &params_impl, p,
                                 params_resource_destroy_cb);
}

static void dmabuf_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
};

static bool format_seen(uint32_t *seen, size_t n, uint32_t format) {
  for (size_t i = 0; i < n; i++)
    if (seen[i] == format)
      return true;
  return false;
}

static void dmabuf_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  struct lws *lws = data;
  if (version > 3)
    version = 3;
  struct wl_resource *resource =
      wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &dmabuf_impl, lws, NULL);
  if (version >= 3 && lws->backend && lws->backend->dmabuf_formats) {
    uint32_t seen[256];
    size_t nseen = 0;
    for (size_t i = 0; i < lws->backend->dmabuf_format_count; i++) {
      const struct lws_dmabuf_format *f = &lws->backend->dmabuf_formats[i];
      if (!format_seen(seen, nseen, f->format) && nseen < 256)
        seen[nseen++] = f->format;
    }
    for (size_t i = 0; i < nseen; i++)
      zwp_linux_dmabuf_v1_send_format(resource, seen[i]);
    for (size_t i = 0; i < lws->backend->dmabuf_format_count; i++) {
      const struct lws_dmabuf_format *f = &lws->backend->dmabuf_formats[i];
      zwp_linux_dmabuf_v1_send_modifier(resource, f->format,
                                        (uint32_t)(f->modifier >> 32),
                                        (uint32_t)(f->modifier & 0xffffffffu));
    }
  }
}

void lws_dmabuf_init(struct lws *lws) {
  if (!lws || !lws->display || !lws->backend)
    return;
  ensure_buffers_list();
  if (!lws->backend->dmabuf_supported || !lws->backend->dmabuf_formats ||
      lws->backend->dmabuf_format_count == 0) {
    lws_log(lws, "dmabuf: GPU pass-through unavailable (wl_shm only)");
    return;
  }
  if (!wl_global_create(lws->display, &zwp_linux_dmabuf_v1_interface, 3, lws,
                        dmabuf_bind)) {
    lws_log(lws, "dmabuf: could not create zwp_linux_dmabuf_v1 global");
    return;
  }
  lws_log(lws, "dmabuf: zwp_linux_dmabuf_v1 v3 exposed (%zu format/modifier "
               "combinations from parent)",
          lws->backend->dmabuf_format_count);
}

void lws_dmabuf_destroy(struct lws *lws) {
  (void)lws;
  if (!g_buffers_ready)
    return;
  struct lws_dmabuf_buffer *buf, *tmp;
  wl_list_for_each_safe(buf, tmp, &g_buffers, link) {
    wl_list_remove(&buf->link);
    buf->link.next = NULL;
    buf->link.prev = NULL;
    buf->current_for = NULL;
    buf->resource = NULL;
    if (buf->fd >= 0)
      close(buf->fd);
    buf->fd = -1;
    free(buf);
  }
  wl_list_init(&g_buffers);
  g_buffers_ready = false;
}
