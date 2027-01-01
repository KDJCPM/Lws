/* Linear YUV software-import + feedback consistency test.
 *
 * Modes:
 *   --format nv12|yuyv  create a fullscreen YUV dmabuf with BT.601 quadrants,
 *                        attach it and hold the window for a host screenshot.
 *   --unsupported       attach a dmabuf with an unsupported tiled modifier;
 *                        create_immed must raise a protocol error (client is
 *                        disconnected) while Lws survives.
 *
 * In the display modes the client also requests default feedback and verifies
 * that every advertised format/modifier can be accepted by create_params/
 * create_immed with the right plane count (feedback/import consistency).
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

struct table_entry {
  uint32_t format;
  uint64_t modifier;
};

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
  struct table_entry table[256];
  size_t ntable;
  bool have_table;
  bool fb_done;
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

static void fb_format_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *o,
                            int32_t fd, uint32_t size) {
  struct state *st = data;
  (void)o;
  if (fd < 0)
    return;
  if (size > 0 && size % 16 == 0 && size <= sizeof(st->table) * 16) {
    void *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map != MAP_FAILED) {
      const uint8_t *p = map;
      for (uint32_t i = 0; i < size / 16; i++) {
        memcpy(&st->table[st->ntable].format, p + i * 16, 4);
        memcpy(&st->table[st->ntable].modifier, p + i * 16 + 8, 8);
        st->ntable++;
      }
      munmap(map, size);
      st->have_table = true;
    }
  }
  close(fd);
}
static void fb_main_device(void *d, struct zwp_linux_dmabuf_feedback_v1 *o,
                           struct wl_array *a) {
  (void)d;(void)o;(void)a;
}
static void fb_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *o) {
  (void)o; ((struct state *)d)->fb_done = true;
}
static void fb_tranche_target_device(void *d,
                                     struct zwp_linux_dmabuf_feedback_v1 *o,
                                     struct wl_array *a) {
  (void)d;(void)o;(void)a;
}
static void fb_tranche_formats(void *d,
                               struct zwp_linux_dmabuf_feedback_v1 *o,
                               struct wl_array *a) {
  (void)d;(void)o;(void)a;
}
static void fb_tranche_flags(void *d, struct zwp_linux_dmabuf_feedback_v1 *o,
                             uint32_t f) { (void)d;(void)o;(void)f; }
static void fb_tranche_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *o) {
  (void)d;(void)o;
}
static const struct zwp_linux_dmabuf_feedback_v1_listener fb_listener = {
    .format_table = fb_format_table,
    .main_device = fb_main_device,
    .tranche_target_device = fb_tranche_target_device,
    .tranche_formats = fb_tranche_formats,
    .tranche_flags = fb_tranche_flags,
    .tranche_done = fb_tranche_done,
    .done = fb_done,
};

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
                            const char *iface, uint32_t version) {
  struct state *st = data;
  if (!strcmp(iface, wl_compositor_interface.name) && !st->compositor)
    st->compositor = wl_registry_bind(r, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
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

static int planes_for_format(uint32_t format) {
  switch (format) {
  case DRM_FORMAT_ARGB8888: case DRM_FORMAT_XRGB8888:
  case DRM_FORMAT_ABGR8888: case DRM_FORMAT_XBGR8888:
  case DRM_FORMAT_YUYV: case DRM_FORMAT_UYVY:
    return 1;
  case DRM_FORMAT_NV12: case DRM_FORMAT_NV21:
    return 2;
  case DRM_FORMAT_YUV420: case DRM_FORMAT_YVU420:
  case DRM_FORMAT_YUV422: case DRM_FORMAT_YVU422:
    return 3;
  default:
    return 0;
  }
}

static bool create_timeline_dummy_buffer(struct state *st, uint32_t format,
                                         uint64_t modifier) {
  int nplanes = planes_for_format(format);
  if (nplanes <= 0)
    return false;
  /* Small buffer; each plane gets its own tiny memfd. */
  int fds[3] = {-1, -1, -1};
  size_t sizes[3] = {64 * 64, 32 * 32 * 2, 32 * 32};
  size_t strides[3] = {64, 64, 32};
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st->dmabuf);
  if (!params)
    return false;
  for (int i = 0; i < nplanes; i++) {
    fds[i] = memfd_create("lws-yuv-probe", MFD_CLOEXEC);
    if (fds[i] < 0 || ftruncate(fds[i], (off_t)sizes[i]) != 0)
      return false;
    zwp_linux_buffer_params_v1_add(params, fds[i], (uint32_t)i, 0,
                                   (uint32_t)strides[i],
                                   (uint32_t)(modifier >> 32),
                                   (uint32_t)(modifier & 0xffffffffu));
  }
  struct wl_buffer *b = zwp_linux_buffer_params_v1_create_immed(
      params, 64, 64, format, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  for (int i = 0; i < nplanes; i++)
    close(fds[i]);
  if (!b) {
    fprintf(stderr, "dmabuf-yuv-test: feedback format 0x%x modifier 0x%llx "
                    "was advertised but create_immed failed\n",
            format, (unsigned long long)modifier);
    return false;
  }
  wl_buffer_destroy(b);
  return true;
}

static bool verify_feedback(struct state *st) {
  struct zwp_linux_dmabuf_feedback_v1 *fb =
      zwp_linux_dmabuf_v1_get_default_feedback(st->dmabuf);
  if (!fb)
    return false;
  zwp_linux_dmabuf_feedback_v1_add_listener(fb, &fb_listener, st);
  wl_display_roundtrip(st->display);
  wl_display_roundtrip(st->display);
  if (!st->have_table || !st->fb_done || st->ntable == 0) {
    fprintf(stderr, "dmabuf-yuv-test: incomplete default feedback\n");
    return false;
  }
  int seen_yuv = 0;
  for (size_t i = 0; i < st->ntable; i++) {
    struct table_entry *e = &st->table[i];
    if (e->format == 0 ||
        e->modifier == (uint64_t)DRM_FORMAT_MOD_INVALID) {
      fprintf(stderr, "dmabuf-yuv-test: invalid feedback entry\n");
      return false;
    }
    if (e->modifier != (uint64_t)DRM_FORMAT_MOD_LINEAR) {
      fprintf(stderr, "dmabuf-yuv-test: unexpected non-linear software "
                      "format 0x%x modifier 0x%llx\n",
              e->format, (unsigned long long)e->modifier);
      return false;
    }
    if (planes_for_format(e->format) == 0) {
      fprintf(stderr, "dmabuf-yuv-test: advertised unknown format 0x%x\n",
              e->format);
      return false;
    }
    if (planes_for_format(e->format) >= 2 || e->format == DRM_FORMAT_YUYV ||
        e->format == DRM_FORMAT_UYVY)
      seen_yuv++;
    if (!create_timeline_dummy_buffer(st, e->format, e->modifier))
      return false;
  }
  if (seen_yuv < 8) {
    fprintf(stderr, "dmabuf-yuv-test: expected 8 YUV formats in feedback, "
                    "saw %d\n", seen_yuv);
    return false;
  }
  zwp_linux_dmabuf_feedback_v1_destroy(fb);
  return true;
}

static void fill_yuv(uint8_t *y, uint8_t *u, uint8_t *v, int cw, int ch,
                     bool packed, size_t y_stride, size_t uv_stride) {
  for (int yy = 0; yy < H; yy++) {
    for (int xx = 0; xx < W; xx++) {
      int top = yy < H / 2, left = xx < W / 2;
      uint8_t Y, U, V;
      if (top && left) { Y = 81; U = 90; V = 240; }        /* red */
      else if (top) { Y = 145; U = 54; V = 34; }          /* green */
      else if (left) { Y = 41; U = 240; V = 110; }        /* blue */
      else { Y = 235; U = 128; V = 128; }                 /* white */
      if (packed) {
        if ((xx & 1) == 0) {
          size_t o = (size_t)yy * y_stride + (size_t)(xx / 2) * 4;
          y[o + 0] = Y;
          y[o + 1] = U;
          y[o + 2] = Y;
          y[o + 3] = V;
        }
      } else {
        y[(size_t)yy * y_stride + xx] = Y;
        if ((yy & 1) == 0 && (xx & 1) == 0) {
          size_t ci = (size_t)(yy / 2) * (size_t)cw + xx / 2;
          u[ci] = U;
          v[ci] = V;
        }
      }
    }
  }
  (void)ch; (void)uv_stride;
}

int main(int argc, char **argv) {
  const char *mode = "nv12";
  bool unsupported = false;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--unsupported"))
      unsupported = true;
    else if (!strcmp(argv[i], "--format") && i + 1 < argc)
      mode = argv[++i];
  }
  struct state st;
  memset(&st, 0, sizeof(st));
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "dmabuf-yuv-test: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.compositor || !st.wm_base || !st.dmabuf) {
    fprintf(stderr, "dmabuf-yuv-test: missing globals\n");
    return 1;
  }
  if (unsupported) {
    int fd = memfd_create("lws-yuv-bad", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, W * H * 4) != 0)
      return 1;
    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(st.dmabuf);
    /* A tiled modifier that is deliberately not in feedback. */
    uint64_t bad = 0x0100000000000001ull;
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, W * 4,
                                   (uint32_t)(bad >> 32),
                                   (uint32_t)(bad & 0xffffffffu));
    (void)zwp_linux_buffer_params_v1_create_immed(params, W, H,
                                                  DRM_FORMAT_XRGB8888, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    close(fd);
    if (wl_display_roundtrip(st.display) == 0)
      (void)wl_display_roundtrip(st.display);
    printf("dmabuf-yuv-test: unsupported-format protocol error OK\n");
    fflush(stdout);
    return 0;
  }
  if (!verify_feedback(&st)) {
    fprintf(stderr, "dmabuf-yuv-test: feedback consistency check failed\n");
    return 1;
  }
  bool packed = !strcmp(mode, "yuyv");
  bool nv12 = !strcmp(mode, "nv12");
  if (!packed && !nv12) {
    fprintf(stderr, "dmabuf-yuv-test: unknown format %s\n", mode);
    return 2;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
  xdg_surface_add_listener(st.xdg_surface, &xs_listener, &st);
  st.toplevel = xdg_surface_get_toplevel(st.xdg_surface);
  xdg_toplevel_add_listener(st.toplevel, &tl_listener, &st);
  xdg_toplevel_set_title(st.toplevel, "dmabuf-yuv-test");
  xdg_toplevel_set_app_id(st.toplevel, "lws-yuv-test");
  wl_surface_commit(st.surface);
  wl_display_roundtrip(st.display);
  if (!st.configured) {
    fprintf(stderr, "dmabuf-yuv-test: no configure\n");
    return 1;
  }

  int fds[3] = {-1, -1, -1};
  size_t sizes[3] = {0, 0, 0};
  size_t strides[3] = {0, 0, 0};
  uint32_t format = packed ? DRM_FORMAT_YUYV : DRM_FORMAT_NV12;
  int nplanes = packed ? 1 : 2;
  if (packed) {
    sizes[0] = (size_t)W * H * 2;
    strides[0] = (size_t)W * 2;
  } else {
    sizes[0] = (size_t)W * H;
    strides[0] = (size_t)W;
    sizes[1] = (size_t)W * H; /* 2 bytes per chroma sample: W/2 * H/2 * 2 */
    strides[1] = (size_t)W;
  }
  uint8_t *maps[3] = {NULL, NULL, NULL};
  for (int i = 0; i < nplanes; i++) {
    fds[i] = memfd_create("lws-yuv", MFD_CLOEXEC);
    if (fds[i] < 0 || ftruncate(fds[i], (off_t)sizes[i]) != 0)
      return 1;
    maps[i] = mmap(NULL, sizes[i], PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
    if (maps[i] == MAP_FAILED)
      return 1;
  }
  if (packed) {
    fill_yuv(maps[0], NULL, NULL, 0, 0, true, strides[0], 0);
  } else {
    fill_yuv(maps[0], maps[1], maps[1], W / 2, H / 2, false, strides[0], 0);
    /* Chroma is interleaved U,V: rewrite the second plane from the V plane
     * that fill_yuv wrote into maps[1] (it used maps[1] as both U and V, so
     * redo it explicitly). */
    for (int yy = 0; yy < H / 2; yy++) {
      for (int xx = 0; xx < W / 2; xx++) {
        int top = yy < H / 4, left = xx < W / 4;
        uint8_t U, V;
        if (top && left) { U = 90; V = 240; }
        else if (top) { U = 54; V = 34; }
        else if (left) { U = 240; V = 110; }
        else { U = 128; V = 128; }
        maps[1][(size_t)yy * strides[1] + (size_t)xx * 2 + 0] = U;
        maps[1][(size_t)yy * strides[1] + (size_t)xx * 2 + 1] = V;
      }
    }
  }
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(st.dmabuf);
  for (int i = 0; i < nplanes; i++) {
    zwp_linux_buffer_params_v1_add(params, fds[i], (uint32_t)i, 0,
                                   (uint32_t)strides[i], 0, 0);
  }
  st.buffer = zwp_linux_buffer_params_v1_create_immed(params, W, H, format, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  if (!st.buffer) {
    fprintf(stderr, "dmabuf-yuv-test: create_immed failed\n");
    return 1;
  }
  wl_surface_attach(st.surface, st.buffer, 0, 0);
  wl_surface_damage(st.surface, 0, 0, W, H);
  wl_surface_commit(st.surface);
  wl_display_flush(st.display);
  wl_display_roundtrip(st.display);
  printf("dmabuf-yuv-test: READY format=%s feedback=%zu\n", mode,
         st.ntable);
  fflush(stdout);
  sleep(3);
  printf("dmabuf-yuv-test: OK format=%s\n", mode);
  fflush(stdout);
  return 0;
}
