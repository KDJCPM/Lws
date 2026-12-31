/* Nested Wayland output backend: run Lws as a Wayland client inside another
 * compositor (the equivalent of wlroots' WLR_BACKENDS=wayland / labwc's
 * nested mode). The parent provides a wl_surface/xdg_toplevel, wl_shm and
 * wl_seat; Lws renders into shm buffers and forwards parent input events to
 * its own seat.
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"

#include "dmabuf.h"
#include "lws.h"
#include "syncobj.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client.h>
#include <linux-dmabuf-v1-client-protocol.h>
#include <linux-drm-syncobj-v1-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <xdg-shell-client-protocol.h>

#define NESTED_BUFFERS 2
#define NESTED_POINTER_AXIS_UNIT 15.0

struct nested_buffer {
  struct nested_state *state;
  struct wl_buffer *buffer;
  uint32_t *pixels;
  size_t size;
  int width, height, stride;
  bool busy;
};

struct gpu_view;
struct parent_feedback;

struct gpu_import {
  struct nested_state *state;
  struct gpu_view *view;
  struct lws_dmabuf_buffer *dmabuf;
  struct wl_buffer *buffer;
  struct lws_sync_commit *sync; /* explicit sync points for this import */
  struct wl_list link;
};

/* One parent GPU subsurface representing a visible dmabuf surface in the
 * active window tree (top-level or subsurface). */
struct gpu_view {
  struct nested_state *state;
  struct lws_surface *owner; /* lws surface; identity/key */
  struct wl_surface *wl_surface;
  struct wl_subsurface *subsurface;
  struct wp_viewport *viewport;
  struct gpu_import *import;
  struct wl_callback *frame_cb;
  /* Parent explicit sync: wp_linux_drm_syncobj_surface_v1 for this parent GPU
   * surface and the latest imported timeline proxies. */
  struct wp_linux_drm_syncobj_surface_v1 *sync_surface;
  struct wp_linux_drm_syncobj_timeline_v1 *sync_acquire;
  struct wp_linux_drm_syncobj_timeline_v1 *sync_release;
  struct wl_list link;
  int x, y;
  int width, height;
  double source_x, source_y, source_width, source_height;
};

/* Parent dmabuf feedback object. We keep both default feedback and feedback
 * for our parent toplevel surface; the surface one is preferred when valid.
 * Each object accumulates one atomic batch and compiles it on done. */
struct parent_feedback {
  struct nested_state *state;
  struct zwp_linux_dmabuf_feedback_v1 *obj;
  bool is_surface;

  /* Pending batch. */
  bool have_main;
  uint64_t main_device;
  struct lws_dmabuf_format *table;
  size_t table_count;
  struct {
    uint64_t target_device;
    uint32_t flags;
    bool flags_set;
    uint16_t *indices;
    size_t count, cap;
  } *tranches;
  size_t tranche_count, tranche_cap;

  /* Compiled snapshot (owned). */
  bool valid;
  struct lws_dmabuf_feedback feedback;
  struct lws_dmabuf_format *formats;
  size_t format_count;
  bool main_from_parent;
  struct wl_list link;
};

struct nested_state {
  struct lws *lws;
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct xdg_wm_base *wm_base;
  struct wl_seat *seat;
  struct wl_keyboard *keyboard;
  struct wl_pointer *pointer;
  struct wl_touch *touch;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct wl_event_source *source;

  /* Optional GPU pass-through: parent dmabuf + subcompositor surfaces. */
  struct wl_subcompositor *subcompositor;
  struct zwp_linux_dmabuf_v1 *parent_dmabuf;
  uint32_t parent_dmabuf_version;
  struct wp_viewporter *parent_viewporter;
  struct wp_linux_drm_syncobj_manager_v1 *parent_syncobj;
  struct wl_list gpu_views;
  struct wl_list gpu_imports;
  struct wl_list parent_feedbacks;
  struct parent_feedback *default_fb;
  struct parent_feedback *surface_fb;
  struct lws_backend *backend;
  /* Legacy parent format list (v3 modifier events), filtered to valid
   * modifiers; used to synthesise v4 feedback for v3-only parents. */
  struct lws_dmabuf_format *formats;
  size_t nformats, formats_cap;
  uint64_t fallback_device;
  bool feedback_notified;

  struct nested_buffer buffers[NESTED_BUFFERS];
  uint32_t *stage; /* latest canvas copy awaiting a free buffer */
  int width, height;
  int requested_width, requested_height;
  uint32_t compositor_version;
  uint32_t seat_version;

  bool configured;
  bool closed;
  bool pending_frame;
  bool verbose;
  int configured_width, configured_height;
  int discrete_axis[2];
  bool discrete_valid[2];
  int32_t pointer_x, pointer_y;
};

static void nested_flush_pending(struct nested_state *st);

static void nested_log(struct nested_state *st, const char *fmt, ...) {
  va_list args;
  fputs("lws: wayland: ", stderr);
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
  fflush(stderr);
  (void)st;
}

/* ---- buffer management ---------------------------------------------------- */

static bool make_shm_file(size_t size, int *fd_out) {
  char path[512];
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (!dir || !*dir)
    dir = getenv("TMPDIR");
  if (!dir || !*dir)
    dir = "/tmp";
  int n = snprintf(path, sizeof(path), "%s/lws-shm-XXXXXX", dir);
  if (n <= 0 || (size_t)n >= sizeof(path))
    return false;
  int fd = mkstemp(path);
  if (fd < 0)
    return false;
  unlink(path);
  if (ftruncate(fd, (off_t)size) != 0) {
    close(fd);
    return false;
  }
  *fd_out = fd;
  return true;
}

static void nested_buffer_release(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  struct nested_buffer *b = data;
  b->busy = false;
  if (b->state && b->state->pending_frame && b->state->lws &&
      !b->state->closed) {
    nested_flush_pending(b->state);
    if (wl_display_flush(b->state->display) < 0 && errno != EAGAIN)
      nested_log(b->state, "wl_display_flush failed: %s", strerror(errno));
  }
}

static const struct wl_buffer_listener nested_buffer_listener = {
    .release = nested_buffer_release,
};

static bool nested_buffer_create(struct nested_state *st,
                                 struct nested_buffer *b, int width,
                                 int height) {
  memset(b, 0, sizeof(*b));
  b->state = st;
  b->width = width;
  b->height = height;
  b->stride = width * 4;
  b->size = (size_t)b->stride * (size_t)height;
  int fd = -1;
  if (!make_shm_file(b->size, &fd)) {
    nested_log(st, "cannot create a shm temp file: %s", strerror(errno));
    return false;
  }
  void *map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    nested_log(st, "mmap(%zu) failed: %s", b->size, strerror(errno));
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool =
      wl_shm_create_pool(st->shm, fd, (int32_t)b->size);
  if (!pool) {
    nested_log(st, "wl_shm_create_pool failed");
    munmap(map, b->size);
    close(fd);
    return false;
  }
  b->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, b->stride,
                                        WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!b->buffer) {
    nested_log(st, "wl_shm_pool_create_buffer failed");
    munmap(map, b->size);
    return false;
  }
  b->pixels = map;
  wl_buffer_add_listener(b->buffer, &nested_buffer_listener, b);
  return true;
}

static void nested_buffer_destroy(struct nested_buffer *b) {
  if (b->buffer) {
    wl_buffer_destroy(b->buffer);
    b->buffer = NULL;
  }
  if (b->pixels) {
    munmap(b->pixels, b->size);
    b->pixels = NULL;
  }
}

/* Convert Lws RGBA (memory R,G,B,A) to wl_shm ARGB8888 (memory B,G,R,A). */
static inline uint32_t swap_rb(uint32_t p) {
  return (p & 0xff00ff00u) | ((p & 0x000000ffu) << 16) |
         ((p >> 16) & 0x000000ffu);
}

static void copy_canvas(uint32_t *dst, const uint32_t *src, int width,
                        int height, int src_stride, int dst_stride) {
  for (int y = 0; y < height; y++) {
    const uint32_t *s = src + (size_t)y * (size_t)src_stride;
    uint32_t *d = dst + (size_t)y * (size_t)dst_stride;
    for (int x = 0; x < width; x++)
      d[x] = swap_rb(s[x]);
  }
}

/* Take the staged canvas and commit it into a free shm buffer. */
static void nested_flush_pending(struct nested_state *st) {
  if (!st || !st->pending_frame || st->closed || !st->lws)
    return;
  if (!st->configured || !st->stage || !st->surface)
    return;
  struct nested_buffer *b = NULL;
  for (int i = 0; i < NESTED_BUFFERS; i++) {
    if (!st->buffers[i].busy && st->buffers[i].buffer) {
      b = &st->buffers[i];
      break;
    }
  }
  if (!b)
    return;
  memcpy(b->pixels, st->stage, b->size);
  wl_surface_attach(st->surface, b->buffer, 0, 0);
  if (st->compositor_version >= 4)
    wl_surface_damage_buffer(st->surface, 0, 0, st->width, st->height);
  else
    wl_surface_damage(st->surface, 0, 0, st->width, st->height);
  wl_surface_commit(st->surface);
  b->busy = true;
  st->pending_frame = false;
  if (wl_display_flush(st->display) < 0 && errno != EAGAIN)
    nested_log(st, "wl_display_flush failed: %s", strerror(errno));
}

/* ---- parent event loop ---------------------------------------------------- */

static int nested_fd_cb(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct nested_state *st = data;
  if (!st || st->closed)
    return 0;
  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
    nested_log(st, "parent Wayland compositor closed the connection");
    st->closed = true;
    if (st->lws)
      lws_request_exit(st->lws, 1);
    return 0;
  }
  if (mask & WL_EVENT_READABLE) {
    if (wl_display_dispatch(st->display) < 0) {
      nested_log(st, "wl_display_dispatch failed: %s", strerror(errno));
      st->closed = true;
      if (st->lws)
        lws_request_exit(st->lws, 1);
      return 0;
    }
  }
  if (!st->closed) {
    nested_flush_pending(st);
    if (wl_display_flush(st->display) < 0 && errno != EAGAIN)
      nested_log(st, "wl_display_flush failed: %s", strerror(errno));
  }
  return 0;
}

/* ---- input forwarding ----------------------------------------------------- */

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
                            uint32_t format, int32_t fd, uint32_t size) {
  (void)data;
  (void)keyboard;
  (void)format;
  (void)size;
  if (fd >= 0)
    close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys) {
  (void)data;
  (void)keyboard;
  (void)serial;
  (void)surface;
  (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface) {
  (void)data;
  (void)keyboard;
  (void)serial;
  (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
                         uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state) {
  (void)keyboard;
  (void)serial;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  /* Wayland wl_keyboard.key carries the Linux evdev scancode; Lws's seat
   * uses the same evdev codes internally. */
  lws_input_key(st->lws, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
                               uint32_t serial, uint32_t mods_depressed,
                               uint32_t mods_latched, uint32_t mods_locked,
                               uint32_t group) {
  (void)data;
  (void)keyboard;
  (void)serial;
  (void)mods_depressed;
  (void)mods_latched;
  (void)mods_locked;
  (void)group;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
                                 int32_t rate, int32_t delay) {
  (void)data;
  (void)keyboard;
  (void)rate;
  (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void pointer_enter(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t surface_x, wl_fixed_t surface_y) {
  (void)pointer;
  (void)serial;
  (void)surface;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  st->pointer_x = (int32_t)wl_fixed_to_double(surface_x);
  st->pointer_y = (int32_t)wl_fixed_to_double(surface_y);
  lws_input_pointer_motion_abs(st->lws, wl_fixed_to_double(surface_x),
                               wl_fixed_to_double(surface_y));
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface) {
  (void)data;
  (void)pointer;
  (void)serial;
  (void)surface;
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
                           uint32_t time, wl_fixed_t surface_x,
                           wl_fixed_t surface_y) {
  (void)pointer;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  st->pointer_x = (int32_t)wl_fixed_to_double(surface_x);
  st->pointer_y = (int32_t)wl_fixed_to_double(surface_y);
  lws_input_pointer_motion_abs(st->lws, wl_fixed_to_double(surface_x),
                               wl_fixed_to_double(surface_y));
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state) {
  (void)pointer;
  (void)serial;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  lws_input_pointer_button(st->lws, button,
                           state == WL_POINTER_BUTTON_STATE_PRESSED);
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
                         uint32_t time, uint32_t axis, wl_fixed_t value) {
  (void)pointer;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) {
    st->discrete_valid[axis < 2 ? axis : 1] = false;
    return;
  }
  /* lws_input_pointer_axis() takes surface pixels: 15 per wheel notch
   * (matching the evdev and control-socket paths). Wayland's continuous axis
   * value is already in surface units, so pass it directly; for discrete
   * steps use 15 px per notch. */
  double delta;
  if (st->discrete_valid[0]) {
    delta = (double)st->discrete_axis[0] * NESTED_POINTER_AXIS_UNIT;
    st->discrete_valid[0] = false;
  } else {
    delta = wl_fixed_to_double(value);
  }
  if (delta != 0.0)
    lws_input_pointer_axis(st->lws, delta);
}

static void pointer_frame(void *data, struct wl_pointer *pointer) {
  (void)data;
  (void)pointer;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer,
                                uint32_t axis_source) {
  (void)data;
  (void)pointer;
  (void)axis_source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis) {
  (void)data;
  (void)pointer;
  (void)time;
  (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete) {
  (void)pointer;
  struct nested_state *st = data;
  if (!st)
    return;
  int idx = axis < 2 ? (int)axis : 1;
  st->discrete_axis[idx] = discrete;
  st->discrete_valid[idx] = true;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = NULL,
    .axis_relative_direction = NULL,
};

static void touch_down(void *data, struct wl_touch *touch, uint32_t serial,
                       uint32_t time, struct wl_surface *surface, int32_t id,
                       wl_fixed_t x, wl_fixed_t y) {
  (void)touch;
  (void)serial;
  (void)time;
  (void)surface;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  lws_input_touch_down(st->lws, id, wl_fixed_to_double(x),
                       wl_fixed_to_double(y));
}

static void touch_up(void *data, struct wl_touch *touch, uint32_t serial,
                     uint32_t time, int32_t id) {
  (void)touch;
  (void)serial;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  lws_input_touch_up(st->lws, id);
}

static void touch_motion(void *data, struct wl_touch *touch, uint32_t time,
                         int32_t id, wl_fixed_t x, wl_fixed_t y) {
  (void)touch;
  (void)time;
  struct nested_state *st = data;
  if (!st || !st->lws)
    return;
  lws_input_touch_motion(st->lws, id, wl_fixed_to_double(x),
                         wl_fixed_to_double(y));
}

static void touch_frame(void *data, struct wl_touch *touch) {
  (void)data;
  (void)touch;
}

static void touch_cancel(void *data, struct wl_touch *touch) {
  (void)data;
  (void)touch;
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
    .shape = NULL,
    .orientation = NULL,
};

static void seat_capabilities(void *data, struct wl_seat *seat,
                              uint32_t caps) {
  struct nested_state *st = data;
  if (!st)
    return;
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !st->keyboard) {
    st->keyboard = wl_seat_get_keyboard(seat);
    if (st->keyboard)
      wl_keyboard_add_listener(st->keyboard, &keyboard_listener, st);
  }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !st->pointer) {
    st->pointer = wl_seat_get_pointer(seat);
    if (st->pointer)
      wl_pointer_add_listener(st->pointer, &pointer_listener, st);
  }
  if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !st->touch) {
    st->touch = wl_seat_get_touch(seat);
    if (st->touch)
      wl_touch_add_listener(st->touch, &touch_listener, st);
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data;
  (void)seat;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ---- xdg-shell ------------------------------------------------------------ */

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base,
                         uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height,
                               struct wl_array *states) {
  (void)toplevel;
  (void)states;
  struct nested_state *st = data;
  if (!st)
    return;
  if (width > 0 && height > 0) {
    st->configured_width = width;
    st->configured_height = height;
  }
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
  (void)toplevel;
  struct nested_state *st = data;
  if (!st)
    return;
  st->closed = true;
  if (st->lws)
    lws_request_exit(st->lws, 0);
}

static void toplevel_configure_bounds(void *data,
                                      struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height) {
  (void)data;
  (void)toplevel;
  (void)width;
  (void)height;
}

static void toplevel_wm_capabilities(void *data,
                                     struct xdg_toplevel *toplevel,
                                     struct wl_array *capabilities) {
  (void)data;
  (void)toplevel;
  (void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface,
                                  uint32_t serial) {
  struct nested_state *st = data;
  xdg_surface_ack_configure(xdg_surface, serial);
  if (!st->configured) {
    if (st->configured_width > 0 && st->configured_height > 0) {
      st->width = st->configured_width;
      st->height = st->configured_height;
    } else {
      st->width = st->requested_width;
      st->height = st->requested_height;
    }
    st->configured = true;
  }
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

/* ---- parent dmabuf legacy (v3) format/modifier events --------------------- */

static void parent_dmabuf_handle_format(void *data,
                                        struct zwp_linux_dmabuf_v1 *dmabuf,
                                        uint32_t format) {
  (void)data;
  (void)dmabuf;
  (void)format;
  /* Format pairs arrive through the modifier event (v3+); Mesa ignores the
   * legacy format event when modifiers are used. */
}

static void parent_dmabuf_handle_modifier(void *data,
                                          struct zwp_linux_dmabuf_v1 *dmabuf,
                                          uint32_t format, uint32_t hi,
                                          uint32_t lo) {
  (void)dmabuf;
  struct nested_state *st = data;
  if (!st || st->parent_dmabuf_version >= 4)
    return;
  uint64_t modifier = ((uint64_t)hi << 32) | (uint64_t)lo;
  if (modifier == (uint64_t)DRM_FORMAT_MOD_INVALID)
    return; /* advertise valid explicit modifiers only */
  for (size_t i = 0; i < st->nformats; i++)
    if (st->formats[i].format == format &&
        st->formats[i].modifier == modifier)
      return;
  if (st->nformats >= 1024)
    return;
  if (st->nformats == st->formats_cap) {
    size_t cap = st->formats_cap ? st->formats_cap * 2 : 32;
    struct lws_dmabuf_format *nf = realloc(st->formats, cap * sizeof(*nf));
    if (!nf)
      return;
    st->formats = nf;
    st->formats_cap = cap;
  }
  st->formats[st->nformats].format = format;
  st->formats[st->nformats].modifier = modifier;
  st->nformats++;
}

static const struct zwp_linux_dmabuf_v1_listener parent_dmabuf_listener = {
    .format = parent_dmabuf_handle_format,
    .modifier = parent_dmabuf_handle_modifier,
};

/* ---- parent dmabuf feedback ---------------------------------------------- */

static void parent_feedback_reset_batch(struct parent_feedback *pf) {
  free(pf->table);
  pf->table = NULL;
  pf->table_count = 0;
  for (size_t i = 0; i < pf->tranche_count; i++)
    free(pf->tranches[i].indices);
  free(pf->tranches);
  pf->tranches = NULL;
  pf->tranche_count = pf->tranche_cap = 0;
  pf->have_main = false;
  pf->main_device = 0;
}

static void parent_feedback_free_compiled(struct parent_feedback *pf) {
  if (!pf)
    return;
  for (size_t i = 0; i < pf->feedback.tranche_count; i++)
    free(pf->feedback.tranches[i].formats);
  free(pf->feedback.tranches);
  free(pf->formats);
  memset(&pf->feedback, 0, sizeof(pf->feedback));
  pf->formats = NULL;
  pf->format_count = 0;
  pf->valid = false;
}

static void parent_feedback_destroy(struct parent_feedback *pf) {
  if (!pf)
    return;
  if (pf->obj) {
    zwp_linux_dmabuf_feedback_v1_destroy(pf->obj);
    pf->obj = NULL;
  }
  parent_feedback_reset_batch(pf);
  parent_feedback_free_compiled(pf);
  if (pf->link.next) {
    wl_list_remove(&pf->link);
    pf->link.next = NULL;
    pf->link.prev = NULL;
  }
  free(pf);
}

static uint64_t render_device_fallback(void) {
  for (int i = 128; i < 136; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
    struct stat sb;
    if (stat(path, &sb) == 0)
      return (uint64_t)sb.st_rdev;
  }
  for (int i = 0; i < 8; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/card%d", i);
    struct stat sb;
    if (stat(path, &sb) == 0)
      return (uint64_t)sb.st_rdev;
  }
  return 0;
}

static bool format_list_add(struct lws_dmabuf_format **list, size_t *n,
                            size_t *cap, uint32_t format, uint64_t modifier) {
  if (modifier == (uint64_t)DRM_FORMAT_MOD_INVALID)
    return true;
  for (size_t i = 0; i < *n; i++)
    if ((*list)[i].format == format && (*list)[i].modifier == modifier)
      return true;
  if (*n == *cap) {
    size_t nc = *cap ? *cap * 2 : 32;
    struct lws_dmabuf_format *nl = realloc(*list, nc * sizeof(*nl));
    if (!nl)
      return false;
    *list = nl;
    *cap = nc;
  }
  (*list)[(*n)++] = (struct lws_dmabuf_format){.format = format,
                                               .modifier = modifier};
  return true;
}

static bool parent_feedback_append_tranche(struct parent_feedback *pf,
                                           uint64_t target) {
  if (pf->tranche_count == pf->tranche_cap) {
    size_t nc = pf->tranche_cap ? pf->tranche_cap * 2 : 4;
    void *nt = realloc(pf->tranches, nc * sizeof(*pf->tranches));
    if (!nt)
      return false;
    pf->tranches = nt;
    pf->tranche_cap = nc;
  }
  memset(&pf->tranches[pf->tranche_count], 0,
         sizeof(pf->tranches[pf->tranche_count]));
  pf->tranches[pf->tranche_count].target_device = target;
  pf->tranche_count++;
  return true;
}

static bool parent_feedback_compile(struct parent_feedback *pf) {
  struct nested_state *st = pf->state;
  struct lws_dmabuf_feedback fb;
  memset(&fb, 0, sizeof(fb));
  uint64_t main_dev = pf->have_main ? pf->main_device : 0;
  if (main_dev == 0)
    main_dev = st->fallback_device ? st->fallback_device
                                   : render_device_fallback();
  if (main_dev == 0) {
    for (size_t i = 0; i < pf->tranche_count; i++)
      if (pf->tranches[i].target_device != 0) {
        main_dev = pf->tranches[i].target_device;
        break;
      }
  }
  fb.tranches = calloc(pf->tranche_count + 2, sizeof(*fb.tranches));
  if (!fb.tranches)
    return false;
  bool have_main = false;
  for (size_t ti = 0; ti < pf->tranche_count; ti++) {
    const typeof(pf->tranches[0]) *pt = &pf->tranches[ti];
    uint64_t target = pt->target_device ? pt->target_device : main_dev;
    struct lws_dmabuf_format *fmts = NULL;
    size_t nfmts = 0, cap = 0;
    for (size_t k = 0; k < pt->count; k++) {
      uint16_t idx = pt->indices[k];
      if (idx >= pf->table_count)
        continue;
      const struct lws_dmabuf_format *row = &pf->table[idx];
      if (!format_list_add(&fmts, &nfmts, &cap, row->format, row->modifier)) {
        free(fmts);
        goto fail;
      }
    }
    if (nfmts == 0) {
      free(fmts);
      continue;
    }
    struct lws_dmabuf_tranche *t = &fb.tranches[fb.tranche_count++];
    t->target_device = target;
    t->flags = pt->flags_set ? pt->flags : 0;
    t->formats = fmts;
    t->format_count = nfmts;
    if (target == main_dev)
      have_main = true;
  }
  if (fb.tranche_count == 0 && st->formats && st->nformats > 0) {
    struct lws_dmabuf_format *fmts = NULL;
    size_t nfmts = 0, cap = 0;
    for (size_t i = 0; i < st->nformats; i++)
      if (!format_list_add(&fmts, &nfmts, &cap, st->formats[i].format,
                           st->formats[i].modifier)) {
        free(fmts);
        goto fail;
      }
    if (nfmts > 0) {
      struct lws_dmabuf_tranche *t = &fb.tranches[fb.tranche_count++];
      t->target_device = main_dev;
      t->flags = 0;
      t->formats = fmts;
      t->format_count = nfmts;
      have_main = true;
    } else {
      free(fmts);
    }
  }
  if (fb.tranche_count == 0)
    goto fail;
  struct lws_dmabuf_format *all = NULL;
  size_t nall = 0, capall = 0;
  for (size_t ti = 0; ti < fb.tranche_count; ti++)
    for (size_t k = 0; k < fb.tranches[ti].format_count; k++)
      if (!format_list_add(&all, &nall, &capall,
                           fb.tranches[ti].formats[k].format,
                           fb.tranches[ti].formats[k].modifier)) {
        free(all);
        goto fail;
      }
  if (nall == 0) {
    free(all);
    goto fail;
  }
  if (!have_main) {
    struct lws_dmabuf_tranche *t = &fb.tranches[fb.tranche_count++];
    t->target_device = main_dev;
    t->flags = 0;
    t->formats = calloc(nall, sizeof(*t->formats));
    if (!t->formats) {
      free(all);
      goto fail;
    }
    memcpy(t->formats, all, nall * sizeof(*t->formats));
    t->format_count = nall;
  }
  fb.main_device = main_dev;
  parent_feedback_free_compiled(pf);
  pf->feedback = fb;
  pf->formats = all;
  pf->format_count = nall;
  pf->valid = true;
  return true;

fail:
  for (size_t i = 0; i < fb.tranche_count; i++)
    free(fb.tranches[i].formats);
  free(fb.tranches);
  return false;
}

static void nested_feedback_select(struct nested_state *st) {
  struct parent_feedback *pf = NULL;
  if (st->surface_fb && st->surface_fb->valid)
    pf = st->surface_fb;
  else if (st->default_fb && st->default_fb->valid)
    pf = st->default_fb;
  if (!pf || !st->backend)
    return;
  st->backend->dmabuf_formats = pf->formats;
  st->backend->dmabuf_format_count = pf->format_count;
  st->backend->dmabuf_feedback = &pf->feedback;
  if (st->backend->dmabuf_supported && st->lws)
    lws_dmabuf_feedback_changed(st->lws);
}

static void parent_feedback_done(void *data,
                                 struct zwp_linux_dmabuf_feedback_v1 *obj) {
  (void)obj;
  struct parent_feedback *pf = data;
  struct nested_state *st = pf->state;
  bool ok = parent_feedback_compile(pf);
  parent_feedback_reset_batch(pf);
  if (ok) {
    nested_feedback_select(st);
    if (st->verbose)
      nested_log(st, "parent dmabuf feedback: %zu formats, %zu tranches, "
                     "main %llu", pf->format_count,
                 pf->feedback.tranche_count,
                 (unsigned long long)pf->feedback.main_device);
  }
}

static void parent_feedback_format_table(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj, int32_t fd,
    uint32_t size) {
  (void)obj;
  struct parent_feedback *pf = data;
  if (fd >= 0) {
    if (size > 0 && size % 16 == 0 && size <= 1024 * 1024) {
      size_t n = size / 16;
      void *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (map != MAP_FAILED) {
        free(pf->table);
        pf->table = calloc(n, sizeof(*pf->table));
        if (pf->table) {
          pf->table_count = n;
          for (size_t i = 0; i < n; i++) {
            const uint8_t *e = (const uint8_t *)map + i * 16;
            uint32_t fmt = 0;
            uint64_t mod = 0;
            memcpy(&fmt, e, sizeof(fmt));
            memcpy(&mod, e + 8, sizeof(mod));
            pf->table[i].format = fmt;
            pf->table[i].modifier = mod;
          }
        }
        munmap(map, size);
      }
    }
    close(fd);
  }
}

static void parent_feedback_main_device(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj,
    struct wl_array *device) {
  (void)obj;
  struct parent_feedback *pf = data;
  /* Do not reset the batch here: a compositor is allowed to send
   * format_table before main_device. The previous batch was cleared on done. */
  if (device && device->size >= sizeof(dev_t)) {
    dev_t dev = 0;
    memcpy(&dev, device->data, sizeof(dev));
    pf->main_device = (uint64_t)dev;
    pf->have_main = true;
  }
}

static void parent_feedback_tranche_done(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj) {
  (void)data;
  (void)obj;
}

static void parent_feedback_tranche_target_device(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj,
    struct wl_array *device) {
  (void)obj;
  struct parent_feedback *pf = data;
  dev_t dev = 0;
  if (device && device->size >= sizeof(dev_t))
    memcpy(&dev, device->data, sizeof(dev));
  parent_feedback_append_tranche(pf, (uint64_t)dev);
}

static void parent_feedback_tranche_formats(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj,
    struct wl_array *indices) {
  (void)obj;
  struct parent_feedback *pf = data;
  if (pf->tranche_count == 0)
    parent_feedback_append_tranche(pf, 0);
  if (!indices || !indices->data)
    return;
  typeof(pf->tranches[0]) *t = &pf->tranches[pf->tranche_count - 1];
  size_t n = indices->size / sizeof(uint16_t);
  const uint16_t *idx = indices->data;
  for (size_t i = 0; i < n; i++) {
    if (t->count == t->cap) {
      size_t nc = t->cap ? t->cap * 2 : 32;
      uint16_t *ni = realloc(t->indices, nc * sizeof(*ni));
      if (!ni)
        return;
      t->indices = ni;
      t->cap = nc;
    }
    t->indices[t->count++] = idx[i];
  }
}

static void parent_feedback_tranche_flags(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj, uint32_t flags) {
  (void)obj;
  struct parent_feedback *pf = data;
  if (pf->tranche_count == 0)
    parent_feedback_append_tranche(pf, 0);
  pf->tranches[pf->tranche_count - 1].flags = flags;
  pf->tranches[pf->tranche_count - 1].flags_set = true;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener
    parent_feedback_listener = {
        .done = parent_feedback_done,
        .format_table = parent_feedback_format_table,
        .main_device = parent_feedback_main_device,
        .tranche_done = parent_feedback_tranche_done,
        .tranche_target_device = parent_feedback_tranche_target_device,
        .tranche_formats = parent_feedback_tranche_formats,
        .tranche_flags = parent_feedback_tranche_flags,
};

static struct parent_feedback *parent_feedback_create(
    struct nested_state *st, struct wl_surface *surface, bool is_surface) {
  if (!st || !st->parent_dmabuf || st->parent_dmabuf_version < 4)
    return NULL;
  struct parent_feedback *pf = calloc(1, sizeof(*pf));
  if (!pf)
    return NULL;
  pf->state = st;
  pf->is_surface = is_surface;
  if (is_surface) {
    if (!surface)
      goto fail;
    pf->obj = zwp_linux_dmabuf_v1_get_surface_feedback(st->parent_dmabuf,
                                                       surface);
  } else {
    pf->obj = zwp_linux_dmabuf_v1_get_default_feedback(st->parent_dmabuf);
  }
  if (!pf->obj)
    goto fail;
  wl_list_insert(st->parent_feedbacks.prev, &pf->link);
  zwp_linux_dmabuf_feedback_v1_add_listener(pf->obj,
                                            &parent_feedback_listener, pf);
  if (is_surface)
    st->surface_fb = pf;
  else
    st->default_fb = pf;
  return pf;
fail:
  free(pf);
  return NULL;
}

static void nested_feedback_synthesize_v3(struct nested_state *st) {
  if (!st || !st->formats || st->nformats == 0)
    return;
  struct parent_feedback *pf = calloc(1, sizeof(*pf));
  if (!pf)
    return;
  pf->state = st;
  pf->is_surface = false;
  uint64_t main_dev = st->fallback_device ? st->fallback_device
                                          : render_device_fallback();
  struct lws_dmabuf_format *fmts = NULL;
  size_t n = 0, cap = 0;
  for (size_t i = 0; i < st->nformats; i++)
    if (!format_list_add(&fmts, &n, &cap, st->formats[i].format,
                         st->formats[i].modifier)) {
      free(fmts);
      free(pf);
      return;
    }
  if (n == 0) {
    free(fmts);
    free(pf);
    return;
  }
  pf->feedback.tranches = calloc(1, sizeof(*pf->feedback.tranches));
  if (!pf->feedback.tranches) {
    free(fmts);
    free(pf);
    return;
  }
  pf->feedback.tranches[0].target_device = main_dev;
  pf->feedback.tranches[0].flags = 0;
  pf->feedback.tranches[0].formats = fmts;
  pf->feedback.tranches[0].format_count = n;
  pf->feedback.tranche_count = 1;
  pf->feedback.main_device = main_dev;
  /* Keep a separate union array: parent_feedback_free_compiled frees both
   * the tranche format arrays and this union. */
  pf->formats = calloc(n, sizeof(*pf->formats));
  if (!pf->formats) {
    free(fmts);
    free(pf->feedback.tranches);
    free(pf);
    return;
  }
  memcpy(pf->formats, fmts, n * sizeof(*pf->formats));
  pf->format_count = n;
  pf->valid = true;
  wl_list_insert(st->parent_feedbacks.prev, &pf->link);
  st->default_fb = pf;
  nested_feedback_select(st);
}

/* ---- GPU dmabuf pass-through (multi-surface views) ----------------------- */

static void gpu_view_destroy(struct nested_state *st, struct gpu_view *v);

static void gpu_import_release(void *data, struct wl_buffer *buffer) {
  struct gpu_import *imp = data;
  if (!imp)
    return;
  if (imp->view && imp->view->import == imp)
    imp->view->import = NULL;
  wl_list_remove(&imp->link);
  imp->link.next = NULL;
  imp->link.prev = NULL;
  if (imp->dmabuf)
    lws_dmabuf_parent_released(imp->dmabuf);
  if (imp->sync) {
    (void)lws_sync_commit_signal_release(imp->sync);
    lws_sync_commit_unref(imp->sync);
  }
  if (buffer)
    wl_buffer_destroy(buffer);
  free(imp);
}

static const struct wl_buffer_listener gpu_release_listener = {
    .release = gpu_import_release,
};

static void gpu_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)time;
  struct gpu_view *v = data;
  if (!v)
    return;
  if (v->frame_cb == cb)
    v->frame_cb = NULL;
  wl_callback_destroy(cb);
  struct nested_state *st = v->state;
  if (!st || st->closed || !st->lws || !v->owner)
    return;
  lws_gpu_frame_done(st->lws, v->owner);
}

static const struct wl_callback_listener gpu_frame_listener = {
    .done = gpu_frame_done,
};

static void gpu_view_request_frame(struct gpu_view *v) {
  if (!v || v->frame_cb || !v->wl_surface)
    return;
  v->frame_cb = wl_surface_frame(v->wl_surface);
  if (v->frame_cb)
    wl_callback_add_listener(v->frame_cb, &gpu_frame_listener, v);
}

static void gpu_view_damage(struct nested_state *st, struct gpu_view *v,
                            int width, int height) {
  if (!st || !v || !v->wl_surface)
    return;
  if (st->compositor_version >= 4)
    wl_surface_damage_buffer(v->wl_surface, 0, 0, width, height);
  else
    wl_surface_damage(v->wl_surface, 0, 0, width, height);
}

static struct gpu_view *gpu_view_create(struct nested_state *st,
                                        struct lws_surface *owner) {
  if (!st || !st->compositor || !st->subcompositor || !st->surface)
    return NULL;
  struct gpu_view *v = calloc(1, sizeof(*v));
  if (!v)
    return NULL;
  v->state = st;
  v->owner = owner;
  v->wl_surface = wl_compositor_create_surface(st->compositor);
  if (!v->wl_surface)
    goto fail;
  v->subsurface = wl_subcompositor_get_subsurface(st->subcompositor,
                                                  v->wl_surface, st->surface);
  if (!v->subsurface)
    goto fail;
  wl_subsurface_set_desync(v->subsurface);
  if (st->parent_viewporter) {
    v->viewport =
        wp_viewporter_get_viewport(st->parent_viewporter, v->wl_surface);
    if (!v->viewport)
      goto fail;
  }
  wl_list_insert(st->gpu_views.prev, &v->link);
  return v;
fail:
  if (v->subsurface)
    wl_subsurface_destroy(v->subsurface);
  if (v->wl_surface)
    wl_surface_destroy(v->wl_surface);
  free(v);
  return NULL;
}

static void gpu_view_destroy(struct nested_state *st, struct gpu_view *v) {
  if (!v)
    return;
  if (v->frame_cb) {
    wl_callback_destroy(v->frame_cb);
    v->frame_cb = NULL;
  }
  if (v->import) {
    v->import->view = NULL;
    v->import = NULL;
  }
  if (v->wl_surface) {
    wl_surface_attach(v->wl_surface, NULL, 0, 0);
    wl_surface_commit(v->wl_surface);
  }
  if (v->viewport) {
    wp_viewport_destroy(v->viewport);
    v->viewport = NULL;
  }
  if (v->sync_surface) {
    wp_linux_drm_syncobj_surface_v1_destroy(v->sync_surface);
    v->sync_surface = NULL;
  }
  if (v->sync_acquire) {
    wp_linux_drm_syncobj_timeline_v1_destroy(v->sync_acquire);
    v->sync_acquire = NULL;
  }
  if (v->sync_release) {
    wp_linux_drm_syncobj_timeline_v1_destroy(v->sync_release);
    v->sync_release = NULL;
  }
  if (v->subsurface) {
    wl_subsurface_destroy(v->subsurface);
    v->subsurface = NULL;
  }
  if (v->wl_surface) {
    wl_surface_destroy(v->wl_surface);
    v->wl_surface = NULL;
  }
  if (v->link.next) {
    wl_list_remove(&v->link);
    v->link.next = NULL;
    v->link.prev = NULL;
  }
  (void)st;
  free(v);
}

static void gpu_import_sync_discard(struct lws_sync_commit *sync) {
  if (!sync)
    return;
  (void)lws_sync_commit_signal_release(sync);
  lws_sync_commit_unref(sync);
}

/* Takes ownership of `sync` (may be NULL). */
static bool gpu_view_import(struct nested_state *st, struct gpu_view *v,
                            struct lws_dmabuf_buffer *buffer,
                            struct lws_sync_commit *sync) {
  if (!st || !v || !buffer || !st->parent_dmabuf) {
    gpu_import_sync_discard(sync);
    return false;
  }
  if (v->import) {
    v->import->view = NULL;
    v->import = NULL;
    wl_surface_attach(v->wl_surface, NULL, 0, 0);
  }
  if (buffer->nplanes <= 0 || buffer->nplanes > 4) {
    gpu_import_sync_discard(sync);
    return false;
  }
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st->parent_dmabuf);
  if (!params) {
    gpu_import_sync_discard(sync);
    return false;
  }
  lws_dmabuf_backend_acquired(buffer);
  for (int i = 0; i < buffer->nplanes; i++) {
    if (buffer->fds[i] < 0) {
      zwp_linux_buffer_params_v1_destroy(params);
      lws_dmabuf_parent_released(buffer);
      gpu_import_sync_discard(sync);
      return false;
    }
    zwp_linux_buffer_params_v1_add(
        params, buffer->fds[i], (uint32_t)i, buffer->planes[i].offset,
        buffer->planes[i].stride, (uint32_t)(buffer->modifier >> 32),
        (uint32_t)(buffer->modifier & 0xffffffffu));
  }
  struct wl_buffer *parent_buffer = zwp_linux_buffer_params_v1_create_immed(
      params, buffer->width, buffer->height, buffer->format, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  if (!parent_buffer) {
    lws_dmabuf_parent_released(buffer);
    gpu_import_sync_discard(sync);
    nested_log(st, "parent rejected dmabuf %ux%u format 0x%x modifier 0x%llx",
               buffer->width, buffer->height, buffer->format,
               (unsigned long long)buffer->modifier);
    return false;
  }
  struct gpu_import *imp = calloc(1, sizeof(*imp));
  if (!imp) {
    lws_dmabuf_parent_released(buffer);
    wl_buffer_destroy(parent_buffer);
    gpu_import_sync_discard(sync);
    return false;
  }
  imp->state = st;
  imp->view = v;
  imp->dmabuf = buffer;
  imp->buffer = parent_buffer;
  imp->sync = sync;
  wl_list_insert(&st->gpu_imports, &imp->link);
  wl_buffer_add_listener(parent_buffer, &gpu_release_listener, imp);
  v->import = imp;
  return true;
}

static struct gpu_view *gpu_view_find(struct nested_state *st,
                                      struct lws_surface *owner) {
  struct gpu_view *v;
  wl_list_for_each(v, &st->gpu_views, link) {
    if (v->owner == owner)
      return v;
  }
  return NULL;
}

static void nested_dmabuf_surface_gone(struct lws_backend *backend,
                                       struct lws_surface *surface) {
  struct nested_state *st = backend ? backend->ctx : NULL;
  if (!st || st->closed)
    return;
  struct gpu_view *v = gpu_view_find(st, surface);
  if (v)
    gpu_view_destroy(st, v);
  if (wl_display_flush(st->display) < 0 && errno != EAGAIN)
    nested_log(st, "gpu surface-gone flush failed: %s", strerror(errno));
}

/* Forward a client's acquire/release points to the parent GPU surface when
 * the parent exposes wp_linux_drm_syncobj_v1. Returns true when the parent owns
 * wait/signal; false means the caller must bridge locally (wait before import,
 * signal on parent buffer release). */
static bool gpu_view_forward_sync(struct nested_state *st, struct gpu_view *v,
                                  struct lws_sync_commit *sync) {
  if (!st || !v || !sync || !st->parent_syncobj)
    return false;
  if (!lws_sync_commit_has_acquire(sync) ||
      !lws_sync_commit_has_release(sync))
    return false;
  int afd = lws_sync_commit_acquire_fd(sync);
  int rfd = lws_sync_commit_release_fd(sync);
  if (afd < 0 || rfd < 0)
    return false;
  if (!v->sync_surface) {
    v->sync_surface = wp_linux_drm_syncobj_manager_v1_get_surface(
        st->parent_syncobj, v->wl_surface);
    if (!v->sync_surface)
      return false;
  }
  struct wp_linux_drm_syncobj_timeline_v1 *at =
      wp_linux_drm_syncobj_manager_v1_import_timeline(st->parent_syncobj, afd);
  struct wp_linux_drm_syncobj_timeline_v1 *rt =
      wp_linux_drm_syncobj_manager_v1_import_timeline(st->parent_syncobj, rfd);
  if (!at || !rt) {
    if (at)
      wp_linux_drm_syncobj_timeline_v1_destroy(at);
    if (rt)
      wp_linux_drm_syncobj_timeline_v1_destroy(rt);
    return false;
  }
  uint64_t ap = lws_sync_commit_acquire_point(sync);
  uint64_t rp = lws_sync_commit_release_point(sync);
  wp_linux_drm_syncobj_surface_v1_set_acquire_point(
      v->sync_surface, at, (uint32_t)(ap >> 32), (uint32_t)ap);
  wp_linux_drm_syncobj_surface_v1_set_release_point(
      v->sync_surface, rt, (uint32_t)(rp >> 32), (uint32_t)rp);
  /* Points set before the last commit are not affected by destroying the
   * timeline protocol objects; keep the latest pair until replaced/view
   * destruction as a belt-and-braces lifetime rule. */
  if (v->sync_acquire)
    wp_linux_drm_syncobj_timeline_v1_destroy(v->sync_acquire);
  if (v->sync_release)
    wp_linux_drm_syncobj_timeline_v1_destroy(v->sync_release);
  v->sync_acquire = at;
  v->sync_release = rt;
  lws_sync_commit_mark_forwarded(sync);
  return true;
}

static bool nested_sync_dmabufs(struct lws_backend *backend,
                                const struct lws_dmabuf_view *views,
                                size_t count) {
  struct nested_state *st = backend ? backend->ctx : NULL;
  if (!st || st->closed)
    return false;
  bool ok = true;
  bool parent_commit = false;
  for (size_t i = 0; i < count; i++) {
    const struct lws_dmabuf_view *in = &views[i];
    if (!in->surface || !in->buffer)
      continue;
    struct gpu_view *v = gpu_view_find(st, in->surface);
    bool created = false;
    if (!v) {
      v = gpu_view_create(st, in->surface);
      if (!v) {
        ok = false;
        continue;
      }
      created = true;
    }
    bool geom_changed =
        created || v->x != in->x || v->y != in->y ||
        v->width != in->width || v->height != in->height ||
        v->source_x != in->source_x || v->source_y != in->source_y ||
        v->source_width != in->source_width ||
        v->source_height != in->source_height;
    v->x = in->x;
    v->y = in->y;
    v->width = in->width;
    v->height = in->height;
    v->source_x = in->source_x;
    v->source_y = in->source_y;
    v->source_width = in->source_width;
    v->source_height = in->source_height;

    struct lws_sync_commit *sync =
        lws_syncobj_surface_commit_ref(in->surface);
    bool sync_changed =
        sync && (!v->import || v->import->sync != sync);
    bool new_buffer =
        !v->import || v->import->dmabuf != in->buffer || sync_changed;
    if (new_buffer) {
      if (sync && !gpu_view_forward_sync(st, v, sync))
        (void)lws_sync_commit_wait_acquire(sync, 2000000000LL);
      if (!gpu_view_import(st, v, in->buffer, sync)) {
        sync = NULL; /* consumed even on failure */
        ok = false;
        wl_surface_attach(v->wl_surface, NULL, 0, 0);
        wl_surface_commit(v->wl_surface);
        continue;
      }
      sync = NULL; /* owned by the import */
    }
    if (sync)
      lws_sync_commit_unref(sync);
    if (geom_changed) {
      wl_subsurface_set_position(v->subsurface, in->x, in->y);
      if (v->viewport) {
        double sw = in->source_width > 0.0 ? in->source_width
                                           : (double)in->buffer->width;
        double sh = in->source_height > 0.0 ? in->source_height
                                            : (double)in->buffer->height;
        wp_viewport_set_source(v->viewport, wl_fixed_from_double(in->source_x),
                               wl_fixed_from_double(in->source_y),
                               wl_fixed_from_double(sw),
                               wl_fixed_from_double(sh));
        wp_viewport_set_destination(v->viewport, in->width > 0 ? in->width : 1,
                                    in->height > 0 ? in->height : 1);
      }
      parent_commit = true;
    }
    bool need_commit = created || new_buffer || geom_changed || !v->frame_cb;
    if (need_commit) {
      if (new_buffer)
        wl_surface_attach(v->wl_surface, v->import->buffer, 0, 0);
      gpu_view_request_frame(v);
      gpu_view_damage(st, v, in->buffer->width, in->buffer->height);
      wl_surface_commit(v->wl_surface);
    } else {
      gpu_view_request_frame(v);
    }
  }
  /* Destroy views that are no longer in the tree. */
  struct gpu_view *v, *tmp;
  wl_list_for_each_safe(v, tmp, &st->gpu_views, link) {
    bool present = false;
    for (size_t i = 0; i < count; i++)
      if (views[i].surface == v->owner) {
        present = true;
        break;
      }
    if (!present)
      gpu_view_destroy(st, v);
  }
  /* Keep GPU subsurfaces in the same stacking order as the surface tree. */
  struct gpu_view *prev = NULL;
  wl_list_for_each(v, &st->gpu_views, link) {
    if (prev) {
      wl_subsurface_place_above(v->subsurface, prev->wl_surface);
      parent_commit = true;
    }
    prev = v;
  }
  if (parent_commit && st->surface)
    wl_surface_commit(st->surface);
  if (wl_display_flush(st->display) < 0 && errno != EAGAIN)
    nested_log(st, "gpu flush failed: %s", strerror(errno));
  return ok;
}

/* ---- registry ------------------------------------------------------------- */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version) {
  struct nested_state *st = data;
  if (strcmp(interface, wl_compositor_interface.name) == 0 && !st->compositor) {
    st->compositor_version = version < 4 ? version : 4;
    st->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                      st->compositor_version);
  } else if (strcmp(interface, wl_shm_interface.name) == 0 && !st->shm) {
    st->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, xdg_wm_base_interface.name) == 0 &&
             !st->wm_base) {
    uint32_t v = version < 3 ? version : 3;
    st->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, v);
    xdg_wm_base_add_listener(st->wm_base, &wm_base_listener, st);
  } else if (strcmp(interface, wl_seat_interface.name) == 0 && !st->seat) {
    st->seat_version = version < 7 ? version : 7;
    st->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                st->seat_version);
    wl_seat_add_listener(st->seat, &seat_listener, st);
  } else if (strcmp(interface, wl_subcompositor_interface.name) == 0 &&
             !st->subcompositor) {
    st->subcompositor =
        wl_registry_bind(registry, name, &wl_subcompositor_interface, 1);
  } else if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
             !st->parent_dmabuf && version >= 3) {
    st->parent_dmabuf_version = version >= 4 ? 4 : 3;
    st->parent_dmabuf = wl_registry_bind(
        registry, name, &zwp_linux_dmabuf_v1_interface,
        st->parent_dmabuf_version);
    zwp_linux_dmabuf_v1_add_listener(st->parent_dmabuf,
                                     &parent_dmabuf_listener, st);
    if (st->parent_dmabuf_version >= 4)
      (void)parent_feedback_create(st, NULL, false);
  } else if (strcmp(interface, wp_viewporter_interface.name) == 0 &&
             !st->parent_viewporter) {
    st->parent_viewporter =
        wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
  } else if (strcmp(interface,
                    wp_linux_drm_syncobj_manager_v1_interface.name) == 0 &&
             !st->parent_syncobj) {
    st->parent_syncobj = wl_registry_bind(
        registry, name, &wp_linux_drm_syncobj_manager_v1_interface, 1);
    if (st->parent_syncobj && st->backend) {
      st->backend->syncobj_parent_supported = true;
      if (st->verbose)
        nested_log(st, "parent explicit sync available "
                       "(wp_linux_drm_syncobj_v1 forwarding enabled)");
    }
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ---- attach / present / destroy ------------------------------------------- */

static bool nested_attach(struct lws_backend *backend, struct lws *lws) {
  struct nested_state *st = backend->ctx;
  if (!st || !lws || !st->display)
    return false;
  st->lws = lws;
  int fd = wl_display_get_fd(st->display);
  if (fd < 0)
    return false;
  backend->fd = fd;
  st->source = wl_event_loop_add_fd(lws->loop, fd, WL_EVENT_READABLE,
                                    nested_fd_cb, st);
  if (!st->source) {
    nested_log(st, "wl_event_loop_add_fd failed");
    st->lws = NULL;
    return false;
  }
  /* Flush the configure ack / any setup requests before waiting for events. */
  wl_display_flush(st->display);
  nested_flush_pending(st);
  return true;
}

static void nested_detach(struct lws_backend *backend) {
  struct nested_state *st = backend ? backend->ctx : NULL;
  if (!st)
    return;
  if (st->source) {
    wl_event_source_remove(st->source);
    st->source = NULL;
  }
  st->lws = NULL;
}

static bool nested_present(struct lws_backend *backend, const uint32_t *pixels,
                           int width, int height, int stride) {
  struct nested_state *st = backend ? backend->ctx : NULL;
  if (!st || st->closed || !st->stage)
    return false;
  if (width != st->width || height != st->height) {
    nested_log(st, "present size %dx%d does not match output %dx%d", width,
               height, st->width, st->height);
    return false;
  }
  copy_canvas(st->stage, pixels, st->width, st->height, stride, st->width);
  st->pending_frame = true;
  nested_flush_pending(st);
  return true;
}

static void nested_destroy(struct lws_backend *backend) {
  if (!backend || !backend->ctx)
    return;
  struct nested_state *st = backend->ctx;
  if (st->source) {
    wl_event_source_remove(st->source);
    st->source = NULL;
  }
  struct gpu_view *gv, *gv_tmp;
  wl_list_for_each_safe(gv, gv_tmp, &st->gpu_views, link)
      gpu_view_destroy(st, gv);
  /* Parent dmabuf imports may hold pointers into lws_dmabuf_buffer objects that
   * lws_destroy has already released; only tear down the parent proxies. */
  struct gpu_import *imp, *imp_tmp;
  wl_list_for_each_safe(imp, imp_tmp, &st->gpu_imports, link) {
    wl_list_remove(&imp->link);
    /* imp->dmabuf may already be freed by lws_dmabuf_destroy(); do not touch
     * it here (same rule as before explicit sync). */
    if (imp->sync) {
      (void)lws_sync_commit_signal_release(imp->sync);
      lws_sync_commit_unref(imp->sync);
      imp->sync = NULL;
    }
    if (imp->buffer)
      wl_buffer_destroy(imp->buffer);
    free(imp);
  }
  wl_list_init(&st->gpu_imports);
  struct parent_feedback *pf, *pf_tmp;
  wl_list_for_each_safe(pf, pf_tmp, &st->parent_feedbacks, link)
      parent_feedback_destroy(pf);
  wl_list_init(&st->parent_feedbacks);
  st->default_fb = NULL;
  st->surface_fb = NULL;
  if (st->parent_viewporter) {
    wp_viewporter_destroy(st->parent_viewporter);
    st->parent_viewporter = NULL;
  }
  if (st->parent_syncobj) {
    wp_linux_drm_syncobj_manager_v1_destroy(st->parent_syncobj);
    st->parent_syncobj = NULL;
  }
  if (st->parent_dmabuf) {
    zwp_linux_dmabuf_v1_destroy(st->parent_dmabuf);
    st->parent_dmabuf = NULL;
  }
  if (st->subcompositor) {
    wl_subcompositor_destroy(st->subcompositor);
    st->subcompositor = NULL;
  }
  free(st->formats);
  st->formats = NULL;
  st->nformats = st->formats_cap = 0;
  for (int i = 0; i < NESTED_BUFFERS; i++)
    nested_buffer_destroy(&st->buffers[i]);
  free(st->stage);
  st->stage = NULL;
  if (st->keyboard) {
    wl_keyboard_destroy(st->keyboard);
    st->keyboard = NULL;
  }
  if (st->pointer) {
    wl_pointer_destroy(st->pointer);
    st->pointer = NULL;
  }
  if (st->touch) {
    wl_touch_destroy(st->touch);
    st->touch = NULL;
  }
  if (st->seat) {
    wl_seat_destroy(st->seat);
    st->seat = NULL;
  }
  if (st->toplevel) {
    xdg_toplevel_destroy(st->toplevel);
    st->toplevel = NULL;
  }
  if (st->xdg_surface) {
    xdg_surface_destroy(st->xdg_surface);
    st->xdg_surface = NULL;
  }
  if (st->surface) {
    wl_surface_destroy(st->surface);
    st->surface = NULL;
  }
  if (st->wm_base) {
    xdg_wm_base_destroy(st->wm_base);
    st->wm_base = NULL;
  }
  if (st->shm) {
    wl_shm_destroy(st->shm);
    st->shm = NULL;
  }
  if (st->compositor) {
    wl_compositor_destroy(st->compositor);
    st->compositor = NULL;
  }
  if (st->registry) {
    wl_registry_destroy(st->registry);
    st->registry = NULL;
  }
  if (st->display) {
    wl_display_flush(st->display);
    wl_display_disconnect(st->display);
    st->display = NULL;
  }
  free(st);
  backend->ctx = NULL;
  backend->width = backend->height = 0;
  backend->fd = -1;
  backend->present = NULL;
  backend->attach = NULL;
  backend->detach = NULL;
  backend->destroy = NULL;
  backend->dmabuf_supported = false;
  backend->dmabuf_formats = NULL;
  backend->dmabuf_format_count = 0;
  backend->dmabuf_feedback = NULL;
  backend->sync_dmabufs = NULL;
  backend->dmabuf_surface_gone = NULL;
}

/* Wait until xdg_surface.configure arrives, bounded so a broken parent cannot
 * hang the startup. */
static bool nested_wait_configured(struct nested_state *st, int timeout_ms) {
  for (int waited = 0; waited < timeout_ms; waited += 10) {
    wl_display_dispatch_pending(st->display);
    if (st->configured)
      return true;
    if (wl_display_flush(st->display) < 0 && errno != EAGAIN)
      return false;
    struct pollfd pfd;
    pfd.fd = wl_display_get_fd(st->display);
    pfd.events = POLLIN;
    pfd.revents = 0;
    int ready = poll(&pfd, 1, 10);
    if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
      if (wl_display_dispatch(st->display) < 0)
        return false;
    }
  }
  return st->configured;
}

bool lws_wayland_backend_open(struct lws_backend *backend,
                              const struct lws_config *config) {
  if (!backend || !config)
    return false;
  memset(backend, 0, sizeof(*backend));
  backend->name = "wayland";
  backend->fd = -1;

  struct nested_state *st = calloc(1, sizeof(*st));
  if (!st) {
    nested_log(NULL, "out of memory");
    return false;
  }
  st->verbose = config->verbose;
  st->backend = backend;
  wl_list_init(&st->gpu_imports);
  wl_list_init(&st->gpu_views);
  wl_list_init(&st->parent_feedbacks);
  st->requested_width =
      config->width > 0 ? config->width : 1080;
  st->requested_height =
      config->height > 0 ? config->height : 570;

  st->display = wl_display_connect(config->parent_display &&
                                            *config->parent_display
                                        ? config->parent_display
                                        : NULL);
  if (!st->display) {
    nested_log(st,
               "cannot connect to a parent Wayland compositor (check "
               "WAYLAND_DISPLAY/XDG_RUNTIME_DIR or --parent-display); use "
               "--no-output for headless or --backend=drm for KMS");
    free(st);
    return false;
  }
  st->registry = wl_display_get_registry(st->display);
  if (!st->registry) {
    nested_log(st, "wl_display_get_registry failed");
    goto fail;
  }
  wl_registry_add_listener(st->registry, &registry_listener, st);
  if (wl_display_roundtrip(st->display) < 0) {
    nested_log(st, "parent roundtrip failed: %s", strerror(errno));
    goto fail;
  }
  if (!st->compositor || !st->shm || !st->wm_base) {
    nested_log(st,
               "parent compositor lacks required globals (wl_compositor=%s, "
               "wl_shm=%s, xdg_wm_base=%s)",
               st->compositor ? "yes" : "no", st->shm ? "yes" : "no",
               st->wm_base ? "yes" : "no");
    goto fail;
  }
  /* Let seat capabilities and parent dmabuf format/modifier events arrive. */
  wl_display_roundtrip(st->display);

  st->surface = wl_compositor_create_surface(st->compositor);
  if (!st->surface) {
    nested_log(st, "wl_compositor_create_surface failed");
    goto fail;
  }
  if (st->parent_dmabuf && st->parent_dmabuf_version >= 4)
    (void)parent_feedback_create(st, st->surface, true);
  st->xdg_surface =
      xdg_wm_base_get_xdg_surface(st->wm_base, st->surface);
  if (!st->xdg_surface) {
    nested_log(st, "xdg_wm_base_get_xdg_surface failed");
    goto fail;
  }
  xdg_surface_add_listener(st->xdg_surface, &xdg_surface_listener, st);
  st->toplevel = xdg_surface_get_toplevel(st->xdg_surface);
  if (!st->toplevel) {
    nested_log(st, "xdg_surface_get_toplevel failed");
    goto fail;
  }
  xdg_toplevel_add_listener(st->toplevel, &toplevel_listener, st);
  xdg_toplevel_set_title(st->toplevel, "Lws");
  xdg_toplevel_set_app_id(st->toplevel, "lws");
  /* Fixed-size window: makes the parent's configure match our output and
   * avoids a mid-session resize we do not support. */
  xdg_toplevel_set_min_size(st->toplevel, st->requested_width,
                            st->requested_height);
  xdg_toplevel_set_max_size(st->toplevel, st->requested_width,
                            st->requested_height);
  wl_surface_commit(st->surface);
  wl_display_flush(st->display);

  if (!nested_wait_configured(st, 3000)) {
    nested_log(st,
               "parent did not send xdg_surface.configure within 3 s; cannot "
               "map the nested window");
    goto fail;
  }

  /* Now that configure gave us the final size, allocate the shm buffers. */
  st->width = st->width > 0 ? st->width : st->requested_width;
  st->height = st->height > 0 ? st->height : st->requested_height;
  st->stage = malloc((size_t)st->width * (size_t)st->height * 4);
  if (!st->stage) {
    nested_log(st, "out of memory for the staging canvas");
    goto fail;
  }
  for (int i = 0; i < NESTED_BUFFERS; i++) {
    if (!nested_buffer_create(st, &st->buffers[i], st->width, st->height))
      goto fail;
  }

  backend->ctx = st;
  backend->width = st->width;
  backend->height = st->height;
  backend->fd = wl_display_get_fd(st->display);
  backend->attach = nested_attach;
  backend->detach = nested_detach;
  backend->present = nested_present;
  backend->destroy = nested_destroy;
  st->fallback_device = render_device_fallback();
  if (st->parent_dmabuf && st->parent_dmabuf_version < 4)
    nested_feedback_synthesize_v3(st);
  if (st->parent_dmabuf && st->parent_dmabuf_version >= 4) {
    /* Surface feedback was requested when the toplevel surface was created;
     * give the parent a roundtrip to deliver it before deciding. */
    wl_display_roundtrip(st->display);
  }
  struct parent_feedback *pf = NULL;
  if (st->surface_fb && st->surface_fb->valid)
    pf = st->surface_fb;
  else if (st->default_fb && st->default_fb->valid)
    pf = st->default_fb;
  if (st->parent_dmabuf && st->subcompositor && pf) {
    backend->dmabuf_supported = true;
    backend->dmabuf_formats = pf->formats;
    backend->dmabuf_format_count = pf->format_count;
    backend->dmabuf_feedback = &pf->feedback;
    backend->sync_dmabufs = nested_sync_dmabufs;
    backend->dmabuf_surface_gone = nested_dmabuf_surface_gone;
    nested_log(st, "GPU dmabuf pass-through ready (v4 feedback: %zu valid "
                   "format/modifier combinations, %zu tranches)",
               pf->format_count, pf->feedback.tranche_count);
  } else if (st->verbose) {
    nested_log(st,
               "parent lacks GPU dmabuf pass-through (dmabuf=%s subcompositor=%s "
               "formats=%zu); clients use wl_shm",
               st->parent_dmabuf ? "yes" : "no",
               st->subcompositor ? "yes" : "no",
               st->default_fb ? st->default_fb->format_count : 0);
  }
  if (st->verbose)
    nested_log(st, "nested window ready: %dx%d (parent compositor %s)",
               st->width, st->height, "connected");
  return true;

fail:
  nested_destroy(&(struct lws_backend){.ctx = st});
  return false;
}
