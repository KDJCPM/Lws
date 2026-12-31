/* wp_linux_drm_syncobj_v1 test client.
 *
 * Modes:
 *   probe            check DRM syncobj timeline support on --drm-device
 *   basic            commit a software-import dmabuf with delayed acquire point
 *                    and wait for the compositor's release point
 *   repeat-import    use two imported timeline objects for acquire/release
 *   destroy-timeline destroy the timeline protocol object before commit
 *   invalid-timeline import /dev/null (expects manager invalid_timeline)
 *   surface-exists   get_surface twice (expects surface_exists)
 *   no-buffer        acquire point without a buffer (expects no_buffer)
 *   no-acquire       buffer with only release point
 *   no-release       buffer with only acquire point
 *   conflicting      acquire >= release on the same timeline
 *   unsupported      shm buffer with explicit sync points
 *   no-surface       set point after wl_surface destroyed
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <xdg-shell-client-protocol.h>
#include <linux-dmabuf-v1-client-protocol.h>
#include <linux-drm-syncobj-v1-client-protocol.h>

#define W 200
#define H 150
#define WAIT_NS (3000LL * 1000 * 1000)

struct client {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct xdg_wm_base *wm_base;
  struct wl_shm *shm;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  struct wp_linux_drm_syncobj_manager_v1 *sync_mgr;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct wp_linux_drm_syncobj_surface_v1 *sync_surface;
  struct wl_buffer *buffer;
  int drm_fd;
  uint32_t timeline;
  int sync_fd;
  bool configured;
  bool released;
};

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void xs_configure(void *data, struct xdg_surface *xs,
                         uint32_t serial) {
  struct client *c = data;
  xdg_surface_ack_configure(xs, serial);
  c->configured = true;
}
static const struct xdg_surface_listener xs_listener = {
    .configure = xs_configure,
};
static void tl_configure(void *data, struct xdg_toplevel *t, int32_t w,
                         int32_t h, struct wl_array *states) {
  (void)data;
  (void)t;
  (void)w;
  (void)h;
  (void)states;
}
static void tl_close(void *data, struct xdg_toplevel *t) {
  (void)data;
  (void)t;
}
static void tl_bounds(void *data, struct xdg_toplevel *t, int32_t w,
                      int32_t h) {
  (void)data;
  (void)t;
  (void)w;
  (void)h;
}
static void tl_caps(void *data, struct xdg_toplevel *t, struct wl_array *c) {
  (void)data;
  (void)t;
  (void)c;
}
static const struct xdg_toplevel_listener tl_listener = {
    .configure = tl_configure,
    .close = tl_close,
    .configure_bounds = tl_bounds,
    .wm_capabilities = tl_caps,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface,
                            uint32_t version) {
  struct client *c = data;
  if (strcmp(iface, wl_compositor_interface.name) == 0 && !c->compositor)
    c->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                     version < 4 ? version : 4);
  else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && !c->wm_base) {
    c->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                  version < 3 ? version : 3);
    xdg_wm_base_add_listener(c->wm_base, &wm_listener, c);
  } else if (strcmp(iface, wl_shm_interface.name) == 0 && !c->shm)
    c->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
           !c->dmabuf)
    c->dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface,
                                 version < 4 ? version : 4);
  else if (strcmp(iface, wp_linux_drm_syncobj_manager_v1_interface.name) ==
               0 &&
           !c->sync_mgr)
    c->sync_mgr = wl_registry_bind(
        registry, name, &wp_linux_drm_syncobj_manager_v1_interface, 1);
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

static bool connect_client(struct client *c, const char *drm_device) {
  memset(c, 0, sizeof(*c));
  c->drm_fd = open(drm_device, O_RDWR | O_CLOEXEC);
  if (c->drm_fd < 0) {
    fprintf(stderr, "drm-syncobj-test: cannot open %s: %s\n", drm_device,
            strerror(errno));
    return false;
  }
  c->display = wl_display_connect(NULL);
  if (!c->display) {
    fprintf(stderr, "drm-syncobj-test: cannot connect to Wayland\n");
    return false;
  }
  c->registry = wl_display_get_registry(c->display);
  wl_registry_add_listener(c->registry, &registry_listener, c);
  wl_display_roundtrip(c->display);
  if (!c->compositor || !c->dmabuf || !c->sync_mgr) {
    fprintf(stderr,
            "drm-syncobj-test: missing globals (compositor=%d dmabuf=%d "
            "syncobj=%d); is wp_linux_drm_syncobj_v1 advertised?\n",
            c->compositor != NULL, c->dmabuf != NULL, c->sync_mgr != NULL);
    return false;
  }
  return true;
}

static bool create_timeline(struct client *c,
                            struct wp_linux_drm_syncobj_timeline_v1 **out) {
  if (drmSyncobjCreate(c->drm_fd, 0, &c->timeline) != 0) {
    fprintf(stderr, "drm-syncobj-test: drmSyncobjCreate failed: %s\n",
            strerror(errno));
    return false;
  }
  if (drmSyncobjHandleToFD(c->drm_fd, c->timeline, &c->sync_fd) != 0) {
    fprintf(stderr, "drm-syncobj-test: drmSyncobjHandleToFD failed: %s\n",
            strerror(errno));
    return false;
  }
  *out = wp_linux_drm_syncobj_manager_v1_import_timeline(c->sync_mgr,
                                                         c->sync_fd);
  return *out != NULL;
}

static struct wp_linux_drm_syncobj_timeline_v1 *import_same_timeline(
    struct client *c, int *out_fd) {
  int fd = -1;
  if (drmSyncobjHandleToFD(c->drm_fd, c->timeline, &fd) != 0)
    return NULL;
  struct wp_linux_drm_syncobj_timeline_v1 *tl =
      wp_linux_drm_syncobj_manager_v1_import_timeline(c->sync_mgr, fd);
  if (out_fd)
    *out_fd = fd;
  else
    close(fd);
  return tl;
}

static bool make_sync_surface(struct client *c) {
  if (!c->surface)
    c->surface = wl_compositor_create_surface(c->compositor);
  c->sync_surface =
      wp_linux_drm_syncobj_manager_v1_get_surface(c->sync_mgr, c->surface);
  return c->sync_surface != NULL;
}

static bool make_xdg_toplevel(struct client *c) {
  if (!c->surface)
    c->surface = wl_compositor_create_surface(c->compositor);
  c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
  if (!c->xdg_surface)
    return false;
  xdg_surface_add_listener(c->xdg_surface, &xs_listener, c);
  c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
  if (!c->toplevel)
    return false;
  xdg_toplevel_add_listener(c->toplevel, &tl_listener, c);
  xdg_toplevel_set_title(c->toplevel, "drm-syncobj-test");
  xdg_toplevel_set_app_id(c->toplevel, "lws-syncobj-test");
  return true;
}

static struct wl_buffer *make_dmabuf(struct client *c, int *out_fd,
                                     uint32_t **out_pixels) {
  int fd = memfd_create("lws-syncobj-dmabuf", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, W * H * 4) != 0) {
    if (fd >= 0)
      close(fd);
    return NULL;
  }
  uint32_t *pixels =
      mmap(NULL, W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    close(fd);
    return NULL;
  }
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = (y < H / 2) ? 0xffff0000u : 0xff0000ffu;
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(c->dmabuf);
  if (!params) {
    munmap(pixels, W * H * 4);
    close(fd);
    return NULL;
  }
  zwp_linux_buffer_params_v1_add(params, fd, 0, 0, W * 4, 0, 0);
  struct wl_buffer *buffer = zwp_linux_buffer_params_v1_create_immed(
      params, W, H, DRM_FORMAT_ARGB8888, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  *out_fd = fd;
  if (out_pixels)
    *out_pixels = pixels;
  return buffer;
}

static void set_points(struct client *c,
                       struct wp_linux_drm_syncobj_timeline_v1 *acquire_tl,
                       struct wp_linux_drm_syncobj_timeline_v1 *release_tl,
                       uint64_t acquire, uint64_t release) {
  wp_linux_drm_syncobj_surface_v1_set_acquire_point(
      c->sync_surface, acquire_tl, (uint32_t)(acquire >> 32),
      (uint32_t)acquire);
  wp_linux_drm_syncobj_surface_v1_set_release_point(
      c->sync_surface, release_tl, (uint32_t)(release >> 32),
      (uint32_t)release);
}

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int wait_point(struct client *c, uint64_t point) {
  int64_t deadline = mono_ns() + WAIT_NS;
  for (;;) {
    if (mono_ns() >= deadline) {
      fprintf(stderr, "drm-syncobj-test: wait point %llu timed out\n",
              (unsigned long long)point);
      return -ETIMEDOUT;
    }
    uint32_t h = c->timeline;
    uint64_t pt = point;
    uint32_t first = 0;
    int ret = drmSyncobjTimelineWait(
        c->drm_fd, &h, &pt, 1, deadline,
        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &first);
    if (ret == 0)
      return 0;
    if (ret != -EINVAL && ret != -ETIMEDOUT) {
      fprintf(stderr, "drm-syncobj-test: wait point %llu failed: %s\n",
              (unsigned long long)point, strerror(-ret));
      return ret;
    }
    usleep(2000);
  }
}

struct signal_arg {
  int fd;
  uint32_t handle;
  uint64_t point;
  int delay_ms;
};
static void *signal_thread(void *data) {
  struct signal_arg *a = data;
  usleep((useconds_t)a->delay_ms * 1000);
  uint32_t h = a->handle;
  uint64_t pt = a->point;
  int ret = drmSyncobjTimelineSignal(a->fd, &h, &pt, 1);
  if (ret != 0)
    fprintf(stderr, "drm-syncobj-test: signal thread failed: %s\n",
            strerror(-ret));
  return NULL;
}

static int do_basic(struct client *c, const char *mode, bool expect_wait) {
  struct wp_linux_drm_syncobj_timeline_v1 *tl = NULL;
  if (!create_timeline(c, &tl) || !make_xdg_toplevel(c) ||
      !make_sync_surface(c)) {
    fprintf(stderr, "drm-syncobj-test: setup failed\n");
    return 1;
  }
  wl_surface_commit(c->surface);
  wl_display_roundtrip(c->display);
  if (!c->configured) {
    fprintf(stderr, "drm-syncobj-test: no configure\n");
    return 1;
  }
  int dmabuf_fd = -1;
  uint32_t *pixels = NULL;
  c->buffer = make_dmabuf(c, &dmabuf_fd, &pixels);
  if (!c->buffer) {
    fprintf(stderr, "drm-syncobj-test: dmabuf create failed\n");
    return 1;
  }

  struct wp_linux_drm_syncobj_timeline_v1 *release_tl = tl;
  int extra_fd = -1;
  if (strcmp(mode, "repeat-import") == 0) {
    release_tl = import_same_timeline(c, &extra_fd);
    if (!release_tl) {
      fprintf(stderr, "drm-syncobj-test: second timeline import failed\n");
      return 1;
    }
  }
  set_points(c, tl, release_tl, 1, 2);
  if (strcmp(mode, "destroy-timeline") == 0) {
    wp_linux_drm_syncobj_timeline_v1_destroy(tl);
    tl = NULL;
  }

  wl_surface_attach(c->surface, c->buffer, 0, 0);
  wl_surface_damage(c->surface, 0, 0, W, H);

  /* A non-null buffer attached with explicit sync: the acquire point must be
   * signalled before the compositor reads the buffer. */
  pthread_t th;
  bool delayed = expect_wait && strcmp(mode, "basic") == 0;
  struct signal_arg sa = {.fd = c->drm_fd,
                          .handle = c->timeline,
                          .point = 1,
                          .delay_ms = 350};
  if (delayed)
    pthread_create(&th, NULL, signal_thread, &sa);
  else {
    uint32_t h = c->timeline;
    uint64_t pt = 1;
    drmSyncobjTimelineSignal(c->drm_fd, &h, &pt, 1);
  }
  int64_t t0 = now_ms();
  wl_surface_commit(c->surface);
  if (wl_display_roundtrip(c->display) < 0) {
    fprintf(stderr, "drm-syncobj-test: roundtrip failed: %s\n",
            strerror(errno));
    return 1;
  }
  int64_t elapsed = now_ms() - t0;
  if (delayed) {
    pthread_join(th, NULL);
    if (elapsed < 250) {
      fprintf(stderr,
              "drm-syncobj-test: commit did not wait for acquire point "
              "(elapsed %lld ms)\n",
              (long long)elapsed);
      return 1;
    }
  }
  if (wait_point(c, 2) != 0) {
    fprintf(stderr, "drm-syncobj-test: release point was not signalled\n");
    return 1;
  }
  (void)extra_fd; /* keep the second import fd open until the roundtrip above */
  printf("drm-syncobj-test: %s OK (wait_ms=%lld)\n", mode,
         (long long)elapsed);
  fflush(stdout);
  munmap(pixels, W * H * 4);
  close(dmabuf_fd);
  return 0;
}

static int do_error(struct client *c, const char *mode) {
  struct wp_linux_drm_syncobj_timeline_v1 *tl = NULL;
  if (strcmp(mode, "invalid-timeline") == 0) {
    int bad = open("/dev/null", O_RDONLY);
    if (bad < 0)
      return 1;
    (void)wp_linux_drm_syncobj_manager_v1_import_timeline(c->sync_mgr, bad);
    close(bad);
    goto expect_error;
  }
  if (!create_timeline(c, &tl)) {
    fprintf(stderr, "drm-syncobj-test: timeline setup failed\n");
    return 1;
  }
  if (strcmp(mode, "surface-exists") == 0) {
    if (make_sync_surface(c))
      (void)wp_linux_drm_syncobj_manager_v1_get_surface(c->sync_mgr,
                                                        c->surface);
    goto expect_error;
  }
  if (!make_sync_surface(c)) {
    fprintf(stderr, "drm-syncobj-test: sync surface setup failed\n");
    return 1;
  }
  if (strcmp(mode, "no-buffer") == 0) {
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(c->sync_surface, tl, 0,
                                                      1);
    wl_surface_commit(c->surface);
    goto expect_error;
  }
  if (strcmp(mode, "no-surface") == 0) {
    wl_surface_destroy(c->surface);
    c->surface = NULL;
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(c->sync_surface, tl, 0,
                                                      1);
    goto expect_error;
  }
  if (strcmp(mode, "unsupported") == 0) {
    if (!c->shm) {
      fprintf(stderr, "drm-syncobj-test: wl_shm missing\n");
      return 1;
    }
    int fd = memfd_create("lws-syncobj-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, W * H * 4) != 0)
      return 1;
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, W * H * 4);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, W, H, W * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    set_points(c, tl, tl, 1, 2);
    wl_surface_attach(c->surface, buf, 0, 0);
    wl_surface_damage(c->surface, 0, 0, W, H);
    wl_surface_commit(c->surface);
    goto expect_error;
  }
  /* Buffer error modes. */
  int dmabuf_fd = -1;
  struct wl_buffer *buf = make_dmabuf(c, &dmabuf_fd, NULL);
  if (!buf) {
    fprintf(stderr, "drm-syncobj-test: dmabuf create failed\n");
    return 1;
  }
  wl_surface_attach(c->surface, buf, 0, 0);
  wl_surface_damage(c->surface, 0, 0, W, H);
  if (strcmp(mode, "no-acquire") == 0) {
    wp_linux_drm_syncobj_surface_v1_set_release_point(c->sync_surface, tl, 0,
                                                      2);
  } else if (strcmp(mode, "no-release") == 0) {
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(c->sync_surface, tl, 0,
                                                      1);
  } else if (strcmp(mode, "conflicting") == 0) {
    set_points(c, tl, tl, 2, 2);
  } else {
    fprintf(stderr, "drm-syncobj-test: unknown mode %s\n", mode);
    return 2;
  }
  wl_surface_commit(c->surface);

expect_error:
  if (wl_display_roundtrip(c->display) == 0) {
    /* A second roundtrip may be needed for the server to flush its error. */
    if (wl_display_roundtrip(c->display) == 0) {
      fprintf(stderr, "drm-syncobj-test: %s: expected protocol error\n",
              mode);
      return 1;
    }
  }
  printf("drm-syncobj-test: %s OK (protocol error)\n", mode);
  fflush(stdout);
  return 0;
}

int main(int argc, char **argv) {
  const char *drm_device = "/dev/dri/card0";
  bool expect_wait = false;
  const char *mode = NULL;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--drm-device") == 0 && i + 1 < argc)
      drm_device = argv[++i];
    else if (strcmp(argv[i], "--expect-wait") == 0)
      expect_wait = true;
    else if (!mode)
      mode = argv[i];
  }
  if (!mode) {
    fprintf(stderr, "usage: %s [--drm-device PATH] [--expect-wait] MODE\n",
            argv[0]);
    return 2;
  }
  if (strcmp(mode, "probe") == 0) {
    int fd = open(drm_device, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      fprintf(stderr, "probe: cannot open %s: %s\n", drm_device,
              strerror(errno));
      return 2;
    }
    uint64_t cap = 0;
    int rc = drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap);
    uint32_t h = 0;
    bool create_ok = rc == 0 && cap && drmSyncobjCreate(fd, 0, &h) == 0;
    if (create_ok)
      drmSyncobjDestroy(fd, h);
    close(fd);
    printf("probe: DRM_CAP_SYNCOBJ_TIMELINE=%llu create=%d\n",
           (unsigned long long)(rc == 0 ? cap : 0), create_ok);
    return create_ok ? 0 : 1;
  }
  struct client c;
  if (!connect_client(&c, drm_device))
    return 1;
  int rc;
  if (strcmp(mode, "basic") == 0 || strcmp(mode, "repeat-import") == 0 ||
      strcmp(mode, "destroy-timeline") == 0) {
    rc = do_basic(&c, mode, expect_wait);
  } else {
    rc = do_error(&c, mode);
  }
  wl_display_disconnect(c.display);
  if (c.drm_fd >= 0)
    close(c.drm_fd);
  return rc;
}
