/* wp_linux_drm_syncobj_v1 explicit synchronization.
 *
 * The compositor imports client DRM syncobj timelines on a local DRM device
 * (the DRM backend's card node, or the first DRM node that supports timeline
 * syncobj) and uses libdrm's timeline wait/signal ioctls:
 *
 * - GPU pass-through without a syncobj-capable parent: wait the acquire point
 *   before importing the dmabuf into the parent compositor, and signal the
 *   release point when the parent releases the imported buffer.
 * - GPU pass-through with a parent that exposes wp_linux_drm_syncobj_v1: the
 *   nested backend forwards the client's timeline fds and points to the parent
 *   GPU surface; the parent waits/signals them.
 * - CPU/software dmabuf import: wait the acquire point before reading, copy,
 *   then signal the release point.
 *
 * When no DRM device with timeline syncobj support and no syncobj-capable
 * parent is available, the global is not advertised (matching wlroots, which
 * disables the protocol when DRM_CAP_SYNCOBJ_TIMELINE is missing). Implicit
 * synchronization clients are unaffected.
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"
#include "dmabuf.h"
#include "linux-drm-syncobj-v1-server-protocol.h"
#include "syncobj.h"

#include <drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

#define LWS_SYNCOBJ_LOG(lws, fmt, ...)                                         \
  lws_log((lws), "syncobj: " fmt, ##__VA_ARGS__)

struct lws_syncobj_state {
  struct lws *lws;
  struct wl_global *global;
  int drm_fd;                 /* local DRM device for wait/signal, or -1 */
  int refs;
  struct wl_list timelines;   /* lws_sync_timeline.link */
  struct wl_list commits;     /* lws_sync_commit.link */
};

struct lws_sync_timeline {
  struct lws_syncobj_state *state;
  struct wl_resource *resource;
  int fd;                     /* original client syncobj fd, kept for parent */
  uint32_t handle;            /* local DRM handle, valid if handle_valid */
  bool handle_valid;
  int refs;
  struct wl_list link;
};

struct lws_sync_commit {
  int refs;
  struct lws *lws;
  struct lws_sync_timeline *acquire;
  struct lws_sync_timeline *release;
  uint64_t acquire_point;
  uint64_t release_point;
  bool acquire_waited;
  bool release_signaled;
  bool forwarded;             /* parent compositor owns wait/signal */
  struct wl_list link;        /* lws_syncobj_state.commits */
};

struct lws_sync_surface {
  struct lws *lws;
  struct wl_resource *resource;
  struct lws_surface *surface; /* NULL once the wl_surface was destroyed */
  struct lws_sync_timeline *pending_acquire;
  struct lws_sync_timeline *pending_release;
  uint64_t pending_acquire_point;
  uint64_t pending_release_point;
};

/* ---- local DRM device ----------------------------------------------------- */

static bool syncobj_probe_fd(int fd) {
  if (fd < 0)
    return false;
  uint64_t cap = 0;
  if (drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) != 0 || cap == 0)
    return false;
  /* A capability is not enough on every driver: make sure a timeline syncobj
   * can actually be created. */
  uint32_t handle = 0;
  if (drmSyncobjCreate(fd, 0, &handle) != 0)
    return false;
  drmSyncobjDestroy(fd, handle);
  return true;
}

static int syncobj_open_device(const struct lws_config *cfg) {
  int fd = -1;
  /* Prefer the configured/primary card node: clients create their timelines
   * on the primary node and syncobj fds are easiest to import on the same DRM
   * device. Fall back to render nodes. */
  if (cfg && cfg->drm_device && *cfg->drm_device) {
    fd = open(cfg->drm_device, O_RDWR | O_CLOEXEC);
    if (syncobj_probe_fd(fd))
      return fd;
    if (fd >= 0)
      close(fd);
  }
  char path[64];
  for (int i = 0; i < 8; i++) {
    snprintf(path, sizeof(path), "/dev/dri/card%d", i);
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (syncobj_probe_fd(fd))
      return fd;
    if (fd >= 0)
      close(fd);
  }
  for (int i = 128; i < 136; i++) {
    snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (syncobj_probe_fd(fd))
      return fd;
    if (fd >= 0)
      close(fd);
  }
  return -1;
}

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Wait for a timeline point using an absolute CLOCK_MONOTONIC deadline and
 * WAIT_FOR_SUBMIT. Some drivers (e.g. virtio-gpu without a GPU fence) only
 * wait for the next timeline point and return EINVAL/ETIMEDOUT immediately for
 * later points; retry until the deadline or the point becomes signalled. */
static int syncobj_wait_point(int fd, uint32_t handle, uint64_t point,
                              int64_t timeout_ns) {
  if (timeout_ns < 0)
    timeout_ns = 0;
  int64_t deadline = mono_ns() + timeout_ns;
  for (;;) {
    int64_t now = mono_ns();
    if (now >= deadline)
      return -ETIMEDOUT;
    uint32_t h = handle;
    uint64_t pt = point;
    uint32_t first = 0;
    int ret = drmSyncobjTimelineWait(
        fd, &h, &pt, 1, deadline, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
        &first);
    if (ret == 0)
      return 0;
    if (ret != -EINVAL && ret != -ETIMEDOUT)
      return ret;
    if (mono_ns() >= deadline)
      return ret;
    usleep(2000);
  }
}

/* ---- state / timeline refcounting ---------------------------------------- */

static void state_unref(struct lws_syncobj_state *st) {
  if (!st)
    return;
  if (--st->refs > 0)
    return;
  if (st->drm_fd >= 0)
    close(st->drm_fd);
  free(st);
}

static struct lws_syncobj_state *state_ref(struct lws_syncobj_state *st) {
  if (st)
    st->refs++;
  return st;
}

static void timeline_free(struct lws_sync_timeline *tl) {
  if (!tl)
    return;
  if (tl->link.next) {
    wl_list_remove(&tl->link);
    tl->link.next = NULL;
    tl->link.prev = NULL;
  }
  if (tl->resource)
    tl->resource = NULL;
  if (tl->handle_valid && tl->state && tl->state->drm_fd >= 0)
    drmSyncobjDestroy(tl->state->drm_fd, tl->handle);
  if (tl->fd >= 0)
    close(tl->fd);
  state_unref(tl->state);
  free(tl);
}

static void timeline_unref(struct lws_sync_timeline *tl) {
  if (!tl)
    return;
  if (--tl->refs > 0)
    return;
  timeline_free(tl);
}

static struct lws_sync_timeline *timeline_ref(struct lws_sync_timeline *tl) {
  if (tl)
    tl->refs++;
  return tl;
}

/* ---- timeline protocol object -------------------------------------------- */

static void timeline_handle_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface
    timeline_impl = {
        .destroy = timeline_handle_destroy,
};

static void timeline_resource_destroy(struct wl_resource *resource) {
  struct lws_sync_timeline *tl = wl_resource_get_user_data(resource);
  if (!tl)
    return;
  tl->resource = NULL;
  timeline_unref(tl);
}

/* ---- commit object -------------------------------------------------------- */

static bool commit_signal_release_locked(struct lws_sync_commit *c) {
  if (!c || !c->release)
    return true;
  if (c->release_signaled)
    return true;
  if (!c->release->handle_valid || !c->release->state ||
      c->release->state->drm_fd < 0) {
    if (c->lws)
      LWS_SYNCOBJ_LOG(c->lws, "release point %llu on timeline without a local DRM "
                      "syncobj handle cannot be signalled",
                      (unsigned long long)c->release_point);
    return false;
  }
  uint32_t h = c->release->handle;
  uint64_t pt = c->release_point;
  int ret = drmSyncobjTimelineSignal(c->release->state->drm_fd, &h, &pt, 1);
  if (ret != 0) {
    if (c->lws)
      LWS_SYNCOBJ_LOG(c->lws, "timeline signal point %llu failed: %s",
                      (unsigned long long)c->release_point, strerror(-ret));
    return false;
  }
  c->release_signaled = true;
  return true;
}

bool lws_sync_commit_forwarded(const struct lws_sync_commit *c) {
  return c && c->forwarded;
}

void lws_sync_commit_mark_forwarded(struct lws_sync_commit *c) {
  if (c)
    c->forwarded = true;
}

bool lws_sync_commit_has_acquire(const struct lws_sync_commit *c) {
  return c && c->acquire;
}
bool lws_sync_commit_has_release(const struct lws_sync_commit *c) {
  return c && c->release;
}
int lws_sync_commit_acquire_fd(const struct lws_sync_commit *c) {
  return c && c->acquire ? c->acquire->fd : -1;
}
int lws_sync_commit_release_fd(const struct lws_sync_commit *c) {
  return c && c->release ? c->release->fd : -1;
}
uint64_t lws_sync_commit_acquire_point(const struct lws_sync_commit *c) {
  return c ? c->acquire_point : 0;
}
uint64_t lws_sync_commit_release_point(const struct lws_sync_commit *c) {
  return c ? c->release_point : 0;
}

struct lws_sync_commit *lws_sync_commit_ref(struct lws_sync_commit *c) {
  if (c)
    c->refs++;
  return c;
}

bool lws_sync_commit_wait_acquire(struct lws_sync_commit *c,
                                  int64_t timeout_ns) {
  if (!c)
    return true;
  if (c->forwarded)
    return true;
  if (c->acquire_waited)
    return true;
  if (!c->acquire) {
    c->acquire_waited = true;
    return true;
  }
  c->acquire_waited = true;
  if (!c->acquire->handle_valid || !c->acquire->state ||
      c->acquire->state->drm_fd < 0) {
    if (c->lws)
      LWS_SYNCOBJ_LOG(c->lws, "acquire point %llu on timeline without a local DRM "
                      "syncobj handle; continuing",
                      (unsigned long long)c->acquire_point);
    return false;
  }
  int ret = syncobj_wait_point(c->acquire->state->drm_fd,
                               c->acquire->handle, c->acquire_point,
                               timeout_ns);
  if (ret != 0) {
    if (c->lws)
      LWS_SYNCOBJ_LOG(c->lws, "acquire wait point %llu timed out/failed: %s; "
                      "continuing to avoid a fence deadlock",
                      (unsigned long long)c->acquire_point, strerror(-ret));
    return false;
  }
  return true;
}

bool lws_sync_commit_signal_release(struct lws_sync_commit *c) {
  if (!c || !c->release)
    return true;
  if (c->release_signaled)
    return true;
  return commit_signal_release_locked(c);
}

void lws_sync_commit_unref(struct lws_sync_commit *c) {
  if (!c)
    return;
  if (--c->refs > 0)
    return;
  if (c->link.next || c->link.prev) {
    wl_list_remove(&c->link);
    c->link.next = NULL;
    c->link.prev = NULL;
  }
  /* If nobody consumed the release point (surface replaced/destroyed before
   * the buffer was used), signal it now so the client is not stuck. */
  if (c->release && !c->release_signaled)
    (void)commit_signal_release_locked(c);
  timeline_unref(c->acquire);
  timeline_unref(c->release);
  free(c);
}

static struct lws_sync_commit *commit_new(struct lws_surface *surface,
                                          struct lws_sync_surface *ss) {
  struct lws_sync_commit *c = calloc(1, sizeof(*c));
  if (!c)
    return NULL;
  c->refs = 1;
  c->lws = surface->lws;
  c->link.next = NULL;
  c->link.prev = NULL;
  struct lws_syncobj_state *st =
      surface->lws ? surface->lws->syncobj_state : NULL;
  if (st)
    wl_list_insert(st->commits.prev, &c->link);
  /* Transfer the pending references into the commit. */
  c->acquire = ss->pending_acquire;
  c->release = ss->pending_release;
  c->acquire_point = ss->pending_acquire_point;
  c->release_point = ss->pending_release_point;
  ss->pending_acquire = NULL;
  ss->pending_release = NULL;
  return c;
}

static void sync_surface_discard_pending(struct lws_sync_surface *ss) {
  if (!ss)
    return;
  timeline_unref(ss->pending_acquire);
  timeline_unref(ss->pending_release);
  ss->pending_acquire = NULL;
  ss->pending_release = NULL;
}

static void sync_surface_destroy(struct lws_sync_surface *ss) {
  if (!ss)
    return;
  sync_surface_discard_pending(ss);
  if (ss->surface && ss->surface->sync == ss)
    ss->surface->sync = NULL;
  ss->surface = NULL;
  ss->lws = NULL;
  free(ss);
}

/* ---- syncobj surface protocol object ------------------------------------- */

static void sync_surface_handle_destroy(struct wl_client *client,
                                        struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void sync_surface_set_acquire(struct wl_client *client,
                                     struct wl_resource *resource,
                                     struct wl_resource *timeline_resource,
                                     uint32_t point_hi, uint32_t point_lo) {
  (void)client;
  struct lws_sync_surface *ss = wl_resource_get_user_data(resource);
  if (!ss || !ss->surface) {
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
        "the associated wl_surface was destroyed");
    return;
  }
  struct lws_sync_timeline *tl =
      timeline_resource ? wl_resource_get_user_data(timeline_resource) : NULL;
  if (!tl) {
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
        "invalid timeline object");
    return;
  }
  struct lws_sync_timeline *old = ss->pending_acquire;
  ss->pending_acquire = timeline_ref(tl);
  ss->pending_acquire_point = ((uint64_t)point_hi << 32) | point_lo;
  timeline_unref(old);
}

static void sync_surface_set_release(struct wl_client *client,
                                     struct wl_resource *resource,
                                     struct wl_resource *timeline_resource,
                                     uint32_t point_hi, uint32_t point_lo) {
  (void)client;
  struct lws_sync_surface *ss = wl_resource_get_user_data(resource);
  if (!ss || !ss->surface) {
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
        "the associated wl_surface was destroyed");
    return;
  }
  struct lws_sync_timeline *tl =
      timeline_resource ? wl_resource_get_user_data(timeline_resource) : NULL;
  if (!tl) {
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
        "invalid timeline object");
    return;
  }
  struct lws_sync_timeline *old = ss->pending_release;
  ss->pending_release = timeline_ref(tl);
  ss->pending_release_point = ((uint64_t)point_hi << 32) | point_lo;
  timeline_unref(old);
}

static const struct wp_linux_drm_syncobj_surface_v1_interface
    sync_surface_impl = {
        .destroy = sync_surface_handle_destroy,
        .set_acquire_point = sync_surface_set_acquire,
        .set_release_point = sync_surface_set_release,
};

static void sync_surface_resource_destroy(struct wl_resource *resource) {
  struct lws_sync_surface *ss = wl_resource_get_user_data(resource);
  if (!ss)
    return;
  /* Committed points survive destroying the sync surface object; only the
   * pending ones may be discarded. */
  sync_surface_destroy(ss);
}

/* ---- manager protocol object --------------------------------------------- */

static void manager_handle_destroy(struct wl_client *client,
                                   struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void manager_get_surface(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                struct wl_resource *surface_resource) {
  struct lws_syncobj_state *st = wl_resource_get_user_data(resource);
  struct lws_surface *surface =
      surface_resource ? wl_resource_get_user_data(surface_resource) : NULL;
  if (!st || !surface) {
    wl_resource_post_error(resource,
                           WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                           "invalid wl_surface");
    return;
  }
  if (surface->sync) {
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
        "wp_linux_drm_syncobj_surface_v1 already created for this surface");
    return;
  }
  struct lws_sync_surface *ss = calloc(1, sizeof(*ss));
  if (!ss) {
    wl_client_post_no_memory(client);
    return;
  }
  ss->lws = st->lws;
  ss->surface = surface;
  uint32_t version = wl_resource_get_version(resource);
  if (version > 1)
    version = 1;
  ss->resource = wl_resource_create(
      client, &wp_linux_drm_syncobj_surface_v1_interface, version, id);
  if (!ss->resource) {
    free(ss);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(ss->resource, &sync_surface_impl, ss,
                                 sync_surface_resource_destroy);
  surface->sync = ss;
}

static void manager_import_timeline(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t id,
                                    int32_t fd) {
  struct lws_syncobj_state *st = wl_resource_get_user_data(resource);
  if (!st) {
    if (fd >= 0)
      close(fd);
    return;
  }
  struct lws_sync_timeline *tl = calloc(1, sizeof(*tl));
  if (!tl) {
    if (fd >= 0)
      close(fd);
    wl_client_post_no_memory(client);
    return;
  }
  tl->state = state_ref(st);
  tl->fd = fd;
  tl->refs = 1;
  tl->handle_valid = false;
  if (st->drm_fd >= 0 && fd >= 0) {
    uint32_t handle = 0;
    int ret = drmSyncobjFDToHandle(st->drm_fd, fd, &handle);
    if (ret == 0) {
      tl->handle = handle;
      tl->handle_valid = true;
    }
  }
  bool parent =
      st->lws && st->lws->backend && st->lws->backend->syncobj_parent_supported;
  if (!tl->handle_valid && !parent) {
    LWS_SYNCOBJ_LOG(st->lws, "failed to import DRM syncobj timeline fd %d: %s",
                    fd, fd >= 0 ? "unsupported timeline" : "invalid fd");
    timeline_unref(tl);
    wl_resource_post_error(
        resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
        "failed to import drm_syncobj timeline");
    return;
  }
  uint32_t version = wl_resource_get_version(resource);
  if (version > 1)
    version = 1;
  tl->resource = wl_resource_create(
      client, &wp_linux_drm_syncobj_timeline_v1_interface, version, id);
  if (!tl->resource) {
    timeline_unref(tl);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(tl->resource, &timeline_impl, tl,
                                 timeline_resource_destroy);
  wl_list_insert(st->timelines.prev, &tl->link);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl = {
    .destroy = manager_handle_destroy,
    .get_surface = manager_get_surface,
    .import_timeline = manager_import_timeline,
};

static void manager_bind(struct wl_client *client, void *data,
                         uint32_t version, uint32_t id) {
  struct lws_syncobj_state *st = data;
  if (version > 1)
    version = 1;
  struct wl_resource *resource = wl_resource_create(
      client, &wp_linux_drm_syncobj_manager_v1_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &manager_impl, st, NULL);
}

/* ---- public API ----------------------------------------------------------- */

void lws_syncobj_init(struct lws *lws) {
  if (!lws || lws->syncobj_state)
    return;
  bool parent = lws->backend && lws->backend->syncobj_parent_supported;
  int fd = syncobj_open_device(&lws->config);
  if (fd < 0 && !parent) {
    LWS_SYNCOBJ_LOG(lws, "DRM syncobj timeline unavailable; "
                          "wp_linux_drm_syncobj_v1 not advertised (implicit sync only)");
    return;
  }
  struct lws_syncobj_state *st = calloc(1, sizeof(*st));
  if (!st) {
    if (fd >= 0)
      close(fd);
    return;
  }
  st->lws = lws;
  st->drm_fd = fd;
  st->refs = 1;
  wl_list_init(&st->timelines);
  wl_list_init(&st->commits);
  st->global = wl_global_create(lws->display,
                                &wp_linux_drm_syncobj_manager_v1_interface, 1,
                                st, manager_bind);
  if (!st->global) {
    LWS_SYNCOBJ_LOG(lws, "failed to create wp_linux_drm_syncobj_manager_v1 global");
    if (fd >= 0)
      close(fd);
    free(st);
    return;
  }
  lws->syncobj_state = st;
  LWS_SYNCOBJ_LOG(lws, "wp_linux_drm_syncobj_v1 enabled (local %s, parent forward %s)",
                  fd >= 0 ? "DRM syncobj" : "none",
                  parent ? "yes" : "no");
}

void lws_syncobj_destroy(struct lws *lws) {
  if (!lws || !lws->syncobj_state)
    return;
  struct lws_syncobj_state *st = lws->syncobj_state;
  lws->syncobj_state = NULL;
  if (st->global) {
    wl_global_destroy(st->global);
    st->global = NULL;
  }
  /* Commits may still be referenced by backend GPU imports / DRM direct
   * scanout that are torn down after lws_destroy(); drop their lws pointer so
   * logging cannot touch freed memory. */
  struct lws_sync_commit *c;
  wl_list_for_each(c, &st->commits, link) c->lws = NULL;
  st->lws = NULL;
  /* Timelines still referenced by backend GPU imports are released when the
   * backend destroys those imports; the state lives until the last timeline
   * reference goes away. */
  state_unref(st);
}

bool lws_syncobj_available(const struct lws *lws) {
  if (!lws || !lws->syncobj_state)
    return false;
  const struct lws_syncobj_state *st = lws->syncobj_state;
  return st->global != NULL;
}

bool lws_syncobj_commit(struct lws_surface *surface) {
  if (!surface || surface->destroyed)
    return true;
  struct lws_sync_surface *ss = surface->sync;
  bool attaching = surface->pending_attach;
  bool has_buffer = attaching && surface->pending_buffer;
  bool is_dmabuf =
      has_buffer && lws_dmabuf_from_resource(surface->pending_buffer) != NULL;

  if (!ss) {
    /* Without a sync object only a commit that attaches a buffer (or NULL)
     * replaces the current explicit-sync state; damage/frame commits keep it. */
    if (attaching && surface->sync_commit) {
      struct lws_sync_commit *old = surface->sync_commit;
      surface->sync_commit = NULL;
      lws_sync_commit_unref(old);
    }
    return true;
  }

  if (ss->pending_acquire && !has_buffer) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
        "acquire point set but no buffer attached");
    return false;
  }
  if (ss->pending_release && !has_buffer) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
        "release point set but no buffer attached");
    return false;
  }
  if (!attaching) {
    /* No buffer attach in this commit: the current buffer (and its sync
     * points) are unchanged. */
    return true;
  }
  if (!has_buffer) {
    /* attach(NULL): unmap/replace the current buffer; its release point is
     * signalled when unused (or when the backend finishes with it). */
    struct lws_sync_commit *old = surface->sync_commit;
    surface->sync_commit = NULL;
    if (old)
      lws_sync_commit_unref(old);
    return true;
  }
  if (!ss->pending_acquire) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
        "buffer attached but no acquire point set");
    return false;
  }
  if (!ss->pending_release) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
        "buffer attached but no release point set");
    return false;
  }
  if (ss->pending_acquire == ss->pending_release &&
      ss->pending_acquire_point >= ss->pending_release_point) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
        "acquire and release points conflict");
    return false;
  }
  if (!is_dmabuf) {
    wl_resource_post_error(
        ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
        "only linux-dmabuf buffers support explicit synchronization");
    return false;
  }

  struct lws_sync_commit *old = surface->sync_commit;
  surface->sync_commit = NULL;
  struct lws_sync_commit *c = commit_new(surface, ss);
  if (!c) {
    if (old)
      lws_sync_commit_unref(old);
    wl_client_post_no_memory(wl_resource_get_client(ss->resource));
    return false;
  }
  surface->sync_commit = c;
  if (old)
    lws_sync_commit_unref(old);
  return true;
}

struct lws_sync_commit *
lws_syncobj_surface_commit_ref(struct lws_surface *surface) {
  if (!surface || !surface->sync_commit)
    return NULL;
  return lws_sync_commit_ref(surface->sync_commit);
}

void lws_syncobj_surface_destroyed(struct lws_surface *surface) {
  if (!surface)
    return;
  struct lws_sync_surface *ss = surface->sync;
  if (ss) {
    ss->surface = NULL;
    sync_surface_discard_pending(ss);
  }
  if (surface->sync_commit) {
    struct lws_sync_commit *c = surface->sync_commit;
    surface->sync_commit = NULL;
    lws_sync_commit_unref(c);
  }
}
