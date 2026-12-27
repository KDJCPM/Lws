/* Input/desktop protocol extensions:
 *   zwp_relative_pointer_manager_v1
 *   zwp_pointer_constraints_v1
 *   zwp_keyboard_shortcuts_inhibit_manager_v1
 *   wp_idle_inhibit_manager_v1
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <idle-inhibit-unstable-v1-server-protocol.h>
#include <keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h>
#include <pointer-constraints-unstable-v1-server-protocol.h>
#include <relative-pointer-unstable-v1-server-protocol.h>

#include <stdlib.h>
#include <string.h>

struct relative_ptr {
  struct lws *lws;
  struct wl_client *client;
  struct wl_resource *resource;
  struct wl_list link;
};

struct pointer_constraint {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_surface *surface;
  struct wl_resource *surface_resource; /* not owned; only compared */
  bool locked;
  uint32_t lifetime;
  bool active;
  bool defunct; /* oneshot constraint deactivated once */
  struct wl_list link;
};

struct shortcuts_inhibitor {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_surface *surface;
  bool active;
  struct wl_list link;
};

struct idle_inhibitor {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_surface *surface;
  struct wl_list link;
};

struct pointer_ext_state {
  struct lws *lws;
  struct wl_list relatives;
  struct wl_list constraints;
  struct wl_list shortcuts;
  struct wl_list idle_inhibitors;
};

static struct pointer_ext_state *state_of(struct lws *lws) {
  return lws ? (struct pointer_ext_state *)lws->pointer_ext_state : NULL;
}

/* ---- relative pointer ----------------------------------------------------- */

static void relative_resource_destroy(struct wl_resource *resource) {
  struct relative_ptr *rel = wl_resource_get_user_data(resource);
  if (!rel)
    return;
  if (rel->link.next) {
    wl_list_remove(&rel->link);
    rel->link.next = NULL;
    rel->link.prev = NULL;
  }
  free(rel);
}

static void relative_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_relative_pointer_v1_interface relative_impl = {
    .destroy = relative_destroy,
};

static void relative_manager_destroy(struct wl_client *client,
                                     struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void relative_manager_get(struct wl_client *client,
                                 struct wl_resource *resource, uint32_t id,
                                 struct wl_resource *pointer) {
  (void)pointer;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct pointer_ext_state *st = state_of(lws);
  if (!st)
    return;
  struct relative_ptr *rel = calloc(1, sizeof(*rel));
  if (!rel) {
    wl_client_post_no_memory(client);
    return;
  }
  rel->lws = lws;
  rel->client = client;
  rel->resource =
      wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
  if (!rel->resource) {
    free(rel);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_insert(st->relatives.prev, &rel->link);
  wl_resource_set_implementation(rel->resource, &relative_impl, rel,
                                 relative_resource_destroy);
}

static const struct zwp_relative_pointer_manager_v1_interface
    relative_manager_impl = {
        .destroy = relative_manager_destroy,
        .get_relative_pointer = relative_manager_get,
};

static void relative_manager_bind(struct wl_client *client, void *data,
                                  uint32_t version, uint32_t id) {
  uint32_t v = version < 1 ? version : 1;
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_relative_pointer_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &relative_manager_impl, data, NULL);
}

void lws_pointer_ext_motion(struct lws *lws, double dx, double dy) {
  struct pointer_ext_state *st = state_of(lws);
  if (!st || (!dx && !dy) || !lws->pointer_focus)
    return;
  struct wl_client *client = wl_resource_get_client(lws->pointer_focus);
  uint64_t us = (uint64_t)lws_now_ms() * 1000ULL;
  uint32_t hi = (uint32_t)(us >> 32);
  uint32_t lo = (uint32_t)(us & 0xffffffffu);
  wl_fixed_t fx = wl_fixed_from_double(dx);
  wl_fixed_t fy = wl_fixed_from_double(dy);
  struct relative_ptr *rel;
  wl_list_for_each(rel, &st->relatives, link) {
    if (rel->client == client && rel->resource)
      zwp_relative_pointer_v1_send_relative_motion(rel->resource, hi, lo, fx,
                                                   fy, fx, fy);
  }
}

/* ---- pointer constraints -------------------------------------------------- */

static bool constraint_for_surface(struct pointer_ext_state *st,
                                   struct lws_surface *surface, bool locked,
                                   struct pointer_constraint **out) {
  struct pointer_constraint *c;
  wl_list_for_each(c, &st->constraints, link) {
    if (c->surface == surface && c->locked == locked && !c->defunct) {
      if (out)
        *out = c;
      return true;
    }
  }
  return false;
}

static void constraint_send_active(struct pointer_constraint *c, bool active) {
  if (!c || !c->resource)
    return;
  if (c->locked)
    zwp_locked_pointer_v1_send_locked(c->resource);
  else
    zwp_confined_pointer_v1_send_confined(c->resource);
  (void)active;
}

static void constraint_send_inactive(struct pointer_constraint *c) {
  if (!c || !c->resource)
    return;
  if (c->locked)
    zwp_locked_pointer_v1_send_unlocked(c->resource);
  else
    zwp_confined_pointer_v1_send_unconfined(c->resource);
}

/* Activate/deactivate pointer constraints according to pointer focus. Called
 * when a constraint is created and whenever seat focus changes. */
static void constraints_update(struct lws *lws) {
  struct pointer_ext_state *st = state_of(lws);
  if (!st || !lws)
    return;
  struct wl_resource *focus = lws->pointer_focus;
  bool changed = false;
  struct pointer_constraint *c;
  wl_list_for_each(c, &st->constraints, link) {
    bool want = !c->defunct && c->surface && !c->surface->destroyed &&
                focus && c->surface->resource == focus;
    if (want && !c->active) {
      c->active = true;
      constraint_send_active(c, true);
      changed = true;
    } else if (!want && c->active) {
      c->active = false;
      constraint_send_inactive(c);
      if (c->lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT)
        c->defunct = true;
      changed = true;
    }
  }
  if (changed)
    lws_schedule_repaint(lws);
}

static void constraint_resource_destroy(struct wl_resource *resource) {
  struct pointer_constraint *c = wl_resource_get_user_data(resource);
  if (!c)
    return;
  bool was_active = c->active;
  struct lws *lws = c->lws;
  if (c->link.next) {
    wl_list_remove(&c->link);
    c->link.next = NULL;
    c->link.prev = NULL;
  }
  free(c);
  if (was_active && lws)
    lws_schedule_repaint(lws);
}

static void locked_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void locked_set_hint(struct wl_client *client,
                            struct wl_resource *resource, wl_fixed_t x,
                            wl_fixed_t y) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
}

static void locked_set_region(struct wl_client *client,
                              struct wl_resource *resource,
                              struct wl_resource *region) {
  (void)client;
  (void)resource;
  (void)region;
}

static const struct zwp_locked_pointer_v1_interface locked_impl = {
    .destroy = locked_destroy,
    .set_cursor_position_hint = locked_set_hint,
    .set_region = locked_set_region,
};

static void confined_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void confined_set_region(struct wl_client *client,
                                struct wl_resource *resource,
                                struct wl_resource *region) {
  (void)client;
  (void)resource;
  (void)region;
}

static const struct zwp_confined_pointer_v1_interface confined_impl = {
    .destroy = confined_destroy,
    .set_region = confined_set_region,
};

static struct pointer_constraint *constraint_create(
    struct lws *lws, struct wl_client *client, uint32_t id,
    struct wl_resource *manager, struct wl_resource *surface_res,
    uint32_t lifetime, bool locked) {
  struct pointer_ext_state *st = state_of(lws);
  struct lws_surface *surface =
      surface_res ? wl_resource_get_user_data(surface_res) : NULL;
  (void)manager;
  if (!st || !surface)
    return NULL;
  struct pointer_constraint *c = calloc(1, sizeof(*c));
  if (!c)
    return NULL;
  c->lws = lws;
  c->locked = locked;
  c->surface = surface;
  c->surface_resource = surface_res;
  c->lifetime = lifetime;
  c->resource = wl_resource_create(
      client, locked ? &zwp_locked_pointer_v1_interface
                     : &zwp_confined_pointer_v1_interface,
      1, id);
  if (!c->resource) {
    free(c);
    return NULL;
  }
  wl_list_insert(st->constraints.prev, &c->link);
  wl_resource_set_implementation(
      c->resource, locked ? (const void *)&locked_impl
                           : (const void *)&confined_impl,
      c, constraint_resource_destroy);
  if (lws->pointer_focus && surface->resource == lws->pointer_focus) {
    c->active = true;
    constraint_send_active(c, true);
  }
  return c;
}

static void constraints_manager_destroy(struct wl_client *client,
                                        struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void constraints_lock(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id,
                             struct wl_resource *surface,
                             struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime) {
  (void)pointer;
  (void)region;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct lws_surface *surf =
      surface ? wl_resource_get_user_data(surface) : NULL;
  if (lws && lws->pointer_ext_state && surf &&
      constraint_for_surface((struct pointer_ext_state *)lws->pointer_ext_state,
                             surf, true, NULL)) {
    wl_resource_post_error(
        resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
        "surface already has a pointer lock constraint");
    return;
  }
  if (!constraint_create(lws, client, id, resource, surface, lifetime, true))
    wl_client_post_no_memory(client);
}

static void constraints_confine(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                struct wl_resource *surface,
                                struct wl_resource *pointer,
                                struct wl_resource *region,
                                uint32_t lifetime) {
  (void)pointer;
  (void)region;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct lws_surface *surf =
      surface ? wl_resource_get_user_data(surface) : NULL;
  if (lws && lws->pointer_ext_state && surf &&
      constraint_for_surface((struct pointer_ext_state *)lws->pointer_ext_state,
                             surf, false, NULL)) {
    wl_resource_post_error(
        resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
        "surface already has a pointer confine constraint");
    return;
  }
  if (!constraint_create(lws, client, id, resource, surface, lifetime, false))
    wl_client_post_no_memory(client);
}

static const struct zwp_pointer_constraints_v1_interface constraints_impl = {
    .destroy = constraints_manager_destroy,
    .lock_pointer = constraints_lock,
    .confine_pointer = constraints_confine,
};

static void constraints_manager_bind(struct wl_client *client, void *data,
                                     uint32_t version, uint32_t id) {
  uint32_t v = version < 1 ? version : 1;
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_pointer_constraints_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &constraints_impl, data, NULL);
}

bool lws_pointer_ext_locked(struct lws *lws) {
  struct pointer_ext_state *st = state_of(lws);
  if (!st || !lws || !lws->pointer_focus)
    return false;
  struct pointer_constraint *c;
  wl_list_for_each(c, &st->constraints, link) {
    if (!c->locked || !c->active || !c->surface || c->surface->destroyed)
      continue;
    if (c->surface->resource == lws->pointer_focus)
      return true;
  }
  return false;
}

static void shortcuts_update(struct lws *lws);

void lws_pointer_ext_focus_changed(struct lws *lws) {
  constraints_update(lws);
  shortcuts_update(lws);
}

/* ---- keyboard shortcuts inhibit ------------------------------------------- */

static void shortcuts_resource_destroy(struct wl_resource *resource) {
  struct shortcuts_inhibitor *s = wl_resource_get_user_data(resource);
  if (!s)
    return;
  if (s->surface && s->surface->shortcuts_inhibited)
    s->surface->shortcuts_inhibited = false;
  s->active = false;
  if (s->link.next) {
    wl_list_remove(&s->link);
    s->link.next = NULL;
    s->link.prev = NULL;
  }
  free(s);
}

static void shortcuts_destroy(struct wl_client *client,
                              struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_interface shortcuts_impl =
    {
        .destroy = shortcuts_destroy,
    };

static void shortcuts_manager_destroy(struct wl_client *client,
                                      struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void shortcuts_inhibit(struct wl_client *client,
                              struct wl_resource *resource, uint32_t id,
                              struct wl_resource *surface_res,
                              struct wl_resource *seat) {
  (void)seat;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct pointer_ext_state *st = state_of(lws);
  struct lws_surface *surface =
      surface_res ? wl_resource_get_user_data(surface_res) : NULL;
  if (!st || !surface)
    return;
  if (surface->shortcuts_inhibited) {
    wl_resource_post_error(
        resource,
        ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
        "surface already inhibits keyboard shortcuts");
    return;
  }
  struct shortcuts_inhibitor *s = calloc(1, sizeof(*s));
  if (!s) {
    wl_client_post_no_memory(client);
    return;
  }
  s->lws = lws;
  s->surface = surface;
  s->resource = wl_resource_create(
      client, &zwp_keyboard_shortcuts_inhibitor_v1_interface, 1, id);
  if (!s->resource) {
    free(s);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_insert(st->shortcuts.prev, &s->link);
  wl_resource_set_implementation(s->resource, &shortcuts_impl, s,
                                 shortcuts_resource_destroy);
  surface->shortcuts_inhibited = true;
  s->active = lws->keyboard_focus && surface->resource == lws->keyboard_focus;
  if (s->active)
    zwp_keyboard_shortcuts_inhibitor_v1_send_active(s->resource);
  else
    zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(s->resource);
}

static void shortcuts_update(struct lws *lws) {
  struct pointer_ext_state *st = state_of(lws);
  if (!st || !lws)
    return;
  struct shortcuts_inhibitor *s;
  wl_list_for_each(s, &st->shortcuts, link) {
    bool want = s->surface && s->surface->resource &&
                s->surface->resource == lws->keyboard_focus;
    if (want == s->active)
      continue;
    s->active = want;
    if (!s->resource)
      continue;
    if (want)
      zwp_keyboard_shortcuts_inhibitor_v1_send_active(s->resource);
    else
      zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(s->resource);
  }
}

static const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface
    shortcuts_manager_impl = {
        .destroy = shortcuts_manager_destroy,
        .inhibit_shortcuts = shortcuts_inhibit,
    };

static void shortcuts_manager_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  uint32_t v = version < 1 ? version : 1;
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &shortcuts_manager_impl, data,
                                 NULL);
}

/* ---- idle inhibit --------------------------------------------------------- */

static void idle_resource_destroy(struct wl_resource *resource) {
  struct idle_inhibitor *i = wl_resource_get_user_data(resource);
  if (!i)
    return;
  if (i->link.next) {
    wl_list_remove(&i->link);
    i->link.next = NULL;
    i->link.prev = NULL;
  }
  free(i);
}

static void idle_destroy(struct wl_client *client,
                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zwp_idle_inhibitor_v1_interface idle_inhibitor_impl = {
    .destroy = idle_destroy,
};

static void idle_manager_destroy(struct wl_client *client,
                                 struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void idle_manager_create(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                struct wl_resource *surface_res) {
  struct lws *lws = wl_resource_get_user_data(resource);
  struct pointer_ext_state *st = state_of(lws);
  struct lws_surface *surface =
      surface_res ? wl_resource_get_user_data(surface_res) : NULL;
  if (!st || !surface)
    return;
  struct idle_inhibitor *i = calloc(1, sizeof(*i));
  if (!i) {
    wl_client_post_no_memory(client);
    return;
  }
  i->lws = lws;
  i->surface = surface;
  i->resource = wl_resource_create(
      client, &zwp_idle_inhibitor_v1_interface, 1, id);
  if (!i->resource) {
    free(i);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_insert(st->idle_inhibitors.prev, &i->link);
  wl_resource_set_implementation(i->resource, &idle_inhibitor_impl, i,
                                 idle_resource_destroy);
}

static const struct zwp_idle_inhibit_manager_v1_interface idle_manager_impl = {
    .destroy = idle_manager_destroy,
    .create_inhibitor = idle_manager_create,
};

static void idle_manager_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
  uint32_t v = version < 1 ? version : 1;
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_idle_inhibit_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &idle_manager_impl, data, NULL);
}

/* ---- surface/lifecycle hooks ---------------------------------------------- */

void lws_pointer_ext_surface_gone(struct lws *lws,
                                  struct lws_surface *surface) {
  struct pointer_ext_state *st = state_of(lws);
  if (!st || !surface)
    return;
  struct pointer_constraint *c;
  wl_list_for_each(c, &st->constraints, link) {
    if (c->surface == surface) {
      if (c->active)
        constraint_send_inactive(c);
      c->surface = NULL;
      c->active = false;
      c->defunct = true;
    }
  }
  struct shortcuts_inhibitor *s;
  wl_list_for_each(s, &st->shortcuts, link) {
    if (s->surface == surface) {
      if (s->active && s->resource) {
        s->active = false;
        zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(s->resource);
      }
      s->surface = NULL;
    }
  }
  struct idle_inhibitor *i;
  wl_list_for_each(i, &st->idle_inhibitors, link) {
    if (i->surface == surface)
      i->surface = NULL;
  }
  surface->shortcuts_inhibited = false;
}

void lws_pointer_ext_init(struct lws *lws) {
  if (!lws || !lws->display || lws->pointer_ext_state)
    return;
  struct pointer_ext_state *st = calloc(1, sizeof(*st));
  if (!st)
    return;
  st->lws = lws;
  wl_list_init(&st->relatives);
  wl_list_init(&st->constraints);
  wl_list_init(&st->shortcuts);
  wl_list_init(&st->idle_inhibitors);
  lws->pointer_ext_state = (void *)st;
  if (!wl_global_create(lws->display, &zwp_relative_pointer_manager_v1_interface,
                        1, lws, relative_manager_bind))
    lws_log(lws, "pointer-ext: could not create relative-pointer manager");
  if (!wl_global_create(lws->display, &zwp_pointer_constraints_v1_interface, 1,
                        lws, constraints_manager_bind))
    lws_log(lws, "pointer-ext: could not create pointer-constraints manager");
  if (!wl_global_create(
          lws->display,
          &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, lws,
          shortcuts_manager_bind))
    lws_log(lws,
            "pointer-ext: could not create keyboard-shortcuts-inhibit manager");
  if (!wl_global_create(lws->display, &zwp_idle_inhibit_manager_v1_interface, 1,
                        lws, idle_manager_bind))
    lws_log(lws, "pointer-ext: could not create idle-inhibit manager");
}

void lws_pointer_ext_destroy(struct lws *lws) {
  if (!lws || !lws->pointer_ext_state)
    return;
  struct pointer_ext_state *st =
      (struct pointer_ext_state *)lws->pointer_ext_state;
  struct relative_ptr *rel, *rtmp;
  wl_list_for_each_safe(rel, rtmp, &st->relatives, link) {
    wl_list_remove(&rel->link);
    free(rel);
  }
  struct pointer_constraint *c, *ctmp;
  wl_list_for_each_safe(c, ctmp, &st->constraints, link) {
    wl_list_remove(&c->link);
    free(c);
  }
  struct shortcuts_inhibitor *s, *stmp;
  wl_list_for_each_safe(s, stmp, &st->shortcuts, link) {
    wl_list_remove(&s->link);
    free(s);
  }
  struct idle_inhibitor *i, *itmp;
  wl_list_for_each_safe(i, itmp, &st->idle_inhibitors, link) {
    wl_list_remove(&i->link);
    free(i);
  }
  lws->pointer_ext_state = NULL;
  free(st);
}
