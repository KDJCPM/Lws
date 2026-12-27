/* Nested Wayland output backend: run Lws as a Wayland client inside another
 * compositor (the equivalent of wlroots' WLR_BACKENDS=wayland / labwc's
 * nested mode). The parent provides a wl_surface/xdg_toplevel, wl_shm and
 * wl_seat; Lws renders into shm buffers and forwards parent input events to
 * its own seat.
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"

#include "lws.h"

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
  /* Let seat capabilities/device creation arrive. */
  wl_display_roundtrip(st->display);

  st->surface = wl_compositor_create_surface(st->compositor);
  if (!st->surface) {
    nested_log(st, "wl_compositor_create_surface failed");
    goto fail;
  }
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
  if (st->verbose)
    nested_log(st, "nested window ready: %dx%d (parent compositor %s)",
               st->width, st->height, "connected");
  return true;

fail:
  nested_destroy(&(struct lws_backend){.ctx = st});
  return false;
}
