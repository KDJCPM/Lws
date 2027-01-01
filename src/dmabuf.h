/* zwp_linux_dmabuf_v1 server objects and GPU buffer ownership.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_DMABUF_H
#define LWS_DMABUF_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

struct lws;
struct lws_surface;

/* One client wl_buffer created by zwp_linux_buffer_params_v1.create(_immed).
 * The fd is duplicated/owned by this object. `current_for` points at the
 * surface whose committed buffer this is; the buffer may not be released to
 * the client until it is no longer current and the display backend has
 * released its imported copy. */
struct lws_dmabuf_buffer {
  struct lws *lws;
  struct wl_resource *resource; /* client wl_buffer, or NULL once destroyed */
  int fds[4];                   /* owned fds, one per plane */
  uint32_t format;
  uint64_t modifier;
  int width, height;
  int nplanes;
  struct {
    uint32_t offset;
    uint32_t stride;
  } planes[4];

  struct lws_surface *current_for;
  int refs;          /* resource + current surface references */
  int backend_uses;  /* imported parent wl_buffers not yet released */
  bool release_sent;
  bool resource_gone;
  struct wl_list link; /* lws dmabuf list (debug/cleanup) */
};

/* Create the zwp_linux_dmabuf_v1 v4 global (with feedback) if the display
 * backend supports GPU pass-through (backend->dmabuf_supported &&
 * dmabuf_format_count > 0); otherwise do nothing. Called from lws_create()
 * after the backend is known. */
void lws_dmabuf_init(struct lws *lws);

/* Destroy the global and release any remaining buffer objects. */
void lws_dmabuf_destroy(struct lws *lws);

/* Returns the dmabuf object for a client wl_buffer resource, or NULL when the
 * resource is a wl_shm / single-pixel / unknown buffer. */
struct lws_dmabuf_buffer *lws_dmabuf_from_resource(struct wl_resource *buffer);

/* Surface commit integration:
 *  - lws_dmabuf_surface_set() makes `buffer` the surface's current dmabuf
 *    (takes a reference, drops the previous current buffer; previous buffers
 *    are released to the client once no longer current and no longer used by
 *    the backend). The compositor clears the CPU image for this surface.
 *  - lws_dmabuf_surface_clear() clears the current dmabuf (attach(NULL) or an
 *    shm/single-pixel buffer replaced it).
 *  - lws_dmabuf_surface_destroyed() is called from lws_surface_destroy(). */
void lws_dmabuf_surface_set(struct lws_surface *surface,
                            struct lws_dmabuf_buffer *buffer);
void lws_dmabuf_surface_clear(struct lws_surface *surface);
void lws_dmabuf_surface_destroyed(struct lws_surface *surface);

/* True when the software importer can read this buffer (LINEAR RGB or YUV with
 * the expected plane count/fds). Used by the z-order fallback. */
bool lws_dmabuf_software_importable(const struct lws_dmabuf_buffer *buffer);

/* Called by a backend after its dmabuf_feedback snapshot changed; re-sends
 * feedback to all live default/surface feedback objects. */
void lws_dmabuf_feedback_changed(struct lws *lws);

/* Called by a display backend when the parent compositor releases an imported
 * wl_buffer built from this dmabuf. Decrements backend_uses and sends
 * wl_buffer.release to the client when the buffer is no longer current and no
 * backend use remains. */
void lws_dmabuf_parent_released(struct lws_dmabuf_buffer *buffer);

/* Called by the backend when it starts importing a dmabuf as a parent
 * wl_buffer (takes a reference and increments backend_uses). On import
 * failure the backend must call lws_dmabuf_parent_released() to undo it. */
void lws_dmabuf_backend_acquired(struct lws_dmabuf_buffer *buffer);

#endif
