/* Standard output backends for Lws: DRM/KMS, nested Wayland, headless.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_BACKEND_H
#define LWS_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

struct lws;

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
