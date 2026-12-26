/* xdg-shell, xdg_toplevel_icon_v1 and xdg-decoration support.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <stdlib.h>
#include <string.h>

/* Internal hook called by surface.c after a wl_surface.commit. */
void lws_xdg_surface_commit(struct lws_surface *surface);

#define ICON_MAX_SIDE 2048
#define ICON_MAX_SCALE 8
#define TITLE_MAX 1023
#define APP_ID_MAX 255
#define ICON_NAME_MAX 255

static const struct xdg_wm_base_interface wm_base_impl;
static const struct xdg_positioner_interface positioner_impl;
static const struct xdg_surface_interface xdg_surface_impl;
static const struct xdg_toplevel_interface xdg_toplevel_impl;
static const struct xdg_popup_interface popup_impl;
static const struct xdg_toplevel_icon_manager_v1_interface icon_manager_impl;
static const struct xdg_toplevel_icon_v1_interface icon_impl;
static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl;
static const struct zxdg_toplevel_decoration_v1_interface decoration_impl;

/* ---- small string helper -------------------------------------------------- */

/* Copy at most max bytes of a UTF-8 string, never splitting a sequence. */
static char *dup_string_capped(const char *src, size_t max) {
  if (!src)
    return NULL;
  size_t len = strlen(src);
  if (len > max) {
    len = max;
    while (len > 0 && ((unsigned char)src[len] & 0xC0u) == 0x80u)
      len--;
  }
  char *out = malloc(len + 1);
  if (!out)
    return NULL;
  memcpy(out, src, len);
  out[len] = '\0';
  return out;
}

/* ---- icons ---------------------------------------------------------------- */

struct lws_icon *lws_icon_ref(struct lws_icon *icon) {
  if (!icon || icon->refs <= 0)
    return NULL;
  icon->refs++;
  return icon;
}

void lws_icon_unref(struct lws_icon *icon) {
  if (!icon || icon->refs <= 0)
    return;
  icon->refs--;
  if (icon->refs > 0)
    return;
  if (icon->link.next)
    wl_list_remove(&icon->link);
  icon->link.next = NULL;
  icon->link.prev = NULL;
  struct lws_icon_entry *entry, *next;
  wl_list_for_each_safe(entry, next, &icon->entries, link) {
    wl_list_remove(&entry->link);
    free(entry->pixels);
    free(entry);
  }
  free(icon->name);
  free(icon);
}

static void icon_resource_destroy(struct wl_resource *resource) {
  struct lws_icon *icon = wl_resource_get_user_data(resource);
  if (!icon)
    return;
  icon->resource_gone = true;
  icon->resource = NULL;
  lws_icon_unref(icon);
}

static uint32_t icon_pixel_to_rgba(uint32_t pixel, uint32_t format) {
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
    if (r > a)
      r = a;
    if (g > a)
      g = a;
    if (b > a)
      b = a;
  }
  return (a << 24) | (b << 16) | (g << 8) | r;
}

static void icon_manager_destroy(struct wl_client *client,
                                 struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void icon_manager_create_icon(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  struct lws_icon *icon = calloc(1, sizeof(*icon));
  if (!icon) {
    wl_client_post_no_memory(client);
    return;
  }
  struct wl_resource *ires = wl_resource_create(
      client, &xdg_toplevel_icon_v1_interface, 1, id);
  if (!ires) {
    free(icon);
    wl_client_post_no_memory(client);
    return;
  }
  icon->lws = lws;
  icon->resource = ires;
  icon->refs = 1;
  wl_list_init(&icon->entries);
  wl_list_insert(&lws->icons, &icon->link);
  wl_resource_set_implementation(ires, &icon_impl, icon,
                                 icon_resource_destroy);
}

static void icon_manager_set_icon(struct wl_client *client,
                                  struct wl_resource *resource,
                                  struct wl_resource *toplevel,
                                  struct wl_resource *icon_resource) {
  (void)client;
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;

  struct lws_toplevel *t = NULL;
  if (toplevel &&
      wl_resource_instance_of(toplevel, &xdg_toplevel_interface,
                              &xdg_toplevel_impl))
    t = wl_resource_get_user_data(toplevel);
  if (!t || t->lws != lws || t->dead || !t->xdg_toplevel) {
    wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                           "set_icon: invalid xdg_toplevel");
    return;
  }

  struct lws_icon *icon = NULL;
  if (icon_resource) {
    if (!wl_resource_instance_of(icon_resource,
                                 &xdg_toplevel_icon_v1_interface, &icon_impl)) {
      wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                             "set_icon: invalid xdg_toplevel_icon_v1");
      return;
    }
    icon = wl_resource_get_user_data(icon_resource);
    if (!icon || icon->lws != lws || icon->resource_gone) {
      wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                             "set_icon: invalid xdg_toplevel_icon_v1");
      return;
    }
  }

  struct lws_icon *effective = NULL;
  if (icon) {
    /* Assigned icons are immutable from now on, whether or not the toplevel
     * commit that applies them has happened yet. */
    icon->immutable = true;
    if (!wl_list_empty(&icon->entries) || (icon->name && *icon->name))
      effective = lws_icon_ref(icon);
  }

  if (t->pending_icon_set && t->pending_icon)
    lws_icon_unref(t->pending_icon);
  t->pending_icon = effective;
  t->pending_icon_set = true;
}

static void icon_destroy(struct wl_client *client,
                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void icon_set_name(struct wl_client *client,
                          struct wl_resource *resource,
                          const char *icon_name) {
  struct lws_icon *icon = wl_resource_get_user_data(resource);
  if (!icon)
    return;
  if (icon->immutable) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                           "icon has already been assigned to a toplevel");
    return;
  }
  char *copy = dup_string_capped(icon_name ? icon_name : "", ICON_NAME_MAX);
  if (!copy) {
    wl_client_post_no_memory(client);
    return;
  }
  free(icon->name);
  icon->name = copy;
}

static void icon_add_buffer(struct wl_client *client,
                            struct wl_resource *resource,
                            struct wl_resource *buffer, int32_t scale) {
  (void)client;
  struct lws_icon *icon = wl_resource_get_user_data(resource);
  if (!icon)
    return;
  if (icon->immutable) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                           "icon has already been assigned to a toplevel");
    return;
  }
  if (!buffer) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer is null");
    return;
  }
  struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
  if (!shm) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer must be backed by wl_shm");
    return;
  }
  const int width = wl_shm_buffer_get_width(shm);
  const int height = wl_shm_buffer_get_height(shm);
  const int stride = wl_shm_buffer_get_stride(shm);
  const uint32_t format = wl_shm_buffer_get_format(shm);
  if (scale < 1 || scale > ICON_MAX_SCALE) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer has an unsupported scale");
    return;
  }
  if (width <= 0 || height <= 0 || width != height ||
      width > ICON_MAX_SIDE) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer must be square and at most %d px",
                           ICON_MAX_SIDE);
    return;
  }
  if ((int64_t)stride < (int64_t)width * 4) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer stride is too small");
    return;
  }
  if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer format must be ARGB8888 or XRGB8888");
    return;
  }

  uint32_t *pixels =
      malloc((size_t)width * (size_t)height * sizeof(uint32_t));
  if (!pixels) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_shm_buffer_begin_access(shm);
  const uint8_t *data = wl_shm_buffer_get_data(shm);
  if (!data) {
    wl_shm_buffer_end_access(shm);
    free(pixels);
    wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                           "icon buffer has no backing storage");
    return;
  }
  for (int y = 0; y < height; y++) {
    const uint32_t *src =
        (const uint32_t *)(const void *)(data + (size_t)y * (size_t)stride);
    uint32_t *dst = pixels + (size_t)y * (size_t)width;
    for (int x = 0; x < width; x++)
      dst[x] = icon_pixel_to_rgba(src[x], format);
  }
  wl_shm_buffer_end_access(shm);

  struct lws_icon_entry *entry = NULL;
  struct lws_icon_entry *cur;
  wl_list_for_each(cur, &icon->entries, link) {
    if (cur->width == width && cur->height == height && cur->scale == scale) {
      entry = cur;
      break;
    }
  }
  if (entry) {
    free(entry->pixels);
    entry->pixels = pixels;
  } else {
    entry = calloc(1, sizeof(*entry));
    if (!entry) {
      free(pixels);
      wl_resource_post_no_memory(resource);
      return;
    }
    entry->width = width;
    entry->height = height;
    entry->scale = scale;
    entry->pixels = pixels;
    wl_list_insert(&icon->entries, &entry->link);
  }
}

static const struct xdg_toplevel_icon_manager_v1_interface icon_manager_impl = {
    .destroy = icon_manager_destroy,
    .create_icon = icon_manager_create_icon,
    .set_icon = icon_manager_set_icon,
};

static const struct xdg_toplevel_icon_v1_interface icon_impl = {
    .destroy = icon_destroy,
    .set_name = icon_set_name,
    .add_buffer = icon_add_buffer,
};

static void icon_manager_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
  (void)version;
  struct lws *lws = data;
  if (!lws || !lws->display)
    return;
  struct wl_resource *res = wl_resource_create(
      client, &xdg_toplevel_icon_manager_v1_interface, 1, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &icon_manager_impl, lws, NULL);
  xdg_toplevel_icon_manager_v1_send_icon_size(res, 128);
  xdg_toplevel_icon_manager_v1_send_icon_size(res, 256);
  xdg_toplevel_icon_manager_v1_send_done(res);
}

/* ---- toplevel lifecycle --------------------------------------------------- */

static void toplevel_cancel_close_timer(struct lws_toplevel *t) {
  if (t && t->close_timer) {
    wl_event_source_remove(t->close_timer);
    t->close_timer = NULL;
  }
}

static void toplevel_maybe_free(struct lws_toplevel *t) {
  if (!t)
    return;
  if (t->xdg_surface || t->xdg_toplevel || t->decoration)
    return;
  struct lws *lws = t->lws;
  toplevel_cancel_close_timer(t);
  if (t->link.next) {
    t->dead = true;
    lws_xdg_toplevel_unmapped(t);
  } else if (lws && lws->active == t) {
    lws->active = NULL;
    if (!lws->quitting) {
      lws_focus_refresh(lws);
      lws_schedule_repaint(lws);
    }
  }
  if (t->surface) {
    if (t->surface->toplevel == t)
      t->surface->toplevel = NULL;
    t->surface = NULL;
  }
  if (t->icon) {
    lws_icon_unref(t->icon);
    t->icon = NULL;
  }
  if (t->pending_icon) {
    lws_icon_unref(t->pending_icon);
    t->pending_icon = NULL;
  }
  free(t->title);
  free(t->app_id);
  free(t->pending_title);
  free(t->pending_app_id);
  free(t);
}

static void toplevel_resource_destroy(struct wl_resource *resource) {
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  t->xdg_toplevel = NULL;
  toplevel_cancel_close_timer(t);
  const bool was_task = t->mapped || t->link.next != NULL;
  t->dead = true;
  t->mapped = false;
  if (was_task)
    lws_xdg_toplevel_unmapped(t);
  toplevel_maybe_free(t);
}

static void xdg_surface_resource_destroy(struct wl_resource *resource) {
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  if (t->xdg_toplevel) {
    struct wl_resource *toplevel = t->xdg_toplevel;
    /* t->xdg_surface is still set, so the toplevel destroy handler cannot
     * free t underneath us. */
    wl_resource_destroy(toplevel);
  }
  t->xdg_surface = NULL;
  toplevel_maybe_free(t);
}

void lws_xdg_toplevel_mapped(struct lws_toplevel *t) {
  if (!t || !t->lws || t->mapped || t->dead || t->closing)
    return;
  struct lws *lws = t->lws;
  if (lws->quitting)
    return;
  t->mapped = true;
  if (t->link.next)
    wl_list_remove(&t->link);
  wl_list_insert(&lws->toplevels, &t->link);
  if (lws->overview)
    lws_overview_leave(lws, false);
  lws_activate_toplevel(lws, t);
}

void lws_xdg_toplevel_unmapped(struct lws_toplevel *t) {
  if (!t || !t->lws)
    return;
  struct lws *lws = t->lws;
  const bool was_linked = t->link.next != NULL;
  t->mapped = false;
  if (!was_linked)
    return;

  const bool was_active = lws->active == t;
  wl_list_remove(&t->link);
  toplevel_cancel_close_timer(t);

  if (was_active) {
    struct lws_toplevel *next = NULL;
    if (!wl_list_empty(&lws->toplevels))
      next = wl_container_of(lws->toplevels.next, next, link);
    lws->active = next;
    if (!lws->quitting && next)
      lws_xdg_toplevel_send_configure(next, true, true);
  }

  if (lws->quitting)
    return;
  if (lws->overview)
    lws_overview_task_removed(lws, t);
  lws_focus_refresh(lws);
  lws_schedule_repaint(lws);
}

void lws_xdg_toplevel_send_configure(struct lws_toplevel *t, bool activated,
                                     bool fullscreen) {
  if (!t || !t->lws || t->dead || t->lws->quitting)
    return;
  struct lws *lws = t->lws;
  if (!t->xdg_toplevel || !t->xdg_surface || !lws->display)
    return;

  struct wl_array states;
  wl_array_init(&states);
  if (fullscreen) {
    uint32_t *slot = wl_array_add(&states, sizeof(uint32_t));
    if (slot)
      *slot = XDG_TOPLEVEL_STATE_FULLSCREEN;
  }
  if (activated) {
    uint32_t *slot = wl_array_add(&states, sizeof(uint32_t));
    if (slot)
      *slot = XDG_TOPLEVEL_STATE_ACTIVATED;
  }
  const int32_t width = lws->output.width > 0 ? lws->output.width : 1080;
  const int32_t height = lws->output.height > 0 ? lws->output.height : 570;
  xdg_toplevel_send_configure(t->xdg_toplevel, width, height, &states);
  wl_array_release(&states);

  const uint32_t serial = wl_display_next_serial(lws->display);
  t->configure_serial = serial;
  xdg_surface_send_configure(t->xdg_surface, serial);
}

static void toplevel_apply_pending(struct lws_toplevel *t, bool *changed) {
  if (t->pending_title_set) {
    free(t->title);
    t->title = t->pending_title;
    t->pending_title = NULL;
    t->pending_title_set = false;
    *changed = true;
  }
  if (t->pending_app_id_set) {
    free(t->app_id);
    t->app_id = t->pending_app_id;
    t->pending_app_id = NULL;
    t->pending_app_id_set = false;
    *changed = true;
  }
  if (t->pending_icon_set) {
    if (t->icon)
      lws_icon_unref(t->icon);
    t->icon = t->pending_icon;
    t->pending_icon = NULL;
    t->pending_icon_set = false;
    *changed = true;
  }
}

static void maybe_map_toplevel(struct lws_toplevel *t) {
  if (!t || !t->lws || t->mapped || t->dead || t->closing)
    return;
  if (!t->xdg_toplevel || !t->xdg_surface)
    return;
  if (!t->initial_configure_sent || !t->configured)
    return;
  struct lws_surface *surface = t->surface;
  if (!surface || surface->destroyed || !surface->image ||
      surface->image_w <= 0 || surface->image_h <= 0)
    return;
  lws_xdg_toplevel_mapped(t);
}

void lws_xdg_surface_commit(struct lws_surface *surface) {
  if (!surface || surface->destroyed)
    return;
  struct lws_toplevel *t = surface->toplevel;
  if (!t || !t->lws || !t->xdg_surface)
    return;
  struct lws *lws = t->lws;
  if (t->dead)
    return;

  if (!t->xdg_toplevel) {
    /* xdg_surface without a toplevel role (the popup stub, or a client that
     * committed before assigning a role). Send a single bare configure so the
     * client is not stuck waiting. */
    if (!t->initial_configure_sent && surface->image) {
      const uint32_t serial = wl_display_next_serial(lws->display);
      t->configure_serial = serial;
      t->initial_configure_sent = true;
      xdg_surface_send_configure(t->xdg_surface, serial);
    }
    return;
  }

  bool changed = false;
  toplevel_apply_pending(t, &changed);

  if (!t->initial_configure_sent) {
    t->initial_configure_sent = true;
    lws_xdg_toplevel_send_configure(t, true, true);
  }

  if (t->mapped) {
    if (!surface->image) {
      /* attach(NULL) + commit unmaps an xdg_toplevel (the resource stays
       * alive and the client may map it again later). */
      lws_xdg_toplevel_unmapped(t);
      return;
    }
    if (changed && !lws->quitting)
      lws_ui_task_changed(lws, t);
    if (!lws->quitting)
      lws_schedule_repaint(lws);
    return;
  }

  maybe_map_toplevel(t);
}

/* ---- xdg_wm_base and xdg_positioner --------------------------------------- */

static void wm_base_destroy(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void positioner_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void positioner_noop2(struct wl_client *client,
                             struct wl_resource *resource, int32_t a,
                             int32_t b) {
  (void)client;
  (void)resource;
  (void)a;
  (void)b;
}

static void positioner_noop4(struct wl_client *client,
                             struct wl_resource *resource, int32_t a, int32_t b,
                             int32_t c, int32_t d) {
  (void)client;
  (void)resource;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
}

static void positioner_noop_u32(struct wl_client *client,
                                struct wl_resource *resource, uint32_t value) {
  (void)client;
  (void)resource;
  (void)value;
}

static void positioner_noop1(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  (void)resource;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = positioner_destroy,
    .set_size = positioner_noop2,
    .set_anchor_rect = positioner_noop4,
    .set_anchor = positioner_noop_u32,
    .set_gravity = positioner_noop_u32,
    .set_constraint_adjustment = positioner_noop_u32,
    .set_offset = positioner_noop2,
    .set_reactive = positioner_noop1,
    .set_parent_size = positioner_noop2,
    .set_parent_configure = positioner_noop_u32,
};

static void wm_base_create_positioner(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  int version = wl_resource_get_version(resource);
  if (version < 1)
    version = 1;
  if (version > 3)
    version = 3;
  struct wl_resource *pres =
      wl_resource_create(client, &xdg_positioner_interface, version, id);
  if (!pres) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(pres, &positioner_impl, NULL, NULL);
}

static struct lws_surface *find_surface(struct lws *lws,
                                        struct wl_resource *resource) {
  if (!lws || !resource)
    return NULL;
  struct lws_surface *surface;
  wl_list_for_each(surface, &lws->surfaces, link) {
    if (surface->resource == resource)
      return surface;
  }
  return NULL;
}

static void wm_base_get_xdg_surface(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t id,
                                    struct wl_resource *surface_resource) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  struct lws_surface *surface = find_surface(lws, surface_resource);
  if (!surface || surface->destroyed) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "get_xdg_surface: argument is not a live wl_surface");
    return;
  }
  if (surface->toplevel) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "wl_surface already has an xdg_surface role");
    return;
  }

  struct lws_toplevel *t = calloc(1, sizeof(*t));
  if (!t) {
    wl_client_post_no_memory(client);
    return;
  }
  int version = wl_resource_get_version(resource);
  if (version < 1)
    version = 1;
  if (version > 3)
    version = 3;
  struct wl_resource *xres =
      wl_resource_create(client, &xdg_surface_interface, version, id);
  if (!xres) {
    free(t);
    wl_client_post_no_memory(client);
    return;
  }
  t->lws = lws;
  t->surface = surface;
  t->xdg_surface = xres;
  surface->toplevel = t;
  wl_resource_set_implementation(xres, &xdg_surface_impl, t,
                                 xdg_surface_resource_destroy);
}

static void wm_base_pong(struct wl_client *client,
                         struct wl_resource *resource, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)serial;
}

static void wm_base_bind(struct wl_client *client, void *data,
                         uint32_t version, uint32_t id) {
  struct lws *lws = data;
  if (!lws || !lws->display)
    return;
  int v = (int)version;
  if (v > 3)
    v = 3;
  if (v < 1)
    v = 1;
  struct wl_resource *res =
      wl_resource_create(client, &xdg_wm_base_interface, v, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &wm_base_impl, lws, NULL);
}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

/* ---- xdg_popup stub ------------------------------------------------------- */

struct lws_popup {
  struct lws *lws;
  struct wl_resource *resource;
  struct wl_resource *xdg_surface;
  struct wl_listener surface_destroy;
  bool listener_added;
};

static void popup_resource_destroy(struct wl_resource *resource) {
  struct lws_popup *popup = wl_resource_get_user_data(resource);
  if (!popup)
    return;
  if (popup->listener_added && popup->xdg_surface) {
    wl_list_remove(&popup->surface_destroy.link);
    popup->surface_destroy.link.next = NULL;
    popup->surface_destroy.link.prev = NULL;
  }
  popup->listener_added = false;
  wl_resource_set_user_data(resource, NULL);
  free(popup);
}

static void popup_xdg_surface_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct lws_popup *popup =
      wl_container_of(listener, popup, surface_destroy);
  wl_list_remove(&popup->surface_destroy.link);
  popup->surface_destroy.link.next = NULL;
  popup->surface_destroy.link.prev = NULL;
  popup->listener_added = false;
  popup->xdg_surface = NULL;
  struct wl_resource *resource = popup->resource;
  popup->resource = NULL;
  if (resource)
    wl_resource_destroy(resource); /* frees popup via destroy handler */
  else
    free(popup);
}

static void popup_destroy(struct wl_client *client,
                          struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void popup_grab(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *seat, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  /* Popups are a stub: nothing is mapped, so there is nothing to grab. */
}

static void popup_reposition(struct wl_client *client,
                             struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token) {
  (void)client;
  (void)positioner;
  if (wl_resource_get_version(resource) >= 3)
    xdg_popup_send_repositioned(resource, token);
}

static const struct xdg_popup_interface popup_impl = {
    .destroy = popup_destroy,
    .grab = popup_grab,
    .reposition = popup_reposition,
};

static void xdg_surface_get_popup(struct wl_client *client,
                                  struct wl_resource *resource, uint32_t id,
                                  struct wl_resource *parent,
                                  struct wl_resource *positioner) {
  (void)parent;
  (void)positioner;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t || !t->lws || !t->lws->display)
    return;
  struct lws *lws = t->lws;

  /* Do not advertise real popup support: create a no-op xdg_popup that is
   * immediately dismissed with popup_done. Normal toplevel clients work; a
   * client that actually wants a menu sees it close at once instead of the
   * compositor crashing or hanging. */
  if (t->xdg_toplevel || t->dead ||
      wl_resource_get_destroy_listener(resource,
                                       popup_xdg_surface_gone) != NULL) {
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "xdg_surface already has a role");
    return;
  }

  int version = wl_resource_get_version(resource);
  if (version < 1)
    version = 1;
  if (version > 7)
    version = 7;
  struct wl_resource *pres =
      wl_resource_create(client, &xdg_popup_interface, version, id);
  if (!pres) {
    wl_client_post_no_memory(client);
    return;
  }
  struct lws_popup *popup = calloc(1, sizeof(*popup));
  if (!popup) {
    wl_resource_destroy(pres);
    wl_client_post_no_memory(client);
    return;
  }
  popup->lws = lws;
  popup->resource = pres;
  popup->xdg_surface = resource;
  popup->surface_destroy.notify = popup_xdg_surface_gone;
  wl_resource_set_implementation(pres, &popup_impl, popup,
                                 popup_resource_destroy);
  wl_resource_add_destroy_listener(resource, &popup->surface_destroy);
  popup->listener_added = true;

  const uint32_t serial = wl_display_next_serial(lws->display);
  t->configure_serial = serial;
  t->initial_configure_sent = true;
  xdg_surface_send_configure(resource, serial);
  xdg_popup_send_configure(pres, 0, 0, 1, 1);
  xdg_popup_send_popup_done(pres);
}

/* ---- xdg_surface requests ------------------------------------------------- */

static void xdg_surface_destroy(struct wl_client *client,
                                struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void xdg_surface_get_toplevel(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t id) {
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  if (t->xdg_toplevel || t->dead ||
      wl_resource_get_destroy_listener(resource, popup_xdg_surface_gone) !=
          NULL) {
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "xdg_surface already has a role");
    return;
  }
  int version = wl_resource_get_version(resource);
  if (version < 1)
    version = 1;
  if (version > 3)
    version = 3;
  struct wl_resource *tres =
      wl_resource_create(client, &xdg_toplevel_interface, version, id);
  if (!tres) {
    wl_client_post_no_memory(client);
    return;
  }
  t->xdg_toplevel = tres;
  t->dead = false;
  t->closing = false;
  t->mapped = false;
  t->configured = false;
  t->initial_configure_sent = false;
  wl_resource_set_implementation(tres, &xdg_toplevel_impl, t,
                                 toplevel_resource_destroy);
}

static void xdg_surface_set_window_geometry(struct wl_client *client,
                                            struct wl_resource *resource,
                                            int32_t x, int32_t y, int32_t width,
                                            int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
  /* Every toplevel covers the whole output. */
}

static void xdg_surface_ack_configure(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t serial) {
  (void)client;
  (void)serial;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t || t->dead)
    return;
  t->configured = true;
  maybe_map_toplevel(t);
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure = xdg_surface_ack_configure,
};

/* ---- xdg_toplevel requests ------------------------------------------------ */

static void toplevel_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void toplevel_noop_parent(struct wl_client *client,
                                 struct wl_resource *resource,
                                 struct wl_resource *parent) {
  (void)client;
  (void)resource;
  (void)parent;
}

static void toplevel_set_title(struct wl_client *client,
                               struct wl_resource *resource,
                               const char *title) {
  (void)client;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t || t->dead)
    return;
  char *copy = dup_string_capped(title ? title : "", TITLE_MAX);
  if (!copy)
    return;
  free(t->pending_title);
  t->pending_title = copy;
  t->pending_title_set = true;
}

static void toplevel_set_app_id(struct wl_client *client,
                                struct wl_resource *resource,
                                const char *app_id) {
  (void)client;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t || t->dead)
    return;
  char *copy = dup_string_capped(app_id ? app_id : "", APP_ID_MAX);
  if (!copy)
    return;
  free(t->pending_app_id);
  t->pending_app_id = copy;
  t->pending_app_id_set = true;
}

static void toplevel_show_window_menu(struct wl_client *client,
                                      struct wl_resource *resource,
                                      struct wl_resource *seat, uint32_t serial,
                                      int32_t x, int32_t y) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)x;
  (void)y;
}

static void toplevel_move(struct wl_client *client,
                          struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
}

static void toplevel_resize(struct wl_client *client,
                            struct wl_resource *resource,
                            struct wl_resource *seat, uint32_t serial,
                            uint32_t edges) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)edges;
}

static void toplevel_noop_size(struct wl_client *client,
                               struct wl_resource *resource, int32_t width,
                               int32_t height) {
  (void)client;
  (void)resource;
  (void)width;
  (void)height;
}

static void toplevel_noop(struct wl_client *client,
                          struct wl_resource *resource) {
  (void)client;
  (void)resource;
}

static void toplevel_set_fullscreen(struct wl_client *client,
                                    struct wl_resource *resource,
                                    struct wl_resource *output) {
  (void)client;
  (void)output;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t || t->dead || !t->lws || t->lws->quitting)
    return;
  /* Already fullscreen; reaffirm state for clients that ask explicitly after
   * the initial configure. */
  if (t->initial_configure_sent && t->xdg_toplevel && t->xdg_surface)
    lws_xdg_toplevel_send_configure(t, t->lws->active == t, true);
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_noop_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_noop_size,
    .set_min_size = toplevel_noop_size,
    .set_maximized = toplevel_noop,
    .unset_maximized = toplevel_noop,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_noop,
    .set_minimized = toplevel_noop,
};

/* ---- xdg-decoration ------------------------------------------------------- */

static void decoration_resource_destroy(struct wl_resource *resource) {
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  if (t->decoration == resource)
    t->decoration = NULL;
  toplevel_maybe_free(t);
}

static void decoration_manager_destroy(struct wl_client *client,
                                       struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void decoration_manager_get_toplevel_decoration(
    struct wl_client *client, struct wl_resource *resource, uint32_t id,
    struct wl_resource *toplevel) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  struct lws_toplevel *t = NULL;
  if (toplevel &&
      wl_resource_instance_of(toplevel, &xdg_toplevel_interface,
                              &xdg_toplevel_impl))
    t = wl_resource_get_user_data(toplevel);
  if (!t || t->lws != lws || t->dead || !t->xdg_toplevel) {
    wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                           "get_toplevel_decoration: invalid xdg_toplevel");
    return;
  }

  struct wl_resource *dres = wl_resource_create(
      client, &zxdg_toplevel_decoration_v1_interface, 1, id);
  if (!dres) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(dres, &decoration_impl, t,
                                 decoration_resource_destroy);
  if (t->decoration) {
    wl_resource_post_error(
        dres, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
        "toplevel already has a decoration object");
    return;
  }
  t->decoration = dres;
  zxdg_toplevel_decoration_v1_send_configure(
      dres, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void decoration_manager_bind(struct wl_client *client, void *data,
                                    uint32_t version, uint32_t id) {
  (void)version;
  struct lws *lws = data;
  if (!lws || !lws->display)
    return;
  struct wl_resource *res = wl_resource_create(
      client, &zxdg_decoration_manager_v1_interface, 1, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &decoration_manager_impl, lws, NULL);
}

static void decoration_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void decoration_after_mode_change(struct lws_toplevel *t) {
  if (!t || !t->lws || t->lws->quitting)
    return;
  if (t->initial_configure_sent && t->xdg_toplevel && t->xdg_surface)
    lws_xdg_toplevel_send_configure(t, t->lws->active == t, true);
}

static void decoration_set_mode(struct wl_client *client,
                                struct wl_resource *resource, uint32_t mode) {
  (void)client;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  if (t->dead || !t->xdg_toplevel) {
    wl_resource_post_error(
        resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
        "toplevel was destroyed before its decoration object");
    return;
  }
  if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
      mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) {
    wl_resource_post_error(resource,
                           ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                           "invalid decoration mode %u", mode);
    return;
  }
  /* Server-side decorations are forced; windows are fullscreen anyway. */
  zxdg_toplevel_decoration_v1_send_configure(
      resource, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  decoration_after_mode_change(t);
}

static void decoration_unset_mode(struct wl_client *client,
                                  struct wl_resource *resource) {
  (void)client;
  struct lws_toplevel *t = wl_resource_get_user_data(resource);
  if (!t)
    return;
  if (t->dead || !t->xdg_toplevel) {
    wl_resource_post_error(
        resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
        "toplevel was destroyed before its decoration object");
    return;
  }
  zxdg_toplevel_decoration_v1_send_configure(
      resource, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  decoration_after_mode_change(t);
}

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = decoration_destroy,
    .set_mode = decoration_set_mode,
    .unset_mode = decoration_unset_mode,
};

static const struct zxdg_decoration_manager_v1_interface
    decoration_manager_impl = {
        .destroy = decoration_manager_destroy,
        .get_toplevel_decoration = decoration_manager_get_toplevel_decoration,
};

/* ---- global registration -------------------------------------------------- */

void lws_xdg_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  lws->xdg_wm_base =
      wl_global_create(lws->display, &xdg_wm_base_interface, 3, lws,
                       wm_base_bind);
  lws->xdg_icon_manager = wl_global_create(
      lws->display, &xdg_toplevel_icon_manager_v1_interface, 1, lws,
      icon_manager_bind);
  lws->xdg_decoration_manager = wl_global_create(
      lws->display, &zxdg_decoration_manager_v1_interface, 1, lws,
      decoration_manager_bind);
}
