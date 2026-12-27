/* Protocol feature smoke client: exercises wl_subcompositor-independent extra
 * globals, single-pixel buffers, content-type, tearing-control, fractional
 * scale, xdg-activation and cursor-shape against a running Lws. */
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xdg-shell-client-protocol.h>
#include <single-pixel-buffer-v1-client-protocol.h>
#include <content-type-v1-client-protocol.h>
#include <tearing-control-v1-client-protocol.h>
#include <fractional-scale-v1-client-protocol.h>
#include <cursor-shape-v1-client-protocol.h>
#include <xdg-activation-v1-client-protocol.h>
#include <presentation-time-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h>
#include <idle-inhibit-unstable-v1-client-protocol.h>

/* cursor-shape-v1 references tablet-v2; Lws does not expose tablet-v2. */
const struct wl_interface zwp_tablet_tool_v2_interface = {
    "zwp_tablet_tool_v2", 2, 0, NULL, 0, NULL,
};

struct state {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_seat *seat;
  struct xdg_wm_base *wm_base;
  struct wp_single_pixel_buffer_manager_v1 *single;
  struct wp_content_type_manager_v1 *content;
  struct wp_tearing_control_manager_v1 *tearing;
  struct wp_fractional_scale_manager_v1 *fractional;
  struct wp_cursor_shape_manager_v1 *cursor;
  struct xdg_activation_v1 *activation;
  struct wp_presentation *presentation;
  struct zwp_keyboard_shortcuts_inhibit_manager_v1 *shortcuts;
  struct zwp_idle_inhibit_manager_v1 *idle_inhibit;
  struct wl_subcompositor *subcompositor;
  struct wl_shm *shm;
  struct wp_viewporter *viewporter;
  struct wl_surface *surface;
  struct wl_surface *child_surface;
  struct wl_subsurface *child_subsurface;
  struct wl_shm_pool *child_pool;
  struct wl_buffer *child_buffer;
  uint32_t *child_pixels;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  struct wp_cursor_shape_device_v1 *cursor_dev;
  struct wp_fractional_scale_v1 *fractional_obj;
  struct xdg_activation_token_v1 *token_obj;
  struct wp_presentation_feedback *feedback_obj;
  struct zwp_keyboard_shortcuts_inhibitor_v1 *shortcut_inhibitor;
  struct zwp_idle_inhibitor_v1 *idle_inhibitor;

  bool configured;
  bool shortcut_active;
  bool shortcut_seen_inactive;
  bool keyboard_enter;
  bool keyboard_leave;
  uint32_t key_end_presses;
  bool frame_done;
  bool fractional_seen;
  bool token_done;
  bool single_pixel;
  bool content_set;
  bool tearing_set;
  bool cursor_set;
  bool presentation_seen;
  bool clock_seen;
  bool subsurf_ok;
  uint32_t clock_id;
  char token[64];
  uint32_t preferred_scale;
};

static void pointer_enter(void *d, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)d;
  (void)p;
  (void)serial;
  (void)s;
  (void)x;
  (void)y;
}
static void pointer_leave(void *d, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *s) {
  (void)d;
  (void)p;
  (void)serial;
  (void)s;
}
static void pointer_motion(void *d, struct wl_pointer *p, uint32_t t,
                           wl_fixed_t x, wl_fixed_t y) {
  (void)d;
  (void)p;
  (void)t;
  (void)x;
  (void)y;
}
static void pointer_button(void *d, struct wl_pointer *p, uint32_t serial,
                           uint32_t t, uint32_t b, uint32_t st) {
  (void)d;
  (void)p;
  (void)serial;
  (void)t;
  (void)b;
  (void)st;
}
static void pointer_axis(void *d, struct wl_pointer *p, uint32_t t,
                         uint32_t axis, wl_fixed_t v) {
  (void)d;
  (void)p;
  (void)t;
  (void)axis;
  (void)v;
}
static void pointer_frame(void *d, struct wl_pointer *p) {
  (void)d;
  (void)p;
}
static void pointer_axis_source(void *d, struct wl_pointer *p, uint32_t s) {
  (void)d;
  (void)p;
  (void)s;
}
static void pointer_axis_stop(void *d, struct wl_pointer *p, uint32_t t,
                              uint32_t a) {
  (void)d;
  (void)p;
  (void)t;
  (void)a;
}
static void pointer_axis_discrete(void *d, struct wl_pointer *p, uint32_t a,
                                  int32_t v) {
  (void)d;
  (void)p;
  (void)a;
  (void)v;
}
static void pointer_axis_direction(void *d, struct wl_pointer *p, uint32_t a,
                                   uint32_t dir) {
  (void)d;
  (void)p;
  (void)a;
  (void)dir;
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
    .axis_relative_direction = pointer_axis_direction,
};

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t fmt,
                            int fd, uint32_t size) {
  (void)data;
  (void)k;
  (void)fmt;
  (void)size;
  if (fd >= 0)
    close(fd);
}
static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
  struct state *st = data;
  (void)k;
  (void)serial;
  (void)surface;
  (void)keys;
  st->keyboard_enter = true;
}
static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface) {
  struct state *st = data;
  (void)k;
  (void)serial;
  (void)surface;
  st->keyboard_leave = true;
}
static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial,
                         uint32_t time, uint32_t key, uint32_t state) {
  struct state *st = data;
  (void)k;
  (void)serial;
  (void)time;
  /* Linux evdev KEY_END is 107; wl_keyboard.key carries evdev codes. */
  if (key == 107 && state == WL_KEYBOARD_KEY_STATE_PRESSED)
    st->key_end_presses++;
}
static void keyboard_modifiers(void *data, struct wl_keyboard *k,
                               uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked,
                               uint32_t group) {
  (void)data;
  (void)k;
  (void)serial;
  (void)depressed;
  (void)latched;
  (void)locked;
  (void)group;
}
static void keyboard_repeat_info(void *data, struct wl_keyboard *k,
                                 int32_t rate, int32_t delay) {
  (void)data;
  (void)k;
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

static void shortcut_active(void *data,
                            struct zwp_keyboard_shortcuts_inhibitor_v1 *obj) {
  struct state *st = data;
  st->shortcut_active = true;
  (void)obj;
}
static void shortcut_inactive(void *data,
                              struct zwp_keyboard_shortcuts_inhibitor_v1 *obj) {
  struct state *st = data;
  st->shortcut_seen_inactive = true;
  (void)obj;
}
static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener
    shortcut_listener = {
        .active = shortcut_active,
        .inactive = shortcut_inactive,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  struct state *st = data;
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !st->pointer) {
    st->pointer = wl_seat_get_pointer(seat);
    if (st->pointer)
      wl_pointer_add_listener(st->pointer, &pointer_listener, st);
  }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !st->keyboard) {
    st->keyboard = wl_seat_get_keyboard(seat);
    if (st->keyboard)
      wl_keyboard_add_listener(st->keyboard, &keyboard_listener, st);
  }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data;
  (void)seat;
  (void)name;
}
static const struct wl_seat_listener seat_listener = {.capabilities = seat_caps,
                                                       .name = seat_name};

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void xdg_surface_configure(void *data, struct xdg_surface *xs,
                                  uint32_t serial) {
  struct state *st = data;
  xdg_surface_ack_configure(xs, serial);
  st->configured = true;
}
static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};
static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
                               int32_t h, struct wl_array *states) {
  (void)data;
  (void)t;
  (void)w;
  (void)h;
  (void)states;
}
static void toplevel_close(void *data, struct xdg_toplevel *t) {
  (void)data;
  (void)t;
}
static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w,
                            int32_t h) {
  (void)data;
  (void)t;
  (void)w;
  (void)h;
}
static void toplevel_caps(void *data, struct xdg_toplevel *t,
                          struct wl_array *caps) {
  (void)data;
  (void)t;
  (void)caps;
}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_bounds,
    .wm_capabilities = toplevel_caps,
};

static void frame_done(void *data, struct wl_callback *cb, uint32_t t) {
  struct state *st = data;
  (void)t;
  st->frame_done = true;
  wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void fractional_scale(void *data, struct wp_fractional_scale_v1 *obj,
                             uint32_t scale) {
  struct state *st = data;
  st->preferred_scale = scale;
  st->fractional_seen = true;
  (void)obj;
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {
    .preferred_scale = fractional_scale,
};

static void activation_done(void *data, struct xdg_activation_token_v1 *obj,
                            const char *token) {
  struct state *st = data;
  if (token) {
    snprintf(st->token, sizeof(st->token), "%s", token);
    st->token_done = true;
  }
  (void)obj;
}
static const struct xdg_activation_token_v1_listener activation_listener = {
    .done = activation_done,
};

static void presentation_clock_id(void *data, struct wp_presentation *p,
                                   uint32_t clk_id) {
  struct state *st = data;
  st->clock_id = clk_id;
  st->clock_seen = true;
  (void)p;
}
static const struct wp_presentation_listener presentation_listener = {
    .clock_id = presentation_clock_id,
};

static void feedback_sync_output(void *data,
                                 struct wp_presentation_feedback *fb,
                                 struct wl_output *output) {
  (void)data;
  (void)fb;
  (void)output;
}
static void feedback_presented(void *data,
                               struct wp_presentation_feedback *fb,
                               uint32_t tv_sec_hi, uint32_t tv_sec_lo,
                               uint32_t tv_nsec, uint32_t refresh,
                               uint32_t seq_hi, uint32_t seq_lo,
                               uint32_t flags) {
  struct state *st = data;
  (void)fb;
  (void)tv_sec_hi;
  (void)tv_sec_lo;
  (void)tv_nsec;
  (void)refresh;
  (void)seq_hi;
  (void)seq_lo;
  (void)flags;
  st->presentation_seen = true;
}
static void feedback_discarded(void *data,
                               struct wp_presentation_feedback *fb) {
  (void)data;
  (void)fb;
}
static const struct wp_presentation_feedback_listener feedback_listener = {
    .sync_output = feedback_sync_output,
    .presented = feedback_presented,
    .discarded = feedback_discarded,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface,
                            uint32_t version) {
  struct state *st = data;
  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    st->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
  } else if (strcmp(iface, wl_seat_interface.name) == 0) {
    st->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                version < 5 ? version : 5);
    wl_seat_add_listener(st->seat, &seat_listener, st);
  } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
    st->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                   version < 3 ? version : 3);
    xdg_wm_base_add_listener(st->wm_base, &wm_listener, st);
  } else if (strcmp(iface, wp_single_pixel_buffer_manager_v1_interface.name) ==
             0) {
    st->single = wl_registry_bind(
        registry, name, &wp_single_pixel_buffer_manager_v1_interface, 1);
  } else if (strcmp(iface, wp_content_type_manager_v1_interface.name) == 0) {
    st->content = wl_registry_bind(registry, name,
                                   &wp_content_type_manager_v1_interface, 1);
  } else if (strcmp(iface, wp_tearing_control_manager_v1_interface.name) ==
             0) {
    st->tearing = wl_registry_bind(registry, name,
                                   &wp_tearing_control_manager_v1_interface, 1);
  } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) ==
             0) {
    st->fractional = wl_registry_bind(
        registry, name, &wp_fractional_scale_manager_v1_interface, 1);
  } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
    st->cursor = wl_registry_bind(registry, name,
                                  &wp_cursor_shape_manager_v1_interface, 1);
  } else if (strcmp(iface, xdg_activation_v1_interface.name) == 0) {
    st->activation = wl_registry_bind(registry, name,
                                      &xdg_activation_v1_interface, 1);
  } else if (strcmp(iface,
                    zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) ==
             0) {
    st->shortcuts = wl_registry_bind(
        registry, name,
        &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
  } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
    st->idle_inhibit = wl_registry_bind(
        registry, name, &zwp_idle_inhibit_manager_v1_interface, 1);
  } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
    st->subcompositor = wl_registry_bind(registry, name,
                                         &wl_subcompositor_interface, 1);
  } else if (strcmp(iface, wl_shm_interface.name) == 0) {
    st->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
    st->viewporter = wl_registry_bind(registry, name,
                                      &wp_viewporter_interface, 1);
  } else if (strcmp(iface, wp_presentation_interface.name) == 0) {
    st->presentation = wl_registry_bind(registry, name,
                                        &wp_presentation_interface, 1);
    wp_presentation_add_listener(st->presentation, &presentation_listener,
                                 st);
  }
}
static void registry_remove(void *data, struct wl_registry *registry,
                            uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}
static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static double now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(void) {
  struct state st;
  memset(&st, 0, sizeof(st));
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "test-protocols: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.compositor || !st.wm_base || !st.single || !st.content ||
      !st.tearing || !st.fractional || !st.cursor || !st.activation ||
      !st.presentation || !st.subcompositor || !st.shm || !st.viewporter ||
      !st.shortcuts || !st.idle_inhibit) {
    fprintf(stderr,
            "test-protocols: missing globals (compositor=%d wm=%d single=%d "
            "content=%d tearing=%d fractional=%d cursor=%d activation=%d "
            "presentation=%d subcompositor=%d shm=%d viewporter=%d "
            "shortcuts=%d idle=%d)\n",
            st.compositor != NULL, st.wm_base != NULL, st.single != NULL,
            st.content != NULL, st.tearing != NULL, st.fractional != NULL,
            st.cursor != NULL, st.activation != NULL, st.presentation != NULL,
            st.subcompositor != NULL, st.shm != NULL, st.viewporter != NULL,
            st.shortcuts != NULL, st.idle_inhibit != NULL);
    return 1;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
  xdg_surface_add_listener(st.xdg_surface, &xdg_surface_listener, &st);
  st.toplevel = xdg_surface_get_toplevel(st.xdg_surface);
  xdg_toplevel_add_listener(st.toplevel, &toplevel_listener, &st);
  xdg_toplevel_set_title(st.toplevel, "protocol-test");
  xdg_toplevel_set_app_id(st.toplevel, "lws-protocol-test");
  wl_surface_commit(st.surface);
  wl_display_roundtrip(st.display);
  if (!st.configured) {
    fprintf(stderr, "test-protocols: no xdg_surface.configure\n");
    return 1;
  }

  /* viewport-independent protocols */
  st.fractional_obj =
      wp_fractional_scale_manager_v1_get_fractional_scale(st.fractional,
                                                          st.surface);
  wp_fractional_scale_v1_add_listener(st.fractional_obj,
                                      &fractional_listener, &st);
  struct wp_content_type_v1 *ct =
      wp_content_type_manager_v1_get_surface_content_type(st.content,
                                                          st.surface);
  wp_content_type_v1_set_content_type(ct, WP_CONTENT_TYPE_V1_TYPE_GAME);
  st.content_set = true;
  struct wp_tearing_control_v1 *tc =
      wp_tearing_control_manager_v1_get_tearing_control(st.tearing,
                                                        st.surface);
  wp_tearing_control_v1_set_presentation_hint(
      tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
  st.tearing_set = true;

  if (st.pointer && st.cursor) {
    st.cursor_dev =
        wp_cursor_shape_manager_v1_get_pointer(st.cursor, st.pointer);
    wp_cursor_shape_device_v1_set_shape(st.cursor_dev, 0,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    st.cursor_set = true;
  }

  st.feedback_obj = wp_presentation_feedback(st.presentation, st.surface);
  wp_presentation_feedback_add_listener(st.feedback_obj, &feedback_listener,
                                        &st);

  st.shortcut_inhibitor =
      zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
          st.shortcuts, st.surface, st.seat);
  zwp_keyboard_shortcuts_inhibitor_v1_add_listener(st.shortcut_inhibitor,
                                                   &shortcut_listener, &st);
  st.idle_inhibitor =
      zwp_idle_inhibit_manager_v1_create_inhibitor(st.idle_inhibit, st.surface);

  st.token_obj = xdg_activation_v1_get_activation_token(st.activation);
  xdg_activation_token_v1_add_listener(st.token_obj, &activation_listener, &st);
  xdg_activation_token_v1_set_serial(st.token_obj, 0, st.seat);
  xdg_activation_token_v1_set_surface(st.token_obj, st.surface);
  xdg_activation_token_v1_commit(st.token_obj);

  /* A shm child surface under wl_subcompositor, scaled by wp_viewporter to
   * 200x160 at (20,30). Lws must composite it above the parent image. */
  st.child_surface = wl_compositor_create_surface(st.compositor);
  st.child_subsurface = wl_subcompositor_get_subsurface(
      st.subcompositor, st.child_surface, st.surface);
  wl_subsurface_set_position(st.child_subsurface, 20, 30);
  wl_subsurface_set_desync(st.child_subsurface);
  struct wp_viewport *child_vp =
      wp_viewporter_get_viewport(st.viewporter, st.child_surface);
  wp_viewport_set_source(child_vp, wl_fixed_from_double(0.0),
                         wl_fixed_from_double(0.0),
                         wl_fixed_from_double(100.0),
                         wl_fixed_from_double(80.0));
  wp_viewport_set_destination(child_vp, 200, 160);
  int child_fd = memfd_create("lws-proto-child", MFD_CLOEXEC);
  if (child_fd < 0 || ftruncate(child_fd, 100 * 80 * 4) != 0) {
    fprintf(stderr, "test-protocols: cannot create shm file\n");
    return 1;
  }
  st.child_pixels = mmap(NULL, 100 * 80 * 4, PROT_READ | PROT_WRITE,
                         MAP_SHARED, child_fd, 0);
  if (st.child_pixels == MAP_FAILED) {
    fprintf(stderr, "test-protocols: mmap failed\n");
    return 1;
  }
  for (int i = 0; i < 100 * 80; i++)
    st.child_pixels[i] = 0xff00ff00u; /* opaque green (ARGB8888) */
  st.child_pool = wl_shm_create_pool(st.shm, child_fd, 100 * 80 * 4);
  st.child_buffer = wl_shm_pool_create_buffer(
      st.child_pool, 0, 100, 80, 100 * 4, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(st.child_pool);
  st.child_pool = NULL;
  close(child_fd);
  wl_surface_attach(st.child_surface, st.child_buffer, 0, 0);
  wl_surface_damage(st.child_surface, 0, 0, 100, 80);
  wl_surface_commit(st.child_surface);
  st.subsurf_ok = true;

  /* A single-pixel buffer: bright red, filling the output. */
  struct wl_buffer *buf =
      wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
          st.single, 0xffffffffu, 0, 0, 0xffffffffu);
  if (!buf) {
    fprintf(stderr, "test-protocols: create_u32_rgba_buffer failed\n");
    return 1;
  }
  st.single_pixel = true;
  wl_surface_attach(st.surface, buf, 0, 0);
  wl_surface_damage(st.surface, 0, 0, 100, 100);
  struct wl_callback *cb = wl_surface_frame(st.surface);
  wl_callback_add_listener(cb, &frame_listener, &st);
  wl_surface_commit(st.surface);
  wl_display_flush(st.display);

  double deadline = now_sec() + 3.0;
  while (now_sec() < deadline) {
    wl_display_dispatch_pending(st.display);
    if (st.frame_done && st.fractional_seen && st.token_done &&
        st.presentation_seen && st.clock_seen)
      break;
    struct pollfd pfd = {.fd = wl_display_get_fd(st.display),
                         .events = POLLIN};
    int pr = poll(&pfd, 1, 100);
    if (pr > 0)
      wl_display_dispatch(st.display);
    wl_display_flush(st.display);
  }
  if (!st.token_done) {
    fprintf(stderr, "test-protocols: no activation token\n");
    return 1;
  }
  xdg_activation_v1_activate(st.activation, st.token, st.surface);
  wl_display_roundtrip(st.display);
  if (!st.fractional_seen || st.preferred_scale != 120) {
    fprintf(stderr, "test-protocols: fractional scale missing/wrong (%u)\n",
            st.preferred_scale);
    return 1;
  }
  if (!st.frame_done) {
    fprintf(stderr, "test-protocols: no frame callback\n");
    return 1;
  }
  if (!st.presentation_seen || !st.clock_seen) {
    fprintf(stderr, "test-protocols: no presentation feedback (clock=%d "
                    "presented=%d)\n",
            st.clock_seen, st.presentation_seen);
    return 1;
  }
  printf("protocol-test: OK fractional=%u token=%s single_pixel=%d content=%d "
         "tearing=%d cursor=%d presentation=1 clock=%u subsurf=%d\n",
         st.preferred_scale, st.token, st.single_pixel, st.content_set,
         st.tearing_set, st.cursor_set, st.clock_id, st.subsurf_ok);
  wl_display_roundtrip(st.display);

  if (getenv("LWS_TEST_WAIT_KEY")) {
    /* The smoke script sends Ctrl+End while the inhibitor is active, then
     * releases the inhibitor and sends Ctrl+End again. The first shortcut
     * must reach this client; the second must be handled by Lws (overview),
     * which sends wl_keyboard.leave. */
    deadline = now_sec() + 2.0;
    while (now_sec() < deadline && !st.shortcut_active) {
      wl_display_dispatch_pending(st.display);
      struct pollfd pfd = {.fd = wl_display_get_fd(st.display),
                           .events = POLLIN};
      if (poll(&pfd, 1, 100) > 0)
        wl_display_dispatch(st.display);
      wl_display_flush(st.display);
    }
    if (!st.shortcut_active) {
      fprintf(stderr, "test-protocols: shortcut inhibitor never became active\n");
      return 1;
    }
    printf("protocol-test: READY inhibit=1 idle=1\n");
    fflush(stdout);
    deadline = now_sec() + 4.0;
    while (now_sec() < deadline && st.key_end_presses == 0) {
      wl_display_dispatch_pending(st.display);
      struct pollfd pfd = {.fd = wl_display_get_fd(st.display),
                           .events = POLLIN};
      if (poll(&pfd, 1, 100) > 0)
        wl_display_dispatch(st.display);
      wl_display_flush(st.display);
    }
    if (st.key_end_presses == 0) {
      fprintf(stderr, "test-protocols: inhibited Ctrl+End did not reach client\n");
      return 1;
    }
    uint32_t first_presses = st.key_end_presses;
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(st.shortcut_inhibitor);
    st.shortcut_inhibitor = NULL;
    wl_display_roundtrip(st.display);
    printf("protocol-test: RELEASED key1=%u\n", first_presses);
    fflush(stdout);
    deadline = now_sec() + 4.0;
    while (now_sec() < deadline && !st.keyboard_leave) {
      wl_display_dispatch_pending(st.display);
      struct pollfd pfd = {.fd = wl_display_get_fd(st.display),
                           .events = POLLIN};
      if (poll(&pfd, 1, 100) > 0)
        wl_display_dispatch(st.display);
      wl_display_flush(st.display);
    }
    if (!st.keyboard_leave || st.key_end_presses != first_presses) {
      fprintf(stderr,
              "test-protocols: baseline Ctrl+End was not intercepted "
              "(leave=%d presses=%u first=%u)\n",
              st.keyboard_leave, st.key_end_presses, first_presses);
      return 1;
    }
    printf("protocol-test: INHIBIT_OK key1=%u key2=0 leave=1 idle=1\n",
           first_presses);
    fflush(stdout);
    return 0;
  }

  /* Keep the mapped single-pixel surface alive so screenshots/tests can
   * inspect it before the client exits. */
  struct timespec linger = {.tv_sec = 2, .tv_nsec = 0};
  nanosleep(&linger, NULL);
  return 0;
}
