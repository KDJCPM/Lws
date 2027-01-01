/* Z-order client: shm top-level (red), dmabuf subsurface (green) at 200,150
 * 400x300, and a shm subsurface (blue) above it at 320,220 160x120.
 * Expected visible pixels: red background, green where only the dmabuf is,
 * blue in the overlap. Used with a nested Lws B whose parent supports dmabuf:
 * B must fall back to software composition when CPU content is above the GPU
 * dmabuf, instead of placing the GPU subsurface over the blue child.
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
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xdg-shell-client-protocol.h>
#include <linux-dmabuf-v1-client-protocol.h>

#define W 800
#define H 600

struct state {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_subcompositor *subcompositor;
  struct wl_shm *shm;
  struct xdg_wm_base *wm_base;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  bool configured;
};

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t s) {
  (void)d; xdg_wm_base_pong(w, s);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};
static void xs_configure(void *d, struct xdg_surface *x, uint32_t s) {
  struct state *st = d; xdg_surface_ack_configure(x, s); st->configured = true;
}
static const struct xdg_surface_listener xs_listener = {.configure = xs_configure};
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                         struct wl_array *a) { (void)d;(void)t;(void)w;(void)h;(void)a; }
static void tl_close(void *d, struct xdg_toplevel *t) { (void)d;(void)t; }
static void tl_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) {
  (void)d;(void)t;(void)w;(void)h;
}
static void tl_caps(void *d, struct xdg_toplevel *t, struct wl_array *a) {
  (void)d;(void)t;(void)a;
}
static const struct xdg_toplevel_listener tl_listener = {
    .configure = tl_configure, .close = tl_close,
    .configure_bounds = tl_bounds, .wm_capabilities = tl_caps,
};

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
                            const char *iface, uint32_t version) {
  struct state *st = data;
  if (!strcmp(iface, wl_compositor_interface.name) && !st->compositor)
    st->compositor = wl_registry_bind(r, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
  else if (!strcmp(iface, wl_subcompositor_interface.name) &&
           !st->subcompositor)
    st->subcompositor = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
  else if (!strcmp(iface, wl_shm_interface.name) && !st->shm)
    st->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
  else if (!strcmp(iface, xdg_wm_base_interface.name) && !st->wm_base) {
    st->wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface,
                                   version < 3 ? version : 3);
    xdg_wm_base_add_listener(st->wm_base, &wm_listener, st);
  } else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && !st->dmabuf)
    st->dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface,
                                  version < 4 ? version : 4);
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t n) {
  (void)d;(void)r;(void)n;
}
static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

static struct wl_buffer *make_shm(struct state *st, int w, int h, uint32_t rgb) {
  int fd = memfd_create("lws-zorder-shm", MFD_CLOEXEC);
  size_t size = (size_t)w * (size_t)h * 4;
  if (fd < 0 || ftruncate(fd, (off_t)size) != 0)
    return NULL;
  uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (px == MAP_FAILED) {
    close(fd);
    return NULL;
  }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      px[y * w + x] = rgb;
  struct wl_shm_pool *pool = wl_shm_create_pool(st->shm, fd, (int32_t)size);
  struct wl_buffer *b =
      wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  munmap(px, size);
  close(fd);
  return b;
}

static struct wl_buffer *make_dmabuf(struct state *st, int w, int h,
                                     uint32_t rgb) {
  int fd = memfd_create("lws-zorder-dmabuf", MFD_CLOEXEC);
  size_t size = (size_t)w * (size_t)h * 4;
  if (fd < 0 || ftruncate(fd, (off_t)size) != 0)
    return NULL;
  uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (px == MAP_FAILED) {
    close(fd);
    return NULL;
  }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      px[y * w + x] = rgb;
  munmap(px, size);
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st->dmabuf);
  zwp_linux_buffer_params_v1_add(params, fd, 0, 0, (uint32_t)(w * 4), 0, 0);
  struct wl_buffer *b = zwp_linux_buffer_params_v1_create_immed(
      params, w, h, DRM_FORMAT_ARGB8888, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  close(fd);
  return b;
}

int main(void) {
  struct state st;
  memset(&st, 0, sizeof(st));
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "zorder-test: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.compositor || !st.subcompositor || !st.shm || !st.wm_base ||
      !st.dmabuf) {
    fprintf(stderr, "zorder-test: missing globals\n");
    return 1;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
  xdg_surface_add_listener(st.xdg_surface, &xs_listener, &st);
  st.toplevel = xdg_surface_get_toplevel(st.xdg_surface);
  xdg_toplevel_add_listener(st.toplevel, &tl_listener, &st);
  xdg_toplevel_set_title(st.toplevel, "zorder-test");
  xdg_toplevel_set_app_id(st.toplevel, "lws-zorder-test");
  wl_surface_commit(st.surface);
  wl_display_roundtrip(st.display);
  if (!st.configured) {
    fprintf(stderr, "zorder-test: no configure\n");
    return 1;
  }

  /* Dmabuf subsurface first (below the later shm child). */
  struct wl_surface *dms = wl_compositor_create_surface(st.compositor);
  struct wl_subsurface *dmss =
      wl_subcompositor_get_subsurface(st.subcompositor, dms, st.surface);
  wl_subsurface_set_desync(dmss);
  wl_subsurface_set_position(dmss, 200, 150);
  struct wl_buffer *dmb = make_dmabuf(&st, 400, 300, 0xff00ff00u); /* green */
  if (!dmb) {
    fprintf(stderr, "zorder-test: dmabuf failed\n");
    return 1;
  }
  wl_surface_attach(dms, dmb, 0, 0);
  wl_surface_damage(dms, 0, 0, 400, 300);
  wl_surface_commit(dms);

  /* Shm child above the dmabuf. */
  struct wl_surface *shs = wl_compositor_create_surface(st.compositor);
  struct wl_subsurface *shss =
      wl_subcompositor_get_subsurface(st.subcompositor, shs, st.surface);
  wl_subsurface_set_desync(shss);
  wl_subsurface_set_position(shss, 320, 220);
  struct wl_buffer *shb = make_shm(&st, 160, 120, 0xff0000ffu); /* blue */
  if (!shb) {
    fprintf(stderr, "zorder-test: shm child failed\n");
    return 1;
  }
  wl_surface_attach(shs, shb, 0, 0);
  wl_surface_damage(shs, 0, 0, 160, 120);
  wl_surface_commit(shs);

  /* Top-level red shm canvas. */
  struct wl_buffer *topb = make_shm(&st, W, H, 0xffff0000u); /* red */
  if (!topb) {
    fprintf(stderr, "zorder-test: top shm failed\n");
    return 1;
  }
  wl_surface_attach(st.surface, topb, 0, 0);
  wl_surface_damage(st.surface, 0, 0, W, H);
  wl_surface_commit(st.surface);
  wl_display_flush(st.display);
  wl_display_roundtrip(st.display);
  printf("zorder-test: READY\n");
  fflush(stdout);
  sleep(3);
  printf("zorder-test: OK\n");
  fflush(stdout);
  return 0;
}
