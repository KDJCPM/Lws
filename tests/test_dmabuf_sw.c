/* Software dmabuf import end-to-end test: creates a wl_buffer through
 * zwp_linux_dmabuf_v1 using a LINEAR ARGB8888 fd (an anonymous file, since
 * this exercises the headless CPU-import path), attaches it to an
 * xdg_toplevel and waits for the compositor to release it. The smoke script
 * screenshots Lws and checks the four colour quadrants. */
#include <fcntl.h>
#include <linux/memfd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <wayland-client.h>
#include <xdg-shell-client-protocol.h>
#include <linux-dmabuf-v1-client-protocol.h>

#define W 200
#define H 150

struct state {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct xdg_wm_base *wm_base;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  struct wl_buffer *buffer;
  bool configured;
  bool released;
  int fd;
  uint32_t *pixels;
};

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void xs_configure(void *data, struct xdg_surface *xs,
                         uint32_t serial) {
  struct state *st = data;
  xdg_surface_ack_configure(xs, serial);
  st->configured = true;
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

static void buffer_release(void *data, struct wl_buffer *b) {
  (void)b;
  ((struct state *)data)->released = true;
}
static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface,
                            uint32_t version) {
  struct state *st = data;
  if (strcmp(iface, wl_compositor_interface.name) == 0 && !st->compositor)
    st->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
  else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && !st->wm_base) {
    st->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                   version < 3 ? version : 3);
    xdg_wm_base_add_listener(st->wm_base, &wm_listener, st);
  } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
             !st->dmabuf) {
    st->dmabuf = wl_registry_bind(registry, name,
                                  &zwp_linux_dmabuf_v1_interface,
                                  version < 4 ? version : 4);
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

int main(void) {
  struct state st;
  memset(&st, 0, sizeof(st));
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "dmabuf-software-test: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.compositor || !st.wm_base || !st.dmabuf) {
    fprintf(stderr, "dmabuf-software-test: missing globals\n");
    return 1;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
  xdg_surface_add_listener(st.xdg_surface, &xs_listener, &st);
  st.toplevel = xdg_surface_get_toplevel(st.xdg_surface);
  xdg_toplevel_add_listener(st.toplevel, &tl_listener, &st);
  xdg_toplevel_set_title(st.toplevel, "dmabuf-software-test");
  xdg_toplevel_set_app_id(st.toplevel, "lws-dmabuf-sw-test");
  wl_surface_commit(st.surface);
  wl_display_roundtrip(st.display);
  if (!st.configured) {
    fprintf(stderr, "dmabuf-software-test: no configure\n");
    return 1;
  }

  st.fd = memfd_create("lws-dmabuf-sw", MFD_CLOEXEC);
  if (st.fd < 0 || ftruncate(st.fd, W * H * 4) != 0) {
    fprintf(stderr, "dmabuf-software-test: memfd failed\n");
    return 1;
  }
  st.pixels = mmap(NULL, W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, st.fd, 0);
  if (st.pixels == MAP_FAILED) {
    fprintf(stderr, "dmabuf-software-test: mmap failed\n");
    return 1;
  }
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      uint32_t p;
      if (y < H / 2)
        p = x < W / 2 ? 0xffff0000u : 0xff00ff00u; /* red / green */
      else
        p = x < W / 2 ? 0xff0000ffu : 0xffffffffu; /* blue / white */
      st.pixels[y * W + x] = p; /* ARGB8888 memory order B,G,R,A */
    }
  }
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st.dmabuf);
  if (!params) {
    fprintf(stderr, "dmabuf-software-test: create_params failed\n");
    return 1;
  }
  zwp_linux_buffer_params_v1_add(params, st.fd, 0, 0, W * 4, 0, 0);
  st.buffer = zwp_linux_buffer_params_v1_create_immed(params, W, H,
                                                      DRM_FORMAT_ARGB8888, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  if (!st.buffer) {
    fprintf(stderr, "dmabuf-software-test: create_immed failed\n");
    return 1;
  }
  wl_buffer_add_listener(st.buffer, &buffer_listener, &st);
  wl_surface_attach(st.surface, st.buffer, 0, 0);
  wl_surface_damage(st.surface, 0, 0, W, H);
  wl_surface_commit(st.surface);
  wl_display_flush(st.display);
  wl_display_roundtrip(st.display);
  printf("dmabuf-software-test: READY released=%d\n", st.released);
  fflush(stdout);
  /* Keep the mapped window alive for the smoke script's screenshot. */
  sleep(3);
  printf("dmabuf-software-test: OK released=%d\n", st.released);
  wl_buffer_destroy(st.buffer);
  wl_display_roundtrip(st.display);
  return 0;
}
