/* Lws: a standalone, standard Wayland compositor (DRM/KMS, nested Wayland,
 * headless) with the recent-tasks UI.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_H
#define LWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <xdg-decoration-unstable-v1-server-protocol.h>
#include <xdg-shell-server-protocol.h>
#include <xdg-toplevel-icon-v1-server-protocol.h>

#define LWS_VERSION "0.13.0"
#define LWS_MAX_INPUTS 24
#define LWS_COLS 4

struct lws;
struct lws_backend;
struct lws_toplevel;
struct lws_surface;
struct lws_icon;
struct lws_subsurface;
struct lws_viewport;
struct lws_dmabuf_buffer;
struct lws_sync_surface;
struct lws_sync_commit;
struct lws_presentation_feedback;
struct lws_extra_protocols;

enum lws_backend_kind {
  LWS_BACKEND_DRM = 0,        /* default: standard DRM/KMS output (libdrm) */
  LWS_BACKEND_WAYLAND,        /* nested Wayland client window */
  LWS_BACKEND_HEADLESS,       /* --no-output: compose in memory */
};

/* A run configuration. Strings point into argv or are constant. */
struct lws_config {
  enum lws_backend_kind backend; /* selected output backend */
  bool no_output;             /* true when backend == LWS_BACKEND_HEADLESS */
  const char *drm_device;     /* default /dev/dri/card0 */
  const char *drm_connector;  /* optional connector name substring */
  const char *drm_mode;       /* optional WxH or WxH@R */
  const char *parent_display; /* nested Wayland parent socket name (default $WAYLAND_DISPLAY) */
  int width, height;          /* 0: default (headless 1080x570, Android panel) */
  const char *socket_name;    /* default wayland-0 */
  const char *runtime_dir;    /* default $XDG_RUNTIME_DIR, /data/local/lws, or /tmp/lws-UID */
  const char *socket_path;    /* resolved by main; optional for lws_create */
  const char *control_path;   /* resolved by main; optional for lws_create */
  const char *screenshot;     /* PNG written on exit and SIGUSR1 */
  const char *record_dir;     /* PNG sequence directory (optional) */
  int record_fps;             /* default 30 */
  const char *control;        /* line-oriented automation socket (optional) */
  const char *evdev[LWS_MAX_INPUTS];
  int evdev_count;
  bool grab;                  /* EVIOCGRAB touchscreen and safe keyboards/mice */
  bool grab_set;              /* --grab or --no-grab was given */
  int exit_after;             /* seconds; 0 = never */
  bool verbose;
  bool no_cursor;             /* do not draw the software pointer */
};

/* The scanout canvas. Pixels are RGBA in memory order (little-endian uint32
 * 0xAABBGGRR), premultiplied; backends convert to their native format. */
struct lws_output {
  int width, height, stride;
  uint32_t *pixels;
};

struct lws_platform {
  struct lws_backend *backend; /* DRM/KMS or nested Wayland, NULL = headless */
  int listen_fd;               /* bound Wayland listening socket */
  int control_fd;              /* bound automation socket, or -1 */
  int input_fds[LWS_MAX_INPUTS];
  int input_count;
};

struct lws_icon_entry {
  int width, height, scale;
  uint32_t *pixels;           /* premultiplied RGBA in memory order */
  struct wl_list link;
};

/* One xdg_toplevel_icon_v1 object. It is refcounted because a toplevel can
 * keep the icon after the client destroys the protocol object, and because
 * set_icon is double-buffered until the next wl_surface.commit. */
struct lws_icon {
  struct lws *lws;
  struct wl_resource *resource;
  struct wl_list entries;
  char *name;
  bool immutable;
  bool resource_gone;
  int refs;
  struct wl_list link;        /* lws->icons */
};

struct lws_frame_callback {
  struct wl_resource *resource;
  struct wl_list link;
};

/* One wl_subsurface relationship: `surface` is a child of `parent`. */
struct lws_subsurface {
  struct lws *lws;
  struct lws_surface *surface;
  struct lws_surface *parent;
  struct wl_resource *resource;
  int x, y;              /* committed position relative to parent */
  int pending_x, pending_y;
  bool pending_position;
  bool sync;             /* wl_subsurface.set_sync (cached commits) */
  bool placed;           /* in parent->children list */
  struct wl_list link;   /* parent->children, bottom to top */
};

/* wp_viewport state for one surface (double-buffered on commit). */
struct lws_viewport {
  struct lws_surface *surface;
  struct wl_resource *resource;
  bool has_source;
  double source_x, source_y, source_w, source_h;
  bool has_destination;
  int destination_w, destination_h;
  bool pending_source, pending_destination;
  bool pending_has_source, pending_has_destination;
  double pending_source_x, pending_source_y, pending_source_w, pending_source_h;
  int pending_destination_w, pending_destination_h;
};

/* A wl_surface. A toplevel owns at most one; popups are not implemented. */
struct lws_surface {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_toplevel *toplevel;
  struct wl_list link;        /* lws->surfaces */
  struct wl_list callbacks;   /* pending wl_callback objects */

  /* Double-buffered attach state. */
  struct wl_resource *pending_buffer;
  bool pending_attach;
  uint32_t pending_transform;
  bool pending_transform_set;
  int pending_scale;
  bool pending_scale_set;

  /* The last committed picture, copied out of the client's shm buffer. */
  uint32_t *image;
  int image_w, image_h;
  uint64_t image_serial;
  /* True once a non-NULL buffer has been committed (shm, dmabuf or
   * single-pixel), independent of whether a CPU image exists. xdg mapping
   * and unmap-on-attach(NULL) use this instead of `image`. */
  bool has_content;

  int buffer_scale;
  uint32_t buffer_transform;
  bool destroyed;

  /* Subsurface tree: a surface is either a toplevel/role surface or the child
   * of one. `children` holds lws_subsurface.link entries in stacking order
   * (bottom first, above the parent image). */
  struct lws_surface *parent;
  struct lws_subsurface *subsurface;
  struct wl_list children;

  /* wp_viewporter state. */
  struct lws_viewport *viewport;

  /* Committed dmabuf buffer, if the surface currently displays GPU memory.
   * Owned by the dmabuf module; backend show/hide callbacks consume it. */
  struct lws_dmabuf_buffer *dmabuf;

  /* wp_linux_drm_syncobj_v1 addon and committed sync points (owned by
   * src/syncobj.c). */
  struct lws_sync_surface *sync;
  struct lws_sync_commit *sync_commit;
  bool dmabuf_reject_logged; /* rate-limit unsupported software-import log */

  /* wp_presentation feedback objects waiting for the next presentation. */
  struct wl_list presentation_feedbacks;

  /* wp_content_type_v1 / wp_tearing_control_v1 hints. */
  uint32_t content_type;
  bool tearing_hint;

  /* zwp_keyboard_shortcuts_inhibit_manager_v1: while set, Lws does not
   * intercept its own Ctrl+End shortcut for this (active) surface. */
  bool shortcuts_inhibited;
};

/* A mapped xdg_toplevel. Lws keeps exactly one active (visible) window and
 * every other mapped toplevel is minimized. The list is MRU order: the active
 * window is at the head. */
struct lws_toplevel {
  struct lws *lws;
  struct lws_surface *surface;
  struct wl_resource *xdg_surface;
  struct wl_resource *xdg_toplevel;
  struct wl_resource *decoration;
  struct wl_list link;        /* lws->toplevels, MRU order */

  char *title;
  char *app_id;
  char *pending_title;
  char *pending_app_id;
  bool pending_title_set;
  bool pending_app_id_set;

  struct lws_icon *icon;          /* committed */
  struct lws_icon *pending_icon;  /* set_icon, applied on commit */
  bool pending_icon_set;

  bool configured;            /* initial xdg_surface.configure was acked */
  bool initial_configure_sent;
  bool mapped;
  bool closing;
  bool dead;                  /* resources may outlive task removal */
  struct wl_event_source *close_timer;
  uint32_t configure_serial;
};

/* Computed recent-tasks layout for the current output size. */
struct lws_layout {
  int width, height;
  double scale;
  int header_h;
  int cols;
  int rows_visible;
  double row_h;
  double grid_h;
  double close_box;           /* close hit target edge in pixels */
};

struct lws {
  struct wl_display *display;
  struct wl_event_loop *loop;
  struct wl_event_source *idle_repaint;
  struct wl_event_source *clock_timer;
  struct wl_event_source *record_timer;
  struct wl_event_source *exit_timer;
  struct wl_event_source *signal_sources[4];

  struct lws_config config;
  struct lws_output output;
  struct lws_backend *backend;
  bool repaint_pending;
  bool running;
  bool quitting;
  int exit_code;
  uint64_t frames;

  struct wl_list toplevels;   /* MRU, head is most recent */
  struct wl_list surfaces;
  struct wl_list icons;
  struct lws_toplevel *active;   /* visible fullscreen window, or NULL */
  bool overview;                 /* recent-tasks UI shown */
  struct lws_toplevel *selected; /* selection while overview is shown */
  double scroll;                 /* grid scroll in pixels */

  /* Software pointer. */
  double pointer_x, pointer_y;
  bool pointer_visible;
  bool hw_cursor; /* DRM backend is showing the hardware cursor plane */
  bool zorder_fallback_logged; /* nested GPU -> software z-order fallback */

  /* Globals and resource lists. */
  struct wl_global *wl_compositor;
  struct wl_global *wl_output;
  struct wl_global *wl_seat;
  struct wl_global *xdg_wm_base;
  struct wl_global *xdg_icon_manager;
  struct wl_global *xdg_decoration_manager;

  struct wl_list output_resources;
  struct wl_list keyboard_resources;
  struct wl_list pointer_resources;
  struct wl_list touch_resources;
  struct wl_list control_clients;

  /* Seat state. */
  bool ctrl_down, shift_down, alt_down, super_down, capslock;
  uint32_t keys_down[32];       /* evdev codes, for keyboard enter */
  struct wl_resource *keyboard_focus; /* focused wl_surface */
  struct wl_resource *pointer_focus;
  struct wl_resource *touch_focus;
  int32_t touch_ids[16];
  int touch_count;
  bool pointer_button_down;

  /* Automation control listener. */
  struct wl_event_source *control_listener;
  int control_listen_fd;

  /* Recording/screenshot state. */
  uint32_t record_index;
  int record_fps;
  char *record_dir;
  char *screenshot_path;
  char *runtime_dir;
  char *socket_path;
  char *control_path;

  /* Private module state. */
  void *input_state;
  void *control_state;
  struct lws_extra_protocols *extra;
  void *data_state;
  void *pointer_ext_state;
  void *screencopy_state;
  void *syncobj_state;

  /* Cached time for the recent-tasks header. */
  char clock_text[16];
  char date_text[16];
  time_t clock_second;
};

/* --- compositor.c --- */
struct lws *lws_create(const struct lws_config *config,
                       const struct lws_platform *platform);
int lws_run(struct lws *lws);
void lws_destroy(struct lws *lws);
void lws_schedule_repaint(struct lws *lws);
void lws_repaint_now(struct lws *lws);
/* Called by the nested GPU backend when the parent presented a frame; forwards
 * pending frame callbacks and presentation feedback for the visible surface. */
void lws_gpu_frame_done(struct lws *lws, struct lws_surface *surface);
void lws_request_exit(struct lws *lws, int code);
const char *lws_socket_path(const struct lws *lws);
struct lws_toplevel *lws_task_at(struct lws *lws, int index);
int lws_task_count(struct lws *lws);
int lws_task_index(struct lws *lws, struct lws_toplevel *t);
void lws_activate_toplevel(struct lws *lws, struct lws_toplevel *t);
void lws_close_toplevel(struct lws *lws, struct lws_toplevel *t, bool send_close);
bool lws_capture_screenshot(struct lws *lws, const char *path);
void lws_log(const struct lws *lws, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* --- output.c --- */
bool lws_output_init(struct lws *lws);
bool lws_output_present(struct lws *lws);
void lws_output_destroy(struct lws *lws);

/* --- surface.c --- */
struct lws_surface *lws_surface_create(struct lws *lws, struct wl_resource *res);
void lws_surface_destroy(struct lws_surface *surface);
void lws_surface_send_frame_callbacks(struct lws_surface *surface);
void lws_surface_commit(struct lws_surface *surface);
bool lws_surface_copy_buffer(struct lws_surface *surface,
                             struct wl_resource *buffer);
/* DRM direct-scanout fallback: software-import the surface's current dmabuf
 * (waiting/signalling explicit-sync points) and release it. */
bool lws_surface_fallback_software(struct lws_surface *surface);
/* Materialize the current dmabuf into surface->image without releasing it
 * (used by capture for DRM direct scanout). */
bool lws_surface_capture_direct(struct lws_surface *surface);
void lws_surface_clear_image(struct lws_surface *surface);
bool lws_surface_visible(const struct lws_surface *surface);
void lws_surface_set_buffer(struct lws_surface *surface, struct wl_resource *b);

/* --- xdg.c --- */
void lws_xdg_init(struct lws *lws);
void lws_xdg_toplevel_mapped(struct lws_toplevel *t);
void lws_xdg_toplevel_unmapped(struct lws_toplevel *t);
void lws_xdg_toplevel_send_configure(struct lws_toplevel *t,
                                     bool activated, bool fullscreen);
struct lws_icon *lws_icon_ref(struct lws_icon *icon);
void lws_icon_unref(struct lws_icon *icon);

/* --- seat.c --- */
void lws_seat_init(struct lws *lws);
void lws_seat_destroy(struct lws *lws);
void lws_focus_refresh(struct lws *lws);
void lws_seat_surface_gone(struct lws *lws, struct lws_surface *surface);
void lws_input_key(struct lws *lws, uint32_t code, bool pressed);
void lws_input_pointer_motion(struct lws *lws, double dx, double dy);
void lws_input_pointer_motion_abs(struct lws *lws, double x, double y);
void lws_input_pointer_button(struct lws *lws, uint32_t button, bool pressed);
void lws_input_pointer_axis(struct lws *lws, double delta);
void lws_input_touch_down(struct lws *lws, int32_t id, double x, double y);
void lws_input_touch_motion(struct lws *lws, int32_t id, double x, double y);
void lws_input_touch_up(struct lws *lws, int32_t id);

/* --- overview.c --- */
void lws_overview_enter(struct lws *lws);
void lws_overview_leave(struct lws *lws, bool activate_selected);
void lws_overview_task_removed(struct lws *lws, struct lws_toplevel *t);
void lws_overview_pointer_motion(struct lws *lws, double x, double y);
void lws_overview_pointer_button(struct lws *lws, uint32_t button, bool pressed);
void lws_overview_pointer_axis(struct lws *lws, double delta);
void lws_overview_touch_down(struct lws *lws, int32_t id, double x, double y);
void lws_overview_touch_motion(struct lws *lws, int32_t id, double x, double y);
void lws_overview_touch_up(struct lws *lws, int32_t id);
void lws_overview_render(struct lws *lws);
void lws_overview_layout(struct lws *lws, struct lws_layout *layout);
void lws_overview_key(struct lws *lws, uint32_t code, bool pressed);

/* --- render.c --- */
void lws_render_desktop(struct lws *lws);
void lws_render_cursor(struct lws *lws);
/* Render the arrow cursor into a transparent ARGB bitmap for a hardware
 * cursor plane; returns the hotspot (tip) coordinates. */
void lws_cursor_bitmap(uint32_t *pixels, int width, int height, int *hot_x,
                       int *hot_y);
void lws_render_frame(struct lws *lws);
bool lws_render_capture(struct lws *lws, const char *path);
void lws_ui_second(struct lws *lws);
void lws_ui_task_changed(struct lws *lws, struct lws_toplevel *t);

/* --- input.c --- */
bool lws_input_init(struct lws *lws, const int *fds, int count);
void lws_input_destroy(struct lws *lws);
bool lws_control_init(struct lws *lws, int listen_fd);
void lws_control_destroy(struct lws *lws);

/* --- util.c / socket helpers --- */
void lws_log_set_verbose(bool verbose);
int lws_bind_unix(const char *path);
int lws_make_runtime_dir(const char *preferred, char **path_out);
int lws_bind_wayland(const char *runtime_dir, const char *name, char **path_out);
int lws_bind_control(const char *path);
char *lws_strdup(const char *s);
char *lws_strdup_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t lws_now_ms(void);
bool lws_mkdir_p(const char *path, int mode);
void lws_unlink_quiet(const char *path);

/* --- subcompositor.c --- */
void lws_subcompositor_init(struct lws *lws);
void lws_subsurface_surface_destroyed(struct lws_surface *surface);
void lws_subsurface_commit(struct lws_surface *surface);
void lws_subsurface_child_commit(struct lws_surface *surface);

/* --- viewporter.c --- */
void lws_viewporter_init(struct lws *lws);
void lws_viewport_surface_destroyed(struct lws_surface *surface);
void lws_viewport_commit(struct lws_surface *surface);
void lws_viewport_size(const struct lws_surface *surface, int buffer_w,
                       int buffer_h, int *width, int *height);
void lws_viewport_source(const struct lws_surface *surface, int buffer_w,
                         int buffer_h, double *x, double *y, double *w,
                         double *h);

/* --- render.c surface tree --- */
struct lws_canvas;
void lws_render_surface_tree(struct lws *lws, struct lws_surface *surface,
                             struct lws_canvas *canvas, double x, double y,
                             double width, double height, int depth);

/* --- data_device.c: wl_data_device_manager + primary selection --- */
void lws_data_device_init(struct lws *lws);
void lws_data_device_destroy(struct lws *lws);
void lws_data_device_focus_changed(struct lws *lws);
void lws_data_device_pointer_motion(struct lws *lws);
bool lws_data_device_pointer_button(struct lws *lws, uint32_t button,
                                    bool pressed);

/* --- pointer_ext.c: pointer constraints, relative pointer, shortcuts/idle inhibit --- */
void lws_pointer_ext_init(struct lws *lws);
void lws_pointer_ext_destroy(struct lws *lws);
bool lws_pointer_ext_locked(struct lws *lws);
void lws_pointer_ext_motion(struct lws *lws, double dx, double dy);
void lws_pointer_ext_surface_gone(struct lws *lws, struct lws_surface *surface);
void lws_pointer_ext_focus_changed(struct lws *lws);

/* --- screencopy.c: wlr-screencopy-unstable-v1 --- */
void lws_screencopy_init(struct lws *lws);
void lws_screencopy_destroy(struct lws *lws);

/* --- main.c / probe.c helpers --- */
int lws_main(int argc, char **argv);
int lws_probe_inputs(const struct lws_config *config, int *fds, int max);

#endif
