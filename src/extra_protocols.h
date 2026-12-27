/* Additional standard Wayland protocols exposed by Lws.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_EXTRA_PROTOCOLS_H
#define LWS_EXTRA_PROTOCOLS_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

struct lws;
struct lws_surface;

/* Creates the following globals (when their XML/interface is available):
 *   wp_presentation v1 (or 2)
 *   wp_fractional_scale_manager_v1 v1
 *   wp_cursor_shape_manager_v1 v1
 *   wp_single_pixel_buffer_manager_v1 v1
 *   wp_content_type_manager_v1 v1
 *   wp_tearing_control_manager_v1 v1
 *   zxdg_output_manager_v1 v3
 *   xdg_activation_v1 v1
 * Called from lws_create() after the Wayland display exists. */
void lws_extra_protocols_init(struct lws *lws);
void lws_extra_protocols_destroy(struct lws *lws);

/* wp_presentation: called after a frame has been presented to the output for
 * `surface` (or NULL for the overview/desktop when no client surface is
 * visible: pending feedbacks for hidden surfaces are discarded). */
void lws_extra_present(struct lws *lws, struct lws_surface *surface);

/* wp_presentation: called when a surface is destroyed or its content is
 * replaced/hidden so pending feedback objects are discarded and destroyed. */
void lws_extra_surface_gone(struct lws_surface *surface);

/* wp_single_pixel_buffer_v1: if `buffer` is a wl_buffer created by
 * create_u32_rgba_buffer, return its premultiplied RGBA color in memory order
 * (0xAABBGGRR) and true; otherwise false. Used by surface.c instead of
 * wl_shm_buffer_get(). */
bool lws_single_pixel_buffer_color(struct wl_resource *buffer, uint32_t *rgba);

#endif
