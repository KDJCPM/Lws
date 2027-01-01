/* zwp_linux_dmabuf_v1 v4 (+ zwp_linux_dmabuf_feedback_v1) server objects,
 * feedback forwarding and GPU buffer ownership.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"
#include "dmabuf.h"
#include "linux-dmabuf-v1-server-protocol.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define LWS_DMABUF_MAX_SIDE 8192
#define LWS_DMABUF_MAX_PIXELS 16777216ULL
#define LWS_DMABUF_MAX_PLANES 4
#define LWS_DMABUF_FEEDBACK_VERSION 4

static struct wl_list g_buffers; /* lws_dmabuf_buffer.link */
static bool g_buffers_ready;
static struct wl_list g_feedbacks; /* dmabuf_feedback.link */
static bool g_feedbacks_ready;

struct dmabuf_feedback {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_surface *surface; /* NULL for default feedback */
  bool is_surface;
  bool inert;                  /* associated wl_surface was destroyed */
  struct wl_list link;
};

static void ensure_lists(void) {
  if (!g_buffers_ready) {
    wl_list_init(&g_buffers);
    g_buffers_ready = true;
  }
  if (!g_feedbacks_ready) {
    wl_list_init(&g_feedbacks);
    g_feedbacks_ready = true;
  }
}

static const struct wl_buffer_interface dmabuf_wl_buffer_impl;

/* Software fallback: when no parent GPU pass-through is available (DRM,
 * headless, or nested on a non-dmabuf parent), expose the common linear
 * 32-bit RGB dmabufs and import them into the CPU canvas with mmap(). This
 * keeps the dmabuf protocol complete and lets Lws itself act as a dmabuf
 * parent for nested compositors; GPU tiled/compressed formats still require a
 * real dmabuf-capable parent. */
static struct lws_dmabuf_format g_sw_formats[] = {
    {.format = DRM_FORMAT_ARGB8888, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_XRGB8888, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_ABGR8888, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_XBGR8888, .modifier = DRM_FORMAT_MOD_LINEAR},
    /* Linear packed/planar YUV for software import (BT.601 limited range). */
    {.format = DRM_FORMAT_YUYV, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_UYVY, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_NV12, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_NV21, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_YUV420, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_YVU420, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_YUV422, .modifier = DRM_FORMAT_MOD_LINEAR},
    {.format = DRM_FORMAT_YVU422, .modifier = DRM_FORMAT_MOD_LINEAR},
};
static struct lws_dmabuf_tranche g_sw_tranche;
static struct lws_dmabuf_feedback g_sw_feedback;
static bool g_sw_active;

static uint64_t software_device(void) {
  for (int i = 128; i < 136; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
    struct stat sb;
    if (stat(path, &sb) == 0)
      return (uint64_t)sb.st_rdev;
  }
  for (int i = 0; i < 8; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/card%d", i);
    struct stat sb;
    if (stat(path, &sb) == 0)
      return (uint64_t)sb.st_rdev;
  }
  return 0;
}

static bool hardware_dmabuf(const struct lws *lws) {
  return lws && lws->backend && lws->backend->dmabuf_supported &&
         lws->backend->dmabuf_formats &&
         lws->backend->dmabuf_format_count > 0;
}

static bool modifier_valid(uint64_t modifier) {
  return modifier != (uint64_t)DRM_FORMAT_MOD_INVALID;
}

/* ---- buffer reference / release management ------------------------------- */

static const struct lws_dmabuf_format *active_formats(struct lws *lws,
                                                       size_t *count) {
  if (hardware_dmabuf(lws)) {
    *count = lws->backend->dmabuf_format_count;
    return lws->backend->dmabuf_formats;
  }
  if (g_sw_active) {
    *count = sizeof(g_sw_formats) / sizeof(g_sw_formats[0]);
    return g_sw_formats;
  }
  *count = 0;
  return NULL;
}

static bool format_has_valid_modifier(struct lws *lws, uint32_t format) {
  size_t n = 0;
  const struct lws_dmabuf_format *fmts = active_formats(lws, &n);
  for (size_t i = 0; i < n; i++) {
    if (fmts[i].format == format && modifier_valid(fmts[i].modifier))
      return true;
  }
  return false;
}

static bool format_supported(struct lws *lws, uint32_t format,
                             uint64_t modifier) {
  size_t n = 0;
  const struct lws_dmabuf_format *fmts = active_formats(lws, &n);
  if (!fmts)
    return false;
  /* Legacy clients that bind v3 (or ignore v4 feedback) may still pass the
   * implicit DRM_FORMAT_MOD_INVALID. Accept it when the format has a valid
   * explicit pair and forward it unchanged to the parent compositor, which
   * derives the effective modifier from the dmabuf. Feedback itself only ever
   * advertises explicit valid modifiers. */
  if (!modifier_valid(modifier))
    return format_has_valid_modifier(lws, format);
  for (size_t i = 0; i < n; i++) {
    if (fmts[i].format == format && fmts[i].modifier == modifier)
      return true;
  }
  return false;
}

static void dmabuf_close_fds(struct lws_dmabuf_buffer *buf) {
  if (!buf)
    return;
  for (int i = 0; i < 4; i++) {
    if (buf->fds[i] >= 0)
      close(buf->fds[i]);
    buf->fds[i] = -1;
  }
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
  dmabuf_close_fds(buf);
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

bool lws_dmabuf_software_importable(const struct lws_dmabuf_buffer *b) {
  if (!b)
    return false;
  if (b->modifier != (uint64_t)DRM_FORMAT_MOD_LINEAR &&
      b->modifier != (uint64_t)DRM_FORMAT_MOD_INVALID)
    return false;
  int planes = 0;
  switch (b->format) {
  case DRM_FORMAT_ARGB8888:
  case DRM_FORMAT_XRGB8888:
  case DRM_FORMAT_ABGR8888:
  case DRM_FORMAT_XBGR8888:
  case DRM_FORMAT_YUYV:
  case DRM_FORMAT_UYVY:
    planes = 1;
    break;
  case DRM_FORMAT_NV12:
  case DRM_FORMAT_NV21:
    planes = 2;
    break;
  case DRM_FORMAT_YUV420:
  case DRM_FORMAT_YVU420:
  case DRM_FORMAT_YUV422:
  case DRM_FORMAT_YVU422:
    planes = 3;
    break;
  default:
    return false;
  }
  if (b->nplanes != planes)
    return false;
  for (int i = 0; i < planes; i++)
    if (b->fds[i] < 0)
      return false;
  return true;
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
  if (!surface || !g_feedbacks_ready)
    return;
  struct dmabuf_feedback *fb;
  wl_list_for_each(fb, &g_feedbacks, link) {
    if (fb->is_surface && fb->surface == surface) {
      fb->surface = NULL;
      fb->inert = true;
    }
  }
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
  int fds[LWS_DMABUF_MAX_PLANES];
  int nplanes;
  struct {
    bool set;
    uint32_t offset;
    uint32_t stride;
  } planes[LWS_DMABUF_MAX_PLANES];
  uint64_t modifier;
  bool modifier_set;
  bool used;
};

static void params_close_fds(struct dmabuf_params *p) {
  if (!p)
    return;
  for (int i = 0; i < LWS_DMABUF_MAX_PLANES; i++) {
    if (p->fds[i] >= 0)
      close(p->fds[i]);
    p->fds[i] = -1;
  }
}

static void params_resource_destroy(struct wl_resource *resource) {
  struct dmabuf_params *p = wl_resource_get_user_data(resource);
  if (!p)
    return;
  p->resource = NULL;
  params_close_fds(p);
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
  const uint64_t modifier =
      ((uint64_t)modifier_hi << 32) | (uint64_t)modifier_lo;
  if (p->modifier_set && p->modifier != modifier) {
    close(fd);
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                           "modifier differs between planes");
    return;
  }
  p->modifier = modifier;
  p->modifier_set = true;
  p->fds[plane_idx] = fd;
  p->planes[plane_idx].set = true;
  p->planes[plane_idx].offset = offset;
  p->planes[plane_idx].stride = stride;
  if ((int)plane_idx + 1 > p->nplanes)
    p->nplanes = (int)plane_idx + 1;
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
  if (p->nplanes <= 0 || p->nplanes > LWS_DMABUF_MAX_PLANES)
    return NULL;
  for (int i = 0; i < p->nplanes; i++)
    if (!p->planes[i].set || p->fds[i] < 0)
      return NULL;
  if (flags != 0)
    return NULL;
  if (!format_supported(p->lws, format, p->modifier))
    return NULL;
  struct lws_dmabuf_buffer *buf = calloc(1, sizeof(*buf));
  if (!buf)
    return NULL;
  for (int i = 0; i < 4; i++)
    buf->fds[i] = -1;
  buf->lws = p->lws;
  for (int i = 0; i < p->nplanes; i++) {
    buf->fds[i] = p->fds[i];
    p->fds[i] = -1; /* ownership transferred */
  }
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
  ensure_lists();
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
    /* create_immed has no 'created' event; a failure may terminate the client
     * with a fatal protocol error. The params object remains alive until the
     * client destroys it. */
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                           "could not create dmabuf wl_buffer");
    return;
  }
  /* The client destroys the params object after create_immed (Mesa does
   * create_immed immediately followed by destroy). Do not destroy it here:
   * the incoming destroy would then reference an already-deleted object and
   * the server would raise "invalid object". */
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
  for (int i = 0; i < LWS_DMABUF_MAX_PLANES; i++)
    p->fds[i] = -1;
  p->lws = lws;
  uint32_t version = wl_resource_get_version(resource);
  if (version > LWS_DMABUF_FEEDBACK_VERSION)
    version = LWS_DMABUF_FEEDBACK_VERSION;
  p->resource = wl_resource_create(
      client, &zwp_linux_buffer_params_v1_interface, version, params_id);
  if (!p->resource) {
    params_close_fds(p);
    free(p);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(p->resource, &params_impl, p,
                                 params_resource_destroy_cb);
}

/* ---- feedback snapshot and events ---------------------------------------- */

struct fb_pair {
  uint32_t format;
  uint64_t modifier;
};

struct fb_tranche {
  uint64_t device;
  uint32_t flags;
  uint16_t *indices;
  size_t count;
};

struct fb_snapshot {
  uint64_t main_device;
  struct fb_pair *table;
  size_t table_count;
  struct fb_tranche *tranches;
  size_t tranche_count;
};

static void fb_snapshot_free(struct fb_snapshot *s) {
  if (!s)
    return;
  for (size_t i = 0; i < s->tranche_count; i++)
    free(s->tranches[i].indices);
  free(s->tranches);
  free(s->table);
  memset(s, 0, sizeof(*s));
}

static ssize_t fb_pair_find(const struct fb_snapshot *s, uint32_t format,
                            uint64_t modifier) {
  for (size_t i = 0; i < s->table_count; i++)
    if (s->table[i].format == format && s->table[i].modifier == modifier)
      return (ssize_t)i;
  return -1;
}

static bool fb_pair_add(struct fb_snapshot *s, uint32_t format,
                        uint64_t modifier) {
  if (!modifier_valid(modifier) || fb_pair_find(s, format, modifier) >= 0)
    return true;
  struct fb_pair *nt =
      realloc(s->table, (s->table_count + 1) * sizeof(*nt));
  if (!nt)
    return false;
  s->table = nt;
  s->table[s->table_count].format = format;
  s->table[s->table_count].modifier = modifier;
  s->table_count++;
  return true;
}

/* Build a compact, valid snapshot: explicit modifiers only, unique pairs,
 * tranches with non-empty index lists, and at least one tranche whose target
 * equals main_device (as required by the protocol). */
static bool fb_snapshot_build(struct lws *lws, struct fb_snapshot *out) {
  memset(out, 0, sizeof(*out));
  const struct lws_backend *b = lws ? lws->backend : NULL;
  const bool hw = hardware_dmabuf(lws);
  const struct lws_dmabuf_feedback *src =
      hw && b ? b->dmabuf_feedback : (g_sw_active ? &g_sw_feedback : NULL);
  if (src && src->tranche_count > 0) {
    for (size_t ti = 0; ti < src->tranche_count; ti++) {
      const struct lws_dmabuf_tranche *t = &src->tranches[ti];
      for (size_t fi = 0; fi < t->format_count; fi++)
        if (!fb_pair_add(out, t->formats[fi].format,
                         t->formats[fi].modifier)) {
          fb_snapshot_free(out);
          return false;
        }
    }
    out->main_device = src->main_device;
    if (out->main_device == 0) {
      for (size_t ti = 0; ti < src->tranche_count; ti++)
        if (src->tranches[ti].target_device != 0) {
          out->main_device = src->tranches[ti].target_device;
          break;
        }
    }
  } else if (hw && b && b->dmabuf_formats) {
    for (size_t i = 0; i < b->dmabuf_format_count; i++)
      if (!fb_pair_add(out, b->dmabuf_formats[i].format,
                       b->dmabuf_formats[i].modifier)) {
        fb_snapshot_free(out);
        return false;
      }
    out->main_device = 0;
  }
  if (out->table_count == 0) {
    fb_snapshot_free(out);
    return false;
  }
  size_t src_count = (src && src->tranche_count > 0) ? src->tranche_count : 1;
  out->tranches = calloc(src_count + 1, sizeof(*out->tranches));
  if (!out->tranches) {
    fb_snapshot_free(out);
    return false;
  }
  bool have_main = false;
  for (size_t ti = 0; ti < src_count; ti++) {
    const struct lws_dmabuf_tranche *t =
        (src && src->tranche_count > 0) ? &src->tranches[ti] : NULL;
    struct fb_tranche *dst = &out->tranches[out->tranche_count];
    dst->device = t ? t->target_device : out->main_device;
    if (dst->device == 0)
      dst->device = out->main_device;
    dst->flags = t ? t->flags : 0;
    size_t n = t ? t->format_count : out->table_count;
    dst->indices = calloc(n ? n : 1, sizeof(uint16_t));
    if (!dst->indices) {
      fb_snapshot_free(out);
      return false;
    }
    for (size_t fi = 0; fi < n; fi++) {
      uint32_t format = t ? t->formats[fi].format : out->table[fi].format;
      uint64_t mod = t ? t->formats[fi].modifier : out->table[fi].modifier;
      if (!modifier_valid(mod))
        continue;
      ssize_t idx = fb_pair_find(out, format, mod);
      if (idx < 0 || idx > 0xffff)
        continue;
      dst->indices[dst->count++] = (uint16_t)idx;
    }
    if (dst->count == 0) {
      free(dst->indices);
      dst->indices = NULL;
      continue;
    }
    if (dst->device == out->main_device)
      have_main = true;
    out->tranche_count++;
  }
  if (!have_main) {
    /* Protocol requires a tranche targeting main_device. Add a fallback
     * tranche containing every valid pair (also keeps clients working when
     * the parent advertised only scanout/vendor tranches). */
    struct fb_tranche *dst = &out->tranches[out->tranche_count];
    dst->device = out->main_device;
    dst->flags = 0;
    dst->indices = calloc(out->table_count, sizeof(uint16_t));
    if (!dst->indices) {
      fb_snapshot_free(out);
      return false;
    }
    for (size_t i = 0; i < out->table_count; i++)
      dst->indices[dst->count++] = (uint16_t)i;
    out->tranche_count++;
  }
  return true;
}

static int create_table_fd(const struct fb_snapshot *s) {
  const size_t size = s->table_count * 16;
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (!dir || !*dir)
    dir = getenv("TMPDIR");
  if (!dir || !*dir)
    dir = "/tmp";
  char path[512];
  int n = snprintf(path, sizeof(path), "%s/lws-dmabuf-table-XXXXXX", dir);
  if (n <= 0 || (size_t)n >= sizeof(path))
    return -1;
  int fd = mkstemp(path);
  if (fd < 0)
    return -1;
  unlink(path);
  if (ftruncate(fd, (off_t)size) != 0) {
    close(fd);
    return -1;
  }
  uint8_t *map = calloc(1, size);
  if (!map) {
    close(fd);
    return -1;
  }
  for (size_t i = 0; i < s->table_count; i++) {
    uint8_t *e = map + i * 16;
    uint32_t fmt = s->table[i].format;
    uint64_t mod = s->table[i].modifier;
    memcpy(e, &fmt, sizeof(fmt));
    /* e[4..7] stays zero padding */
    memcpy(e + 8, &mod, sizeof(mod));
  }
  size_t done = 0;
  while (done < size) {
    ssize_t w = write(fd, map + done, size - done);
    if (w > 0) {
      done += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR)
      continue;
    free(map);
    close(fd);
    return -1;
  }
  free(map);
  if (lseek(fd, 0, SEEK_SET) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void send_device_event(struct wl_resource *resource, bool main_dev,
                              uint64_t value) {
  dev_t dev = (dev_t)value;
  struct wl_array arr;
  arr.size = sizeof(dev);
  arr.alloc = 0;
  arr.data = &dev;
  if (main_dev)
    zwp_linux_dmabuf_feedback_v1_send_main_device(resource, &arr);
  else
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(resource, &arr);
}

static bool feedback_send_snapshot(struct lws *lws,
                                   struct wl_resource *resource) {
  struct fb_snapshot s;
  if (!fb_snapshot_build(lws, &s))
    return false;
  send_device_event(resource, true, s.main_device);
  int fd = create_table_fd(&s);
  if (fd < 0) {
    fb_snapshot_free(&s);
    return false;
  }
  const uint32_t size = (uint32_t)(s.table_count * 16);
  zwp_linux_dmabuf_feedback_v1_send_format_table(resource, fd, size);
  close(fd); /* the event closure owns a dup */
  for (size_t ti = 0; ti < s.tranche_count; ti++) {
    const struct fb_tranche *t = &s.tranches[ti];
    send_device_event(resource, false, t->device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(resource, t->flags);
    struct wl_array indices;
    indices.size = (uint32_t)(t->count * sizeof(uint16_t));
    indices.alloc = 0;
    indices.data = t->indices;
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(resource, &indices);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(resource);
  }
  zwp_linux_dmabuf_feedback_v1_send_done(resource);
  fb_snapshot_free(&s);
  return true;
}

static void feedback_resource_destroy(struct wl_resource *resource) {
  struct dmabuf_feedback *fb = wl_resource_get_user_data(resource);
  if (!fb)
    return;
  fb->resource = NULL;
  if (fb->link.next) {
    wl_list_remove(&fb->link);
    fb->link.next = NULL;
    fb->link.prev = NULL;
  }
  free(fb);
}

static void feedback_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = feedback_destroy,
};

static void feedback_create(struct wl_client *client, struct lws *lws,
                            struct lws_surface *surface, bool is_surface,
                            uint32_t id, uint32_t version) {
  if (!client || !lws)
    return;
  ensure_lists();
  if (version > LWS_DMABUF_FEEDBACK_VERSION)
    version = LWS_DMABUF_FEEDBACK_VERSION;
  struct dmabuf_feedback *fb = calloc(1, sizeof(*fb));
  if (!fb) {
    wl_client_post_no_memory(client);
    return;
  }
  fb->lws = lws;
  fb->surface = surface;
  fb->is_surface = is_surface;
  fb->resource = wl_resource_create(
      client, &zwp_linux_dmabuf_feedback_v1_interface, version, id);
  if (!fb->resource) {
    free(fb);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_insert(g_feedbacks.prev, &fb->link);
  wl_resource_set_implementation(fb->resource, &feedback_impl, fb,
                                 feedback_resource_destroy);
  if (!fb->inert && !feedback_send_snapshot(lws, fb->resource)) {
    wl_list_remove(&fb->link);
    fb->link.next = NULL;
    fb->link.prev = NULL;
  }
}

void lws_dmabuf_feedback_changed(struct lws *lws) {
  if (!lws || !g_feedbacks_ready)
    return;
  struct dmabuf_feedback *fb;
  wl_list_for_each(fb, &g_feedbacks, link) {
    if (fb->lws != lws || fb->inert || !fb->resource)
      continue;
    (void)feedback_send_snapshot(lws, fb->resource);
  }
}

/* ---- zwp_linux_dmabuf_v1 -------------------------------------------------- */

static void dmabuf_get_default_feedback(struct wl_client *client,
                                        struct wl_resource *resource,
                                        uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  feedback_create(client, lws, NULL, false, id,
                  wl_resource_get_version(resource));
}

static void dmabuf_get_surface_feedback(struct wl_client *client,
                                        struct wl_resource *resource,
                                        uint32_t id,
                                        struct wl_resource *surface_res) {
  struct lws *lws = wl_resource_get_user_data(resource);
  struct lws_surface *surface =
      surface_res ? wl_resource_get_user_data(surface_res) : NULL;
  if (!lws || !surface) {
    wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                           "invalid surface for feedback");
    return;
  }
  feedback_create(client, lws, surface, true, id,
                  wl_resource_get_version(resource));
}

static void dmabuf_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_get_default_feedback,
    .get_surface_feedback = dmabuf_get_surface_feedback,
};

static bool format_seen(uint32_t *seen, size_t n, uint32_t format) {
  for (size_t i = 0; i < n; i++)
    if (seen[i] == format)
      return true;
  return false;
}

static void send_legacy_formats(struct lws *lws, struct wl_resource *resource,
                                uint32_t version) {
  struct fb_snapshot s;
  if (!fb_snapshot_build(lws, &s))
    return;
  uint32_t seen[256];
  size_t nseen = 0;
  for (size_t i = 0; i < s.table_count; i++) {
    const uint32_t f = s.table[i].format;
    if (!format_seen(seen, nseen, f) && nseen < 256)
      seen[nseen++] = f;
  }
  for (size_t i = 0; i < nseen; i++)
    zwp_linux_dmabuf_v1_send_format(resource, seen[i]);
  if (version >= 3) {
    for (size_t i = 0; i < s.table_count; i++) {
      const struct fb_pair *p = &s.table[i];
      zwp_linux_dmabuf_v1_send_modifier(resource, p->format,
                                        (uint32_t)(p->modifier >> 32),
                                        (uint32_t)(p->modifier & 0xffffffffu));
    }
  }
  fb_snapshot_free(&s);
}

static void dmabuf_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  struct lws *lws = data;
  if (version > LWS_DMABUF_FEEDBACK_VERSION)
    version = LWS_DMABUF_FEEDBACK_VERSION;
  struct wl_resource *resource =
      wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &dmabuf_impl, lws, NULL);
  if (version < 4 && (hardware_dmabuf(lws) || g_sw_active))
    send_legacy_formats(lws, resource, version);
}

void lws_dmabuf_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  ensure_lists();
  if (!lws->backend || !lws->backend->dmabuf_supported) {
    /* Last-resort software dmabuf import for linear 32-bit RGB. */
    g_sw_active = true;
    g_sw_tranche.target_device = software_device();
    g_sw_tranche.flags = 0;
    g_sw_tranche.formats = g_sw_formats;
    g_sw_tranche.format_count = sizeof(g_sw_formats) / sizeof(g_sw_formats[0]);
    g_sw_feedback.main_device = g_sw_tranche.target_device;
    g_sw_feedback.tranches = &g_sw_tranche;
    g_sw_feedback.tranche_count = 1;
    if (!wl_global_create(lws->display, &zwp_linux_dmabuf_v1_interface,
                          LWS_DMABUF_FEEDBACK_VERSION, lws, dmabuf_bind)) {
      g_sw_active = false;
      lws_log(lws, "dmabuf: could not create zwp_linux_dmabuf_v1 global");
      return;
    }
    lws_log(lws, "dmabuf: zwp_linux_dmabuf_v1 v4 + feedback exposed "
                 "(software import: linear RGB + YUV)");
    return;
  }
  if (!wl_global_create(lws->display, &zwp_linux_dmabuf_v1_interface,
                        LWS_DMABUF_FEEDBACK_VERSION, lws, dmabuf_bind)) {
    lws_log(lws, "dmabuf: could not create zwp_linux_dmabuf_v1 global");
    return;
  }
  lws_log(lws, "dmabuf: zwp_linux_dmabuf_v1 v4 + feedback exposed (%zu "
               "valid format/modifier combinations from parent)",
          lws->backend->dmabuf_format_count);
}

void lws_dmabuf_destroy(struct lws *lws) {
  (void)lws;
  if (g_feedbacks_ready) {
    struct dmabuf_feedback *fb, *ftmp;
    wl_list_for_each_safe(fb, ftmp, &g_feedbacks, link) {
      wl_list_remove(&fb->link);
      fb->link.next = NULL;
      fb->link.prev = NULL;
      free(fb);
    }
    wl_list_init(&g_feedbacks);
    g_feedbacks_ready = false;
  }
  if (!g_buffers_ready)
    return;
  struct lws_dmabuf_buffer *buf, *tmp;
  wl_list_for_each_safe(buf, tmp, &g_buffers, link) {
    wl_list_remove(&buf->link);
    buf->link.next = NULL;
    buf->link.prev = NULL;
    buf->current_for = NULL;
    buf->resource = NULL;
    dmabuf_close_fds(buf);
    free(buf);
  }
  wl_list_init(&g_buffers);
  g_buffers_ready = false;
  g_sw_active = false;
}
