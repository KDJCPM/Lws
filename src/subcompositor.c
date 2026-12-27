/* wl_subcompositor: subsurface tree for client surfaces.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <stdlib.h>
#include <string.h>

static const struct wl_subcompositor_interface subcompositor_impl;
static const struct wl_subsurface_interface subsurface_impl;

static void subsurface_free(struct lws_subsurface *sub, bool destroy_resource) {
  if (!sub)
    return;
  struct lws_surface *child = sub->surface;
  struct lws_surface *parent = sub->parent;
  if (sub->placed) {
    wl_list_remove(&sub->link);
    sub->placed = false;
  }
  if (child && child->subsurface == sub) {
    child->subsurface = NULL;
    child->parent = NULL;
  }
  if (parent) {
    /* The parent may be destroyed first; nothing else to clear here. */
  }
  if (destroy_resource && sub->resource) {
    struct wl_resource *res = sub->resource;
    sub->resource = NULL;
    wl_resource_set_user_data(res, NULL);
    wl_resource_destroy(res);
  }
  free(sub);
}

static void subsurface_resource_destroy(struct wl_resource *resource) {
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (!sub)
    return;
  sub->resource = NULL;
  subsurface_free(sub, false);
}

static void subsurface_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void subsurface_set_position(struct wl_client *client,
                                    struct wl_resource *resource, int32_t x,
                                    int32_t y) {
  (void)client;
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (!sub)
    return;
  sub->pending_x = x;
  sub->pending_y = y;
  sub->pending_position = true;
  /* Position takes effect on the parent's next commit. */
  lws_schedule_repaint(sub->lws);
}

static struct lws_subsurface *sub_from_surface(struct wl_resource *resource,
                                               struct lws_surface **out) {
  if (!resource)
    return NULL;
  *out = wl_resource_get_user_data(resource);
  return *out ? (*out)->subsurface : NULL;
}

static void subsurface_place_above(struct wl_client *client,
                                   struct wl_resource *resource,
                                   struct wl_resource *sibling_resource) {
  (void)client;
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (!sub || !sub->parent)
    return;
  struct lws_surface *sibling = NULL;
  struct lws_subsurface *sib_sub = sub_from_surface(sibling_resource, &sibling);
  if (!sibling)
    return;
  if (!(sibling == sub->parent || (sibling->parent == sub->parent && sib_sub))) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "place_above: not a sibling surface");
    return;
  }
  wl_list_remove(&sub->link);
  if (sibling == sub->parent) {
    wl_list_insert(sub->parent->children.prev, &sub->link);
  } else {
    wl_list_insert(&sib_sub->link, &sub->link);
  }
  lws_schedule_repaint(sub->lws);
}

static void subsurface_place_below(struct wl_client *client,
                                   struct wl_resource *resource,
                                   struct wl_resource *sibling_resource) {
  (void)client;
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (!sub || !sub->parent)
    return;
  struct lws_surface *sibling = NULL;
  struct lws_subsurface *sib_sub = sub_from_surface(sibling_resource, &sibling);
  if (!sibling)
    return;
  if (!(sibling == sub->parent || (sibling->parent == sub->parent && sib_sub))) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "place_below: not a sibling surface");
    return;
  }
  wl_list_remove(&sub->link);
  if (sibling == sub->parent) {
    wl_list_insert(&sub->parent->children, &sub->link);
  } else {
    wl_list_insert(sib_sub->link.prev, &sub->link);
  }
  lws_schedule_repaint(sub->lws);
}

static void subsurface_set_sync(struct wl_client *client,
                                struct wl_resource *resource) {
  (void)client;
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (sub)
    sub->sync = true;
}

static void subsurface_set_desync(struct wl_client *client,
                                  struct wl_resource *resource) {
  (void)client;
  struct lws_subsurface *sub = wl_resource_get_user_data(resource);
  if (sub)
    sub->sync = false;
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static bool creates_cycle(struct lws_surface *child, struct lws_surface *parent) {
  for (struct lws_surface *p = parent; p; p = p->parent) {
    if (p == child)
      return true;
  }
  return false;
}

static void subcompositor_get_subsurface(struct wl_client *client,
                                         struct wl_resource *resource,
                                         uint32_t id,
                                         struct wl_resource *surface_resource,
                                         struct wl_resource *parent_resource) {
  (void)resource;
  struct lws_surface *surface = wl_resource_get_user_data(surface_resource);
  struct lws_surface *parent = wl_resource_get_user_data(parent_resource);
  if (!surface || !parent) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "get_subsurface: invalid surface");
    return;
  }
  if (surface == parent) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "get_subsurface: surface is its own parent");
    return;
  }
  if (surface->subsurface || surface->parent || surface->toplevel) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "get_subsurface: surface already has a role");
    return;
  }
  if (creates_cycle(surface, parent)) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "get_subsurface: parent cycle");
    return;
  }
  struct lws_subsurface *sub = calloc(1, sizeof(*sub));
  if (!sub) {
    wl_client_post_no_memory(client);
    return;
  }
  sub->lws = surface->lws;
  sub->surface = surface;
  sub->parent = parent;
  sub->sync = true; /* protocol default is synchronized */
  surface->parent = parent;
  surface->subsurface = sub;
  wl_list_insert(parent->children.prev, &sub->link);
  sub->placed = true;

  sub->resource =
      wl_resource_create(client, &wl_subsurface_interface, 1, id);
  if (!sub->resource) {
    subsurface_free(sub, false);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(sub->resource, &subsurface_impl, sub,
                                 subsurface_resource_destroy);
}

static void subcompositor_destroy(struct wl_client *client,
                                  struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = subcompositor_destroy,
    .get_subsurface = subcompositor_get_subsurface,
};

static void subcompositor_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource =
      wl_resource_create(client, &wl_subcompositor_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &subcompositor_impl, lws, NULL);
}

void lws_subcompositor_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  if (!wl_global_create(lws->display, &wl_subcompositor_interface, 1, lws,
                        subcompositor_bind))
    lws_log(lws, "subcompositor: could not create wl_subcompositor global");
}

/* Called when a parent surface commits: apply pending child positions. */
void lws_subsurface_commit(struct lws_surface *surface) {
  if (!surface)
    return;
  struct lws_subsurface *sub, *tmp;
  wl_list_for_each_safe(sub, tmp, &surface->children, link) {
    if (sub->pending_position) {
      sub->x = sub->pending_x;
      sub->y = sub->pending_y;
      sub->pending_position = false;
      if (sub->lws)
        lws_schedule_repaint(sub->lws);
    }
  }
}

/* A subsurface committed its own surface. Synchronized subsurfaces are
 * rendered from the last committed image immediately (Lws commits parent and
 * child state in the same event-loop turn for typical clients); position and
 * stacking updates remain parent-commit driven. */
void lws_subsurface_child_commit(struct lws_surface *surface) {
  if (surface && surface->lws)
    lws_schedule_repaint(surface->lws);
}

void lws_subsurface_surface_destroyed(struct lws_surface *surface) {
  if (!surface)
    return;
  /* Remove from the parent's child list. */
  if (surface->subsurface)
    subsurface_free(surface->subsurface, true);
  /* Detach and destroy any children of this surface: they cannot outlive
   * their parent in a useful state. */
  struct lws_subsurface *sub, *tmp;
  wl_list_for_each_safe(sub, tmp, &surface->children, link) {
    struct lws_surface *child = sub->surface;
    if (child) {
      child->parent = NULL;
      child->subsurface = NULL;
    }
    sub->surface = NULL;
    sub->parent = NULL;
    subsurface_free(sub, true);
  }
  wl_list_init(&surface->children);
}
