/* wp_viewporter: source crop and destination scale per surface.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <viewporter-server-protocol.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const struct wp_viewporter_interface viewporter_impl;
static const struct wp_viewport_interface viewport_impl;

static void viewport_resource_destroy(struct wl_resource *resource) {
  struct lws_viewport *vp = wl_resource_get_user_data(resource);
  if (!vp)
    return;
  vp->resource = NULL;
  if (vp->surface && vp->surface->viewport == vp)
    vp->surface->viewport = NULL;
  free(vp);
}

static void viewport_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void viewport_set_source(struct wl_client *client,
                                struct wl_resource *resource, wl_fixed_t x,
                                wl_fixed_t y, wl_fixed_t width,
                                wl_fixed_t height) {
  (void)client;
  struct lws_viewport *vp = wl_resource_get_user_data(resource);
  if (!vp)
    return;
  if (!vp->surface) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "wl_surface was destroyed");
    return;
  }
  double fx = wl_fixed_to_double(x);
  double fy = wl_fixed_to_double(y);
  double fw = wl_fixed_to_double(width);
  double fh = wl_fixed_to_double(height);
  bool reset = fx == -1.0 && fy == -1.0 && fw == -1.0 && fh == -1.0;
  if (!reset) {
    if (fx < 0.0 || fy < 0.0 || fw <= 0.0 || fh <= 0.0) {
      wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                             "invalid viewport source");
      return;
    }
  }
  vp->pending_source = true;
  if (reset) {
    vp->pending_has_source = false;
  } else {
    vp->pending_has_source = true;
    vp->pending_source_x = fx;
    vp->pending_source_y = fy;
    vp->pending_source_w = fw;
    vp->pending_source_h = fh;
  }
}

static void viewport_set_destination(struct wl_client *client,
                                     struct wl_resource *resource,
                                     int32_t width, int32_t height) {
  (void)client;
  struct lws_viewport *vp = wl_resource_get_user_data(resource);
  if (!vp)
    return;
  if (!vp->surface) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "wl_surface was destroyed");
    return;
  }
  bool reset = width == -1 && height == -1;
  if (!reset && (width <= 0 || height <= 0)) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "invalid viewport destination");
    return;
  }
  vp->pending_destination = true;
  if (reset) {
    vp->pending_has_destination = false;
  } else {
    vp->pending_has_destination = true;
    vp->pending_destination_w = width;
    vp->pending_destination_h = height;
  }
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = viewport_destroy,
    .set_source = viewport_set_source,
    .set_destination = viewport_set_destination,
};

static void viewporter_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void viewporter_get_viewport(struct wl_client *client,
                                    struct wl_resource *resource,
                                    uint32_t id,
                                    struct wl_resource *surface_resource) {
  struct lws_surface *surface = wl_resource_get_user_data(surface_resource);
  if (!surface) {
    wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "invalid surface");
    return;
  }
  if (surface->viewport) {
    wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "surface already has a viewport");
    return;
  }
  struct lws_viewport *vp = calloc(1, sizeof(*vp));
  if (!vp) {
    wl_client_post_no_memory(client);
    return;
  }
  vp->surface = surface;
  vp->resource = wl_resource_create(client, &wp_viewport_interface, 1, id);
  if (!vp->resource) {
    free(vp);
    wl_client_post_no_memory(client);
    return;
  }
  surface->viewport = vp;
  wl_resource_set_implementation(vp->resource, &viewport_impl, vp,
                                 viewport_resource_destroy);
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = viewporter_destroy,
    .get_viewport = viewporter_get_viewport,
};

static void viewporter_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource =
      wl_resource_create(client, &wp_viewporter_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &viewporter_impl, lws, NULL);
}

void lws_viewporter_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  if (!wl_global_create(lws->display, &wp_viewporter_interface, 1, lws,
                        viewporter_bind))
    lws_log(lws, "viewporter: could not create wp_viewporter global");
}

void lws_viewport_commit(struct lws_surface *surface) {
  if (!surface || !surface->viewport)
    return;
  struct lws_viewport *vp = surface->viewport;
  if (vp->pending_source) {
    vp->has_source = vp->pending_has_source;
    if (vp->has_source) {
      vp->source_x = vp->pending_source_x;
      vp->source_y = vp->pending_source_y;
      vp->source_w = vp->pending_source_w;
      vp->source_h = vp->pending_source_h;
    }
    vp->pending_source = false;
  }
  if (vp->pending_destination) {
    vp->has_destination = vp->pending_has_destination;
    if (vp->has_destination) {
      vp->destination_w = vp->pending_destination_w;
      vp->destination_h = vp->pending_destination_h;
    }
    vp->pending_destination = false;
  }
}

void lws_viewport_surface_destroyed(struct lws_surface *surface) {
  if (!surface || !surface->viewport)
    return;
  struct lws_viewport *vp = surface->viewport;
  surface->viewport = NULL;
  /* The wp_viewport object outlives its wl_surface: the protocol requires
   * clients to destroy it themselves and says requests other than destroy
   * raise the no_surface error. Do not destroy the client-owned resource here
   * (doing so made clients that destroy surface-then-viewport, e.g. foot, hit
   * "invalid object"). */
  vp->surface = NULL;
}

void lws_viewport_size(const struct lws_surface *surface, int buffer_w,
                       int buffer_h, int *width, int *height) {
  int w = buffer_w > 0 ? buffer_w : 1;
  int h = buffer_h > 0 ? buffer_h : 1;
  if (surface && surface->viewport) {
    const struct lws_viewport *vp = surface->viewport;
    if (vp->has_destination) {
      w = vp->destination_w;
      h = vp->destination_h;
    } else if (vp->has_source) {
      w = (int)lround(vp->source_w);
      h = (int)lround(vp->source_h);
      if (w < 1)
        w = 1;
      if (h < 1)
        h = 1;
    }
  }
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void lws_viewport_source(const struct lws_surface *surface, int buffer_w,
                         int buffer_h, double *x, double *y, double *w,
                         double *h) {
  double sx = 0.0, sy = 0.0, sw = buffer_w, sh = buffer_h;
  if (surface && surface->viewport && surface->viewport->has_source) {
    const struct lws_viewport *vp = surface->viewport;
    sx = vp->source_x;
    sy = vp->source_y;
    sw = vp->source_w;
    sh = vp->source_h;
  }
  if (sw <= 0.0)
    sw = buffer_w > 0 ? buffer_w : 1;
  if (sh <= 0.0)
    sh = buffer_h > 0 ? buffer_h : 1;
  if (x)
    *x = sx;
  if (y)
    *y = sy;
  if (w)
    *w = sw;
  if (h)
    *h = sh;
}
