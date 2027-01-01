/* Standard output backends for Lws: DRM/KMS, nested Wayland, headless.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_BACKEND_H
#define LWS_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct lws;
struct lws_surface;
struct lws_dmabuf_buffer;

struct lws_dmabuf_format {
  uint32_t format;
  uint64_t modifier;
};

/* One preference tranche advertised through zwp_linux_dmabuf_feedback_v1. */
struct lws_dmabuf_tranche {
  uint64_t target_device; /* dev_t value */
  uint32_t flags;
  struct lws_dmabuf_format *formats;
  size_t format_count;
};

/* Complete feedback snapshot supplied by a backend that can forward dmabufs
 * to a parent compositor. Modifiers must be explicit and valid (not
 * DRM_FORMAT_MOD_INVALID); the dmabuf module filters defensively anyway. */
struct lws_dmabuf_feedback {
  uint64_t main_device; /* dev_t value */
  struct lws_dmabuf_tranche *tranches;
  size_t tranche_count;
};

/* One visible dmabuf surface in the active window tree. The compositor fills
 * these in stacking order (bottom first) and asks the backend to reconcile
 * parent GPU subsurfaces. x/y are output coordinates; width/height are the
 * destination size; source_* is the buffer crop in pixels. */
struct lws_dmabuf_view {
  struct lws_surface *surface;
  struct lws_dmabuf_buffer *buffer;
  int x, y;
  int width, height;
  double source_x, source_y, source_width, source_height;
};

/* A display backend owns one output (one panel/connector/window). The
 * compositor renders into its CPU canvas and calls present(); the backend
 * copies those pixels to KMS/wayland and presents them. Pixels are RGBA in
 * memory order (little-endian uint32 0xAABBGGRR), premultiplied. */
struct lws_backend {
  const char *name;      /* "drm", "wayland", "headless" */
  void *ctx;             /* private, owned by the backend */
  int width, height;     /* resolved output size after open() */
  int fd;                /* async fd watched in the compositor loop, or -1 */

  /* Register the backend's fd with lws->loop (if any), remember lws for input
   * injection, and finish any setup that needs the compositor. Called once
   * from lws_create() after the seat exists. */
  bool (*attach)(struct lws_backend *backend, struct lws *lws);

  /* Remove all event sources added in attach(). Called from lws_destroy()
   * before the event loop is destroyed. May be NULL if there is no fd. */
  void (*detach)(struct lws_backend *backend);

  /* Present one rendered canvas frame. Returns false only on a fatal error;
   * a dropped/coalesced frame (backend busy) returns true. */
  bool (*present)(struct lws_backend *backend, const uint32_t *pixels,
                  int width, int height, int stride);

  /* Release backend resources (DRM buffers/master, Wayland connection, shm
   * buffers). Called by main after lws_destroy(); may be NULL. */
  void (*destroy)(struct lws_backend *backend);

  /* Optional GPU/dmabuf pass-through (currently the nested Wayland backend
   * with a parent that supports zwp_linux_dmabuf_v1 + wl_subcompositor).
   * dmabuf_formats is the union of valid format/modifier pairs that can be
   * imported through the parent; the compositor advertises it (legacy
   * format/modifier events for v3 clients) and validates client buffers
   * against it. dmabuf_feedback, when non-NULL, supplies the /real/ v4
   * feedback (devices, tranches, flags) and is forwarded to clients.
   * sync_dmabufs reconciles all visible dmabuf surfaces (top-level and
   * subsurfaces) as parent GPU subsurfaces; it is called even with count==0
   * to hide everything. The backend must call lws_dmabuf_parent_released()
   * when the parent releases an imported buffer, and
   * lws_dmabuf_feedback_changed() when dmabuf_feedback changes. */
  bool dmabuf_supported;
  const struct lws_dmabuf_format *dmabuf_formats;
  size_t dmabuf_format_count;
  const struct lws_dmabuf_feedback *dmabuf_feedback;
  bool (*sync_dmabufs)(struct lws_backend *backend,
                       const struct lws_dmabuf_view *views, size_t count);
  /* Optional direct KMS scanout (DRM backend): try to put a fullscreen
   * top-level dmabuf directly on the primary plane. Returns true when the
   * backend took ownership of the scanout and no CPU frame is needed; false
   * means the compositor must fall back to software import + CPU present. */
  bool (*scanout_dmabufs)(struct lws_backend *backend,
                          const struct lws_dmabuf_view *views, size_t count);
  /* Optional capture hook: materialize directly scanned content into the CPU
   * canvas before a screenshot/screencopy frame is composed (DRM direct
   * scanout only; parent-displayed GPU content remains unavailable). */
  void (*capture_prepare)(struct lws_backend *backend);
  /* Optional hardware cursor update (DRM): called at repaint start before CPU
   * composition/direct scanout so the cursor plane tracks pointer state. */
  void (*update_cursor)(struct lws_backend *backend);
  /* Called when an lws_surface is destroyed, before its memory is freed, so
   * the backend can drop any GPU view still holding that surface pointer. */
  void (*dmabuf_surface_gone)(struct lws_backend *backend,
                             struct lws_surface *surface);
  /* True when the parent compositor exposes wp_linux_drm_syncobj_v1, so the
   * nested backend can forward explicit-sync timeline points instead of
   * bridging them locally on the parent buffer release. */
  bool syncobj_parent_supported;
};

/* Backend open functions fill a caller-owned struct lws_backend. They never
 * require root: they open the standard device/socket and report permission or
 * "busy" errors as plain failures. */
struct lws_config;
bool lws_drm_backend_open(struct lws_backend *backend,
                          const struct lws_config *config);
bool lws_wayland_backend_open(struct lws_backend *backend,
                              const struct lws_config *config);

#endif
