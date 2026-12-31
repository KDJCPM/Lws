/* wp_linux_drm_syncobj_v1 (explicit synchronization) server support.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LWS_SYNCOBJ_H
#define LWS_SYNCOBJ_H

#include <stdbool.h>
#include <stdint.h>

struct lws;
struct lws_surface;
struct lws_sync_commit;
struct lws_sync_timeline;

/* Create the manager global when a DRM syncobj-timeline capable device (or a
 * parent compositor with wp_linux_drm_syncobj_v1) is available. */
void lws_syncobj_init(struct lws *lws);
void lws_syncobj_destroy(struct lws *lws);
bool lws_syncobj_available(const struct lws *lws);

/* Called by surface.c at the start of wl_surface.commit(), before the pending
 * buffer state is applied. Validates the pending acquire/release points against
 * the pending buffer, posts protocol errors on failure (returns false and the
 * caller must abort the commit), and records the committed sync state. */
bool lws_syncobj_commit(struct lws_surface *surface);
/* Called when the wl_surface is destroyed: pending points are discarded and
 * the current commit loses its surface reference (an unreferenced release point
 * is signalled). The protocol object stays alive/inert until the client
 * destroys it. */
void lws_syncobj_surface_destroyed(struct lws_surface *surface);

/* Current committed sync state for the dmabuf on this surface (new ref). */
struct lws_sync_commit *lws_syncobj_surface_commit_ref(struct lws_surface *s);

struct lws_sync_commit *lws_sync_commit_ref(struct lws_sync_commit *c);
void lws_sync_commit_unref(struct lws_sync_commit *c);
/* Wait for the acquire timeline point (bounded; skipped if already waited or
 * handled by a parent compositor). */
bool lws_sync_commit_wait_acquire(struct lws_sync_commit *c, int64_t timeout_ns);
/* Signal the release timeline point (idempotent). */
bool lws_sync_commit_signal_release(struct lws_sync_commit *c);

/* Parent forwarding helpers: the nested backend imports these fds into a
 * parent that exposes wp_linux_drm_syncobj_v1 and sets the same points on the
 * parent GPU surface. */
bool lws_sync_commit_has_acquire(const struct lws_sync_commit *c);
bool lws_sync_commit_has_release(const struct lws_sync_commit *c);
int lws_sync_commit_acquire_fd(const struct lws_sync_commit *c);
int lws_sync_commit_release_fd(const struct lws_sync_commit *c);
uint64_t lws_sync_commit_acquire_point(const struct lws_sync_commit *c);
uint64_t lws_sync_commit_release_point(const struct lws_sync_commit *c);
bool lws_sync_commit_forwarded(const struct lws_sync_commit *c);
void lws_sync_commit_mark_forwarded(struct lws_sync_commit *c);

#endif
