/* Validate zwp_linux_dmabuf_v1 v4 + zwp_linux_dmabuf_feedback_v1 full event
 * stream and surface feedback against a running Lws nested inside a parent
 * that exposes dmabuf. Run through tests/dmabuf-feedback-smoke.sh. */
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <linux-dmabuf-v1-client-protocol.h>

#define MAX_TABLE 4096
#define MAX_TRANCHES 16
#define MAX_INDICES 4096
#define MOD_INVALID 0x00ffffffffffffffULL

struct table_entry {
  uint32_t format;
  uint64_t modifier;
};

struct tranche {
  uint64_t target;
  uint32_t flags;
  bool have_flags;
  uint16_t idx[MAX_INDICES];
  size_t nidx;
  bool used;
};

struct feedback {
  const char *name;
  bool done;
  size_t last_table;
  size_t last_tranches;
  bool have_main;
  bool have_table;
  uint64_t main_device;
  struct table_entry table[MAX_TABLE];
  size_t ntable;
  struct tranche tranches[MAX_TRANCHES];
  size_t ntranches;
  bool in_tranche;
  int errors;
};

struct state {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  uint32_t version;
  struct wl_surface *surface;
  struct zwp_linux_dmabuf_feedback_v1 *default_fb;
  struct zwp_linux_dmabuf_feedback_v1 *surface_fb;
  struct feedback def;
  struct feedback surf;
  unsigned legacy_format, legacy_modifier;
};

static void fb_error(struct feedback *f, const char *msg) {
  if (f->errors < 8)
    fprintf(stderr, "dmabuf-feedback-test: %s: %s\n", f->name, msg);
  f->errors++;
}

static void fb_reset_batch(struct feedback *f) {
  f->have_main = false;
  f->have_table = false;
  f->ntable = 0;
  f->ntranches = 0;
  f->in_tranche = false;
  memset(f->tranches, 0, sizeof(f->tranches));
}

static bool fb_validate(struct feedback *f, struct state *st) {
  if (!f->have_main)
    fb_error(f, "missing main_device");
  if (!f->have_table || f->ntable == 0)
    fb_error(f, "missing/empty format_table");
  if (f->ntranches == 0)
    fb_error(f, "no tranches");
  bool have_main_tranche = false;
  for (size_t ti = 0; ti < f->ntranches; ti++) {
    struct tranche *t = &f->tranches[ti];
    if (!t->used)
      fb_error(f, "unused tranche slot");
    if (!t->have_flags)
      fb_error(f, "tranche missing flags event");
    if (t->flags & ~1u)
      fb_error(f, "invalid tranche flags");
    if (t->nidx == 0)
      fb_error(f, "empty tranche");
    if (t->target == f->main_device)
      have_main_tranche = true;
    for (size_t i = 0; i < t->nidx; i++) {
      if (t->idx[i] >= f->ntable) {
        fb_error(f, "tranche index out of table range");
        continue;
      }
      for (size_t j = i + 1; j < t->nidx; j++)
        if (t->idx[i] == t->idx[j])
          fb_error(f, "duplicate index in tranche");
      const struct table_entry *e = &f->table[t->idx[i]];
      if (e->format == 0)
        fb_error(f, "DRM_FORMAT_INVALID in format table");
      if (e->modifier == MOD_INVALID)
        fb_error(f, "DRM_FORMAT_MOD_INVALID advertised in format table");
    }
  }
  if (!have_main_tranche)
    fb_error(f, "no tranche targeting main_device");
  for (size_t i = 0; i < f->ntable; i++) {
    if (f->table[i].format == 0)
      fb_error(f, "DRM_FORMAT_INVALID in table");
    if (f->table[i].modifier == MOD_INVALID)
      fb_error(f, "DRM_FORMAT_MOD_INVALID in table");
  }
  for (size_t i = 0; i < f->ntable; i++)
    for (size_t j = i + 1; j < f->ntable; j++)
      if (f->table[i].format == f->table[j].format &&
          f->table[i].modifier == f->table[j].modifier)
        fb_error(f, "duplicate format/modifier pair in table");
  return f->errors == 0;
}

static void fb_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *obj) {
  (void)obj;
  struct feedback *f = data;
  if (f->in_tranche)
    fb_error(f, "done while tranche open");
  bool ok = fb_validate(f, NULL);
  f->last_table = f->ntable;
  f->last_tranches = f->ntranches;
  f->done = true;
  fb_reset_batch(f);
  if (!ok)
    f->errors++;
}

static void fb_format_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *obj,
                            int32_t fd, uint32_t size) {
  (void)obj;
  struct feedback *f = data;
  if (f->have_table)
    fb_error(f, "duplicate format_table in one batch");
  f->have_table = true;
  if (size == 0 || size % 16 != 0) {
    fb_error(f, "bad format_table size");
    if (fd >= 0)
      close(fd);
    return;
  }
  size_t n = size / 16;
  if (n > MAX_TABLE) {
    fb_error(f, "format_table too large");
    if (fd >= 0)
      close(fd);
    return;
  }
  void *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (map == MAP_FAILED) {
    fb_error(f, "mmap(format_table) failed");
    if (fd >= 0)
      close(fd);
    return;
  }
  for (size_t i = 0; i < n; i++) {
    const uint8_t *e = (const uint8_t *)map + i * 16;
    memcpy(&f->table[i].format, e, sizeof(uint32_t));
    memcpy(&f->table[i].modifier, e + 8, sizeof(uint64_t));
  }
  f->ntable = n;
  munmap(map, size);
  if (fd >= 0)
    close(fd);
}

static void fb_main_device(void *data,
                           struct zwp_linux_dmabuf_feedback_v1 *obj,
                           struct wl_array *device) {
  (void)obj;
  struct feedback *f = data;
  if (f->have_main)
    fb_error(f, "duplicate main_device in one batch");
  f->have_main = true;
  if (!device || device->size < sizeof(dev_t)) {
    fb_error(f, "main_device array too small");
    return;
  }
  dev_t dev = 0;
  memcpy(&dev, device->data, sizeof(dev));
  f->main_device = (uint64_t)dev;
}

static void fb_tranche_done(void *data,
                            struct zwp_linux_dmabuf_feedback_v1 *obj) {
  (void)obj;
  struct feedback *f = data;
  if (!f->in_tranche || f->ntranches == 0) {
    fb_error(f, "tranche_done without open tranche");
    return;
  }
  f->tranches[f->ntranches - 1].used = true;
  f->in_tranche = false;
}

static void fb_tranche_target_device(
    void *data, struct zwp_linux_dmabuf_feedback_v1 *obj,
    struct wl_array *device) {
  (void)obj;
  struct feedback *f = data;
  if (f->in_tranche)
    fb_error(f, "nested tranche_target_device");
  if (f->ntranches >= MAX_TRANCHES) {
    fb_error(f, "too many tranches");
    return;
  }
  if (!device || device->size < sizeof(dev_t)) {
    fb_error(f, "tranche_target_device array too small");
    return;
  }
  dev_t dev = 0;
  memcpy(&dev, device->data, sizeof(dev));
  struct tranche *t = &f->tranches[f->ntranches++];
  memset(t, 0, sizeof(*t));
  t->target = (uint64_t)dev;
  t->used = true;
  f->in_tranche = true;
}

static void fb_tranche_formats(void *data,
                               struct zwp_linux_dmabuf_feedback_v1 *obj,
                               struct wl_array *indices) {
  (void)obj;
  struct feedback *f = data;
  if (!f->in_tranche) {
    fb_error(f, "tranche_formats outside tranche");
    return;
  }
  if (!indices || !indices->data || indices->size % sizeof(uint16_t) != 0) {
    fb_error(f, "bad tranche_formats array");
    return;
  }
  struct tranche *t = &f->tranches[f->ntranches - 1];
  const uint16_t *idx = indices->data;
  size_t n = indices->size / sizeof(uint16_t);
  for (size_t i = 0; i < n; i++) {
    if (t->nidx >= MAX_INDICES) {
      fb_error(f, "too many indices");
      return;
    }
    t->idx[t->nidx++] = idx[i];
  }
}

static void fb_tranche_flags(void *data,
                             struct zwp_linux_dmabuf_feedback_v1 *obj,
                             uint32_t flags) {
  (void)obj;
  struct feedback *f = data;
  if (!f->in_tranche) {
    fb_error(f, "tranche_flags outside tranche");
    return;
  }
  struct tranche *t = &f->tranches[f->ntranches - 1];
  if (t->have_flags)
    fb_error(f, "duplicate tranche_flags");
  t->have_flags = true;
  t->flags = flags;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener fb_listener = {
    .done = fb_done,
    .format_table = fb_format_table,
    .main_device = fb_main_device,
    .tranche_done = fb_tranche_done,
    .tranche_target_device = fb_tranche_target_device,
    .tranche_formats = fb_tranche_formats,
    .tranche_flags = fb_tranche_flags,
};

static void legacy_format(void *data, struct zwp_linux_dmabuf_v1 *d,
                          uint32_t format) {
  (void)d;
  (void)format;
  ((struct state *)data)->legacy_format++;
}
static void legacy_modifier(void *data, struct zwp_linux_dmabuf_v1 *d,
                            uint32_t format, uint32_t hi, uint32_t lo) {
  (void)d;
  (void)format;
  (void)hi;
  (void)lo;
  ((struct state *)data)->legacy_modifier++;
}
static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    .format = legacy_format,
    .modifier = legacy_modifier,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface,
                            uint32_t version) {
  struct state *st = data;
  if (strcmp(iface, wl_compositor_interface.name) == 0 && !st->compositor)
    st->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                      version < 4 ? version : 4);
  else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
           !st->dmabuf) {
    st->version = version < 4 ? version : 4;
    st->dmabuf = wl_registry_bind(registry, name,
                                  &zwp_linux_dmabuf_v1_interface,
                                  st->version);
    zwp_linux_dmabuf_v1_add_listener(st->dmabuf, &dmabuf_listener, st);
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

static bool wait_done(struct state *st, double timeout_s) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + timeout_s;
  while (!(st->def.done && st->surf.done)) {
    wl_display_dispatch_pending(st->display);
    if (st->def.done && st->surf.done)
      break;
    struct pollfd pfd = {.fd = wl_display_get_fd(st->display),
                         .events = POLLIN};
    wl_display_flush(st->display);
    int pr = poll(&pfd, 1, 100);
    if (pr > 0)
      wl_display_dispatch(st->display);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    if (now >= deadline)
      break;
  }
  return st->def.done && st->surf.done;
}

int main(void) {
  struct state st;
  memset(&st, 0, sizeof(st));
  st.def.name = "default";
  st.surf.name = "surface";
  st.display = wl_display_connect(NULL);
  if (!st.display) {
    fprintf(stderr, "dmabuf-feedback-test: cannot connect\n");
    return 2;
  }
  st.registry = wl_display_get_registry(st.display);
  wl_registry_add_listener(st.registry, &registry_listener, &st);
  wl_display_roundtrip(st.display);
  if (!st.dmabuf || !st.compositor) {
    fprintf(stderr, "dmabuf-feedback-test: missing dmabuf/compositor globals\n");
    return 77;
  }
  if (st.version < 4) {
    printf("dmabuf-feedback-test: SKIP server dmabuf version %u < 4\n",
           st.version);
    return 77;
  }
  st.surface = wl_compositor_create_surface(st.compositor);
  if (!st.surface) {
    fprintf(stderr, "dmabuf-feedback-test: create_surface failed\n");
    return 1;
  }
  st.default_fb = zwp_linux_dmabuf_v1_get_default_feedback(st.dmabuf);
  st.surface_fb =
      zwp_linux_dmabuf_v1_get_surface_feedback(st.dmabuf, st.surface);
  if (!st.default_fb || !st.surface_fb) {
    fprintf(stderr, "dmabuf-feedback-test: feedback request failed\n");
    return 1;
  }
  zwp_linux_dmabuf_feedback_v1_add_listener(st.default_fb, &fb_listener,
                                            &st.def);
  zwp_linux_dmabuf_feedback_v1_add_listener(st.surface_fb, &fb_listener,
                                            &st.surf);
  wl_display_flush(st.display);
  if (!wait_done(&st, 5.0)) {
    fprintf(stderr, "dmabuf-feedback-test: timeout waiting for feedback "
                    "(default=%d surface=%d)\n",
            st.def.done, st.surf.done);
    return 1;
  }
  /* Surface feedback must become inert after wl_surface destruction; no
   * protocol error is allowed. */
  zwp_linux_dmabuf_feedback_v1_destroy(st.surface_fb);
  wl_surface_destroy(st.surface);
  zwp_linux_dmabuf_feedback_v1_destroy(st.default_fb);
  wl_display_roundtrip(st.display);

  if (st.legacy_format || st.legacy_modifier) {
    fprintf(stderr, "dmabuf-feedback-test: server sent legacy format/modifier "
                    "events to a v4 client (format=%u modifier=%u)\n",
            st.legacy_format, st.legacy_modifier);
    return 1;
  }
  if (st.def.errors || st.surf.errors) {
    fprintf(stderr, "dmabuf-feedback-test: validation errors: default=%d "
                    "surface=%d\n",
            st.def.errors, st.surf.errors);
    return 1;
  }
  printf("dmabuf-feedback-test: OK version=%u legacy=0 "
         "default(table=%zu tranches=%zu main=0x%llx) "
         "surface(table=%zu tranches=%zu main=0x%llx)\n",
         st.version, st.def.last_table, st.def.last_tranches,
         (unsigned long long)st.def.main_device, st.surf.last_table,
         st.surf.last_tranches, (unsigned long long)st.surf.main_device);
  return 0;
}
