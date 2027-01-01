/* Lws compositor core: lifecycle, event loop, globals, window/MRU
 * management, repaint, screenshots and recording.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"
#include "backend.h"
#include "dmabuf.h"
#include "extra_protocols.h"
#include "syncobj.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Internal to the core module (implemented in surface.c). */
void lws_compositor_global_init(struct lws *lws);

/* ---- wl_output global ----------------------------------------------------- */

static void output_release(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void output_resource_destroy(struct wl_resource *resource) {
  struct lws *lws = wl_resource_get_user_data(resource);
  if (!lws)
    return;
  struct wl_list *link = wl_resource_get_link(resource);
  if (link->next)
    wl_list_remove(link);
}

static const struct wl_output_interface output_impl = {
    .release = output_release,
};

static void output_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  struct lws *lws = data;
  if (!lws || !lws->display)
    return;
  int v = (int)version;
  if (v > 4)
    v = 4;
  if (v < 1)
    v = 1;
  struct wl_resource *res =
      wl_resource_create(client, &wl_output_interface, v, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &output_impl, lws,
                                 output_resource_destroy);
  wl_list_insert(&lws->output_resources, wl_resource_get_link(res));

  wl_output_send_geometry(res, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Lws",
                          "Lws display", WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                      lws->output.width > 0 ? lws->output.width : 1080,
                      lws->output.height > 0 ? lws->output.height : 570,
                      60000);
  if (v >= 2)
    wl_output_send_scale(res, 1);
  if (v >= 4) {
    wl_output_send_name(res, "LWS-1");
    wl_output_send_description(res, "Lws compositor output");
  }
  if (v >= 2)
    wl_output_send_done(res);
}

/* ---- repaint scheduling --------------------------------------------------- */

static void idle_repaint_cb(void *data) {
  struct lws *lws = data;
  if (!lws)
    return;
  lws->idle_repaint = NULL;
  lws_repaint_now(lws);
}

void lws_schedule_repaint(struct lws *lws) {
  if (!lws || lws->quitting || !lws->loop || !lws->display)
    return;
  lws->repaint_pending = true;
  if (lws->idle_repaint)
    return;
  lws->idle_repaint =
      wl_event_loop_add_idle(lws->loop, idle_repaint_cb, lws);
  if (!lws->idle_repaint)
    lws->repaint_pending = false;
}

#define LWS_MAX_DMABUF_VIEWS 32

/* Collect visible dmabuf surfaces (top-level and descendants, bottom first)
 * into output-space views and note whether any visible surface needs CPU
 * compositing. */
static void collect_visible_dmabufs(struct lws *lws, struct lws_surface *surface,
                                    int ox, int oy, bool is_top,
                                    struct lws_dmabuf_view *views,
                                    size_t *nviews, bool *has_cpu,
                                    bool *cpu_above_dmabuf, bool *seen_dmabuf,
                                    int depth) {
  if (!lws || !surface || surface->destroyed || depth > 16)
    return;
  if (surface->dmabuf && surface->dmabuf->nplanes > 0 && surface->dmabuf->fds[0] >= 0) {
    if (*nviews < LWS_MAX_DMABUF_VIEWS) {
      struct lws_dmabuf_buffer *b = surface->dmabuf;
      struct lws_dmabuf_view *v = &views[(*nviews)++];
      memset(v, 0, sizeof(*v));
      v->surface = surface;
      v->buffer = b;
      v->x = ox;
      v->y = oy;
      if (is_top) {
        v->width = lws->output.width;
        v->height = lws->output.height;
      } else {
        lws_viewport_size(surface, b->width, b->height, &v->width, &v->height);
      }
      lws_viewport_source(surface, b->width, b->height, &v->source_x,
                          &v->source_y, &v->source_width, &v->source_height);
    }
  } else if (surface->image || surface->has_content) {
    *has_cpu = true;
    /* Bottom-to-top traversal: if a CPU surface appears after a dmabuf surface,
     * it sits above the GPU content and needs real z-order composition. */
    if (*seen_dmabuf)
      *cpu_above_dmabuf = true;
  }
  if (surface->dmabuf)
    *seen_dmabuf = true;
  struct lws_subsurface *sub;
  wl_list_for_each(sub, &surface->children, link) {
    struct lws_surface *child = sub->surface;
    if (!child)
      continue;
    collect_visible_dmabufs(lws, child, ox + sub->x, oy + sub->y, false,
                            views, nviews, has_cpu, cpu_above_dmabuf,
                            seen_dmabuf, depth + 1);
  }
}

/* CPU-frame callbacks/presentation feedback for every non-dmabuf surface in
 * the visible tree. dmabuf surfaces are paced by the parent GPU frame
 * callback (lws_gpu_frame_done) instead. */
static void present_cpu_tree(struct lws *lws, struct lws_surface *surface) {
  if (!lws || !surface || surface->destroyed)
    return;
  if (!surface->dmabuf) {
    lws_surface_send_frame_callbacks(surface);
    lws_extra_present(lws, surface);
  }
  struct lws_subsurface *sub;
  wl_list_for_each(sub, &surface->children, link)
      present_cpu_tree(lws, sub->surface);
}

void lws_repaint_now(struct lws *lws) {
  if (!lws || !lws->output.pixels || lws->output.width <= 0 ||
      lws->output.height <= 0 || lws->output.stride <= 0)
    return;

  /* Called directly (record tick), cancel any queued idle repaint so we do
   * not paint twice. When called from idle_repaint_cb this is already NULL. */
  if (lws->idle_repaint) {
    wl_event_source_remove(lws->idle_repaint);
    lws->idle_repaint = NULL;
  }
  lws->repaint_pending = false;

  /* Update a hardware cursor plane before deciding what to compose; the
   * cursor is independent of the primary plane and of direct scanout. */
  if (lws->backend && lws->backend->update_cursor)
    lws->backend->update_cursor(lws->backend);

  struct lws_surface *visible = NULL;
  if (!lws->overview && lws->active && lws->active->mapped &&
      !lws->active->dead && lws->active->surface)
    visible = lws->active->surface;

  /* GPU pass-through: forward every visible dmabuf surface (top-level or
   * subsurface) to the parent compositor. This is what lets another nested
   * compositor run inside Lws and still reach the GPU through the chain. */
  struct lws_dmabuf_view views[LWS_MAX_DMABUF_VIEWS];
  size_t nviews = 0;
  bool has_cpu_child = false;
  bool cpu_above_dmabuf = false;
  bool seen_dmabuf = false;
  if (visible)
    collect_visible_dmabufs(lws, visible, 0, 0, true, views, &nviews,
                            &has_cpu_child, &cpu_above_dmabuf, &seen_dmabuf, 0);
  /* GPU subsurfaces are always above the parent CPU surface. If a dmabuf view
   * covers the whole output, the CPU canvas is completely hidden, so skip CPU
   * composition even when the top-level itself is a shm window (this is the
   * common nested-compositor chain: a shm window carrying a fullscreen GPU
   * subsurface). */
  bool full_cover = false;
  for (size_t i = 0; i < nviews; i++) {
    const struct lws_dmabuf_view *v = &views[i];
    if (v->x <= 0 && v->y <= 0 && v->x + v->width >= lws->output.width &&
        v->y + v->height >= lws->output.height) {
      full_cover = true;
      break;
    }
  }
  bool direct_backend = lws->backend && lws->backend->scanout_dmabufs;
  bool nested_gpu = lws->backend && lws->backend->sync_dmabufs;
  bool zorder_fallback = false;
  if (nested_gpu && cpu_above_dmabuf && nviews > 0) {
    /* GPU subsurfaces always render above the nested compositor's CPU canvas.
     * If the surface tree puts CPU content above a linear dmabuf, fall back to
     * software import for all dmabuf views so the CPU tree reproduces the
     * requested z-order. Tiled/compressed buffers cannot be read back, so they
     * keep the GPU path (documented limitation). */
    bool all_soft = true;
    for (size_t i = 0; i < nviews; i++)
      if (!lws_dmabuf_software_importable(views[i].buffer)) {
        all_soft = false;
        break;
      }
    if (all_soft) {
      zorder_fallback = true;
      if (!lws->zorder_fallback_logged) {
        lws_log(lws, "dmabuf: CPU content above linear GPU surface; falling "
                     "back to software composition for z-order");
        lws->zorder_fallback_logged = true;
      }
    }
  }
  if (!zorder_fallback)
    lws->zorder_fallback_logged = false;
  bool need_cpu = !visible || !visible->dmabuf || has_cpu_child;
  if (full_cover && !zorder_fallback)
    need_cpu = false;
  if (zorder_fallback) {
    /* Remove the parent GPU subsurfaces first, then materialize every linear
     * dmabuf view as a CPU image so the tree order (bottom-to-top) is honored. */
    if (lws->backend->sync_dmabufs)
      (void)lws->backend->sync_dmabufs(lws->backend, NULL, 0);
    for (size_t i = 0; i < nviews; i++)
      if (views[i].surface)
        (void)lws_surface_fallback_software(views[i].surface);
    need_cpu = true;
    full_cover = false;
  }
  if (direct_backend) {
    /* Direct KMS scanout is only possible for a single fullscreen top-level
     * dmabuf with no CPU content. Anything else falls back to software import
     * and CPU composition. */
    bool eligible = visible && nviews == 1 && full_cover && !has_cpu_child &&
                    visible->dmabuf == views[0].buffer &&
                    visible->parent == NULL;
    if (eligible &&
        lws->backend->scanout_dmabufs(lws->backend, views, nviews)) {
      lws->frames++;
      return;
    }
    for (size_t i = 0; i < nviews; i++)
      if (views[i].surface)
        (void)lws_surface_fallback_software(views[i].surface);
    need_cpu = true;
  }
  bool sync_ok = true;
  if (!zorder_fallback && lws->backend && lws->backend->sync_dmabufs)
    sync_ok = lws->backend->sync_dmabufs(lws->backend,
                                         nviews ? views : NULL, nviews);
  if (!sync_ok)
    need_cpu = true;

  if (need_cpu) {
    lws_render_frame(lws);
    if (visible)
      present_cpu_tree(lws, visible);
    else
      lws_extra_present(lws, NULL);
    lws_output_present(lws);
  }
  /* When every visible surface is a dmabuf, the CPU canvas is skipped and the
   * parent's GPU frame callback paces client frame callbacks (lws_gpu_frame_done). */
  lws->frames++;
}

/* ---- timers and signals --------------------------------------------------- */

static int clock_timer_cb(void *data) {
  struct lws *lws = data;
  if (!lws)
    return 0;
  lws_ui_second(lws);
  if (!lws->quitting && lws->clock_timer)
    wl_event_source_timer_update(lws->clock_timer, 250);
  return 0;
}

static int record_timer_cb(void *data) {
  struct lws *lws = data;
  if (!lws || lws->quitting)
    return 0;

  lws_repaint_now(lws);
  if (lws->record_dir && *lws->record_dir) {
    char *path = lws_strdup_printf("%s/frame-%06u.png", lws->record_dir,
                                   (unsigned)lws->record_index);
    if (path) {
      if (lws_capture_screenshot(lws, path))
        lws->record_index++;
      free(path);
    }
  }
  if (!lws->quitting && lws->record_timer) {
    int fps = lws->record_fps > 0 ? lws->record_fps : 30;
    int interval = 1000 / fps;
    if (interval < 1)
      interval = 1;
    wl_event_source_timer_update(lws->record_timer, interval);
  }
  return 0;
}

static int exit_timer_cb(void *data) {
  struct lws *lws = data;
  if (lws)
    lws_request_exit(lws, 0);
  return 0;
}

static int signal_cb(int signo, void *data) {
  struct lws *lws = data;
  if (!lws)
    return 0;
  if (signo == SIGUSR1) {
    if (lws->screenshot_path && *lws->screenshot_path)
      (void)lws_capture_screenshot(lws, lws->screenshot_path);
    return 0;
  }
  lws_request_exit(lws, 0);
  return 0;
}

/* ---- toplevel close fallback ---------------------------------------------- */

static void close_timer_cancel(struct lws_toplevel *t) {
  if (t && t->close_timer) {
    wl_event_source_remove(t->close_timer);
    t->close_timer = NULL;
  }
}

static void force_remove_toplevel(struct lws *lws, struct lws_toplevel *t) {
  if (!lws || !t)
    return;
  close_timer_cancel(t);
  t->dead = true;
  t->mapped = false;
  lws_xdg_toplevel_unmapped(t);
}

static int close_timer_cb(void *data) {
  struct lws_toplevel *t = data;
  if (!t)
    return 0;
  struct lws *lws = t->lws;
  struct wl_event_source *src = t->close_timer;
  t->close_timer = NULL;
  if (src)
    wl_event_source_remove(src);
  if (!lws)
    return 0;
  if (t->mapped || t->link.next) {
    t->dead = true;
    t->mapped = false;
    lws_xdg_toplevel_unmapped(t);
  }
  return 0;
}

void lws_close_toplevel(struct lws *lws, struct lws_toplevel *t,
                        bool send_close) {
  if (!lws || !t || t->lws != lws)
    return;
  if (t->dead || !t->mapped)
    return;
  if (t->closing) {
    if (!send_close)
      force_remove_toplevel(lws, t);
    return;
  }

  t->closing = true;
  if (send_close && t->xdg_toplevel && lws->loop) {
    xdg_toplevel_send_close(t->xdg_toplevel);
    if (!t->close_timer) {
      t->close_timer = wl_event_loop_add_timer(lws->loop, close_timer_cb, t);
      if (t->close_timer &&
          wl_event_source_timer_update(t->close_timer, 500) == 0)
        return;
      close_timer_cancel(t);
    } else {
      return;
    }
  }
  force_remove_toplevel(lws, t);
}

/* ---- task list ------------------------------------------------------------ */

int lws_task_count(struct lws *lws) {
  if (!lws)
    return 0;
  int count = 0;
  struct lws_toplevel *t;
  wl_list_for_each(t, &lws->toplevels, link) count++;
  return count;
}

struct lws_toplevel *lws_task_at(struct lws *lws, int index) {
  if (!lws || index < 0)
    return NULL;
  int i = 0;
  struct lws_toplevel *t;
  wl_list_for_each(t, &lws->toplevels, link) {
    if (i == index)
      return t;
    i++;
  }
  return NULL;
}

int lws_task_index(struct lws *lws, struct lws_toplevel *t) {
  if (!lws || !t)
    return -1;
  int i = 0;
  struct lws_toplevel *cur;
  wl_list_for_each(cur, &lws->toplevels, link) {
    if (cur == t)
      return i;
    i++;
  }
  return -1;
}

void lws_activate_toplevel(struct lws *lws, struct lws_toplevel *t) {
  if (!lws || !t || t->lws != lws)
    return;
  if (t->dead || !t->mapped || t->link.next == NULL)
    return;

  /* Leaving the overview happens before any focus refresh so the seat sees
   * the final state (t active, overview false). */
  if (lws->overview) {
    lws->overview = false;
    lws->selected = NULL;
    lws->scroll = 0.0;
  }

  struct lws_toplevel *old = lws->active;
  if (lws->toplevels.next != &t->link) {
    wl_list_remove(&t->link);
    wl_list_insert(&lws->toplevels, &t->link);
  }
  lws->active = t;

  if (lws->quitting)
    return;

  if (old && old != t && old->mapped && !old->dead && old->xdg_toplevel)
    lws_xdg_toplevel_send_configure(old, false, true);
  lws_xdg_toplevel_send_configure(t, true, true);
  lws_focus_refresh(lws);
  lws_ui_task_changed(lws, t);
  lws_schedule_repaint(lws);
}

/* ---- lifecycle ------------------------------------------------------------ */

const char *lws_socket_path(const struct lws *lws) {
  return lws ? lws->socket_path : NULL;
}

void lws_request_exit(struct lws *lws, int code) {
  if (!lws || lws->quitting)
    return;
  lws->quitting = true;
  lws->running = false;
  lws->exit_code = code;
  if (lws->display)
    wl_display_terminate(lws->display);
}

bool lws_capture_screenshot(struct lws *lws, const char *path) {
  if (!lws || !path || !*path)
    return false;
  if (!lws->output.pixels || lws->output.width <= 0 ||
      lws->output.height <= 0)
    return false;
  if (lws->backend && lws->backend->capture_prepare)
    lws->backend->capture_prepare(lws->backend);
  bool ok = lws_render_capture(lws, path);
  if (!ok)
    lws_log(lws, "screenshot: failed to write %s", path);
  return ok;
}

static void lws_destroy_common(struct lws *lws, bool destroy_seat) {
  if (!lws)
    return;
  lws->quitting = true;
  lws->running = false;
  struct wl_display *display = lws->display;
  if (lws->backend) {
    if (lws->backend->detach)
      lws->backend->detach(lws->backend);
    lws->backend = NULL;
  }

  if (display) {
    if (lws->idle_repaint) {
      wl_event_source_remove(lws->idle_repaint);
      lws->idle_repaint = NULL;
    }
    if (lws->clock_timer) {
      wl_event_source_remove(lws->clock_timer);
      lws->clock_timer = NULL;
    }
    if (lws->record_timer) {
      wl_event_source_remove(lws->record_timer);
      lws->record_timer = NULL;
    }
    if (lws->exit_timer) {
      wl_event_source_remove(lws->exit_timer);
      lws->exit_timer = NULL;
    }
    for (int i = 0; i < 4; i++) {
      if (lws->signal_sources[i]) {
        wl_event_source_remove(lws->signal_sources[i]);
        lws->signal_sources[i] = NULL;
      }
    }
  }

  lws_input_destroy(lws);
  lws_control_destroy(lws);
  if (destroy_seat)
    lws_seat_destroy(lws);

  if (display)
    wl_display_destroy_clients(display);

  /* Defensive cleanup. Normally all clients' resources are gone and these
   * lists are empty; do not touch resource pointers here. */
  struct lws_toplevel *t, *tn;
  wl_list_for_each_safe(t, tn, &lws->toplevels, link) {
    if (t->close_timer) {
      wl_event_source_remove(t->close_timer);
      t->close_timer = NULL;
    }
    if (t->link.next)
      wl_list_remove(&t->link);
    if (t->surface) {
      if (t->surface->toplevel == t)
        t->surface->toplevel = NULL;
      t->surface = NULL;
    }
    if (t->icon) {
      lws_icon_unref(t->icon);
      t->icon = NULL;
    }
    if (t->pending_icon) {
      lws_icon_unref(t->pending_icon);
      t->pending_icon = NULL;
    }
    free(t->title);
    free(t->app_id);
    free(t->pending_title);
    free(t->pending_app_id);
    free(t);
  }
  struct lws_surface *s, *sn;
  wl_list_for_each_safe(s, sn, &lws->surfaces, link) {
    wl_list_remove(&s->link);
    lws_syncobj_surface_destroyed(s);
    free(s->image);
    free(s);
  }
  struct lws_icon *ic, *icn;
  wl_list_for_each_safe(ic, icn, &lws->icons, link) {
    wl_list_remove(&ic->link);
    struct lws_icon_entry *e, *en;
    wl_list_for_each_safe(e, en, &ic->entries, link) {
      wl_list_remove(&e->link);
      free(e->pixels);
      free(e);
    }
    free(ic->name);
    free(ic);
  }

  lws_dmabuf_destroy(lws);
  lws_syncobj_destroy(lws);
  lws_extra_protocols_destroy(lws);
  lws_data_device_destroy(lws);
  lws_pointer_ext_destroy(lws);
  lws_screencopy_destroy(lws);
  lws_output_destroy(lws);
  if (display)
    wl_display_destroy(display);

  free(lws->runtime_dir);
  free(lws->socket_path);
  free(lws->control_path);
  free(lws->screenshot_path);
  free(lws->record_dir);
  free(lws);
}

static void close_platform_fds(const struct lws_platform *platform,
                               bool listen_attached, bool input_started,
                               bool control_started) {
  if (!platform)
    return;
  if (!input_started) {
    for (int i = 0; i < platform->input_count && i < LWS_MAX_INPUTS; i++) {
      if (platform->input_fds[i] >= 0)
        close(platform->input_fds[i]);
    }
  }
  if (!control_started && platform->control_fd >= 0)
    close(platform->control_fd);
  if (!listen_attached && platform->listen_fd >= 0)
    close(platform->listen_fd);
}

struct lws *lws_create(const struct lws_config *config,
                       const struct lws_platform *platform) {
  if (!config) {
    close_platform_fds(platform, false, false, false);
    return NULL;
  }

  struct lws *lws = calloc(1, sizeof(*lws));
  if (!lws) {
    close_platform_fds(platform, false, false, false);
    return NULL;
  }

  bool seat_started = false;
  lws->config = *config;
  lws->record_fps = config->record_fps > 0 ? config->record_fps : 30;
  if (lws->record_fps > 120)
    lws->record_fps = 120;
  lws->config.record_fps = lws->record_fps;

  wl_list_init(&lws->toplevels);
  wl_list_init(&lws->surfaces);
  wl_list_init(&lws->icons);
  wl_list_init(&lws->output_resources);
  wl_list_init(&lws->keyboard_resources);
  wl_list_init(&lws->pointer_resources);
  wl_list_init(&lws->touch_resources);
  wl_list_init(&lws->control_clients);
  lws->backend = platform ? platform->backend : NULL;

  lws->runtime_dir = lws_strdup(
      (config->runtime_dir && *config->runtime_dir) ? config->runtime_dir
                                                    : "");
  if (config->socket_path && *config->socket_path) {
    lws->socket_path = lws_strdup(config->socket_path);
  } else {
    const char *name = (config->socket_name && *config->socket_name)
                           ? config->socket_name
                           : "wayland-0";
    if (strchr(name, '/')) {
      lws->socket_path = lws_strdup(name);
    } else {
      const char *dir = (config->runtime_dir && *config->runtime_dir)
                            ? config->runtime_dir
                            : ".";
      lws->socket_path = lws_strdup_printf("%s/%s", dir, name);
    }
  }
  if (config->control_path && *config->control_path) {
    lws->control_path = lws_strdup(config->control_path);
  } else if (config->control && *config->control) {
    lws->control_path = lws_strdup(config->control);
  }
  if (config->screenshot && *config->screenshot)
    lws->screenshot_path = lws_strdup(config->screenshot);
  if (config->record_dir && *config->record_dir)
    lws->record_dir = lws_strdup(config->record_dir);
  if (!lws->runtime_dir || !lws->socket_path)
    goto fail;

  lws->display = wl_display_create();
  if (!lws->display)
    goto fail;
  lws->loop = wl_display_get_event_loop(lws->display);
  if (!lws->loop)
    goto fail;

  if (wl_display_init_shm(lws->display) < 0)
    goto fail;

  if (!lws_output_init(lws))
    goto fail;
  lws->config.width = lws->output.width;
  lws->config.height = lws->output.height;

  lws_compositor_global_init(lws);
  if (!lws->wl_compositor)
    goto fail;

  lws->wl_output = wl_global_create(lws->display, &wl_output_interface, 4,
                                    lws, output_bind);
  if (!lws->wl_output)
    goto fail;

  lws_xdg_init(lws);
  if (!lws->xdg_wm_base || !lws->xdg_icon_manager ||
      !lws->xdg_decoration_manager)
    goto fail;

  /* The seat creates and owns the wl_seat global. */
  seat_started = true;
  lws_seat_init(lws);
  if (!lws->wl_seat)
    goto fail;

  /* Standard protocol globals. dmabuf is only advertised when the display
   * backend can hand GPU buffers through to a parent compositor. */
  lws_subcompositor_init(lws);
  lws_viewporter_init(lws);
  lws_extra_protocols_init(lws);
  lws_dmabuf_init(lws);
  lws_syncobj_init(lws);
  lws_data_device_init(lws);
  lws_pointer_ext_init(lws);
  lws_screencopy_init(lws);

  bool input_started = false;
  bool control_started = false;
  bool listen_attached = false;

  if (platform) {
    const int input_count =
        platform->input_count < 0
            ? 0
            : (platform->input_count > LWS_MAX_INPUTS ? LWS_MAX_INPUTS
                                                      : platform->input_count);
    if (input_count > 0) {
      if (!lws_input_init(lws, platform->input_fds, input_count)) {
        /* lws_input_init only fails before taking any fd. */
        close_platform_fds(platform, false, false, false);
        lws_destroy_common(lws, true);
        return NULL;
      }
      input_started = true;
    }

    if (platform->control_fd >= 0) {
      if (!lws_control_init(lws, platform->control_fd)) {
        /* lws_control_init does not own the fd on failure; close_platform_fds
         * closes it (control_started is still false). */
        close_platform_fds(platform, false, input_started, false);
        lws_destroy_common(lws, true);
        return NULL;
      }
      control_started = true;
    }

    if (platform->listen_fd < 0) {
      close_platform_fds(platform, false, input_started, control_started);
      lws_destroy_common(lws, true);
      return NULL;
    }
    if (wl_display_add_socket_fd(lws->display, platform->listen_fd) < 0) {
      close(platform->listen_fd);
      close_platform_fds(platform, true, input_started, control_started);
      lws_destroy_common(lws, true);
      return NULL;
    }
    listen_attached = true;
  }
  (void)input_started;
  (void)control_started;
  (void)listen_attached;

  /* Let the display backend register its fd and start forwarding input. This
   * happens after the seat/input machinery exists and before the first frame. */
  if (lws->backend && lws->backend->attach) {
    if (!lws->backend->attach(lws->backend, lws)) {
      lws_destroy_common(lws, seat_started);
      return NULL;
    }
  }

  /* Clock timer: 250 ms polling lets lws_ui_second update once per second and
   * schedule an overview repaint only when the text changes. */
  lws->clock_timer =
      wl_event_loop_add_timer(lws->loop, clock_timer_cb, lws);
  if (lws->clock_timer)
    wl_event_source_timer_update(lws->clock_timer, 250);

  if (lws->config.exit_after > 0) {
    lws->exit_timer =
        wl_event_loop_add_timer(lws->loop, exit_timer_cb, lws);
    if (lws->exit_timer) {
      int64_t ms = (int64_t)lws->config.exit_after * 1000;
      if (ms > INT_MAX)
        ms = INT_MAX;
      if (ms < 1)
        ms = 1;
      wl_event_source_timer_update(lws->exit_timer, (int)ms);
    }
  }

  if (lws->record_dir) {
    lws_mkdir_p(lws->record_dir, 0755);
    lws->record_timer =
        wl_event_loop_add_timer(lws->loop, record_timer_cb, lws);
    if (lws->record_timer) {
      int interval = 1000 / lws->record_fps;
      if (interval < 1)
        interval = 1;
      wl_event_source_timer_update(lws->record_timer, interval);
    }
  }

  static const int signals[4] = {SIGINT, SIGTERM, SIGUSR1, SIGHUP};
  for (int i = 0; i < 4; i++) {
    lws->signal_sources[i] =
        wl_event_loop_add_signal(lws->loop, signals[i], signal_cb, lws);
  }

  /* Fill clock_text/date_text before the first frame. */
  lws_ui_second(lws);
  lws_schedule_repaint(lws);
  return lws;

fail:
  lws->quitting = true;
  close_platform_fds(platform, false, false, false);
  lws_destroy_common(lws, seat_started);
  return NULL;
}

int lws_run(struct lws *lws) {
  if (!lws || !lws->display)
    return 1;
  lws->exit_code = 0;
  if (!lws->quitting) {
    lws->running = true;
    wl_display_run(lws->display);
    lws->running = false;
  }
  return lws->exit_code;
}

void lws_gpu_frame_done(struct lws *lws, struct lws_surface *surface) {
  if (!lws || !surface || surface->destroyed)
    return;
  if (!lws_surface_visible(surface))
    return;
  lws_surface_send_frame_callbacks(surface);
  lws_extra_present(lws, surface);
  /* A full-output GPU subsurface can hide the CPU underlay, in which case the
   * parent shm surface receives no CPU presentation. Pace those non-dmabuf
   * surfaces from the same parent GPU frame so nested compositors do not
   * starve their shm frame callbacks. */
  if (lws->active && lws->active->surface)
    present_cpu_tree(lws, lws->active->surface);
}

void lws_destroy(struct lws *lws) {
  if (!lws)
    return;
  lws->quitting = true;
  lws->running = false;
  if (lws->screenshot_path && *lws->screenshot_path && lws->output.pixels &&
      lws->output.width > 0 && lws->output.height > 0)
    (void)lws_capture_screenshot(lws, lws->screenshot_path);
  lws_destroy_common(lws, true);
}
