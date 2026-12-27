/* Additional standard Wayland protocols exposed by Lws.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "extra_protocols.h"

#include <content-type-v1-server-protocol.h>
#include <cursor-shape-v1-server-protocol.h>
#include <fractional-scale-v1-server-protocol.h>
#include <presentation-time-server-protocol.h>
#include <single-pixel-buffer-v1-server-protocol.h>
#include <tearing-control-v1-server-protocol.h>
#include <xdg-activation-v1-server-protocol.h>
#include <xdg-output-unstable-v1-server-protocol.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LWS_PRESENTATION_CLOCK CLOCK_MONOTONIC
#define LWS_FRACTIONAL_SCALE 120

/* cursor-shape-v1's generated request table references the tablet-v2 tool
 * interface even though Lws does not expose tablet-v2. Clients without a
 * tablet tool object never reach get_tablet_tool_v2; provide the symbol so
 * the protocol object links cleanly. */
const struct wl_interface zwp_tablet_tool_v2_interface = {
    "zwp_tablet_tool_v2", 2, 0, NULL, 0, NULL,
};

struct lws_presentation_feedback {
  struct wl_resource *resource;
  struct lws_surface *surface;
  struct wl_list link;
};

struct surface_binding {
  struct wl_resource *resource;
  struct lws_surface *surface;
  struct wl_list link;
};

struct single_pixel_buffer {
  struct wl_resource *resource;
  uint32_t rgba;
  struct wl_list link;
};

struct activation_token_record {
  char token[40];
  struct wl_list link;
};

struct activation_token_obj {
  struct lws *lws;
  char token[40];
  bool committed;
};

struct lws_extra_protocols {
  struct lws *lws;
  uint32_t token_counter;
  struct wl_list tokens;
  struct wl_list bindings;
};

/* One-process-per-compositor; buffer objects have no lws pointer in the
 * single-pixel protocol, so keep a small global list for surface.c's lookup. */
static struct wl_list g_single_pixels;
static bool g_single_pixels_ready;

static void ensure_single_pixels(void) {
  if (!g_single_pixels_ready) {
    wl_list_init(&g_single_pixels);
    g_single_pixels_ready = true;
  }
}

/* ---- wp_presentation ------------------------------------------------------ */

static void presentation_feedback_resource_destroy(struct wl_resource *res) {
  struct lws_presentation_feedback *fb = wl_resource_get_user_data(res);
  if (!fb)
    return;
  if (fb->link.next) {
    wl_list_remove(&fb->link);
    fb->link.next = NULL;
    fb->link.prev = NULL;
  }
  free(fb);
}

static void discard_feedback(struct lws_presentation_feedback *fb) {
  if (!fb || !fb->resource)
    return;
  wp_presentation_feedback_send_discarded(fb->resource);
  wl_resource_destroy(fb->resource);
}

static void discard_surface_feedback(struct lws_surface *surface) {
  if (!surface)
    return;
  struct lws_presentation_feedback *fb, *tmp;
  wl_list_for_each_safe(fb, tmp, &surface->presentation_feedbacks, link)
      discard_feedback(fb);
}

static void presentation_feedback(struct wl_client *client,
                                  struct wl_resource *resource,
                                  struct wl_resource *surface_resource,
                                  uint32_t callback) {
  struct lws *lws = wl_resource_get_user_data(resource);
  struct lws_surface *surface = wl_resource_get_user_data(surface_resource);
  if (!lws || !surface)
    return;
  struct lws_presentation_feedback *fb = calloc(1, sizeof(*fb));
  if (!fb) {
    wl_client_post_no_memory(client);
    return;
  }
  fb->resource = wl_resource_create(client, &wp_presentation_feedback_interface,
                                    1, callback);
  if (!fb->resource) {
    free(fb);
    wl_client_post_no_memory(client);
    return;
  }
  fb->surface = surface;
  wl_list_insert(surface->presentation_feedbacks.prev, &fb->link);
  wl_resource_set_implementation(fb->resource, NULL, fb,
                                 presentation_feedback_resource_destroy);
}

static void presentation_destroy(struct wl_client *client,
                                 struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy = presentation_destroy,
    .feedback = presentation_feedback,
};

static void presentation_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource =
      wl_resource_create(client, &wp_presentation_interface,
                         version < 1 ? version : 1, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &presentation_impl, lws, NULL);
  wp_presentation_send_clock_id(resource, (uint32_t)LWS_PRESENTATION_CLOCK);
}

void lws_extra_present(struct lws *lws, struct lws_surface *surface) {
  if (!lws)
    return;
  if (!surface) {
    /* Overview/desktop: pending feedback on hidden client surfaces is
     * discarded rather than left hanging. */
    struct lws_surface *s;
    wl_list_for_each(s, &lws->surfaces, link) discard_surface_feedback(s);
    return;
  }
  if (!surface->lws)
    return;
  struct timespec ts;
  clock_gettime(LWS_PRESENTATION_CLOCK, &ts);
  uint64_t seq = lws->frames;
  uint32_t sec_hi = (uint32_t)((uint64_t)ts.tv_sec >> 32);
  uint32_t sec_lo = (uint32_t)((uint64_t)ts.tv_sec & 0xffffffffu);
  uint32_t seq_hi = (uint32_t)(seq >> 32);
  uint32_t seq_lo = (uint32_t)(seq & 0xffffffffu);
  struct lws_presentation_feedback *fb, *tmp;
  wl_list_for_each_safe(fb, tmp, &surface->presentation_feedbacks, link) {
    if (!fb->resource)
      continue;
    wp_presentation_feedback_send_presented(fb->resource, sec_hi, sec_lo,
                                            (uint32_t)ts.tv_nsec, 60000,
                                            seq_hi, seq_lo, 0);
    wl_resource_destroy(fb->resource);
  }
}

void lws_extra_surface_gone(struct lws_surface *surface) {
  if (!surface)
    return;
  struct lws *lws = surface->lws;
  if (lws && lws->extra) {
    struct surface_binding *b, *tmp;
    wl_list_for_each_safe(b, tmp, &lws->extra->bindings, link) {
      if (b->surface == surface)
        b->surface = NULL;
    }
  }
  discard_surface_feedback(surface);
}

/* ---- wp_fractional_scale_manager_v1 --------------------------------------- */

static void fractional_scale_destroy(struct wl_client *client,
                                     struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_fractional_scale_v1_interface fractional_scale_impl = {
    .destroy = fractional_scale_destroy,
};

static void fractional_scale_get(struct wl_client *client,
                                 struct wl_resource *resource, uint32_t id,
                                 struct wl_resource *surface_resource) {
  (void)resource;
  (void)surface_resource;
  struct wl_resource *obj = wl_resource_create(
      client, &wp_fractional_scale_v1_interface, 1, id);
  if (!obj) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(obj, &fractional_scale_impl, NULL, NULL);
  wp_fractional_scale_v1_send_preferred_scale(obj, LWS_FRACTIONAL_SCALE);
}

static void fractional_manager_destroy(struct wl_client *client,
                                       struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_fractional_scale_manager_v1_interface
    fractional_manager_impl = {
        .destroy = fractional_manager_destroy,
        .get_fractional_scale = fractional_scale_get,
};

static void fractional_manager_bind(struct wl_client *client, void *data,
                                    uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_fractional_scale_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &fractional_manager_impl, NULL,
                                 NULL);
}

/* ---- wp_cursor_shape_manager_v1 ------------------------------------------- */

static void cursor_shape_device_destroy(struct wl_client *client,
                                        struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void cursor_shape_device_set_shape(struct wl_client *client,
                                          struct wl_resource *resource,
                                          uint32_t serial, uint32_t shape) {
  (void)client;
  (void)resource;
  (void)serial;
  (void)shape;
  /* Lws draws a software arrow; shape requests are accepted and ignored. */
}

static const struct wp_cursor_shape_device_v1_interface cursor_shape_device_impl =
    {
        .destroy = cursor_shape_device_destroy,
        .set_shape = cursor_shape_device_set_shape,
};

static void cursor_shape_get_pointer(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t device_id,
                                     struct wl_resource *pointer) {
  (void)resource;
  (void)pointer;
  struct wl_resource *dev = wl_resource_create(
      client, &wp_cursor_shape_device_v1_interface, 1, device_id);
  if (!dev) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(dev, &cursor_shape_device_impl, NULL, NULL);
}

static void cursor_shape_get_tablet_tool(struct wl_client *client,
                                         struct wl_resource *resource,
                                         uint32_t device_id,
                                         struct wl_resource *tool) {
  (void)resource;
  (void)tool;
  struct wl_resource *dev = wl_resource_create(
      client, &wp_cursor_shape_device_v1_interface, 1, device_id);
  if (!dev) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(dev, &cursor_shape_device_impl, NULL, NULL);
}

static void cursor_shape_manager_destroy(struct wl_client *client,
                                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_cursor_shape_manager_v1_interface
    cursor_shape_manager_impl = {
        .destroy = cursor_shape_manager_destroy,
        .get_pointer = cursor_shape_get_pointer,
        .get_tablet_tool_v2 = cursor_shape_get_tablet_tool,
};

static void cursor_shape_manager_bind(struct wl_client *client, void *data,
                                      uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_cursor_shape_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &cursor_shape_manager_impl, NULL,
                                 NULL);
}

/* ---- wp_single_pixel_buffer_manager_v1 ------------------------------------ */

static void single_pixel_destroy_request(struct wl_client *client,
                                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_buffer_interface single_pixel_wl_buffer_impl = {
    .destroy = single_pixel_destroy_request,
};

static void single_pixel_resource_destroy(struct wl_resource *resource) {
  struct single_pixel_buffer *b = wl_resource_get_user_data(resource);
  if (!b)
    return;
  if (b->link.next) {
    wl_list_remove(&b->link);
    b->link.next = NULL;
    b->link.prev = NULL;
  }
  free(b);
}

static void single_pixel_create(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                uint32_t red, uint32_t green, uint32_t blue,
                                uint32_t alpha) {
  (void)resource;
  ensure_single_pixels();
  struct single_pixel_buffer *b = calloc(1, sizeof(*b));
  if (!b) {
    wl_client_post_no_memory(client);
    return;
  }
  /* Inputs are 32-bit UNORM percentages; use the top byte of each. Canvas
   * pixels are premultiplied 0xAABBGGRR (R in the low byte). */
  uint8_t r = (uint8_t)(red >> 24);
  uint8_t g = (uint8_t)(green >> 24);
  uint8_t bl = (uint8_t)(blue >> 24);
  uint8_t a = (uint8_t)(alpha >> 24);
  b->rgba = ((uint32_t)a << 24) | ((uint32_t)bl << 16) | ((uint32_t)g << 8) |
            (uint32_t)r;
  b->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
  if (!b->resource) {
    free(b);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_insert(&g_single_pixels, &b->link);
  wl_resource_set_implementation(b->resource, &single_pixel_wl_buffer_impl, b,
                                 single_pixel_resource_destroy);
}

static void single_pixel_manager_destroy(struct wl_client *client,
                                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_single_pixel_buffer_manager_v1_interface
    single_pixel_manager_impl = {
        .destroy = single_pixel_manager_destroy,
        .create_u32_rgba_buffer = single_pixel_create,
};

static void single_pixel_manager_bind(struct wl_client *client, void *data,
                                      uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_single_pixel_buffer_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &single_pixel_manager_impl, NULL,
                                 NULL);
}

bool lws_single_pixel_buffer_color(struct wl_resource *buffer, uint32_t *rgba) {
  if (!buffer || !rgba || !g_single_pixels_ready)
    return false;
  struct single_pixel_buffer *b;
  wl_list_for_each(b, &g_single_pixels, link) {
    if (b->resource == buffer) {
      *rgba = b->rgba;
      return true;
    }
  }
  return false;
}

/* ---- surface bindings shared by content-type / tearing-control ------------ */

static void binding_resource_destroy(struct wl_resource *resource);

static struct surface_binding *binding_create(struct lws *lws,
                                              struct wl_client *client,
                                              struct wl_resource *resource,
                                              uint32_t id,
                                              struct wl_resource *surface_res,
                                              const struct wl_interface *iface,
                                              const void *impl) {
  struct lws_surface *surface = wl_resource_get_user_data(surface_res);
  if (!lws || !lws->extra || !surface) {
    wl_resource_post_error(resource, 0, "invalid surface");
    return NULL;
  }
  struct surface_binding *b = calloc(1, sizeof(*b));
  if (!b) {
    wl_client_post_no_memory(client);
    return NULL;
  }
  b->resource = wl_resource_create(client, iface, 1, id);
  if (!b->resource) {
    free(b);
    wl_client_post_no_memory(client);
    return NULL;
  }
  b->surface = surface;
  wl_list_insert(lws->extra->bindings.prev, &b->link);
  wl_resource_set_implementation(b->resource, impl, b,
                                 binding_resource_destroy);
  return b;
}

static void binding_resource_destroy(struct wl_resource *resource) {
  struct surface_binding *b = wl_resource_get_user_data(resource);
  if (!b)
    return;
  if (b->link.next) {
    wl_list_remove(&b->link);
    b->link.next = NULL;
    b->link.prev = NULL;
  }
  free(b);
}

/* ---- wp_content_type_manager_v1 ------------------------------------------- */

static void content_type_destroy(struct wl_client *client,
                                 struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void content_type_set(struct wl_client *client,
                             struct wl_resource *resource, uint32_t content_type) {
  (void)client;
  struct surface_binding *b = wl_resource_get_user_data(resource);
  if (b && b->surface)
    b->surface->content_type = content_type;
}

static const struct wp_content_type_v1_interface content_type_impl = {
    .destroy = content_type_destroy,
    .set_content_type = content_type_set,
};

static void content_type_get(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id,
                             struct wl_resource *surface_res) {
  struct lws *lws = wl_resource_get_user_data(resource);
  (void)binding_create(lws, client, resource, id, surface_res,
                       &wp_content_type_v1_interface, &content_type_impl);
}

static void content_type_manager_destroy(struct wl_client *client,
                                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_content_type_manager_v1_interface
    content_type_manager_impl = {
        .destroy = content_type_manager_destroy,
        .get_surface_content_type = content_type_get,
};

static void content_type_manager_bind(struct wl_client *client, void *data,
                                      uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_content_type_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &content_type_manager_impl, lws,
                                 NULL);
}

/* ---- wp_tearing_control_manager_v1 ---------------------------------------- */

static void tearing_control_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void tearing_control_set_hint(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t hint) {
  (void)client;
  struct surface_binding *b = wl_resource_get_user_data(resource);
  if (b && b->surface)
    b->surface->tearing_hint = (hint == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
}

static const struct wp_tearing_control_v1_interface tearing_control_impl = {
    .set_presentation_hint = tearing_control_set_hint,
    .destroy = tearing_control_destroy,
};

static void tearing_control_get(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                struct wl_resource *surface_res) {
  struct lws *lws = wl_resource_get_user_data(resource);
  (void)binding_create(lws, client, resource, id, surface_res,
                       &wp_tearing_control_v1_interface, &tearing_control_impl);
}

static void tearing_manager_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_tearing_control_manager_v1_interface
    tearing_manager_impl = {
        .destroy = tearing_manager_destroy,
        .get_tearing_control = tearing_control_get,
};

static void tearing_manager_bind(struct wl_client *client, void *data,
                                 uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_tearing_control_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &tearing_manager_impl, lws, NULL);
}

/* ---- zxdg_output_manager_v1 (v3) ------------------------------------------ */

static void xdg_output_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = xdg_output_destroy,
};

static void xdg_output_get(struct wl_client *client,
                           struct wl_resource *resource, uint32_t id,
                           struct wl_resource *output) {
  (void)output;
  struct lws *lws = wl_resource_get_user_data(resource);
  struct wl_resource *obj =
      wl_resource_create(client, &zxdg_output_v1_interface, 3, id);
  if (!obj) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(obj, &xdg_output_impl, NULL, NULL);
  int w = lws ? lws->output.width : 1080;
  int h = lws ? lws->output.height : 570;
  zxdg_output_v1_send_logical_position(obj, 0, 0);
  zxdg_output_v1_send_logical_size(obj, w, h);
  zxdg_output_v1_send_name(obj, "LWS-1");
  zxdg_output_v1_send_description(obj, "Lws compositor output");
  zxdg_output_v1_send_done(obj);
}

static void xdg_output_manager_destroy(struct wl_client *client,
                                       struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct zxdg_output_manager_v1_interface xdg_output_manager_impl = {
    .destroy = xdg_output_manager_destroy,
    .get_xdg_output = xdg_output_get,
};

static void xdg_output_manager_bind(struct wl_client *client, void *data,
                                    uint32_t version, uint32_t id) {
  struct lws *lws = data;
  uint32_t v = version < 3 ? version : 3;
  struct wl_resource *resource = wl_resource_create(
      client, &zxdg_output_manager_v1_interface, v, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &xdg_output_manager_impl, lws,
                                 NULL);
}

/* ---- xdg_activation_v1 ---------------------------------------------------- */

static void activation_token_resource_destroy(struct wl_resource *resource) {
  struct activation_token_obj *obj = wl_resource_get_user_data(resource);
  free(obj);
}

static void activation_token_set_serial(struct wl_client *client,
                                        struct wl_resource *resource,
                                        uint32_t serial,
                                        struct wl_resource *seat) {
  (void)client;
  (void)resource;
  (void)serial;
  (void)seat;
}

static void activation_token_set_app_id(struct wl_client *client,
                                        struct wl_resource *resource,
                                        const char *app_id) {
  (void)client;
  (void)resource;
  (void)app_id;
}

static void activation_token_set_surface(struct wl_client *client,
                                         struct wl_resource *resource,
                                         struct wl_resource *surface) {
  (void)client;
  (void)resource;
  (void)surface;
}

static void activation_token_commit(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  struct activation_token_obj *obj = wl_resource_get_user_data(resource);
  if (!obj || !obj->lws || !obj->lws->extra || obj->committed)
    return;
  obj->committed = true;
  struct activation_token_record *rec = calloc(1, sizeof(*rec));
  if (!rec)
    return;
  snprintf(obj->token, sizeof(obj->token), "lws-%u-%llu",
           ++obj->lws->extra->token_counter,
           (unsigned long long)obj->lws->frames);
  snprintf(rec->token, sizeof(rec->token), "%s", obj->token);
  wl_list_insert(obj->lws->extra->tokens.prev, &rec->link);
  xdg_activation_token_v1_send_done(resource, obj->token);
}

static void activation_token_destroy(struct wl_client *client,
                                     struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct xdg_activation_token_v1_interface activation_token_impl = {
    .set_serial = activation_token_set_serial,
    .set_app_id = activation_token_set_app_id,
    .set_surface = activation_token_set_surface,
    .commit = activation_token_commit,
    .destroy = activation_token_destroy,
};

static void activation_get_token(struct wl_client *client,
                                 struct wl_resource *resource, uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(resource);
  struct activation_token_obj *obj = calloc(1, sizeof(*obj));
  if (!obj) {
    wl_client_post_no_memory(client);
    return;
  }
  obj->lws = lws;
  struct wl_resource *tok = wl_resource_create(
      client, &xdg_activation_token_v1_interface, 1, id);
  if (!tok) {
    free(obj);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(tok, &activation_token_impl, obj,
                                 activation_token_resource_destroy);
}

static void activation_activate(struct wl_client *client,
                                struct wl_resource *resource,
                                const char *token,
                                struct wl_resource *surface_res) {
  (void)client;
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws || !lws->extra || !token)
    return;
  bool found = false;
  struct activation_token_record *rec, *tmp;
  wl_list_for_each_safe(rec, tmp, &lws->extra->tokens, link) {
    if (strcmp(rec->token, token) == 0) {
      found = true;
      wl_list_remove(&rec->link);
      rec->link.next = NULL;
      rec->link.prev = NULL;
      free(rec);
      break;
    }
  }
  if (!found)
    return;
  struct lws_surface *surface = wl_resource_get_user_data(surface_res);
  if (!surface)
    return;
  struct lws_toplevel *t;
  wl_list_for_each(t, &lws->toplevels, link) {
    if (t->surface == surface && t->mapped && !t->dead) {
      lws_activate_toplevel(lws, t);
      return;
    }
  }
}

static void activation_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = activation_destroy,
    .get_activation_token = activation_get_token,
    .activate = activation_activate,
};

static void activation_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *resource =
      wl_resource_create(client, &xdg_activation_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &activation_impl, lws, NULL);
}

/* ---- lifecycle ------------------------------------------------------------ */

static void add_global(struct lws *lws, const struct wl_interface *iface,
                       uint32_t version, wl_global_bind_func_t bind) {
  if (!wl_global_create(lws->display, iface, version, lws, bind))
    lws_log(lws, "protocol: could not create %s global", iface->name);
}

void lws_extra_protocols_init(struct lws *lws) {
  if (!lws || !lws->display)
    return;
  if (lws->extra)
    return;
  struct lws_extra_protocols *st = calloc(1, sizeof(*st));
  if (!st) {
    lws_log(lws, "protocol: out of memory");
    return;
  }
  st->lws = lws;
  wl_list_init(&st->tokens);
  wl_list_init(&st->bindings);
  lws->extra = st;
  ensure_single_pixels();

  add_global(lws, &wp_presentation_interface, 1, presentation_bind);
  add_global(lws, &wp_fractional_scale_manager_v1_interface, 1,
             fractional_manager_bind);
  add_global(lws, &wp_cursor_shape_manager_v1_interface, 1,
             cursor_shape_manager_bind);
  add_global(lws, &wp_single_pixel_buffer_manager_v1_interface, 1,
             single_pixel_manager_bind);
  add_global(lws, &wp_content_type_manager_v1_interface, 1,
             content_type_manager_bind);
  add_global(lws, &wp_tearing_control_manager_v1_interface, 1,
             tearing_manager_bind);
  add_global(lws, &zxdg_output_manager_v1_interface, 3, xdg_output_manager_bind);
  add_global(lws, &xdg_activation_v1_interface, 1, activation_bind);
}

void lws_extra_protocols_destroy(struct lws *lws) {
  if (!lws || !lws->extra)
    return;
  struct lws_extra_protocols *st = lws->extra;
  struct activation_token_record *rec, *rtmp;
  wl_list_for_each_safe(rec, rtmp, &st->tokens, link) {
    wl_list_remove(&rec->link);
    free(rec);
  }
  struct surface_binding *b, *btmp;
  wl_list_for_each_safe(b, btmp, &st->bindings, link) {
    wl_list_remove(&b->link);
    free(b);
  }
  if (g_single_pixels_ready) {
    struct single_pixel_buffer *sp, *sptmp;
    wl_list_for_each_safe(sp, sptmp, &g_single_pixels, link) {
      wl_list_remove(&sp->link);
      free(sp);
    }
    wl_list_init(&g_single_pixels);
    g_single_pixels_ready = false;
  }
  lws->extra = NULL;
  free(st);
}
