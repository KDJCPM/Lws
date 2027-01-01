/* Fullscreen dmabuf client for DRM direct-scanout / fallback smoke tests.
 *
 * --virtio-gpu: allocate a real dma-buf from the virtio-gpu render node (VM
 *               only), so the DRM backend can import it into KMS and scan it
 *               out directly.
 * --memfd:      use an anonymous file fd; KMS import fails and the backend
 *               must fall back to software import + CPU composition.
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <drm.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <virtgpu_drm.h>
#include <xdg-shell-client-protocol.h>
#include <linux-dmabuf-v1-client-protocol.h>
#include <wlr-screencopy-unstable-v1-client-protocol.h>

struct state {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct xdg_wm_base *wm_base;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  struct wl_output *output;
  struct wl_shm *shm;
  struct zwlr_screencopy_manager_v1 *screencopy;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct wl_buffer *buffer;
  bool configured;
  bool released;
  int width, height;
  bool virtio;
  int drm_fd;
  uint32_t bo_handle;
  int dmabuf_fd;
  void *map;
  size_t map_size;

  /* Screencopy capture. */
  struct zwlr_screencopy_frame_v1 *sc_frame;
  struct wl_buffer *sc_buffer;
  int sc_fd;
  uint32_t *sc_pixels;
  int sc_w, sc_h, sc_stride;
  bool sc_ready, sc_failed;
  bool want_screencopy;
  const char *control;
};

static void control_move(const char *path, double x, double y) {
  if (!path || !*path)
    return;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
    char cmd[64];
    int n = snprintf(cmd, sizeof(cmd), "move %.0f %.0f\n", x, y);
    if (write(fd, cmd, (size_t)n) > 0) {
      char reply[64];
      ssize_t r = read(fd, reply, sizeof(reply));
      (void)r;
    }
  }
  close(fd);
}

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};
static void xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
  struct state *st = data;
  xdg_surface_ack_configure(xs, serial);
  st->configured = true;
}
static const struct xdg_surface_listener xs_listener = {.configure = xs_configure};
static void tl_configure(void *data, struct xdg_toplevel *t, int32_t w,
                         int32_t h, struct wl_array *s) {
  (void)data; (void)t; (void)w; (void)h; (void)s;
}
static void tl_close(void *data, struct xdg_toplevel *t) {
  (void)data; (void)t;
}
static void tl_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {
  (void)data; (void)t; (void)w; (void)h;
}
static void tl_caps(void *data, struct xdg_toplevel *t, struct wl_array *c) {
  (void)data; (void)t; (void)c;
}
static const struct xdg_toplevel_listener tl_listener = {
    .configure = tl_configure, .close = tl_close,
    .configure_bounds = tl_bounds, .wm_capabilities = tl_caps,
};
static void buffer_release(void *data, struct wl_buffer *b) {
  (void)b;
  ((struct state *)data)->released = true;
}
static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void sc_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                      uint32_t format, uint32_t width, uint32_t height,
                      uint32_t stride) {
  struct state *st = data;
  st->sc_w = (int)width;
  st->sc_h = (int)height;
  st->sc_stride = (int)stride;
  st->sc_fd = memfd_create("lws-screencopy", MFD_CLOEXEC);
  if (st->sc_fd < 0 || ftruncate(st->sc_fd, (off_t)stride * height) != 0) {
    st->sc_failed = true;
    return;
  }
  st->sc_pixels = mmap(NULL, (size_t)stride * height, PROT_READ | PROT_WRITE,
                       MAP_SHARED, st->sc_fd, 0);
  if (st->sc_pixels == MAP_FAILED) {
    st->sc_pixels = NULL;
    st->sc_failed = true;
    return;
  }
  struct wl_shm_pool *pool =
      wl_shm_create_pool(st->shm, st->sc_fd, (int32_t)(stride * height));
  st->sc_buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)width,
                                            (int32_t)height, (int32_t)stride,
                                            format);
  wl_shm_pool_destroy(pool);
  zwlr_screencopy_frame_v1_copy(frame, st->sc_buffer);
}
static void sc_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) {
  (void)d; (void)f; (void)fl;
}
static void sc_ready(void *d, struct zwlr_screencopy_frame_v1 *f,
                     uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec) {
  (void)f; (void)sec_hi; (void)sec_lo; (void)nsec;
  ((struct state *)d)->sc_ready = true;
}
static void sc_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
  (void)f; ((struct state *)d)->sc_failed = true;
}
static const struct zwlr_screencopy_frame_v1_listener sc_listener = {
    .buffer = sc_buffer,
    .flags = sc_flags,
    .ready = sc_ready,
    .failed = sc_failed,
};

static bool run_screencopy(struct state *st) {
  if (!st->output || !st->shm || !st->screencopy) {
    fprintf(stderr, "dmabuf-direct-test: screencopy globals missing\n");
    return false;
  }
  st->sc_ready = st->sc_failed = false;
  st->sc_frame = zwlr_screencopy_manager_v1_capture_output(st->screencopy, 0,
                                                          st->output);
  if (!st->sc_frame)
    return false;
  zwlr_screencopy_frame_v1_add_listener(st->sc_frame, &sc_listener, st);
  for (int i = 0; i < 100 && !st->sc_ready && !st->sc_failed; i++) {
    if (wl_display_roundtrip(st->display) < 0)
      return false;
    usleep(10000);
  }
  if (!st->sc_ready || !st->sc_pixels || st->sc_w != st->width ||
      st->sc_h != st->height) {
    fprintf(stderr, "dmabuf-direct-test: screencopy failed (ready=%d w=%d h=%d)\n",
            st->sc_ready, st->sc_w, st->sc_h);
    return false;
  }
  struct {
    const char *name;
    int x, y;
    int r, g, b;
  } pts[4] = {
      {"red", st->width / 4, st->height / 4, 255, 0, 0},
      {"green", st->width * 3 / 4, st->height / 4, 0, 255, 0},
      {"blue", st->width / 4, st->height * 3 / 4, 0, 0, 255},
      {"white", st->width * 3 / 4, st->height * 3 / 4, 255, 255, 255},
  };
  for (int i = 0; i < 4; i++) {
    uint32_t p = st->sc_pixels[(size_t)pts[i].y * (size_t)(st->sc_stride / 4) +
                               (size_t)pts[i].x];
    int r = (int)((p >> 16) & 0xff), g = (int)((p >> 8) & 0xff),
        b = (int)(p & 0xff);
    if (abs(r - pts[i].r) > 40 || abs(g - pts[i].g) > 40 ||
        abs(b - pts[i].b) > 40) {
      fprintf(stderr,
              "dmabuf-direct-test: screencopy pixel %s at (%d,%d) = %d,%d,%d\n",
              pts[i].name, pts[i].x, pts[i].y, r, g, b);
      return false;
    }
  }
  printf("dmabuf-direct-test: SCREENCOPY OK mode=%s size=%dx%d\n",
         st->virtio ? "virtio-gpu" : "memfd", st->sc_w, st->sc_h);
  fflush(stdout);
  return true;
}

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
                            const char *iface, uint32_t version) {
  struct state *st = data;
  if (!strcmp(iface, wl_compositor_interface.name) && !st->compositor)
    st->compositor = wl_registry_bind(r, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
  else if (!strcmp(iface, wl_output_interface.name) && !st->output)
    st->output = wl_registry_bind(r, name, &wl_output_interface, 1);
  else if (!strcmp(iface, wl_shm_interface.name) && !st->shm)
    st->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
  else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name) &&
           !st->screencopy)
    st->screencopy = wl_registry_bind(
        r, name, &zwlr_screencopy_manager_v1_interface, version < 1 ? version : 1);
  else if (!strcmp(iface, xdg_wm_base_interface.name) && !st->wm_base) {
    st->wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface,
                                   version < 3 ? version : 3);
    xdg_wm_base_add_listener(st->wm_base, &wm_listener, st);
  } else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && !st->dmabuf)
    st->dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface,
                                  version < 4 ? version : 4);
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t n) {
  (void)d; (void)r; (void)n;
}
static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

static bool make_dmabuf(struct state *st) {
  size_t size = (size_t)st->width * (size_t)st->height * 4;
  if (st->virtio) {
    const char *dev = getenv("LWS_DIRECT_DEVICE");
    if (!dev || !*dev)
      dev = "/dev/dri/card0";
    st->drm_fd = open(dev, O_RDWR | O_CLOEXEC);
    if (st->drm_fd < 0) {
      fprintf(stderr, "dmabuf-direct-test: open %s: %s\n", dev,
              strerror(errno));
      return false;
    }
    struct drm_virtgpu_resource_create rc;
    memset(&rc, 0, sizeof(rc));
    rc.target = 2; /* PIPE_TEXTURE_2D */
    /* VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM; memory layout matches DRM XRGB8888
     * (B,G,R,X) and is what the host 2D resource parser expects. */
    rc.format = 2;
    rc.width = (uint32_t)st->width;
    rc.height = (uint32_t)st->height;
    rc.depth = 1;
    rc.array_size = 1;
    rc.size = (uint32_t)size;
    rc.stride = (uint32_t)(st->width * 4);
    if (drmIoctl(st->drm_fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc) != 0) {
      fprintf(stderr, "dmabuf-direct-test: virtgpu resource create: %s\n",
              strerror(errno));
      return false;
    }
    st->bo_handle = rc.bo_handle;
    struct drm_virtgpu_map mp;
    memset(&mp, 0, sizeof(mp));
    mp.handle = rc.bo_handle;
    if (drmIoctl(st->drm_fd, DRM_IOCTL_VIRTGPU_MAP, &mp) != 0) {
      fprintf(stderr, "dmabuf-direct-test: virtgpu map: %s\n", strerror(errno));
      return false;
    }
    st->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, st->drm_fd,
                   (off_t)mp.offset);
    if (st->map == MAP_FAILED) {
      fprintf(stderr, "dmabuf-direct-test: virtgpu mmap: %s\n", strerror(errno));
      return false;
    }
    st->map_size = size;
    if (drmPrimeHandleToFD(st->drm_fd, rc.bo_handle, DRM_CLOEXEC,
                           &st->dmabuf_fd) != 0) {
      fprintf(stderr, "dmabuf-direct-test: prime handle2fd: %s\n",
              strerror(errno));
      return false;
    }
  } else {
    st->dmabuf_fd = memfd_create("lws-direct-memfd", MFD_CLOEXEC);
    if (st->dmabuf_fd < 0 || ftruncate(st->dmabuf_fd, (off_t)size) != 0) {
      fprintf(stderr, "dmabuf-direct-test: memfd: %s\n", strerror(errno));
      return false;
    }
    st->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   st->dmabuf_fd, 0);
    if (st->map == MAP_FAILED) {
      fprintf(stderr, "dmabuf-direct-test: mmap: %s\n", strerror(errno));
      return false;
    }
    st->map_size = size;
  }
  uint32_t *px = st->map;
  for (int y = 0; y < st->height; y++) {
    for (int x = 0; x < st->width; x++) {
      uint32_t c;
      if (y < st->height / 2)
        c = x < st->width / 2 ? 0xffff0000u : 0xff00ff00u;
      else
        c = x < st->width / 2 ? 0xff0000ffu : 0xffffffffu;
      px[y * (size_t)st->width + x] = c;
    }
  }
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st->dmabuf);
  if (!params)
    return false;
  zwp_linux_buffer_params_v1_add(params, st->dmabuf_fd, 0, 0,
                                 (uint32_t)(st->width * 4), 0, 0);
  st->buffer = zwp_linux_buffer_params_v1_create_immed(
      params, (int32_t)st->width, (int32_t)st->height,
      st->virtio ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  return st->buffer != NULL;
}

int main(int argc, char **argv) {
  struct state st;
  memset(&st, 0, sizeof(st));
  st.width = 800;
  st.height = 600;
  st.drm_fd = -1;
  st.dmabuf_fd = -1;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--virtio-gpu"))
      st.virtio = true;
    else if (!strcmp(argv[i], "--memfd"))
      st.virtio = false;
    else if (!strcmp(argv[i], "--screencopy"))
      st.want_screencopy = true;
    else if (!strcmp(argv[i], "--control") && i + 1 < argc)
      st.control = argv[++i];
    else if (!strcmp(argv[i], "--width") && i + 1 < argc)
      st.width = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--height") && i + 1 < argc)
      st.height = atoi(argv[++i]);
  }
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "dmabuf-direct-test: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.compositor || !st.wm_base || !st.dmabuf) {
    fprintf(stderr, "dmabuf-direct-test: missing globals\n");
    return 1;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
  xdg_surface_add_listener(st.xdg_surface, &xs_listener, &st);
  st.toplevel = xdg_surface_get_toplevel(st.xdg_surface);
  xdg_toplevel_add_listener(st.toplevel, &tl_listener, &st);
  xdg_toplevel_set_title(st.toplevel, "dmabuf-direct-test");
  xdg_toplevel_set_app_id(st.toplevel, "lws-dmabuf-direct-test");
  wl_surface_commit(st.surface);
  wl_display_roundtrip(st.display);
  if (!st.configured) {
    fprintf(stderr, "dmabuf-direct-test: no configure\n");
    return 1;
  }
  if (!make_dmabuf(&st)) {
    fprintf(stderr, "dmabuf-direct-test: buffer setup failed\n");
    return 1;
  }
  wl_buffer_add_listener(st.buffer, &buffer_listener, &st);
  wl_surface_attach(st.surface, st.buffer, 0, 0);
  wl_surface_damage(st.surface, 0, 0, st.width, st.height);
  wl_surface_commit(st.surface);
  wl_display_flush(st.display);
  /* Let the compositor flip/import and deliver any release. */
  for (int i = 0; i < 40 && !st.released; i++) {
    usleep(25000);
    wl_display_roundtrip(st.display);
  }
  printf("dmabuf-direct-test: READY mode=%s released=%d\n",
         st.virtio ? "virtio-gpu" : "memfd", st.released);
  fflush(stdout);
  if (st.control) {
    /* Different positions for direct vs CPU mode so the VM test can assert
     * hardware cursor movement in both paths. */
    double mx = st.virtio ? (double)(st.width / 4) : (double)(st.width * 3 / 4);
    double my = st.virtio ? (double)(st.height / 4)
                          : (double)(st.height * 3 / 4);
    control_move(st.control, mx, my);
    usleep(150000);
    wl_display_roundtrip(st.display);
  }
  if (st.want_screencopy && !run_screencopy(&st))
    return 1;
  sleep(2);
  wl_display_roundtrip(st.display);
  printf("dmabuf-direct-test: OK mode=%s released=%d\n",
         st.virtio ? "virtio-gpu" : "memfd", st.released);
  fflush(stdout);
  return 0;
}
