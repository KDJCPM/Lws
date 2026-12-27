/* wl_data_device_manager (clipboard + drag-and-drop) and
 * zwp_primary_selection_device_manager_v1 (primary selection).
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <primary-selection-unstable-v1-server-protocol.h>

#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum data_kind { DATA_CLIPBOARD = 0, DATA_PRIMARY = 1 };

struct data_source {
  struct lws *lws;
  enum data_kind kind;
  struct wl_resource *resource;
  char **mimes;
  size_t n_mimes, cap_mimes;
  uint32_t actions;      /* wl_data_source.set_actions (DnD) */
  bool used;             /* set_selection/start_drag already used it */
  struct wl_list link;   /* data_state.sources */
};

struct data_offer {
  struct lws *lws;
  enum data_kind kind;
  struct wl_resource *resource;
  struct data_device *device; /* NULL after the device was destroyed */
  struct data_source *source; /* NULL if source was destroyed / no data */
  bool is_dnd;
  bool selected;              /* sent as a selection offer */
  bool dropped;               /* DnD drop delivered to the target */
  bool finished;              /* target called finish */
  char **mimes;
  size_t n_mimes, cap_mimes;
  uint32_t actions;           /* target-supported actions */
  uint32_t preferred_action;
  uint32_t action;            /* chosen action (copy/move/none) */
  struct wl_list link;        /* data_state.offers */
};

struct data_device {
  struct lws *lws;
  enum data_kind kind;
  struct wl_client *client;
  struct wl_resource *resource;
  struct data_offer *selection_offer;
  struct data_offer *drag_offer;
  struct wl_list link; /* data_state.devices */
};

struct data_state {
  struct lws *lws;
  struct data_source *selection[2];
  struct wl_list sources;
  struct wl_list devices;
  struct wl_list offers;
  struct wl_client *focus_client;

  /* Drag-and-drop (clipboard device only). */
  bool drag_active;
  bool drag_dropped;
  struct data_source *drag_source;
  struct data_device *drag_device;
  struct data_offer *drag_offer;
  struct wl_resource *drag_surface;
};

static const struct wl_data_source_interface data_source_impl;
static const struct wl_data_offer_interface data_offer_impl;
static const struct wl_data_device_interface data_device_impl;
static const struct wl_data_device_manager_interface data_manager_impl;
static const struct zwp_primary_selection_source_v1_interface primary_source_impl;
static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl;
static const struct zwp_primary_selection_device_v1_interface primary_device_impl;
static const struct zwp_primary_selection_device_manager_v1_interface
    primary_manager_impl;
static void offer_resource_destroy(struct wl_resource *resource);
static void source_maybe_free(struct data_state *st, struct data_source *src);

static struct data_state *state_of(struct lws *lws) {
  return lws ? (struct data_state *)lws->data_state : NULL;
}

/* ---- MIME lists ----------------------------------------------------------- */

static bool mime_add(char ***list, size_t *n, size_t *cap, const char *mime) {
  if (!mime)
    return false;
  for (size_t i = 0; i < *n; i++)
    if (strcmp((*list)[i], mime) == 0)
      return false;
  if (*n == *cap) {
    size_t nc = *cap ? *cap * 2 : 8;
    char **nl = realloc(*list, nc * sizeof(*nl));
    if (!nl)
      return false;
    *list = nl;
    *cap = nc;
  }
  char *copy = strdup(mime);
  if (!copy)
    return false;
  (*list)[(*n)++] = copy;
  return true;
}

static void mime_list_free(char **list, size_t n) {
  for (size_t i = 0; i < n; i++)
    free(list[i]);
  free(list);
}

static void offer_append_mime(struct data_offer *offer, const char *mime) {
  if (!offer || !mime_add(&offer->mimes, &offer->n_mimes, &offer->cap_mimes,
                          mime))
    return;
  if (!offer->resource)
    return;
  if (offer->kind == DATA_CLIPBOARD)
    wl_data_offer_send_offer(offer->resource, mime);
  else
    zwp_primary_selection_offer_v1_send_offer(offer->resource, mime);
}

/* ---- selection helpers ---------------------------------------------------- */

static bool source_is_current(struct data_state *st, struct data_source *src) {
  if (!st || !src)
    return false;
  return st->selection[src->kind] == src;
}

static void source_free(struct data_source *src) {
  if (!src)
    return;
  if (src->link.next) {
    wl_list_remove(&src->link);
    src->link.next = NULL;
    src->link.prev = NULL;
  }
  mime_list_free(src->mimes, src->n_mimes);
  free(src);
}

/* A client-owned wl_data_source can be destroyed while the selection, an
 * offer or a drag still points at it. Keep the struct until those references
 * are gone, then free it so clipboard use does not leak unboundedly. */
static void source_maybe_free(struct data_state *st, struct data_source *src) {
  if (!st || !src || src->resource)
    return;
  if (st->selection[src->kind] == src || st->drag_source == src)
    return;
  struct data_offer *offer;
  wl_list_for_each(offer, &st->offers, link) {
    if (offer->source == src)
      return;
  }
  source_free(src);
}

static struct data_device *device_by_client(struct data_state *st,
                                            enum data_kind kind,
                                            struct wl_client *client) {
  if (!st || !client)
    return NULL;
  struct data_device *dev;
  wl_list_for_each(dev, &st->devices, link) {
    if (dev->kind == kind && dev->client == client)
      return dev;
  }
  return NULL;
}

static void device_clear_selection_offer(struct data_device *dev) {
  if (!dev)
    return;
  if (dev->selection_offer) {
    dev->selection_offer->selected = false;
    dev->selection_offer = NULL;
  }
}

static void send_selection_null(struct data_device *dev) {
  if (!dev || !dev->resource)
    return;
  device_clear_selection_offer(dev);
  if (dev->kind == DATA_CLIPBOARD)
    wl_data_device_send_selection(dev->resource, NULL);
  else
    zwp_primary_selection_device_v1_send_selection(dev->resource, NULL);
}

static struct data_offer *offer_create(struct data_state *st,
                                       struct data_device *dev,
                                       struct data_source *source,
                                       bool is_dnd) {
  if (!st || !dev || !dev->resource)
    return NULL;
  struct data_offer *offer = calloc(1, sizeof(*offer));
  if (!offer)
    return NULL;
  offer->lws = st->lws;
  offer->kind = dev->kind;
  offer->device = dev;
  offer->source = source;
  offer->is_dnd = is_dnd;
  offer->resource = wl_resource_create(
      dev->client,
      dev->kind == DATA_CLIPBOARD ? &wl_data_offer_interface
                                  : &zwp_primary_selection_offer_v1_interface,
      wl_resource_get_version(dev->resource), 0);
  if (!offer->resource) {
    free(offer);
    return NULL;
  }
  wl_list_insert(st->offers.prev, &offer->link);
  if (source) {
    /* Copy the MIME list only; the data_offer event must introduce the object
     * before any wl_data_offer.offer events (see offer_send_mimes). */
    for (size_t i = 0; i < source->n_mimes; i++)
      (void)mime_add(&offer->mimes, &offer->n_mimes, &offer->cap_mimes,
                     source->mimes[i]);
  }
  wl_resource_set_implementation(
      offer->resource,
      (const void *)(dev->kind == DATA_CLIPBOARD ? (const void *)&data_offer_impl
                                                 : (const void *)&primary_offer_impl),
      offer, offer_resource_destroy);
  return offer;
}

static void offer_send_mimes(struct data_offer *offer) {
  if (!offer || !offer->resource)
    return;
  for (size_t i = 0; i < offer->n_mimes; i++) {
    if (offer->kind == DATA_CLIPBOARD)
      wl_data_offer_send_offer(offer->resource, offer->mimes[i]);
    else
      zwp_primary_selection_offer_v1_send_offer(offer->resource,
                                                offer->mimes[i]);
  }
}

/* Send the current selection (or NULL) to one device, creating a fresh offer
 * for the current source. Client-owned old offers stay alive; the client
 * destroys them when it receives the new selection. */
static void device_send_selection(struct data_state *st, struct data_device *dev,
                                  bool focused) {
  if (!st || !dev || !dev->resource)
    return;
  struct data_source *src =
      focused ? st->selection[dev->kind] : NULL;
  if (!src) {
    send_selection_null(dev);
    return;
  }
  struct data_offer *offer = offer_create(st, dev, src, false);
  if (!offer) {
    send_selection_null(dev);
    return;
  }
  offer->selected = true;
  dev->selection_offer = offer;
  if (dev->kind == DATA_CLIPBOARD) {
    wl_data_device_send_data_offer(dev->resource, offer->resource);
    offer_send_mimes(offer);
    wl_data_device_send_selection(dev->resource, offer->resource);
  } else {
    zwp_primary_selection_device_v1_send_data_offer(dev->resource,
                                                    offer->resource);
    offer_send_mimes(offer);
    zwp_primary_selection_device_v1_send_selection(dev->resource,
                                                   offer->resource);
  }
}

/* Update data devices after the selection for `kind` changed. Per the Wayland
 * protocol, selection offers are delivered to the keyboard-focused client
 * immediately before focus and whenever the selection changes while focused;
 * wl-clipboard's wl-paste relies on that (it creates a tiny popup surface to
 * get focus before receiving the offer). Unfocused devices get selection(NULL)
 * if they previously held an offer. */
static void broadcast_selection(struct data_state *st, enum data_kind kind) {
  struct data_device *dev, *tmp;
  wl_list_for_each_safe(dev, tmp, &st->devices, link) {
    if (dev->kind != kind)
      continue;
    bool focused = st->focus_client && dev->client == st->focus_client;
    if (focused)
      device_send_selection(st, dev, true);
    else if (dev->selection_offer)
      send_selection_null(dev);
  }
}

static void send_selection_null_to_client(struct data_state *st,
                                          enum data_kind kind,
                                          struct wl_client *client) {
  struct data_device *dev, *tmp;
  wl_list_for_each_safe(dev, tmp, &st->devices, link) {
    if (dev->kind == kind && dev->client == client)
      send_selection_null(dev);
  }
}

/* Set the selection to `source` (or NULL) and notify devices + old source. */
static void set_selection_internal(struct data_state *st, enum data_kind kind,
                                   struct data_source *source) {
  if (!st)
    return;
  struct data_source *old = st->selection[kind];
  if (old == source)
    return;
  if (old && old->resource) {
    if (kind == DATA_CLIPBOARD)
      wl_data_source_send_cancelled(old->resource);
    else
      zwp_primary_selection_source_v1_send_cancelled(old->resource);
  }
  st->selection[kind] = source;
  broadcast_selection(st, kind);
}

/* ---- drag-and-drop -------------------------------------------------------- */

static void drag_clear_state(struct data_state *st) {
  if (!st)
    return;
  struct data_source *src = st->drag_source;
  st->drag_active = false;
  st->drag_dropped = false;
  st->drag_source = NULL;
  st->drag_device = NULL;
  st->drag_offer = NULL;
  st->drag_surface = NULL;
  (void)src;
}

static void drag_cancel(struct data_state *st, bool notify_source) {
  if (!st || !st->drag_active)
    return;
  if (notify_source && st->drag_source && st->drag_source->resource)
    wl_data_source_send_cancelled(st->drag_source->resource);
  if (st->drag_device && st->drag_device->resource &&
      !st->drag_dropped) {
    wl_data_device_send_leave(st->drag_device->resource);
  }
  if (st->drag_device && st->drag_device->drag_offer == st->drag_offer)
    st->drag_device->drag_offer = NULL;
  drag_clear_state(st);
}

static struct data_device *drag_target_device(struct data_state *st) {
  if (!st || !st->lws)
    return NULL;
  struct wl_resource *focus = st->lws->pointer_focus;
  if (!focus)
    focus = st->lws->keyboard_focus;
  if (!focus)
    return NULL;
  return device_by_client(st, DATA_CLIPBOARD,
                          wl_resource_get_client(focus));
}

static void drag_enter_target(struct data_state *st, struct data_device *dev,
                              struct wl_resource *surface,
                              struct data_source *source) {
  if (!st || !dev || !dev->resource || !surface)
    return;
  struct data_offer *offer = NULL;
  if (source) {
    offer = offer_create(st, dev, source, true);
  }
  st->drag_device = dev;
  st->drag_surface = surface;
  st->drag_offer = offer;
  dev->drag_offer = offer;
  if (offer) {
    wl_data_device_send_data_offer(dev->resource, offer->resource);
    offer_send_mimes(offer);
    if (source && source->actions &&
        wl_resource_get_version(offer->resource) >= 3)
      wl_data_offer_send_source_actions(offer->resource, source->actions);
  }
  wl_data_device_send_enter(dev->resource, wl_display_next_serial(st->lws->display),
                            surface,
                            wl_fixed_from_double(st->lws->pointer_x),
                            wl_fixed_from_double(st->lws->pointer_y),
                            offer ? offer->resource : NULL);
}

/* Re-evaluate the current drag target after pointer/keyboard focus changed.
 * Returns true if the target device changed. */
static void drag_update_target(struct data_state *st) {
  if (!st || !st->drag_active || st->drag_dropped)
    return;
  struct wl_resource *focus = st->lws ? st->lws->pointer_focus : NULL;
  if (!focus && st->lws)
    focus = st->lws->keyboard_focus;
  struct data_device *dev = drag_target_device(st);
  if (!dev || !focus) {
    /* Dragging outside any Lws surface cancels the operation. */
    drag_cancel(st, true);
    return;
  }
  if (dev == st->drag_device && focus == st->drag_surface)
    return;
  if (st->drag_device && st->drag_device->resource)
    wl_data_device_send_leave(st->drag_device->resource);
  if (st->drag_device && st->drag_device->drag_offer == st->drag_offer)
    st->drag_device->drag_offer = NULL;
  drag_enter_target(st, dev, focus, st->drag_source);
}

/* ---- wl_data_offer / primary offer ---------------------------------------- */

static void offer_resource_destroy(struct wl_resource *resource) {
  struct data_offer *offer = wl_resource_get_user_data(resource);
  if (!offer)
    return;
  offer->resource = NULL;
  struct data_state *st = state_of(offer->lws);
  struct data_source *src = offer->source;
  if (st && st->drag_offer == offer && st->drag_active) {
    bool dropped = st->drag_dropped;
    if (offer->device && offer->device->resource && !dropped)
      wl_data_device_send_leave(offer->device->resource);
    if (!dropped && st->drag_source && st->drag_source->resource)
      wl_data_source_send_cancelled(st->drag_source->resource);
    if (offer->device && offer->device->drag_offer == offer)
      offer->device->drag_offer = NULL;
    drag_clear_state(st);
  }
  if (offer->device) {
    if (offer->device->selection_offer == offer)
      offer->device->selection_offer = NULL;
    if (offer->device->drag_offer == offer)
      offer->device->drag_offer = NULL;
  }
  if (offer->link.next) {
    wl_list_remove(&offer->link);
    offer->link.next = NULL;
    offer->link.prev = NULL;
  }
  mime_list_free(offer->mimes, offer->n_mimes);
  free(offer);
  source_maybe_free(st, src);
}

static void offer_send_to_source(struct data_offer *offer, const char *mime,
                                 int32_t fd) {
  if (fd < 0)
    return;
  if (!offer) {
    close(fd);
    return;
  }
  struct data_source *src = offer->source;
  if (!src || !src->resource) {
    close(fd);
    return;
  }
  /* wl_closure_marshal dups the fd for the outgoing event; the request fd
   * received by the server is owned by this handler and must be closed here
   * (same as wlroots' client_data_source_send). Otherwise the sender's pipe
   * write end stays open in Lws and the reader never sees EOF. */
  if (src->kind == DATA_CLIPBOARD)
    wl_data_source_send_send(src->resource, mime ? mime : "", fd);
  else
    zwp_primary_selection_source_v1_send_send(src->resource,
                                              mime ? mime : "", fd);
  close(fd);
}

static void clipboard_offer_accept(struct wl_client *client,
                                   struct wl_resource *resource,
                                   uint32_t serial, const char *mime_type) {
  (void)client;
  (void)serial;
  struct data_offer *offer = wl_resource_get_user_data(resource);
  if (!offer)
    return;
  if (offer->is_dnd && offer->source && offer->source->resource &&
      offer->source->kind == DATA_CLIPBOARD)
    wl_data_source_send_target(offer->source->resource, mime_type);
}

static void clipboard_offer_receive(struct wl_client *client,
                                    struct wl_resource *resource,
                                    const char *mime_type, int32_t fd) {
  (void)client;
  struct data_offer *offer = wl_resource_get_user_data(resource);
  offer_send_to_source(offer, mime_type, fd);
}

static void clipboard_offer_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static uint32_t choose_dnd_action(const struct data_offer *offer) {
  uint32_t allowed = offer->actions;
  if (offer->source && offer->source->actions)
    allowed &= offer->source->actions;
  if (!allowed)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  if (offer->preferred_action && (offer->preferred_action & allowed))
    return offer->preferred_action;
  if (allowed & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
  if (allowed & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
  return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static void offer_update_action(struct data_offer *offer) {
  if (!offer || !offer->is_dnd)
    return;
  uint32_t action = choose_dnd_action(offer);
  if (action == offer->action)
    return;
  offer->action = action;
  if (offer->resource)
    wl_data_offer_send_action(offer->resource, action);
  if (offer->source && offer->source->resource &&
      wl_resource_get_version(offer->source->resource) >= 3)
    wl_data_source_send_action(offer->source->resource, action);
}

static void clipboard_offer_finish(struct wl_client *client,
                                   struct wl_resource *resource) {
  (void)client;
  struct data_offer *offer = wl_resource_get_user_data(resource);
  if (!offer || !offer->is_dnd || offer->finished)
    return;
  struct data_state *st = state_of(offer->lws);
  offer->finished = true;
  if (st && st->drag_source && st->drag_source->resource)
    wl_data_source_send_dnd_finished(st->drag_source->resource);
  if (st && st->drag_offer == offer) {
    if (offer->device && offer->device->drag_offer == offer)
      offer->device->drag_offer = NULL;
    drag_clear_state(st);
  }
}

static void clipboard_offer_set_actions(struct wl_client *client,
                                        struct wl_resource *resource,
                                        uint32_t dnd_actions,
                                        uint32_t preferred_action) {
  (void)client;
  struct data_offer *offer = wl_resource_get_user_data(resource);
  if (!offer)
    return;
  if (dnd_actions & ~7u) {
    wl_resource_post_error(resource,
                           WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,
                           "invalid drag-and-drop actions");
    return;
  }
  if (preferred_action &&
      ((!(preferred_action & dnd_actions)) ||
       (preferred_action & (preferred_action - 1)))) {
    wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_ACTION,
                           "invalid preferred drag-and-drop action");
    return;
  }
  if (!offer->is_dnd) {
    wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_OFFER,
                           "set_actions on a non-drag offer");
    return;
  }
  offer->actions = dnd_actions;
  offer->preferred_action = preferred_action;
  offer_update_action(offer);
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = clipboard_offer_accept,
    .receive = clipboard_offer_receive,
    .destroy = clipboard_offer_destroy,
    .finish = clipboard_offer_finish,
    .set_actions = clipboard_offer_set_actions,
};

static void primary_offer_receive(struct wl_client *client,
                                  struct wl_resource *resource,
                                  const char *mime_type, int32_t fd) {
  (void)client;
  struct data_offer *offer = wl_resource_get_user_data(resource);
  offer_send_to_source(offer, mime_type, fd);
}

static void primary_offer_destroy(struct wl_client *client,
                                  struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl =
    {
        .receive = primary_offer_receive,
        .destroy = primary_offer_destroy,
    };

/* ---- wl_data_source / primary source -------------------------------------- */

static void source_offer_common(struct data_source *src, const char *mime) {
  if (!src || !mime_add(&src->mimes, &src->n_mimes, &src->cap_mimes, mime))
    return;
  /* If this source is already the selection, existing offers need the new
   * MIME type too (clients are allowed to add types before/after commit). */
  struct data_state *st = state_of(src->lws);
  if (!st || !source_is_current(st, src))
    return;
  struct data_offer *offer;
  wl_list_for_each(offer, &st->offers, link) {
    if (offer->source == src && !offer->is_dnd)
      offer_append_mime(offer, mime);
  }
}

static void clipboard_source_offer(struct wl_client *client,
                                   struct wl_resource *resource,
                                   const char *mime_type) {
  (void)client;
  source_offer_common(wl_resource_get_user_data(resource), mime_type);
}

static void clipboard_source_destroy(struct wl_client *client,
                                     struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void clipboard_source_set_actions(struct wl_client *client,
                                         struct wl_resource *resource,
                                         uint32_t dnd_actions) {
  (void)client;
  struct data_source *src = wl_resource_get_user_data(resource);
  if (!src)
    return;
  if (dnd_actions & ~7u) {
    wl_resource_post_error(resource,
                           WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                           "invalid drag-and-drop actions");
    return;
  }
  src->actions = dnd_actions;
}

static const struct wl_data_source_interface data_source_impl = {
    .offer = clipboard_source_offer,
    .destroy = clipboard_source_destroy,
    .set_actions = clipboard_source_set_actions,
};

static void primary_source_offer(struct wl_client *client,
                                 struct wl_resource *resource,
                                 const char *mime_type) {
  (void)client;
  source_offer_common(wl_resource_get_user_data(resource), mime_type);
}

static void primary_source_destroy(struct wl_client *client,
                                   struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_source_v1_interface primary_source_impl =
    {
        .offer = primary_source_offer,
        .destroy = primary_source_destroy,
    };

static void source_resource_destroy(struct wl_resource *resource) {
  struct data_source *src = wl_resource_get_user_data(resource);
  if (!src)
    return;
  src->resource = NULL;
  struct data_state *st = state_of(src->lws);
  if (!st)
    return;
  if (st->selection[src->kind] == src)
    set_selection_internal(st, src->kind, NULL);
  if (st->drag_active && st->drag_source == src)
    drag_cancel(st, false);
  source_maybe_free(st, src);
}

static void source_resource_destroy_clipboard(struct wl_resource *resource) {
  source_resource_destroy(resource);
}

static struct data_source *source_create(struct lws *lws,
                                         enum data_kind kind,
                                         struct wl_client *client,
                                         uint32_t id, uint32_t version) {
  struct data_state *st = state_of(lws);
  if (!st)
    return NULL;
  struct data_source *src = calloc(1, sizeof(*src));
  if (!src)
    return NULL;
  src->lws = lws;
  src->kind = kind;
  if (kind == DATA_CLIPBOARD && version > 3)
    version = 3;
  if (kind == DATA_PRIMARY)
    version = 1;
  src->resource = wl_resource_create(
      client,
      kind == DATA_CLIPBOARD
          ? &wl_data_source_interface
          : &zwp_primary_selection_source_v1_interface,
      version, id);
  if (!src->resource) {
    free(src);
    return NULL;
  }
  wl_list_insert(st->sources.prev, &src->link);
  wl_resource_set_implementation(
      src->resource,
      (const void *)(kind == DATA_CLIPBOARD ? (const void *)&data_source_impl
                                            : (const void *)&primary_source_impl),
      src, source_resource_destroy_clipboard);
  return src;
}

/* ---- wl_data_device / primary device -------------------------------------- */

static void clipboard_device_set_selection(struct wl_client *client,
                                           struct wl_resource *resource,
                                           struct wl_resource *source_res,
                                           uint32_t serial) {
  (void)client;
  (void)serial;
  struct data_device *dev = wl_resource_get_user_data(resource);
  if (!dev)
    return;
  struct data_state *st = state_of(dev->lws);
  if (!st)
    return;
  struct data_source *src = NULL;
  if (source_res) {
    src = wl_resource_get_user_data(source_res);
    if (!src || src->kind != DATA_CLIPBOARD) {
      wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                             "invalid data source");
      return;
    }
    if (src->used) {
      wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                             "data source already used");
      return;
    }
    src->used = true;
  }
  set_selection_internal(st, DATA_CLIPBOARD, src);
}

static void clipboard_device_start_drag(struct wl_client *client,
                                        struct wl_resource *resource,
                                        struct wl_resource *source_res,
                                        struct wl_resource *origin,
                                        struct wl_resource *icon,
                                        uint32_t serial) {
  (void)client;
  (void)icon;
  (void)serial;
  struct data_device *dev = wl_resource_get_user_data(resource);
  if (!dev)
    return;
  struct data_state *st = state_of(dev->lws);
  if (!st)
    return;
  struct data_source *src = NULL;
  if (source_res) {
    src = wl_resource_get_user_data(source_res);
    if (!src || src->kind != DATA_CLIPBOARD) {
      wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                             "invalid data source");
      return;
    }
    if (src->used) {
      wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                             "data source already used");
      return;
    }
    src->used = true;
  }
  (void)origin;
  if (st->drag_active)
    drag_cancel(st, true);
  st->drag_source = src;
  st->drag_active = true;
  st->drag_dropped = false;
  st->drag_device = NULL;
  st->drag_offer = NULL;
  st->drag_surface = NULL;
  drag_update_target(st);
  if (st->drag_active && !st->drag_offer && src) {
    /* Target accepted the enter but offer creation failed: cancel cleanly. */
    drag_cancel(st, true);
  }
}

static void clipboard_device_release(struct wl_client *client,
                                     struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag = clipboard_device_start_drag,
    .set_selection = clipboard_device_set_selection,
    .release = clipboard_device_release,
};

static void primary_device_set_selection(struct wl_client *client,
                                         struct wl_resource *resource,
                                         struct wl_resource *source_res,
                                         uint32_t serial) {
  (void)client;
  (void)serial;
  struct data_device *dev = wl_resource_get_user_data(resource);
  if (!dev)
    return;
  struct data_state *st = state_of(dev->lws);
  if (!st)
    return;
  struct data_source *src = NULL;
  if (source_res) {
    src = wl_resource_get_user_data(source_res);
    if (!src || src->kind != DATA_PRIMARY)
      return;
    if (src->used)
      return;
    src->used = true;
  }
  set_selection_internal(st, DATA_PRIMARY, src);
}

static void primary_device_destroy(struct wl_client *client,
                                   struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_device_v1_interface primary_device_impl =
    {
        .set_selection = primary_device_set_selection,
        .destroy = primary_device_destroy,
    };

static void device_resource_destroy(struct wl_resource *resource) {
  struct data_device *dev = wl_resource_get_user_data(resource);
  if (!dev)
    return;
  struct data_state *st = state_of(dev->lws);
  if (st) {
    if (st->drag_device == dev) {
      if (st->drag_active && !st->drag_dropped && st->drag_source &&
          st->drag_source->resource)
        wl_data_source_send_cancelled(st->drag_source->resource);
      if (dev->drag_offer)
        dev->drag_offer->device = NULL;
      drag_clear_state(st);
    }
    struct data_offer *offer;
    wl_list_for_each(offer, &st->offers, link) {
      if (offer->device == dev) {
        offer->device = NULL;
        offer->selected = false;
      }
    }
    wl_list_remove(&dev->link);
    dev->link.next = NULL;
    dev->link.prev = NULL;
  }
  free(dev);
}

static struct data_device *device_create(struct lws *lws, enum data_kind kind,
                                         struct wl_client *client, uint32_t id,
                                         uint32_t version) {
  struct data_state *st = state_of(lws);
  if (!st)
    return NULL;
  struct data_device *dev = calloc(1, sizeof(*dev));
  if (!dev)
    return NULL;
  dev->lws = lws;
  dev->kind = kind;
  dev->client = client;
  if (kind == DATA_CLIPBOARD && version > 3)
    version = 3;
  if (kind == DATA_PRIMARY)
    version = 1;
  dev->resource = wl_resource_create(
      client,
      kind == DATA_CLIPBOARD ? &wl_data_device_interface
                             : &zwp_primary_selection_device_v1_interface,
      version, id);
  if (!dev->resource) {
    free(dev);
    return NULL;
  }
  wl_list_insert(st->devices.prev, &dev->link);
  wl_resource_set_implementation(
      dev->resource,
      (const void *)(kind == DATA_CLIPBOARD ? (const void *)&data_device_impl
                                            : (const void *)&primary_device_impl),
      dev, device_resource_destroy);
  return dev;
}

/* ---- managers ------------------------------------------------------------- */

static void clipboard_manager_create_source(struct wl_client *client,
                                            struct wl_resource *resource,
                                            uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!source_create(lws, DATA_CLIPBOARD, client, id,
                     wl_resource_get_version(resource)))
    wl_client_post_no_memory(client);
}

static void clipboard_manager_get_device(struct wl_client *client,
                                         struct wl_resource *resource,
                                         uint32_t id,
                                         struct wl_resource *seat) {
  (void)seat;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct data_state *st = state_of(lws);
  struct data_device *dev =
      device_create(lws, DATA_CLIPBOARD, client, id,
                    wl_resource_get_version(resource));
  if (!dev) {
    wl_client_post_no_memory(client);
    return;
  }
  if (st && st->focus_client == client && st->selection[DATA_CLIPBOARD])
    device_send_selection(st, dev, true);
}

static const struct wl_data_device_manager_interface data_manager_impl = {
    .create_data_source = clipboard_manager_create_source,
    .get_data_device = clipboard_manager_get_device,
};

static void primary_manager_create_source(struct wl_client *client,
                                          struct wl_resource *resource,
                                          uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!source_create(lws, DATA_PRIMARY, client, id, 1))
    wl_client_post_no_memory(client);
}

static void primary_manager_get_device(struct wl_client *client,
                                       struct wl_resource *resource,
                                       uint32_t id,
                                       struct wl_resource *seat) {
  (void)seat;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct data_state *st = state_of(lws);
  struct data_device *dev =
      device_create(lws, DATA_PRIMARY, client, id, 1);
  if (!dev) {
    wl_client_post_no_memory(client);
    return;
  }
  if (st && st->focus_client == client && st->selection[DATA_PRIMARY])
    device_send_selection(st, dev, true);
}

static void primary_manager_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_device_manager_v1_interface
    primary_manager_impl = {
        .create_source = primary_manager_create_source,
        .get_device = primary_manager_get_device,
        .destroy = primary_manager_destroy,
};

static void clipboard_manager_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  uint32_t v = version < 3 ? version : 3;
  struct wl_resource *resource = wl_resource_create(
      client, &wl_data_device_manager_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &data_manager_impl, data, NULL);
}

static void primary_manager_bind(struct wl_client *client, void *data,
                                 uint32_t version, uint32_t id) {
  uint32_t v = version < 1 ? version : 1;
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_primary_selection_device_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &primary_manager_impl, data, NULL);
}

/* ---- seat integration ----------------------------------------------------- */

void lws_data_device_focus_changed(struct lws *lws) {
  struct data_state *st = state_of(lws);
  if (!st)
    return;
  struct wl_client *new_focus =
      lws->keyboard_focus ? wl_resource_get_client(lws->keyboard_focus) : NULL;
  if (new_focus != st->focus_client) {
    struct wl_client *old_focus = st->focus_client;
    st->focus_client = new_focus;
    if (old_focus) {
      send_selection_null_to_client(st, DATA_CLIPBOARD, old_focus);
      send_selection_null_to_client(st, DATA_PRIMARY, old_focus);
    }
    if (new_focus) {
      struct data_device *dev, *tmp;
      wl_list_for_each_safe(dev, tmp, &st->devices, link) {
        if (dev->client != new_focus)
          continue;
        if (dev->kind == DATA_CLIPBOARD || dev->kind == DATA_PRIMARY)
          device_send_selection(st, dev, true);
      }
    }
  }
  /* Drag-and-drop follows pointer focus, which may change independently. */
  if (st->drag_active && !st->drag_dropped)
    drag_update_target(st);
}

void lws_data_device_pointer_motion(struct lws *lws) {
  struct data_state *st = state_of(lws);
  if (!st || !st->drag_active || st->drag_dropped)
    return;
  if (!lws->pointer_focus || !st->drag_device ||
      st->drag_device->client != wl_resource_get_client(lws->pointer_focus))
    return;
  if (st->drag_device->resource)
    wl_data_device_send_motion(st->drag_device->resource,
                               (uint32_t)lws_now_ms(),
                               wl_fixed_from_double(lws->pointer_x),
                               wl_fixed_from_double(lws->pointer_y));
}

bool lws_data_device_pointer_button(struct lws *lws, uint32_t button,
                                    bool pressed) {
  struct data_state *st = state_of(lws);
  if (!st || !st->drag_active)
    return false;
  if (st->drag_dropped)
    return true; /* consume events while waiting for target finish */
  if (button == BTN_LEFT && !pressed) {
    struct data_device *dev = st->drag_device;
    st->drag_dropped = true;
    if (dev && dev->resource)
      wl_data_device_send_drop(dev->resource);
    if (st->drag_source && st->drag_source->resource &&
        wl_resource_get_version(st->drag_source->resource) >= 3)
      wl_data_source_send_dnd_drop_performed(st->drag_source->resource);
    return true;
  }
  return true;
}

/* ---- lifecycle ------------------------------------------------------------ */

void lws_data_device_init(struct lws *lws) {
  if (!lws || !lws->display || lws->data_state)
    return;
  struct data_state *st = calloc(1, sizeof(*st));
  if (!st)
    return;
  st->lws = lws;
  wl_list_init(&st->sources);
  wl_list_init(&st->devices);
  wl_list_init(&st->offers);
  lws->data_state = (void *)st;
  if (!wl_global_create(lws->display, &wl_data_device_manager_interface, 3,
                        lws, clipboard_manager_bind))
    lws_log(lws, "data-device: could not create wl_data_device_manager");
  if (!wl_global_create(
          lws->display, &zwp_primary_selection_device_manager_v1_interface, 1,
          lws, primary_manager_bind))
    lws_log(lws, "data-device: could not create primary selection manager");
}

void lws_data_device_destroy(struct lws *lws) {
  if (!lws || !lws->data_state)
    return;
  struct data_state *st = (struct data_state *)lws->data_state;
  struct data_offer *offer, *otmp;
  wl_list_for_each_safe(offer, otmp, &st->offers, link) {
    wl_list_remove(&offer->link);
    mime_list_free(offer->mimes, offer->n_mimes);
    free(offer);
  }
  struct data_device *dev, *dtmp;
  wl_list_for_each_safe(dev, dtmp, &st->devices, link) {
    wl_list_remove(&dev->link);
    free(dev);
  }
  struct data_source *src, *stmp;
  wl_list_for_each_safe(src, stmp, &st->sources, link) {
    wl_list_remove(&src->link);
    mime_list_free(src->mimes, src->n_mimes);
    free(src);
  }
  lws->data_state = NULL;
  free(st);
}
