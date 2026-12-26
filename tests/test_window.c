/* Lws Wayland test client.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A small host-side xdg_toplevel client used by tests/run-tests.sh. It maps
 * one solid-colour toplevel (optionally with an xdg_toplevel_icon_v1 icon),
 * prints "ready" once the compositor has acknowledged the mapping commit, and
 * prints "closed" and exits 0 when the compositor sends xdg_toplevel.close.
 *
 * Protocol flow:
 *   create wl_surface / xdg_surface / xdg_toplevel, set title and app_id,
 *   optionally create an icon and add a 128x128 shm buffer, commit the
 *   surface with no buffer attached, wait for xdg_surface.configure, ack it,
 *   optionally call set_icon, attach the window buffer and commit again.
 *
 * Only libwayland-client and the generated xdg-shell / xdg-toplevel-icon
 * client protocol code are used; everything else is POSIX.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/types.h>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

#define DEFAULT_WIDTH 1080
#define DEFAULT_HEIGHT 570
#define ICON_SIZE 128
#define ICON_BACKGROUND 0x00C853u /* green; pattern stripe is --icon-color */
#define ICON_SOLID_COLOR 0xFF00FFu /* magenta; default --icon-color for solid */
#define ICON_PATTERN_COLOR 0xFFFFFFu /* white; default --icon-color for pattern */
#define WINDOW_DEFAULT_COLOR 0x336699u

enum icon_mode {
  ICON_NONE = 0,
  ICON_SOLID,
  ICON_PATTERN,
};

struct shm_buffer {
  struct wl_buffer *buffer;
  void *data;
  size_t size;
  int fd;
  int width;
  int height;
};

struct app {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct xdg_wm_base *wm_base;
  struct xdg_toplevel_icon_manager_v1 *icon_manager;

  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct xdg_toplevel_icon_v1 *icon;

  struct shm_buffer window_buffer;
  struct shm_buffer icon_buffer;
  bool window_buffer_valid;
  bool icon_buffer_valid;

  uint32_t compositor_version;
  int preferred_icon_size;
  bool icon_done;

  bool mapped;
  bool failed;
  bool running;
  bool icon_set;

  bool stay;
  bool exit_on_close;
  bool icon_color_set;
  bool have_deadline;

  int requested_width;  /* 0: use the configured size */
  int requested_height; /* 0: use the configured size */
  int pending_width;    /* last xdg_toplevel.configure size, 0 if unknown */
  int pending_height;
  int configured_width;
  int configured_height;
  int buffer_width;
  int buffer_height;

  int close_after_ms;
  int64_t deadline_ms;

  uint32_t color;
  uint32_t icon_color;
  enum icon_mode icon_mode;

  const char *title;
  const char *app_id;
  const char *ready_file;
};

static void usage(FILE *to) {
  fprintf(
      to,
      "Usage: test-window [options]\n"
      "\n"
      "Map one xdg_toplevel on an Lws compositor (used by tests/run-tests.sh).\n"
      "\n"
      "Options:\n"
      "  --title TITLE         Window title (default: Lws Test)\n"
      "  --app-id ID           xdg_toplevel app_id (default: lws.test)\n"
      "  --color RRGGBB        Window background colour (default: 336699)\n"
      "  --icon none|solid|pattern\n"
      "                        Toplevel icon via xdg_toplevel_icon_v1 (default:\n"
      "                        none). pattern = green with a diagonal stripe.\n"
      "  --icon-color RRGGBB   Icon colour (default: ff00ff for solid, ffffff\n"
      "                        for pattern)\n"
      "  --width N --height N  Buffer size; default uses the configured size\n"
      "                        (1080x570 if the compositor does not say)\n"
      "  --stay                Ignore xdg_toplevel.close and keep running\n"
      "  --exit-on-close       Exit 0 on xdg_toplevel.close (default)\n"
      "  --no-exit-on-close    Same as --stay\n"
      "  --close-after MS      Exit 0 after MS milliseconds once ready\n"
      "  --ready-file PATH     Write \"ready\\n\" to PATH after mapping\n"
      "  -h, --help            Show this help\n"
      "\n"
      "Output: \"ready\" on stdout once mapped, then \"closed\" when the\n"
      "compositor closes the window.\n");
}

/* --- small helpers -------------------------------------------------------- */

static int64_t monotonic_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (int64_t)now.tv_sec * 1000 + (int64_t)(now.tv_nsec / 1000000);
}

static bool parse_rgb(const char *text, uint32_t *out) {
  if (!text)
    return false;
  if (*text == '#')
    text++;
  if (strlen(text) != 6)
    return false;
  uint32_t value = 0;
  for (size_t i = 0; i < 6; i++) {
    const char c = text[i];
    uint32_t digit;
    if (c >= '0' && c <= '9')
      digit = (uint32_t)(c - '0');
    else if (c >= 'a' && c <= 'f')
      digit = (uint32_t)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      digit = (uint32_t)(c - 'A' + 10);
    else
      return false;
    value = (value << 4) | digit;
  }
  *out = value;
  return true;
}

static bool parse_int_arg(const char *text, long min, long max, int *out) {
  if (!text || !*text)
    return false;
  errno = 0;
  char *end = NULL;
  const long value = strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || value < min || value > max)
    return false;
  *out = (int)value;
  return true;
}

/* --- shm buffers ---------------------------------------------------------- */

static bool shm_buffer_create(struct app *app, struct shm_buffer *buf,
                              int width, int height) {
  memset(buf, 0, sizeof(*buf));
  buf->fd = -1;
  if (width <= 0 || height <= 0) {
    fprintf(stderr, "test-window: invalid buffer size %dx%d\n", width, height);
    return false;
  }
  const size_t stride = (size_t)width * 4u;
  if ((size_t)height > SIZE_MAX / stride) {
    fprintf(stderr, "test-window: buffer size %dx%d overflows\n", width,
            height);
    return false;
  }
  const size_t size = stride * (size_t)height;
  if (size > (size_t)INT32_MAX) {
    fprintf(stderr, "test-window: buffer of %zu bytes is too large\n", size);
    return false;
  }
  const int fd = memfd_create("lws-test-shm", MFD_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "test-window: memfd_create failed: %s\n", strerror(errno));
    return false;
  }
  if (ftruncate(fd, (off_t)size) != 0) {
    fprintf(stderr, "test-window: ftruncate(%zu) failed: %s\n", size,
            strerror(errno));
    close(fd);
    return false;
  }
  void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    fprintf(stderr, "test-window: mmap(%zu) failed: %s\n", size,
            strerror(errno));
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  if (!pool) {
    fprintf(stderr, "test-window: wl_shm_create_pool failed\n");
    munmap(data, size);
    close(fd);
    return false;
  }
  struct wl_buffer *wl_buffer = wl_shm_pool_create_buffer(
      pool, 0, width, height, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  if (!wl_buffer) {
    fprintf(stderr, "test-window: wl_shm_pool_create_buffer failed\n");
    munmap(data, size);
    close(fd);
    return false;
  }
  /* Keep the mapping and fd alive until the client exits: libwayland sends
   * the fd when the pool request is flushed, and the compositor reads the
   * pixels when it handles the commit. */
  buf->buffer = wl_buffer;
  buf->data = data;
  buf->size = size;
  buf->fd = fd;
  buf->width = width;
  buf->height = height;
  return true;
}

static void shm_buffer_destroy(struct shm_buffer *buf) {
  if (buf->buffer) {
    wl_buffer_destroy(buf->buffer);
    buf->buffer = NULL;
  }
  if (buf->data) {
    munmap(buf->data, buf->size);
    buf->data = NULL;
  }
  if (buf->fd >= 0) {
    close(buf->fd);
    buf->fd = -1;
  }
}

static void fill_window(struct shm_buffer *buf, uint32_t rgb) {
  uint32_t *pixels = buf->data;
  const size_t count = (size_t)buf->width * (size_t)buf->height;
  const uint32_t pixel = 0xFF000000u | (rgb & 0x00FFFFFFu);
  for (size_t i = 0; i < count; i++)
    pixels[i] = pixel;
}

/* Solid: every pixel is --icon-color. Pattern: green background with a
 * diagonal stripe through the centre in --icon-color, so the circle centre is
 * the stripe colour and points 28 px from the centre are green. */
static void fill_icon(struct shm_buffer *buf, enum icon_mode mode,
                      uint32_t rgb) {
  const int size = buf->width;
  uint32_t *pixels = buf->data;
  const uint32_t stripe = 0xFF000000u | (rgb & 0x00FFFFFFu);
  const uint32_t background = 0xFF000000u | ICON_BACKGROUND;
  const int half_stripe = size / 6;
  for (int y = 0; y < size; y++) {
    for (int x = 0; x < size; x++) {
      bool on_stripe = false;
      if (mode == ICON_PATTERN) {
        int delta = x - y;
        if (delta < 0)
          delta = -delta;
        on_stripe = delta <= half_stripe;
      }
      pixels[(size_t)y * (size_t)size + (size_t)x] =
          (mode == ICON_SOLID || on_stripe) ? stripe : background;
    }
  }
}

/* --- Wayland listeners ---------------------------------------------------- */

static void wm_base_handle_ping(void *data, struct xdg_wm_base *wm_base,
                                uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_handle_ping,
};

static void icon_manager_handle_icon_size(
    void *data, struct xdg_toplevel_icon_manager_v1 *manager, int32_t size) {
  struct app *app = data;
  (void)manager;
  if (size > 0)
    app->preferred_icon_size = size;
  fprintf(stderr, "test-window: compositor prefers icon size %d\n", size);
}

static void icon_manager_handle_done(
    void *data, struct xdg_toplevel_icon_manager_v1 *manager) {
  struct app *app = data;
  (void)manager;
  app->icon_done = true;
}

static const struct xdg_toplevel_icon_manager_v1_listener icon_manager_listener =
    {
        .icon_size = icon_manager_handle_icon_size,
        .done = icon_manager_handle_done,
};

static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface,
                                   uint32_t version) {
  struct app *app = data;
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    const uint32_t bind_version = version < 4u ? version : 4u;
    app->compositor = wl_registry_bind(registry, name,
                                       &wl_compositor_interface, bind_version);
    app->compositor_version = bind_version;
  } else if (strcmp(interface, wl_shm_interface.name) == 0) {
    app->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
    const uint32_t bind_version = version < 3u ? version : 3u;
    app->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                    bind_version);
    if (app->wm_base)
      xdg_wm_base_add_listener(app->wm_base, &wm_base_listener, app);
  } else if (strcmp(interface,
                    xdg_toplevel_icon_manager_v1_interface.name) == 0) {
    app->icon_manager = wl_registry_bind(
        registry, name, &xdg_toplevel_icon_manager_v1_interface, 1);
    if (app->icon_manager)
      xdg_toplevel_icon_manager_v1_add_listener(app->icon_manager,
                                                &icon_manager_listener, app);
  }
}

static void registry_handle_global_remove(void *data,
                                          struct wl_registry *registry,
                                          uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

static void toplevel_handle_configure(void *data,
                                      struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height,
                                      struct wl_array *states) {
  struct app *app = data;
  (void)toplevel;
  (void)states;
  if (width > 0)
    app->pending_width = width;
  if (height > 0)
    app->pending_height = height;
}

static void toplevel_handle_close(void *data, struct xdg_toplevel *toplevel) {
  struct app *app = data;
  (void)toplevel;
  if (app->stay || !app->exit_on_close) {
    /* The compositor's 500 ms fallback removes the task even though this
     * client ignores the close request. */
    fprintf(stderr, "test-window: close ignored (--stay)\n");
    return;
  }
  printf("closed\n");
  fflush(stdout);
  app->running = false;
}

static void toplevel_handle_configure_bounds(void *data,
                                             struct xdg_toplevel *toplevel,
                                             int32_t width, int32_t height) {
  (void)data;
  (void)toplevel;
  (void)width;
  (void)height;
}

static void toplevel_handle_wm_capabilities(void *data,
                                            struct xdg_toplevel *toplevel,
                                            struct wl_array *capabilities) {
  (void)data;
  (void)toplevel;
  (void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_handle_configure,
    .close = toplevel_handle_close,
    .configure_bounds = toplevel_handle_configure_bounds,
    .wm_capabilities = toplevel_handle_wm_capabilities,
};

static void target_size(const struct app *app, int *width, int *height) {
  int w = app->requested_width > 0 ? app->requested_width
                                   : app->configured_width;
  int h = app->requested_height > 0 ? app->requested_height
                                    : app->configured_height;
  if (w <= 0)
    w = DEFAULT_WIDTH;
  if (h <= 0)
    h = DEFAULT_HEIGHT;
  *width = w;
  *height = h;
}

static bool ensure_window_buffer(struct app *app, int width, int height) {
  if (app->window_buffer_valid && app->buffer_width == width &&
      app->buffer_height == height)
    return true;
  if (app->window_buffer_valid) {
    shm_buffer_destroy(&app->window_buffer);
    app->window_buffer_valid = false;
  }
  if (!shm_buffer_create(app, &app->window_buffer, width, height))
    return false;
  fill_window(&app->window_buffer, app->color);
  app->buffer_width = width;
  app->buffer_height = height;
  app->window_buffer_valid = true;
  return true;
}

static void damage_surface(struct app *app, int width, int height) {
  if (app->compositor_version >= 4u)
    wl_surface_damage_buffer(app->surface, 0, 0, width, height);
  else
    wl_surface_damage(app->surface, 0, 0, width, height);
}

static void xdg_surface_handle_configure(void *data,
                                         struct xdg_surface *xdg_surface,
                                         uint32_t serial) {
  struct app *app = data;
  app->configured_width = app->pending_width;
  app->configured_height = app->pending_height;
  xdg_surface_ack_configure(xdg_surface, serial);
  if (app->failed || !app->running)
    return;

  int width = 0;
  int height = 0;
  target_size(app, &width, &height);
  const bool first_map = !app->mapped;
  const bool size_changed =
      app->window_buffer_valid &&
      (width != app->buffer_width || height != app->buffer_height);
  if (!first_map && !size_changed)
    return;

  /* set_icon is double buffered until the next surface commit; do it right
   * before the commit that maps the toplevel so the icon is applied with the
   * mapping commit. */
  if (first_map && app->icon && !app->icon_set && app->icon_manager) {
    xdg_toplevel_icon_manager_v1_set_icon(app->icon_manager, app->toplevel,
                                          app->icon);
    app->icon_set = true;
  }
  if (!ensure_window_buffer(app, width, height)) {
    app->failed = true;
    app->running = false;
    return;
  }
  wl_surface_attach(app->surface, app->window_buffer.buffer, 0, 0);
  damage_surface(app, width, height);
  wl_surface_commit(app->surface);
  app->mapped = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_handle_configure,
};

/* --- setup / event loop --------------------------------------------------- */

static bool report_display_error(struct app *app) {
  const int err = wl_display_get_error(app->display);
  if (err == 0)
    return false;
  const struct wl_interface *interface = NULL;
  uint32_t id = 0;
  const uint32_t protocol =
      wl_display_get_protocol_error(app->display, &interface, &id);
  fprintf(stderr, "test-window: Wayland error %d (%s)", err, strerror(err));
  if (protocol != 0 && interface != NULL)
    fprintf(stderr, ": protocol error %u on %s (object %u)", protocol,
            interface->name, id);
  fprintf(stderr, "\n");
  return true;
}

static bool roundtrip(struct app *app, const char *what) {
  if (wl_display_roundtrip(app->display) < 0) {
    if (!report_display_error(app))
      fprintf(stderr, "test-window: %s: Wayland roundtrip failed\n", what);
    return false;
  }
  return true;
}

static bool create_icon(struct app *app) {
  if (app->icon_mode == ICON_NONE)
    return true;
  if (!app->icon_manager) {
    fprintf(stderr,
            "test-window: xdg_toplevel_icon_manager_v1 not advertised; "
            "ignoring --icon\n");
    return true;
  }
  app->icon = xdg_toplevel_icon_manager_v1_create_icon(app->icon_manager);
  if (!app->icon) {
    fprintf(stderr, "test-window: create_icon failed\n");
    return false;
  }
  if (!shm_buffer_create(app, &app->icon_buffer, ICON_SIZE, ICON_SIZE))
    return false;
  app->icon_buffer_valid = true;
  fill_icon(&app->icon_buffer, app->icon_mode, app->icon_color);
  xdg_toplevel_icon_v1_add_buffer(app->icon, app->icon_buffer.buffer, 1);
  return true;
}

static bool setup(struct app *app) {
  app->display = wl_display_connect(NULL);
  if (!app->display) {
    const char *display_name = getenv("WAYLAND_DISPLAY");
    fprintf(stderr,
            "test-window: cannot connect to Wayland display %s: %s\n",
            display_name ? display_name : "(WAYLAND_DISPLAY unset)",
            strerror(errno));
    return false;
  }
  app->registry = wl_display_get_registry(app->display);
  if (!app->registry) {
    fprintf(stderr, "test-window: wl_display_get_registry failed\n");
    return false;
  }
  wl_registry_add_listener(app->registry, &registry_listener, app);
  if (!roundtrip(app, "registry"))
    return false;
  if (!app->compositor || !app->shm || !app->wm_base) {
    fprintf(stderr,
            "test-window: missing required globals (wl_compositor=%s "
            "wl_shm=%s xdg_wm_base=%s)\n",
            app->compositor ? "yes" : "no", app->shm ? "yes" : "no",
            app->wm_base ? "yes" : "no");
    return false;
  }

  app->running = true;
  app->surface = wl_compositor_create_surface(app->compositor);
  app->xdg_surface =
      xdg_wm_base_get_xdg_surface(app->wm_base, app->surface);
  if (!app->surface || !app->xdg_surface) {
    fprintf(stderr, "test-window: cannot create surface/xdg_surface\n");
    return false;
  }
  xdg_surface_add_listener(app->xdg_surface, &xdg_surface_listener, app);
  app->toplevel = xdg_surface_get_toplevel(app->xdg_surface);
  if (!app->toplevel) {
    fprintf(stderr, "test-window: get_toplevel failed\n");
    return false;
  }
  xdg_toplevel_add_listener(app->toplevel, &toplevel_listener, app);
  xdg_toplevel_set_title(app->toplevel, app->title);
  xdg_toplevel_set_app_id(app->toplevel, app->app_id);
  if (!create_icon(app))
    return false;

  /* Initial commit must not carry a buffer. The compositor answers with
   * xdg_surface.configure; the configure handler acks it, attaches the
   * window buffer and commits. Two roundtrips guarantee that the mapping
   * commit has been processed before we report ready. */
  wl_surface_commit(app->surface);
  bool mapped_synced = false;
  for (int attempt = 0; attempt < 4 && !mapped_synced; attempt++) {
    const bool was_mapped = app->mapped;
    if (!roundtrip(app, "initial commit / map"))
      return false;
    if (app->failed)
      return false;
    if (app->mapped && was_mapped)
      mapped_synced = true;
  }
  if (!app->mapped) {
    fprintf(stderr,
            "test-window: compositor did not send xdg_surface.configure\n");
    return false;
  }
  if (!mapped_synced) {
    fprintf(stderr, "test-window: could not synchronise the mapping commit\n");
    return false;
  }
  return true;
}

static int run_loop(struct app *app) {
  while (app->running && !app->failed) {
    while (wl_display_prepare_read(app->display) != 0) {
      if (wl_display_dispatch_pending(app->display) < 0) {
        if (!report_display_error(app))
          fprintf(stderr, "test-window: dispatch failed\n");
        return 1;
      }
      if (!app->running || app->failed) {
        wl_display_cancel_read(app->display);
        return app->failed ? 1 : 0;
      }
    }
    if (wl_display_flush(app->display) < 0 && errno != EAGAIN) {
      wl_display_cancel_read(app->display);
      if (!report_display_error(app))
        fprintf(stderr, "test-window: flush failed: %s\n", strerror(errno));
      return 1;
    }
    int timeout = -1;
    if (app->have_deadline) {
      const int64_t remaining = app->deadline_ms - monotonic_ms();
      if (remaining <= 0) {
        wl_display_cancel_read(app->display);
        break;
      }
      timeout = remaining > 60000 ? 60000 : (int)remaining;
    }
    struct pollfd pfd;
    pfd.fd = wl_display_get_fd(app->display);
    pfd.events = POLLIN;
    pfd.revents = 0;
    const int ready = poll(&pfd, 1, timeout);
    if (ready < 0) {
      wl_display_cancel_read(app->display);
      if (errno == EINTR)
        continue;
      fprintf(stderr, "test-window: poll failed: %s\n", strerror(errno));
      return 1;
    }
    if (ready == 0) {
      wl_display_cancel_read(app->display);
      continue;
    }
    if (pfd.revents & POLLIN) {
      if (wl_display_read_events(app->display) < 0) {
        if (!report_display_error(app))
          fprintf(stderr, "test-window: Wayland connection closed\n");
        return 1;
      }
      if (wl_display_dispatch_pending(app->display) < 0) {
        if (!report_display_error(app))
          fprintf(stderr, "test-window: dispatch failed\n");
        return 1;
      }
    } else {
      wl_display_cancel_read(app->display);
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        if (wl_display_dispatch_pending(app->display) < 0 &&
            !report_display_error(app))
          fprintf(stderr, "test-window: Wayland connection closed\n");
        return 1;
      }
    }
  }
  return app->failed ? 1 : 0;
}

static void app_cleanup(struct app *app) {
  if (!app->display)
    return;
  if (app->toplevel) {
    xdg_toplevel_destroy(app->toplevel);
    app->toplevel = NULL;
  }
  if (app->xdg_surface) {
    xdg_surface_destroy(app->xdg_surface);
    app->xdg_surface = NULL;
  }
  if (app->surface) {
    wl_surface_destroy(app->surface);
    app->surface = NULL;
  }
  if (app->window_buffer_valid) {
    shm_buffer_destroy(&app->window_buffer);
    app->window_buffer_valid = false;
  }
  /* The icon was assigned to a toplevel; the toplevel is gone now, so the
   * icon and its wl_buffer can be destroyed in that order. */
  if (app->icon) {
    xdg_toplevel_icon_v1_destroy(app->icon);
    app->icon = NULL;
  }
  if (app->icon_buffer_valid) {
    shm_buffer_destroy(&app->icon_buffer);
    app->icon_buffer_valid = false;
  }
  if (app->icon_manager) {
    xdg_toplevel_icon_manager_v1_destroy(app->icon_manager);
    app->icon_manager = NULL;
  }
  if (app->wm_base) {
    xdg_wm_base_destroy(app->wm_base);
    app->wm_base = NULL;
  }
  if (app->shm) {
    wl_shm_destroy(app->shm);
    app->shm = NULL;
  }
  if (app->compositor) {
    wl_compositor_destroy(app->compositor);
    app->compositor = NULL;
  }
  if (app->registry) {
    wl_registry_destroy(app->registry);
    app->registry = NULL;
  }
  wl_display_flush(app->display);
  wl_display_disconnect(app->display);
  app->display = NULL;
}

static bool write_ready_file(const char *path) {
  FILE *file = fopen(path, "w");
  if (!file) {
    fprintf(stderr, "test-window: cannot write ready file %s: %s\n", path,
            strerror(errno));
    return false;
  }
  bool ok = fputs("ready\n", file) != EOF;
  if (fclose(file) != 0)
    ok = false;
  if (!ok)
    fprintf(stderr, "test-window: cannot write ready file %s: %s\n", path,
            strerror(errno));
  return ok;
}

int main(int argc, char **argv) {
  struct app app;
  memset(&app, 0, sizeof(app));
  app.title = "Lws Test";
  app.app_id = "lws.test";
  app.color = WINDOW_DEFAULT_COLOR;
  app.icon_mode = ICON_NONE;
  app.exit_on_close = true;

  for (int i = 1; i < argc; i++) {
    const char *arg = argv[i];
    if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
      usage(stdout);
      return 0;
    } else if (!strcmp(arg, "--title")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --title needs a value\n");
        return 2;
      }
      app.title = argv[i];
    } else if (!strcmp(arg, "--app-id")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --app-id needs a value\n");
        return 2;
      }
      app.app_id = argv[i];
    } else if (!strcmp(arg, "--color")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --color needs a value\n");
        return 2;
      }
      if (!parse_rgb(argv[i], &app.color)) {
        fprintf(stderr, "test-window: --color expects RRGGBB, got '%s'\n",
                argv[i]);
        return 2;
      }
    } else if (!strcmp(arg, "--icon")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --icon needs a value\n");
        return 2;
      }
      if (!strcmp(argv[i], "none")) {
        app.icon_mode = ICON_NONE;
      } else if (!strcmp(argv[i], "solid")) {
        app.icon_mode = ICON_SOLID;
      } else if (!strcmp(argv[i], "pattern")) {
        app.icon_mode = ICON_PATTERN;
      } else {
        fprintf(stderr,
                "test-window: --icon expects none, solid or pattern, got '%s'\n",
                argv[i]);
        return 2;
      }
    } else if (!strcmp(arg, "--icon-color")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --icon-color needs a value\n");
        return 2;
      }
      if (!parse_rgb(argv[i], &app.icon_color)) {
        fprintf(stderr, "test-window: --icon-color expects RRGGBB, got '%s'\n",
                argv[i]);
        return 2;
      }
      app.icon_color_set = true;
    } else if (!strcmp(arg, "--width")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --width needs a value\n");
        return 2;
      }
      if (!parse_int_arg(argv[i], 1, 8192, &app.requested_width)) {
        fprintf(stderr, "test-window: --width expects 1..8192, got '%s'\n",
                argv[i]);
        return 2;
      }
    } else if (!strcmp(arg, "--height")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --height needs a value\n");
        return 2;
      }
      if (!parse_int_arg(argv[i], 1, 8192, &app.requested_height)) {
        fprintf(stderr, "test-window: --height expects 1..8192, got '%s'\n",
                argv[i]);
        return 2;
      }
    } else if (!strcmp(arg, "--stay")) {
      app.stay = true;
    } else if (!strcmp(arg, "--exit-on-close")) {
      app.exit_on_close = true;
    } else if (!strcmp(arg, "--no-exit-on-close")) {
      app.exit_on_close = false;
    } else if (!strcmp(arg, "--close-after")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --close-after needs a value\n");
        return 2;
      }
      if (!parse_int_arg(argv[i], 0, 600000, &app.close_after_ms)) {
        fprintf(stderr,
                "test-window: --close-after expects 0..600000, got '%s'\n",
                argv[i]);
        return 2;
      }
    } else if (!strcmp(arg, "--ready-file")) {
      if (++i >= argc) {
        fprintf(stderr, "test-window: --ready-file needs a value\n");
        return 2;
      }
      app.ready_file = argv[i];
    } else {
      fprintf(stderr, "test-window: unknown option '%s'\n", arg);
      fprintf(stderr, "Try 'test-window --help'.\n");
      return 2;
    }
  }

  if ((app.requested_width > 0) != (app.requested_height > 0)) {
    fprintf(stderr,
            "test-window: give both --width and --height, or neither\n");
    return 2;
  }
  if (!app.icon_color_set)
    app.icon_color =
        app.icon_mode == ICON_PATTERN ? ICON_PATTERN_COLOR : ICON_SOLID_COLOR;
  if (app.stay)
    app.exit_on_close = false;

  (void)signal(SIGPIPE, SIG_IGN);

  int result = 0;
  if (!setup(&app)) {
    app_cleanup(&app);
    return 1;
  }
  printf("ready\n");
  fflush(stdout);
  if (app.ready_file && !write_ready_file(app.ready_file)) {
    app_cleanup(&app);
    return 1;
  }
  if (app.close_after_ms > 0) {
    app.deadline_ms = monotonic_ms() + app.close_after_ms;
    app.have_deadline = true;
  }
  result = run_loop(&app);
  app_cleanup(&app);
  return result;
}
