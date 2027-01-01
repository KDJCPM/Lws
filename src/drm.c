/* Standard DRM/KMS output backend for Lws.
 *
 * Lws is a standard Wayland compositor: this backend drives one connector and
 * CRTC through the kernel's KMS API using libdrm and dumb scanout buffers. It
 * opens the card node named by --drm-device (default /dev/dri/card0), becomes
 * DRM master, selects a connector and mode, modesets with atomic KMS when the
 * driver supports it (legacy drmModeSetCrtc otherwise), and presents frames
 * through page flips. It never stops another display stack: when another
 * compositor or Android's HWC/SurfaceFlinger already holds DRM master, open()
 * reports the error and the caller can use --nested or --no-output.
 *
 * Buffering: two dumb buffers are used. At most one page flip is in flight. A
 * present() that arrives while a flip is pending is copied into st->stage and
 * coalesced; the flip-complete event copies that staged frame into the buffer
 * that just stopped scanning out and submits the next flip. The buffer
 * currently scanning out is therefore never written.
 *
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"

#include "dmabuf.h"
#include "lws.h"
#include "syncobj.h"

#include <ctype.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define DRM_BACKEND_BUFFERS 2
#define DRM_STATE_MAGIC 0x4c575344u /* "LWSD" */
#define DRM_REFRESH_TOLERANCE 1.0   /* Hz; 59.94 and 60 modes are equivalent */
#define DRM_MAX_MODES_LOGGED 32
#define DRM_MAX_OUTPUT_DIM 16384
#define DRM_MAX_OUTPUT_PIXELS (8192LL * 8192LL)

#define DRM_DEFAULT_DEVICE "/dev/dri/card0"

struct drm_buffer {
  uint32_t handle; /* dumb buffer GEM handle */
  uint32_t fb_id;  /* DRM framebuffer id */
  uint32_t pitch;  /* bytes per row, from the kernel */
  uint64_t size;   /* mapping length in bytes */
  void *map;       /* mmap of the dumb buffer */
};

/* Property names we look up on connectors, CRTCs and planes. The first group
 * is shared by planes and the CRTC, the last three are the connector/CRTC
 * modeset properties. Missing properties are recorded as found == false. */
enum drm_prop_index {
  DRM_PROP_FB_ID = 0,
  DRM_PROP_CRTC_ID,
  DRM_PROP_SRC_X,
  DRM_PROP_SRC_Y,
  DRM_PROP_SRC_W,
  DRM_PROP_SRC_H,
  DRM_PROP_CRTC_X,
  DRM_PROP_CRTC_Y,
  DRM_PROP_CRTC_W,
  DRM_PROP_CRTC_H,
  DRM_PROP_TYPE,
  DRM_PROP_ACTIVE,
  DRM_PROP_MODE_ID,
  DRM_PROP_COUNT
};

struct drm_prop {
  uint32_t id;
  uint64_t value;
  bool found;
};

static const char *const drm_prop_names[DRM_PROP_COUNT] = {
    [DRM_PROP_FB_ID] = "FB_ID",
    [DRM_PROP_CRTC_ID] = "CRTC_ID",
    [DRM_PROP_SRC_X] = "SRC_X",
    [DRM_PROP_SRC_Y] = "SRC_Y",
    [DRM_PROP_SRC_W] = "SRC_W",
    [DRM_PROP_SRC_H] = "SRC_H",
    [DRM_PROP_CRTC_X] = "CRTC_X",
    [DRM_PROP_CRTC_Y] = "CRTC_Y",
    [DRM_PROP_CRTC_W] = "CRTC_W",
    [DRM_PROP_CRTC_H] = "CRTC_H",
    [DRM_PROP_TYPE] = "type",
    [DRM_PROP_ACTIVE] = "ACTIVE",
    [DRM_PROP_MODE_ID] = "MODE_ID",
};

struct drm_direct {
  bool active;
  uint32_t fb_id;
  uint32_t gem_handle;
  int width, height;
  struct lws_dmabuf_buffer *dmabuf; /* acquired backend reference */
  struct lws_sync_commit *sync;     /* explicit-sync points for this buffer */
  struct lws_surface *surface;      /* owner, cleared on surface destruction */
};

struct drm_state {
  uint32_t magic;
  struct lws *lws;              /* set while attached */
  struct wl_event_source *source;
  const char *device;           /* config string or DRM_DEFAULT_DEVICE */
  int fd;
  bool verbose;
  bool master;                  /* drmSetMaster succeeded */
  bool atomic;                  /* atomic KMS available (client cap accepted) */
  bool atomic_used;             /* initial modeset went through atomic KMS */
  bool fatal;                   /* DRM device unusable; present returns false */

  uint32_t connector_id;
  uint32_t encoder_id;
  uint32_t crtc_id;
  int crtc_index;               /* index into drmModeRes.crtcs */
  uint32_t primary_plane;
  int width, height;
  drmModeModeInfo mode;

  struct drm_buffer buffers[DRM_BACKEND_BUFFERS];
  int front;                    /* buffer scanning out, or -1 */
  int pending;                  /* buffer targeted by the in-flight flip, or -1 */
  bool flip_pending;

  uint32_t *stage;              /* newest canvas while a flip is in flight */
  bool stage_valid;
  bool size_mismatch_logged;

  uint64_t flips;               /* completed flips, for rate-limited logging */

  /* Direct KMS scanout of a fullscreen top-level dmabuf. `direct` is the
   * desired/current primary-plane buffer, `retiring` the previous one that may
   * still scan out until the in-flight flip completes, `pending_direct` marks
   * an in-flight flip targeting `direct`. */
  struct drm_direct direct;
  struct drm_direct retiring;
  bool pending_direct;
  bool direct_fallback_logged;
  uint64_t direct_flips;

  /* Hardware cursor plane (used while a direct-scanout buffer is on screen). */
  struct {
    bool ready;
    bool shown;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
    void *map;
    int width, height, hot_x, hot_y;
    int last_x, last_y;
  } cursor;
};

/* ---- logging ------------------------------------------------------------- */

static void drm_log(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
static void drm_log(const char *fmt, ...) {
  va_list args;
  fputs("lws: drm: ", stderr);
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
  fflush(stderr);
}

static void drm_dbg(const struct drm_state *st, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void drm_dbg(const struct drm_state *st, const char *fmt, ...) {
  if (!st || !st->verbose)
    return;
  va_list args;
  fputs("lws: drm: ", stderr);
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
  fflush(stderr);
}

/* libdrm's mode functions return negative errno values, while a few wrappers
 * (drmSetMaster, drmModeSetCrtc, ...) return -1 with errno set. Normalise. */
static int drm_ret_errno(int ret) {
  if (ret >= 0)
    return 0;
  if (ret < -1)
    return -ret;
  int e = errno;
  return e > 0 ? e : EIO;
}

/* ---- small string helpers (avoid non-portable strcasestr) ----------------- */

static bool drm_str_ieq(const char *a, const char *b) {
  if (!a || !b)
    return false;
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool drm_contains_ci(const char *haystack, const char *needle) {
  if (!haystack || !needle)
    return false;
  if (!*needle)
    return true;
  size_t nlen = strlen(needle);
  for (const char *p = haystack; *p; p++) {
    size_t i = 0;
    while (i < nlen && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
      i++;
    if (i == nlen)
      return true;
  }
  return false;
}

/* ---- DRM property helpers ------------------------------------------------- */

static void drm_object_props(int fd, uint32_t object_id, uint32_t object_type,
                             struct drm_prop out[DRM_PROP_COUNT]) {
  for (int i = 0; i < DRM_PROP_COUNT; i++) {
    out[i].id = 0;
    out[i].value = 0;
    out[i].found = false;
  }
  drmModeObjectPropertiesPtr oprops =
      drmModeObjectGetProperties(fd, object_id, object_type);
  if (!oprops)
    return;
  int remaining = DRM_PROP_COUNT;
  for (uint32_t i = 0; i < oprops->count_props && remaining > 0; i++) {
    drmModePropertyPtr prop = drmModeGetProperty(fd, oprops->props[i]);
    if (!prop)
      continue;
    for (int j = 0; j < DRM_PROP_COUNT; j++) {
      if (!out[j].found && strcmp(prop->name, drm_prop_names[j]) == 0) {
        out[j].id = prop->prop_id;
        out[j].value = oprops->prop_values[i];
        out[j].found = true;
        remaining--;
        break;
      }
    }
    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(oprops);
}

/* Add a property when present, silently skip it when the driver does not
 * expose it (optional properties), and report allocation failures. */
static bool drm_atomic_add(drmModeAtomicReqPtr req, uint32_t object_id,
                           const struct drm_prop *prop, uint64_t value) {
  if (!prop->found)
    return true;
  if (object_id == 0 || prop->id == 0)
    return false;
  return drmModeAtomicAddProperty(req, object_id, prop->id, value) >= 0;
}

/* ---- connector / mode / CRTC selection ----------------------------------- */

static void drm_connector_name(const drmModeConnector *conn, char *buf,
                               size_t size) {
  if (!buf || size == 0)
    return;
  const char *type =
      conn ? drmModeGetConnectorTypeName(conn->connector_type) : NULL;
  if (!type || !*type)
    type = "Unknown";
  snprintf(buf, size, "%s-%u", type,
           conn ? (unsigned)conn->connector_type_id : 0u);
}

static bool drm_connector_connected(const drmModeConnector *conn) {
  return conn && conn->connection == DRM_MODE_CONNECTED;
}

static bool drm_connector_has_modes(const drmModeConnector *conn) {
  return conn && conn->count_modes > 0 && conn->modes != NULL;
}

static bool drm_mode_preferred(const drmModeModeInfo *mode) {
  return (mode->type & DRM_MODE_TYPE_PREFERRED) != 0;
}

/* Refresh rate in Hz. The kernel normally fills vrefresh; fall back to the
 * timing calculation for modes that leave it at zero. */
static double drm_mode_refresh(const drmModeModeInfo *mode) {
  if (mode->vrefresh > 0)
    return (double)mode->vrefresh;
  if (mode->clock > 0 && mode->htotal > 0 && mode->vtotal > 0) {
    double den = (double)mode->htotal * (double)mode->vtotal;
    return (double)mode->clock * 1000.0 / den;
  }
  return 0.0;
}

static void drm_mode_desc(const drmModeModeInfo *mode, char *buf, size_t size) {
  if (!buf || size == 0)
    return;
  unsigned refresh = mode->vrefresh;
  if (refresh == 0) {
    double rate = drm_mode_refresh(mode);
    if (rate > 0.0)
      refresh = (unsigned)(rate + 0.5);
  }
  snprintf(buf, size, "%ux%u@%u%s", (unsigned)mode->hdisplay,
           (unsigned)mode->vdisplay, refresh,
           drm_mode_preferred(mode) ? " (preferred)" : "");
}

static void drm_log_connectors(struct drm_state *st, const drmModeRes *res) {
  drm_log("connectors on %s:", st->device);
  for (int i = 0; i < res->count_connectors; i++) {
    drmModeConnectorPtr conn =
        drmModeGetConnector(st->fd, res->connectors[i]);
    if (!conn)
      continue;
    char name[64];
    drm_connector_name(conn, name, sizeof(name));
    const char *state = "unknown";
    if (conn->connection == DRM_MODE_CONNECTED)
      state = "connected";
    else if (conn->connection == DRM_MODE_DISCONNECTED)
      state = "disconnected";
    drm_log("  %s: %s, %d mode%s", name, state, conn->count_modes,
            conn->count_modes == 1 ? "" : "s");
    drmModeFreeConnector(conn);
  }
}

static void drm_log_modes(const drmModeConnector *conn, const char *conn_name) {
  drm_log("modes on %s:", conn_name);
  int limit = conn->count_modes < DRM_MAX_MODES_LOGGED
                  ? conn->count_modes
                  : DRM_MAX_MODES_LOGGED;
  for (int i = 0; i < limit; i++) {
    char desc[96];
    drm_mode_desc(&conn->modes[i], desc, sizeof(desc));
    drm_log("  %s", desc);
  }
  if (conn->count_modes > limit)
    drm_log("  ... (%d more)", conn->count_modes - limit);
}

static bool drm_parse_positive_int(const char **cursor, int *out) {
  const char *p = *cursor;
  if (!p || !isdigit((unsigned char)*p))
    return false;
  errno = 0;
  char *end = NULL;
  long value = strtol(p, &end, 10);
  if (end == p || errno != 0 || value <= 0 || value > 100000)
    return false;
  *cursor = end;
  *out = (int)value;
  return true;
}

/* Parse "WxH" or "WxH@R" (R may be fractional, e.g. 59.94). */
static bool drm_parse_mode_spec(const char *spec, int *width, int *height,
                                double *rate, bool *has_rate) {
  if (!spec || !*spec || !width || !height || !rate || !has_rate)
    return false;
  const char *p = spec;
  *has_rate = false;
  if (!drm_parse_positive_int(&p, width))
    return false;
  if (*p != 'x' && *p != 'X')
    return false;
  p++;
  if (!drm_parse_positive_int(&p, height))
    return false;
  if (*p == '@') {
    p++;
    errno = 0;
    char *end = NULL;
    double value = strtod(p, &end);
    if (end == p || errno != 0 || !(value > 0.0) || value > 1000.0)
      return false;
    *rate = value;
    *has_rate = true;
    p = end;
  }
  while (*p == ' ' || *p == '\t')
    p++;
  return *p == '\0';
}

/* Pick a connector. An explicit --drm-connector is matched by exact name
 * first and then by case-insensitive substring; it may name a connector whose
 * connection state is unknown, as long as it exposes modes. Without an
 * explicit connector only connected connectors with modes are considered, with
 * DSI/eDP/LVDS names preferred. */
static bool drm_pick_connector(struct drm_state *st, const drmModeRes *res,
                               const char *want, drmModeConnectorPtr *out,
                               char *out_name, size_t out_name_size) {
  const int count = res->count_connectors;
  drmModeConnectorPtr *conns =
      calloc((size_t)count, sizeof(*conns));
  if (!conns) {
    drm_log("out of memory");
    return false;
  }
  for (int i = 0; i < count; i++)
    conns[i] = drmModeGetConnector(st->fd, res->connectors[i]);

  int chosen = -1;
  if (want && *want) {
    char first_match[64] = {0};
    bool any_match = false;
    int best_any = -1;
    int best_connected = -1;
    for (int pass = 0; pass < 2 && best_any < 0; pass++) {
      for (int i = 0; i < count; i++) {
        if (!conns[i])
          continue;
        char name[64];
        drm_connector_name(conns[i], name, sizeof(name));
        bool match =
            pass == 0 ? drm_str_ieq(name, want) : drm_contains_ci(name, want);
        if (!match)
          continue;
        any_match = true;
        if (!first_match[0])
          snprintf(first_match, sizeof(first_match), "%s", name);
        if (!drm_connector_has_modes(conns[i]))
          continue;
        if (best_any < 0)
          best_any = i;
        if (drm_connector_connected(conns[i]) && best_connected < 0)
          best_connected = i;
      }
      if (best_any >= 0)
        chosen = best_connected >= 0 ? best_connected : best_any;
    }
    if (chosen < 0) {
      if (any_match) {
        drm_log("connector '%s' matched %s, but it exposes no modes; cannot "
                "drive it",
                want, first_match);
      } else {
        drm_log("no connector on %s matches '%s'", st->device, want);
      }
      drm_log_connectors(st, res);
    }
  } else {
    int best_score = -1;
    for (int i = 0; i < count; i++) {
      if (!conns[i] || !drm_connector_connected(conns[i]) ||
          !drm_connector_has_modes(conns[i]))
        continue;
      char name[64];
      drm_connector_name(conns[i], name, sizeof(name));
      int score = 0;
      if (drm_contains_ci(name, "dsi"))
        score = 3;
      else if (drm_contains_ci(name, "edp"))
        score = 2;
      else if (drm_contains_ci(name, "lvds"))
        score = 1;
      if (score > best_score) {
        best_score = score;
        chosen = i;
      }
    }
    if (chosen < 0) {
      drm_log("no connected connector with modes on %s", st->device);
      drm_log_connectors(st, res);
    }
  }

  bool ok = false;
  if (chosen >= 0) {
    drmModeConnectorPtr keep = conns[chosen];
    drm_connector_name(keep, out_name, out_name_size);
    for (int i = 0; i < count; i++)
      if (i != chosen && conns[i])
        drmModeFreeConnector(conns[i]);
    *out = keep;
    ok = true;
  } else {
    for (int i = 0; i < count; i++)
      if (conns[i])
        drmModeFreeConnector(conns[i]);
  }
  free(conns);
  return ok;
}

static bool drm_pick_mode(struct drm_state *st, const drmModeConnector *conn,
                          const char *conn_name, const char *want,
                          drmModeModeInfo *out) {
  (void)st;
  if (!drm_connector_has_modes(conn)) {
    drm_log("connector %s exposes no modes", conn_name);
    return false;
  }

  if (want && *want) {
    int req_w = 0, req_h = 0;
    double req_rate = 0.0;
    bool has_rate = false;
    if (!drm_parse_mode_spec(want, &req_w, &req_h, &req_rate, &has_rate)) {
      drm_log("invalid --drm-mode '%s': expected WxH or WxH@R (for example "
              "1920x1080 or 1920x1080@60)",
              want);
      return false;
    }
    int best = -1;
    double best_diff = 0.0;
    for (int i = 0; i < conn->count_modes; i++) {
      const drmModeModeInfo *mode = &conn->modes[i];
      if ((int)mode->hdisplay != req_w || (int)mode->vdisplay != req_h)
        continue;
      if (has_rate) {
        double rate = drm_mode_refresh(mode);
        if (rate <= 0.0)
          continue;
        double diff = rate - req_rate;
        if (diff < 0.0)
          diff = -diff;
        if (diff > DRM_REFRESH_TOLERANCE)
          continue;
        bool better = false;
        if (best < 0) {
          better = true;
        } else if (diff < best_diff - 1e-4) {
          better = true;
        } else if (diff <= best_diff + 1e-4 && drm_mode_preferred(mode) &&
                   !drm_mode_preferred(&conn->modes[best])) {
          better = true;
        }
        if (better) {
          best = i;
          best_diff = diff;
        }
      } else {
        /* No refresh requested: prefer the preferred mode, else the fastest
         * mode with this geometry. */
        bool better = false;
        if (best < 0) {
          better = true;
        } else if (drm_mode_preferred(mode) &&
                   !drm_mode_preferred(&conn->modes[best])) {
          better = true;
        } else if (!drm_mode_preferred(mode) &&
                   !drm_mode_preferred(&conn->modes[best]) &&
                   drm_mode_refresh(mode) >
                       drm_mode_refresh(&conn->modes[best])) {
          better = true;
        }
        if (better)
          best = i;
      }
    }
    if (best < 0) {
      drm_log("mode '%s' is not available on connector %s", want, conn_name);
      drm_log_modes(conn, conn_name);
      return false;
    }
    *out = conn->modes[best];
    return true;
  }

  int best = -1;
  for (int i = 0; i < conn->count_modes; i++) {
    if (drm_mode_preferred(&conn->modes[i])) {
      best = i;
      break;
    }
  }
  if (best < 0)
    best = 0; /* first mode */
  *out = conn->modes[best];
  return true;
}

static bool drm_crtc_for_encoder(int fd, const drmModeRes *res,
                                 uint32_t encoder_id, uint32_t *crtc_out,
                                 uint32_t *encoder_out) {
  if (encoder_id == 0)
    return false;
  drmModeEncoderPtr enc = drmModeGetEncoder(fd, encoder_id);
  if (!enc)
    return false;
  uint32_t crtc = 0;
  if (enc->crtc_id != 0) {
    for (int i = 0; i < res->count_crtcs; i++) {
      if (res->crtcs[i] == enc->crtc_id) {
        crtc = enc->crtc_id;
        break;
      }
    }
  }
  if (crtc == 0 && enc->possible_crtcs != 0) {
    for (int i = 0; i < res->count_crtcs && i < 32; i++) {
      if (enc->possible_crtcs & (1u << i)) {
        crtc = res->crtcs[i];
        break;
      }
    }
  }
  if (crtc != 0) {
    *crtc_out = crtc;
    *encoder_out = enc->encoder_id;
  }
  drmModeFreeEncoder(enc);
  return crtc != 0;
}

static bool drm_pick_crtc(struct drm_state *st, const drmModeRes *res,
                          const drmModeConnector *conn, uint32_t *crtc_out,
                          uint32_t *encoder_out, int *crtc_index_out) {
  uint32_t crtc = 0;
  uint32_t encoder = 0;
  if (conn->encoder_id != 0)
    drm_crtc_for_encoder(st->fd, res, conn->encoder_id, &crtc, &encoder);
  if (crtc == 0) {
    for (int i = 0; i < conn->count_encoders && crtc == 0; i++) {
      uint32_t id = conn->encoders ? conn->encoders[i] : 0;
      if (id == 0 || id == conn->encoder_id)
        continue;
      drm_crtc_for_encoder(st->fd, res, id, &crtc, &encoder);
    }
  }
  if (crtc == 0) {
    /* Last resort: any encoder with a usable CRTC. The kernel still validates
     * that the connector can be driven by it. */
    for (int i = 0; i < res->count_encoders && crtc == 0; i++) {
      if (res->encoders[i] == conn->encoder_id)
        continue;
      drm_crtc_for_encoder(st->fd, res, res->encoders[i], &crtc, &encoder);
    }
  }
  if (crtc == 0) {
    drm_log("connector id %u has no usable encoder/CRTC",
            (unsigned)conn->connector_id);
    return false;
  }
  int index = -1;
  for (int i = 0; i < res->count_crtcs; i++) {
    if (res->crtcs[i] == crtc) {
      index = i;
      break;
    }
  }
  if (index < 0) {
    drm_log("CRTC %u is not in the device's CRTC list", (unsigned)crtc);
    return false;
  }
  *crtc_out = crtc;
  *encoder_out = encoder;
  *crtc_index_out = index;
  return true;
}

/* ---- dumb buffers --------------------------------------------------------- */

static void drm_buffer_release(struct drm_state *st, struct drm_buffer *buf) {
  if (!buf)
    return;
  if (buf->map && buf->map != MAP_FAILED && buf->size > 0)
    munmap(buf->map, (size_t)buf->size);
  buf->map = NULL;
  if (st->fd >= 0) {
    if (buf->fb_id != 0) {
      int ret = drmModeRmFB(st->fd, buf->fb_id);
      if (ret != 0 && st->verbose)
        drm_dbg(st, "drmModeRmFB(%u) failed: %s", (unsigned)buf->fb_id,
                strerror(drm_ret_errno(ret)));
      buf->fb_id = 0;
    }
    if (buf->handle != 0) {
      int ret = drmModeDestroyDumbBuffer(st->fd, buf->handle);
      if (ret != 0 && st->verbose)
        drm_dbg(st, "drmModeDestroyDumbBuffer(%u) failed: %s",
                (unsigned)buf->handle, strerror(drm_ret_errno(ret)));
      buf->handle = 0;
    }
  }
  buf->pitch = 0;
  buf->size = 0;
}

static bool drm_buffer_create(struct drm_state *st, struct drm_buffer *buf,
                              int width, int height) {
  memset(buf, 0, sizeof(*buf));
  uint32_t handle = 0;
  uint32_t pitch = 0;
  uint64_t size = 0;
  int ret = drmModeCreateDumbBuffer(st->fd, (uint32_t)width, (uint32_t)height,
                                    32, 0, &handle, &pitch, &size);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    drm_log("drmModeCreateDumbBuffer(%dx%d) failed: %s%s", width, height,
            strerror(err),
            (err == ENOSYS || err == EOPNOTSUPP || err == EINVAL)
                ? " (the DRM driver may not support dumb buffers)"
                : "");
    return false;
  }
  if (pitch < (uint32_t)width * 4u || pitch % 4u != 0u ||
      size < (uint64_t)pitch * (uint64_t)height) {
    drm_log("dumb buffer geometry is invalid: %dx%d, pitch %u, size %llu",
            width, height, (unsigned)pitch, (unsigned long long)size);
    drmModeDestroyDumbBuffer(st->fd, handle);
    return false;
  }
  uint64_t offset = 0;
  ret = drmModeMapDumbBuffer(st->fd, handle, &offset);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    drm_log("drmModeMapDumbBuffer(handle %u) failed: %s", (unsigned)handle,
            strerror(err));
    drmModeDestroyDumbBuffer(st->fd, handle);
    return false;
  }
  void *map = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   st->fd, (off_t)offset);
  if (map == MAP_FAILED) {
    int err = errno;
    drm_log("mmap(dumb buffer %u, %llu bytes) failed: %s", (unsigned)handle,
            (unsigned long long)size, strerror(err));
    drmModeDestroyDumbBuffer(st->fd, handle);
    return false;
  }
  uint32_t fb_id = 0;
  ret = drmModeAddFB(st->fd, (uint32_t)width, (uint32_t)height, 24, 32, pitch,
                     handle, &fb_id);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    drm_dbg(st,
            "drmModeAddFB(depth 24, bpp 32) failed: %s; trying "
            "drmModeAddFB2(XRGB8888)",
            strerror(err));
    uint32_t handles[4] = {handle, 0, 0, 0};
    uint32_t pitches[4] = {pitch, 0, 0, 0};
    uint32_t offsets[4] = {0, 0, 0, 0};
    ret = drmModeAddFB2(st->fd, (uint32_t)width, (uint32_t)height,
                        DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb_id,
                        0);
    if (ret != 0) {
      int err2 = drm_ret_errno(ret);
      drm_log("could not create an XRGB8888 framebuffer for %dx%d: %s", width,
              height, strerror(err2));
      munmap(map, (size_t)size);
      drmModeDestroyDumbBuffer(st->fd, handle);
      return false;
    }
  }
  memset(map, 0, (size_t)size);
  buf->handle = handle;
  buf->fb_id = fb_id;
  buf->pitch = pitch;
  buf->size = size;
  buf->map = map;
  drm_dbg(st, "dumb buffer: handle %u, fb %u, pitch %u, size %llu",
          (unsigned)handle, (unsigned)fb_id, (unsigned)pitch,
          (unsigned long long)size);
  return true;
}

/* ---- primary plane discovery --------------------------------------------- */

/* Find the primary plane that can drive our CRTC. Prefer a plane already bound
 * to our CRTC or unused, since atomic KMS rejects directly moving an active
 * plane from one CRTC to another; prefer one advertising XRGB8888. */
static uint32_t drm_find_primary_plane(struct drm_state *st, int crtc_index) {
  if (crtc_index < 0 || crtc_index >= 32)
    return 0;
  drmModePlaneResPtr planes = drmModeGetPlaneResources(st->fd);
  if (!planes) {
    drm_dbg(st, "drmModeGetPlaneResources failed: %s", strerror(errno));
    return 0;
  }
  uint32_t safe_any = 0;
  uint32_t safe_xrgb = 0;
  uint32_t other_any = 0;
  uint32_t other_xrgb = 0;
  for (uint32_t i = 0; i < planes->count_planes; i++) {
    uint32_t id = planes->planes[i];
    drmModePlanePtr plane = drmModeGetPlane(st->fd, id);
    if (!plane)
      continue;
    if ((plane->possible_crtcs & (1u << crtc_index)) == 0) {
      drmModeFreePlane(plane);
      continue;
    }
    struct drm_prop props[DRM_PROP_COUNT];
    drm_object_props(st->fd, id, DRM_MODE_OBJECT_PLANE, props);
    if (!props[DRM_PROP_TYPE].found ||
        props[DRM_PROP_TYPE].value != DRM_PLANE_TYPE_PRIMARY) {
      drmModeFreePlane(plane);
      continue;
    }
    bool has_xrgb = false;
    for (uint32_t f = 0; f < plane->count_formats; f++) {
      if (plane->formats[f] == DRM_FORMAT_XRGB8888) {
        has_xrgb = true;
        break;
      }
    }
    bool safe = plane->crtc_id == 0 || plane->crtc_id == st->crtc_id;
    if (safe) {
      if (!safe_any)
        safe_any = id;
      if (has_xrgb && !safe_xrgb)
        safe_xrgb = id;
    } else {
      if (!other_any)
        other_any = id;
      if (has_xrgb && !other_xrgb)
        other_xrgb = id;
    }
    drmModeFreePlane(plane);
    if (safe_xrgb)
      break;
  }
  drmModeFreePlaneResources(planes);
  uint32_t chosen = safe_xrgb ? safe_xrgb
                   : safe_any  ? safe_any
                   : other_xrgb ? other_xrgb
                                : other_any;
  if (chosen == 0) {
    drm_dbg(st, "no primary plane found for CRTC %u",
            (unsigned)st->crtc_id);
  } else {
    drm_dbg(st, "primary plane for CRTC %u: %u", (unsigned)st->crtc_id,
            (unsigned)chosen);
    if (safe_xrgb == 0 && other_xrgb == 0)
      drm_dbg(st, "warning: plane %u does not advertise XRGB8888",
              (unsigned)chosen);
  }
  return chosen;
}

/* Legacy fallback: best-effort disable of planes that are still active, so
 * leftover HWC/compositor plane state does not sit on top of our scanout. */
static void drm_legacy_disable_planes(struct drm_state *st) {
  drmModePlaneResPtr planes = drmModeGetPlaneResources(st->fd);
  if (!planes)
    return;
  int disabled = 0;
  for (uint32_t i = 0; i < planes->count_planes; i++) {
    uint32_t id = planes->planes[i];
    drmModePlanePtr plane = drmModeGetPlane(st->fd, id);
    if (!plane)
      continue;
    bool active = plane->crtc_id != 0 || plane->fb_id != 0;
    drmModeFreePlane(plane);
    if (!active)
      continue;
    int ret = drmModeSetPlane(st->fd, id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    if (ret == 0)
      disabled++;
    else
      drm_dbg(st, "could not disable leftover plane %u: %s", (unsigned)id,
              strerror(drm_ret_errno(ret)));
  }
  drmModeFreePlaneResources(planes);
  drm_dbg(st, "disabled %d leftover plane(s) before legacy modeset", disabled);
}

/* ---- initial modeset ------------------------------------------------------ */

static bool drm_atomic_modeset(struct drm_state *st, uint32_t primary_plane) {
  struct drm_prop conn_props[DRM_PROP_COUNT];
  struct drm_prop crtc_props[DRM_PROP_COUNT];
  struct drm_prop plane_props[DRM_PROP_COUNT];

  drm_object_props(st->fd, st->connector_id, DRM_MODE_OBJECT_CONNECTOR,
                   conn_props);
  if (!conn_props[DRM_PROP_CRTC_ID].found) {
    drm_dbg(st, "connector %u has no CRTC_ID property; cannot use atomic KMS",
            (unsigned)st->connector_id);
    return false;
  }
  drm_object_props(st->fd, st->crtc_id, DRM_MODE_OBJECT_CRTC, crtc_props);
  if (!crtc_props[DRM_PROP_ACTIVE].found ||
      !crtc_props[DRM_PROP_MODE_ID].found) {
    drm_dbg(st, "CRTC %u lacks ACTIVE/MODE_ID; cannot use atomic KMS",
            (unsigned)st->crtc_id);
    return false;
  }
  drm_object_props(st->fd, primary_plane, DRM_MODE_OBJECT_PLANE, plane_props);
  if (!plane_props[DRM_PROP_FB_ID].found ||
      !plane_props[DRM_PROP_CRTC_ID].found ||
      !plane_props[DRM_PROP_SRC_W].found ||
      !plane_props[DRM_PROP_SRC_H].found ||
      !plane_props[DRM_PROP_CRTC_W].found ||
      !plane_props[DRM_PROP_CRTC_H].found) {
    drm_dbg(st,
            "primary plane %u lacks required atomic properties; cannot use "
            "atomic KMS",
            (unsigned)primary_plane);
    return false;
  }

  uint32_t blob_id = 0;
  int ret = drmModeCreatePropertyBlob(st->fd, &st->mode, sizeof(st->mode),
                                      &blob_id);
  if (ret != 0) {
    drm_dbg(st, "drmModeCreatePropertyBlob(mode) failed: %s",
            strerror(drm_ret_errno(ret)));
    return false;
  }

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req) {
    drmModeDestroyPropertyBlob(st->fd, blob_id);
    drm_log("out of memory building the atomic modeset request");
    return false;
  }

  bool ok = true;
  int disabled = 0;

  /* Disable every other active plane (FB_ID=0, CRTC_ID=0) so leftover Android
   * HWC or previous-compositor plane state cannot conflict with our CRTC and
   * primary plane. Inactive planes are left alone. Planes without both
   * properties cannot be disabled safely, so they are skipped. */
  drmModePlaneResPtr planes = drmModeGetPlaneResources(st->fd);
  if (planes) {
    for (uint32_t i = 0; i < planes->count_planes && ok; i++) {
      uint32_t pid = planes->planes[i];
      if (pid == primary_plane)
        continue;
      struct drm_prop props[DRM_PROP_COUNT];
      drm_object_props(st->fd, pid, DRM_MODE_OBJECT_PLANE, props);
      if (!props[DRM_PROP_FB_ID].found || !props[DRM_PROP_CRTC_ID].found)
        continue;
      if (props[DRM_PROP_FB_ID].value == 0 &&
          props[DRM_PROP_CRTC_ID].value == 0)
        continue;
      ok = drm_atomic_add(req, pid, &props[DRM_PROP_FB_ID], 0);
      if (ok)
        ok = drm_atomic_add(req, pid, &props[DRM_PROP_CRTC_ID], 0);
      if (ok)
        disabled++;
    }
    drmModeFreePlaneResources(planes);
  }
  if (!ok) {
    drm_log("out of memory building the atomic modeset request");
    goto out;
  }

  /* Connector CRTC_ID, CRTC ACTIVE + MODE_ID, primary plane geometry. */
  ok = drm_atomic_add(req, st->connector_id, &conn_props[DRM_PROP_CRTC_ID],
                      st->crtc_id);
  if (ok)
    ok = drm_atomic_add(req, st->crtc_id, &crtc_props[DRM_PROP_ACTIVE], 1);
  if (ok)
    ok = drm_atomic_add(req, st->crtc_id, &crtc_props[DRM_PROP_MODE_ID],
                        blob_id);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_FB_ID],
                        st->buffers[0].fb_id);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_CRTC_ID],
                        st->crtc_id);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_SRC_X], 0);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_SRC_Y], 0);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_SRC_W],
                        (uint64_t)st->mode.hdisplay << 16);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_SRC_H],
                        (uint64_t)st->mode.vdisplay << 16);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_CRTC_X], 0);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_CRTC_Y], 0);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_CRTC_W],
                        st->mode.hdisplay);
  if (ok)
    ok = drm_atomic_add(req, primary_plane, &plane_props[DRM_PROP_CRTC_H],
                        st->mode.vdisplay);
  if (!ok) {
    drm_log("out of memory building the atomic modeset request");
    goto out;
  }

  ret = drmModeAtomicCommit(st->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    drm_log("atomic modeset failed: %s; falling back to legacy "
            "drmModeSetCrtc",
            strerror(err));
    ok = false;
  } else {
    drm_dbg(st,
            "atomic modeset committed: connector %u, crtc %u, primary plane "
            "%u, %d leftover plane(s) disabled",
            (unsigned)st->connector_id, (unsigned)st->crtc_id,
            (unsigned)primary_plane, disabled);
    ok = true;
  }

out:
  drmModeAtomicFree(req);
  drmModeDestroyPropertyBlob(st->fd, blob_id);
  return ok;
}

static bool drm_legacy_modeset(struct drm_state *st) {
  uint32_t connectors[1] = {st->connector_id};
  int ret = drmModeSetCrtc(st->fd, st->crtc_id, st->buffers[0].fb_id, 0, 0,
                           connectors, 1, &st->mode);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    drm_log("drmModeSetCrtc(crtc %u, fb %u, connector %u) failed: %s",
            (unsigned)st->crtc_id, (unsigned)st->buffers[0].fb_id,
            (unsigned)st->connector_id, strerror(err));
    if (err == EACCES || err == EPERM)
      drm_log("DRM access needs video/render permissions and DRM master; "
              "check /dev/dri permissions or use --nested / --no-output");
    return false;
  }
  drm_dbg(st, "legacy drmModeSetCrtc succeeded: crtc %u, fb %u, connector %u",
          (unsigned)st->crtc_id, (unsigned)st->buffers[0].fb_id,
          (unsigned)st->connector_id);
  return true;
}

static bool drm_initial_modeset(struct drm_state *st) {
  uint32_t primary_plane = 0;
  if (st->atomic) {
    primary_plane = drm_find_primary_plane(st, st->crtc_index);
    if (primary_plane == 0) {
      drm_dbg(st, "no primary plane for CRTC %u; using legacy modeset",
              (unsigned)st->crtc_id);
      st->atomic = false;
    }
  }
  bool done = false;
  if (st->atomic && primary_plane != 0) {
    done = drm_atomic_modeset(st, primary_plane);
    if (done)
      st->atomic_used = true;
  }
  if (!done) {
    drm_legacy_disable_planes(st);
    done = drm_legacy_modeset(st);
  }
  if (!done)
    return false;
  st->primary_plane = primary_plane;
  st->front = 0; /* buffer 0 is what the initial modeset put on screen */
  st->pending = -1;
  st->flip_pending = false;
  return true;
}

/* ---- presentation --------------------------------------------------------- */

/* Lws canvas: 0xAABBGGRR, memory bytes R,G,B,A. XRGB8888: 0x00RRGGBB, memory
 * bytes B,G,R,X. Drop alpha and swap the red and blue channels. */
static inline uint32_t drm_swap_rb(uint32_t pixel) {
  return (pixel & 0x0000ff00u) | ((pixel & 0x000000ffu) << 16) |
         ((pixel >> 16) & 0x000000ffu);
}

/* Copy the canvas into a dumb buffer. Rows are addressed via the kernel's
 * pitch, which may include padding. */
static void drm_buffer_copy(struct drm_state *st, int index,
                            const uint32_t *pixels, int src_stride) {
  struct drm_buffer *buf = &st->buffers[index];
  for (int y = 0; y < st->height; y++) {
    const uint32_t *src = pixels + (size_t)y * (size_t)src_stride;
    uint32_t *dst =
        (uint32_t *)((uint8_t *)buf->map + (size_t)y * (size_t)buf->pitch);
    for (int x = 0; x < st->width; x++)
      dst[x] = drm_swap_rb(src[x]);
  }
}

/* Stage the canvas pixels (stride is exactly st->width pixels). The staging
 * buffer holds the raw Lws canvas; drm_buffer_copy performs the RGBA -> XRGB
 * conversion when the frame is moved into a scanout buffer. */
static void drm_stage_copy(struct drm_state *st, const uint32_t *pixels,
                           int src_stride) {
  for (int y = 0; y < st->height; y++) {
    const uint32_t *src = pixels + (size_t)y * (size_t)src_stride;
    uint32_t *dst = st->stage + (size_t)y * (size_t)st->width;
    memcpy(dst, src, (size_t)st->width * sizeof(uint32_t));
  }
}

static int drm_free_buffer(const struct drm_state *st) {
  for (int i = 0; i < DRM_BACKEND_BUFFERS; i++) {
    if (i == st->front || i == st->pending)
      continue;
    if (!st->buffers[i].map || st->buffers[i].fb_id == 0)
      continue;
    return i;
  }
  return -1;
}

/* ---- direct KMS scanout of fullscreen dmabuf ----------------------------- */

static void drm_cursor_hide(struct drm_state *st);

static void drm_direct_clear(struct drm_state *st, struct drm_direct *d,
                             bool release_dmabuf, bool signal_sync) {
  if (!st || !d || !d->active)
    return;
  if (d->fb_id)
    drmModeRmFB(st->fd, d->fb_id);
  if (d->gem_handle)
    drmCloseBufferHandle(st->fd, d->gem_handle);
  if (d->sync) {
    if (signal_sync)
      (void)lws_sync_commit_signal_release(d->sync);
    lws_sync_commit_unref(d->sync);
  }
  if (release_dmabuf && d->dmabuf)
    lws_dmabuf_parent_released(d->dmabuf);
  memset(d, 0, sizeof(*d));
}

static void drm_direct_retire(struct drm_state *st) {
  if (!st || !st->direct.active)
    return;
  if (st->retiring.active)
    drm_direct_clear(st, &st->retiring, true, true);
  st->retiring = st->direct;
  memset(&st->direct, 0, sizeof(st->direct));
}

static bool drm_direct_import(struct drm_state *st,
                              const struct lws_dmabuf_view *view,
                              struct lws_sync_commit *sync,
                              struct drm_direct *out) {
  struct lws_dmabuf_buffer *buffer = view ? view->buffer : NULL;
  if (!st || !view || !buffer || !buffer->nplanes || buffer->fds[0] < 0)
    return false;
  if (buffer->width != st->width || buffer->height != st->height)
    return false;
  if (buffer->nplanes != 1)
    return false;
  uint32_t gem = 0;
  int ret = drmPrimeFDToHandle(st->fd, buffer->fds[0], &gem);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    if (!st->direct_fallback_logged) {
      drm_log("direct scanout unavailable: cannot import dmabuf fd %d "
              "(format 0x%x): %s; falling back to CPU composition",
              buffer->fds[0], buffer->format, strerror(err));
      st->direct_fallback_logged = true;
    }
    return false;
  }
  uint32_t handles[4] = {gem, 0, 0, 0};
  uint32_t pitches[4] = {buffer->planes[0].stride, 0, 0, 0};
  uint32_t offsets[4] = {buffer->planes[0].offset, 0, 0, 0};
  uint32_t fb = 0;
  if (buffer->modifier == (uint64_t)DRM_FORMAT_MOD_LINEAR ||
      buffer->modifier == (uint64_t)DRM_FORMAT_MOD_INVALID) {
    ret = drmModeAddFB2(st->fd, (uint32_t)buffer->width,
                        (uint32_t)buffer->height, buffer->format, handles,
                        pitches, offsets, &fb, 0);
  } else {
    uint64_t mods[4] = {buffer->modifier, 0, 0, 0};
    ret = drmModeAddFB2WithModifiers(
        st->fd, (uint32_t)buffer->width, (uint32_t)buffer->height,
        buffer->format, handles, pitches, offsets, mods, &fb,
        DRM_MODE_FB_MODIFIERS);
  }
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    if (!st->direct_fallback_logged) {
      drm_log("direct scanout unavailable: cannot create KMS framebuffer for "
              "format 0x%x modifier 0x%llx: %s; falling back to CPU "
              "composition",
              buffer->format, (unsigned long long)buffer->modifier,
              strerror(err));
      st->direct_fallback_logged = true;
    }
    drmCloseBufferHandle(st->fd, gem);
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->active = true;
  out->fb_id = fb;
  out->gem_handle = gem;
  out->width = buffer->width;
  out->height = buffer->height;
  out->dmabuf = buffer;
  out->sync = sync; /* ownership transferred */
  out->surface = view->surface;
  lws_dmabuf_backend_acquired(buffer);
  return true;
}

/* ---- hardware cursor plane ------------------------------------------------ */

static void drm_cursor_hide(struct drm_state *st) {
  if (!st || !st->cursor.ready || !st->cursor.shown)
    return;
  if (drmModeSetCursor2(st->fd, st->crtc_id, 0, 0, 0, 0, 0) != 0) {
    drm_dbg(st, "could not hide hardware cursor: %s", strerror(errno));
  } else {
    st->cursor.shown = false;
  }
  if (st->lws)
    st->lws->hw_cursor = false;
}

static void drm_cursor_update(struct drm_state *st) {
  if (!st || st->magic != DRM_STATE_MAGIC || !st->cursor.ready || !st->lws)
    return;
  struct lws *lws = st->lws;
  bool show = !lws->quitting && !lws->config.no_cursor &&
              lws->pointer_visible && !lws_pointer_ext_locked(lws);
  if (!show) {
    drm_cursor_hide(st);
    return;
  }
  int x = (int)lws->pointer_x - st->cursor.hot_x;
  int y = (int)lws->pointer_y - st->cursor.hot_y;
  if (x < 0)
    x = 0;
  if (y < 0)
    y = 0;
  if (x > st->width - 1)
    x = st->width - 1;
  if (y > st->height - 1)
    y = st->height - 1;
  if (!st->cursor.shown) {
    if (drmModeSetCursor2(st->fd, st->crtc_id, st->cursor.handle,
                          st->cursor.width, st->cursor.height,
                          st->cursor.hot_x, st->cursor.hot_y) != 0) {
      drm_dbg(st, "hardware cursor SetCursor2 failed: %s; using CPU cursor",
              strerror(errno));
      st->cursor.ready = false;
      lws->hw_cursor = false;
      return;
    }
    st->cursor.shown = true;
    st->cursor.last_x = -1;
    st->cursor.last_y = -1;
  }
  if (x != st->cursor.last_x || y != st->cursor.last_y) {
    if (drmModeMoveCursor(st->fd, st->crtc_id, x, y) != 0) {
      drm_dbg(st, "hardware cursor MoveCursor failed: %s", strerror(errno));
    } else {
      st->cursor.last_x = x;
      st->cursor.last_y = y;
      if (st->verbose)
        drm_dbg(st, "hardware cursor shown at %d,%d", x, y);
    }
  }
  lws->hw_cursor = true;
}

static void drm_update_cursor(struct lws_backend *backend) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || !st->lws || st->fatal)
    return;
  drm_cursor_update(st);
}

static void drm_cursor_init(struct drm_state *st) {
  if (!st || st->cursor.ready)
    return;
  const int size = 64;
  uint32_t handle = 0, pitch = 0;
  uint64_t size_bytes = 0;
  int ret = drmModeCreateDumbBuffer(st->fd, (uint32_t)size, (uint32_t)size, 32,
                                    0, &handle, &pitch, &size_bytes);
  if (ret != 0) {
    drm_dbg(st, "no hardware cursor: dumb buffer failed: %s", strerror(errno));
    return;
  }
  uint64_t map_offset = 0;
  if (drmModeMapDumbBuffer(st->fd, handle, &map_offset) != 0) {
    drm_dbg(st, "no hardware cursor: map offset failed: %s", strerror(errno));
    drmModeDestroyDumbBuffer(st->fd, handle);
    return;
  }
  void *map = mmap(NULL, (size_t)size_bytes, PROT_READ | PROT_WRITE,
                   MAP_SHARED, st->fd, (off_t)map_offset);
  if (map == MAP_FAILED) {
    drm_dbg(st, "no hardware cursor: mmap failed: %s", strerror(errno));
    drmModeDestroyDumbBuffer(st->fd, handle);
    return;
  }
  uint32_t *rgba = calloc(1, (size_t)size * (size_t)size * 4);
  if (!rgba) {
    drmModeDestroyDumbBuffer(st->fd, handle);
    return;
  }
  int hot_x = 1, hot_y = 1;
  lws_cursor_bitmap(rgba, size, size, &hot_x, &hot_y);
  for (int y = 0; y < size; y++) {
    const uint32_t *src = rgba + (size_t)y * (size_t)size;
    uint32_t *dst =
        (uint32_t *)((uint8_t *)map + (size_t)y * (size_t)pitch);
    for (int x = 0; x < size; x++) {
      uint32_t p = src[x]; /* Lws 0xAABBGGRR -> KMS ARGB8888 0xAARRGGBB */
      dst[x] = (p & 0xff00ff00u) | ((p & 0x000000ffu) << 16) |
               ((p & 0x00ff0000u) >> 16);
    }
  }
  free(rgba);
  st->cursor.ready = true;
  st->cursor.shown = false;
  st->cursor.handle = handle;
  st->cursor.pitch = pitch;
  st->cursor.size = size_bytes;
  st->cursor.map = map;
  st->cursor.width = size;
  st->cursor.height = size;
  st->cursor.hot_x = hot_x;
  st->cursor.hot_y = hot_y;
  st->cursor.last_x = -1;
  st->cursor.last_y = -1;
  drm_log("hardware cursor plane: %dx%d ARGB8888", size, size);
}

static void drm_cursor_release(struct drm_state *st) {
  if (!st)
    return;
  drm_cursor_hide(st);
  if (st->lws)
    st->lws->hw_cursor = false;
  if (st->cursor.map)
    munmap(st->cursor.map, (size_t)st->cursor.size);
  st->cursor.map = NULL;
  if (st->cursor.ready && st->cursor.handle) {
    drmModeDestroyDumbBuffer(st->fd, st->cursor.handle);
    st->cursor.handle = 0;
  }
  st->cursor.ready = false;
}

/* Called by the compositor for a single fullscreen top-level dmabuf. Returns
 * true when the dmabuf is (or is already) on the primary plane and the CPU
 * frame can be skipped; false asks for software import + CPU composition. */
static bool drm_scanout_dmabufs(struct lws_backend *backend,
                                const struct lws_dmabuf_view *views,
                                size_t count) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || st->fatal || count != 1 ||
      !views || !views[0].surface || !views[0].buffer)
    return false;
  drm_cursor_update(st);
  const struct lws_dmabuf_view *v = &views[0];
  struct lws_surface *surface = v->surface;
  if (surface->parent != NULL)
    return false;
  if (v->x != 0 || v->y != 0 || v->width != st->width ||
      v->height != st->height)
    return false;
  struct lws_dmabuf_buffer *buffer = v->buffer;
  if (buffer->width != st->width || buffer->height != st->height) {
    if (!st->direct_fallback_logged) {
      drm_log("direct scanout unavailable: dmabuf %dx%d does not match the "
              "output %dx%d; falling back to CPU composition",
              buffer->width, buffer->height, st->width, st->height);
      st->direct_fallback_logged = true;
    }
    return false;
  }
  if (buffer->nplanes != 1 || buffer->fds[0] < 0)
    return false;
  struct lws_sync_commit *sc = lws_syncobj_surface_commit_ref(surface);
  if (sc && !lws_sync_commit_forwarded(sc))
    (void)lws_sync_commit_wait_acquire(sc, 2000000000LL);

  if (st->flip_pending) {
    /* A direct flip for this exact buffer is already in flight. */
    if (st->pending_direct && st->direct.active &&
        st->direct.dmabuf == buffer && st->direct.surface == surface) {
      if (sc)
        lws_sync_commit_unref(sc);
      return true;
    }
    if (sc)
      lws_sync_commit_unref(sc);
    return false;
  }
  if (st->direct.active && st->direct.dmabuf == buffer &&
      st->direct.surface == surface && st->direct.sync == sc) {
    if (sc)
      lws_sync_commit_unref(sc);
    if (st->lws)
      lws_gpu_frame_done(st->lws, surface);
    return true;
  }

  struct drm_direct nd;
  if (!drm_direct_import(st, v, sc, &nd)) {
    if (sc)
      lws_sync_commit_unref(sc);
    return false;
  }
  int ret = drmModePageFlip(st->fd, st->crtc_id, nd.fb_id,
                            DRM_MODE_PAGE_FLIP_EVENT, st);
  if (ret != 0) {
    int err = drm_ret_errno(ret);
    if (!st->direct_fallback_logged) {
      drm_log("direct scanout page flip failed: %s; falling back to CPU "
              "composition",
              strerror(err));
      st->direct_fallback_logged = true;
    }
    /* Signal the release point now; the CPU fallback path signals again
     * (idempotent) after its software copy. */
    drm_direct_clear(st, &nd, true, true);
    return false;
  }
  drm_direct_retire(st);
  st->direct = nd;
  st->pending_direct = true;
  st->flip_pending = true;
  st->pending = -1;
  st->direct_fallback_logged = false;
  st->direct_flips++;
  drm_cursor_update(st);
  if (st->verbose || st->direct_flips <= 3)
    drm_log("direct scanout: %dx%d format 0x%x modifier 0x%llx (fb %u)",
            nd.width, nd.height, buffer->format,
            (unsigned long long)buffer->modifier, nd.fb_id);
  return true;
}

static void drm_capture_prepare(struct lws_backend *backend) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || !st->lws)
    return;
  /* The hardware cursor lives on a KMS plane, not in the CPU canvas; make the
   * capture compose the software cursor at the same hotspot so the captured
   * pixels include the visible cursor. The plane itself is left untouched. */
  st->lws->hw_cursor = false;
  if (st->lws->overview)
    return;
  if (st->direct.active && st->direct.surface && st->direct.dmabuf &&
      st->lws->active &&
      st->lws->active->surface == st->direct.surface)
    (void)lws_surface_capture_direct(st->direct.surface);
}

static void drm_dmabuf_surface_gone(struct lws_backend *backend,
                                    struct lws_surface *surface) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || !surface)
    return;
  if (st->direct.surface == surface)
    st->direct.surface = NULL;
  if (st->retiring.surface == surface)
    st->retiring.surface = NULL;
}

/* Submit a page flip for buf index. The page-flip cookie is the state pointer;
 * only one flip is ever in flight. If the kernel rejects the flip, fall back to
 * an immediate legacy modeset so a frame still reaches the panel. */
static bool drm_issue_flip(struct drm_state *st, int index) {
  struct drm_buffer *buf = &st->buffers[index];
  /* A CPU frame replaces any direct-scanout primary-plane buffer; retire the
   * direct buffer and release it when this flip completes. */
  drm_direct_retire(st);
  int ret = drmModePageFlip(st->fd, st->crtc_id, buf->fb_id,
                            DRM_MODE_PAGE_FLIP_EVENT, st);
  if (ret == 0) {
    st->pending = index;
    st->flip_pending = true;
    if (st->verbose && st->flips < 3)
      drm_dbg(st, "page flip queued: buffer %d (fb %u)", index,
              (unsigned)buf->fb_id);
    return true;
  }
  int err = drm_ret_errno(ret);
  drm_log("page flip to buffer %d (fb %u) failed: %s; falling back to "
          "drmModeSetCrtc",
          index, (unsigned)buf->fb_id, strerror(err));
  uint32_t connectors[1] = {st->connector_id};
  ret = drmModeSetCrtc(st->fd, st->crtc_id, buf->fb_id, 0, 0, connectors, 1,
                       &st->mode);
  if (ret == 0) {
    st->front = index;
    st->pending = -1;
    st->flip_pending = false;
    st->flips++;
    drm_dbg(st, "legacy drmModeSetCrtc fallback succeeded; buffer %d is "
                "scanning out",
            index);
    if (st->retiring.active)
      drm_direct_clear(st, &st->retiring, true, true);
    return true;
  }
  drm_log("drmModeSetCrtc fallback failed: %s; the DRM output is unusable",
          strerror(drm_ret_errno(ret)));
  st->fatal = true;
  return false;
}

/* Called after a flip-complete event: if a newer frame was staged while the
 * flip was in flight, copy it into the newly free buffer and submit it. */
static void drm_start_queued_flip(struct drm_state *st) {
  if (!st || st->fatal || st->flip_pending || !st->stage_valid)
    return;
  int index = drm_free_buffer(st);
  if (index < 0) {
    drm_dbg(st, "queued frame has no free buffer yet");
    return;
  }
  drm_buffer_copy(st, index, st->stage, st->width);
  st->stage_valid = false;
  (void)drm_issue_flip(st, index);
}

static void drm_page_flip_handler(int fd, unsigned int sequence,
                                  unsigned int tv_sec, unsigned int tv_usec,
                                  void *user_data) {
  (void)fd;
  (void)sequence;
  (void)tv_sec;
  (void)tv_usec;
  struct drm_state *st = user_data;
  if (!st || st->magic != DRM_STATE_MAGIC)
    return;
  if (st->pending_direct) {
    if (!st->flip_pending) {
      drm_dbg(st, "ignoring unexpected direct page flip event");
      return;
    }
    st->pending_direct = false;
    st->pending = -1;
    st->flip_pending = false;
    st->flips++;
    /* The previous direct buffer (if any) has stopped scanning out. */
    if (st->retiring.active)
      drm_direct_clear(st, &st->retiring, true, true);
    drm_cursor_update(st);
    if (st->direct.active && st->direct.surface && st->lws &&
        !st->lws->quitting)
      lws_gpu_frame_done(st->lws, st->direct.surface);
    if (st->verbose && st->flips <= 3)
      drm_dbg(st, "direct page flip complete (fb %u)", st->direct.fb_id);
    return;
  }
  if (!st->flip_pending || st->pending < 0 ||
      st->pending >= DRM_BACKEND_BUFFERS) {
    drm_dbg(st, "ignoring unexpected page flip event");
    return;
  }
  st->front = st->pending;
  st->pending = -1;
  st->flip_pending = false;
  st->flips++;
  /* A direct buffer retired when this CPU flip was queued is now off-screen. */
  if (st->retiring.active)
    drm_direct_clear(st, &st->retiring, true, true);
  if (st->verbose && st->flips <= 3)
    drm_dbg(st, "page flip complete: buffer %d is scanning out", st->front);
}

static bool drm_present(struct lws_backend *backend, const uint32_t *pixels,
                        int width, int height, int stride) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || !st->stage)
    return false;
  if (st->fatal)
    return false;
  if (!pixels || width <= 0 || height <= 0 || stride < width) {
    drm_log("invalid present arguments: %dx%d, stride %d", width, height,
            stride);
    return false;
  }
  if (width != st->width || height != st->height) {
    if (!st->size_mismatch_logged) {
      drm_log("present size %dx%d does not match the DRM output %dx%d; frame "
              "ignored",
              width, height, st->width, st->height);
      st->size_mismatch_logged = true;
    }
    return false;
  }

  if (st->flip_pending) {
    /* Both buffers are busy (one scanning out, one flip target). Keep the
     * latest frame staged; the flip-complete callback will submit it. */
    drm_stage_copy(st, pixels, stride);
    st->stage_valid = true;
    return true;
  }

  int index = drm_free_buffer(st);
  if (index < 0) {
    /* Defensive: cannot happen while no flip is pending. Stage the frame so a
     * later present/event can send it instead of writing the front buffer. */
    drm_stage_copy(st, pixels, stride);
    st->stage_valid = true;
    return true;
  }
  drm_buffer_copy(st, index, pixels, stride);
  st->stage_valid = false;
  return drm_issue_flip(st, index);
}

/* ---- event loop integration ----------------------------------------------- */

static int drm_fd_cb(int fd, uint32_t mask, void *data) {
  struct lws_backend *backend = data;
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC)
    return 0;

  if (mask & WL_EVENT_READABLE) {
    drmEventContext evctx;
    memset(&evctx, 0, sizeof(evctx));
    evctx.version = DRM_EVENT_CONTEXT_VERSION;
    evctx.page_flip_handler = drm_page_flip_handler;
    errno = 0;
    int ret = drmHandleEvent(fd, &evctx);
    if (ret < 0) {
      int err = errno;
      if (err == EINTR || err == EAGAIN || err == EWOULDBLOCK) {
        drm_dbg(st, "drmHandleEvent interrupted; retrying on the next event");
      } else {
        drm_log("drmHandleEvent failed: %s; stopping presentation",
                strerror(err ? err : EIO));
        st->fatal = true;
      }
    } else if (!st->fatal) {
      /* A flip may have completed in drmHandleEvent; submit any staged
       * frame. */
      drm_start_queued_flip(st);
    }
  }

  if (!st->fatal && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
    drm_log("DRM device %s hung up or reported an error; stopping "
            "presentation",
            st->device);
    st->fatal = true;
  }
  return 0;
}

static bool drm_attach(struct lws_backend *backend, struct lws *lws) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st || st->magic != DRM_STATE_MAGIC || !lws || !lws->loop ||
      st->fd < 0) {
    drm_log("cannot attach DRM backend: invalid backend or event loop");
    return false;
  }
  st->lws = lws;
  if (st->source)
    return true;
  st->source = wl_event_loop_add_fd(lws->loop, st->fd, WL_EVENT_READABLE,
                                    drm_fd_cb, backend);
  if (!st->source) {
    drm_log("wl_event_loop_add_fd(%d) failed", st->fd);
    st->lws = NULL;
    return false;
  }
  drm_dbg(st, "watching DRM fd %d in the compositor event loop", st->fd);
  /* Usually a present() before attach has a flip in flight whose event this
   * source will deliver. If only a staged frame is waiting, submit it now. */
  if (st->stage_valid && !st->flip_pending)
    drm_start_queued_flip(st);
  return true;
}

static void drm_detach(struct lws_backend *backend) {
  struct drm_state *st = backend ? backend->ctx : NULL;
  if (!st)
    return;
  if (st->source) {
    wl_event_source_remove(st->source);
    st->source = NULL;
  }
  if (st->lws)
    st->lws->hw_cursor = false;
  st->lws = NULL;
}

/* ---- teardown ------------------------------------------------------------- */

static void drm_release_state(struct drm_state *st, bool disable_crtc) {
  if (!st)
    return;
  if (st->fd >= 0 && disable_crtc && st->crtc_id != 0) {
    /* Best effort: stop scanout before removing the framebuffers. */
    int ret = drmModeSetCrtc(st->fd, st->crtc_id, 0, 0, 0, NULL, 0, NULL);
    if (ret != 0)
      drm_dbg(st, "could not disable CRTC %u during teardown: %s",
              (unsigned)st->crtc_id, strerror(drm_ret_errno(ret)));
  }
  /* lws_destroy may already have freed dmabuf objects; only release KMS
   * resources and explicit-sync points here. */
  drm_cursor_release(st);
  drm_direct_clear(st, &st->direct, false, true);
  drm_direct_clear(st, &st->retiring, false, true);
  for (int i = 0; i < DRM_BACKEND_BUFFERS; i++)
    drm_buffer_release(st, &st->buffers[i]);
  free(st->stage);
  st->stage = NULL;
  if (st->fd >= 0) {
    if (st->master) {
      if (drmDropMaster(st->fd) != 0 && st->verbose)
        drm_dbg(st, "drmDropMaster failed: %s", strerror(errno));
      st->master = false;
    }
    close(st->fd);
    st->fd = -1;
  }
  st->magic = 0;
  free(st);
}

static void drm_destroy(struct lws_backend *backend) {
  if (!backend || !backend->ctx)
    return;
  struct drm_state *st = backend->ctx;
  drm_detach(backend);
  drm_release_state(st, st->front >= 0);
  backend->ctx = NULL;
  backend->fd = -1;
  backend->width = 0;
  backend->height = 0;
  backend->attach = NULL;
  backend->detach = NULL;
  backend->present = NULL;
  backend->destroy = NULL;
}

/* ---- open ----------------------------------------------------------------- */

bool lws_drm_backend_open(struct lws_backend *backend,
                          const struct lws_config *config) {
  if (!backend || !config)
    return false;
  memset(backend, 0, sizeof(*backend));
  backend->name = "drm";
  backend->fd = -1;

  struct drm_state *st = calloc(1, sizeof(*st));
  if (!st) {
    drm_log("out of memory");
    return false;
  }
  st->magic = DRM_STATE_MAGIC;
  st->fd = -1;
  st->front = -1;
  st->pending = -1;
  st->verbose = config->verbose;
  st->device = (config->drm_device && *config->drm_device)
                   ? config->drm_device
                   : DRM_DEFAULT_DEVICE;

  drmModeResPtr res = NULL;
  drmModeConnectorPtr conn = NULL;
  uint32_t crtc_id = 0;
  uint32_t encoder_id = 0;
  int crtc_index = -1;
  int atomic_ret = -1;
  bool ok = false;

  st->fd = open(st->device, O_RDWR | O_CLOEXEC);
  if (st->fd < 0) {
    int err = errno;
    drm_log("cannot open %s: %s", st->device, strerror(err));
    if (err == EACCES || err == EPERM) {
      drm_log("DRM access needs video/render permissions (for example "
              "membership in the 'video' or 'render' group, or a udev rule for "
              "/dev/dri/*); use --nested / --no-output if access is not "
              "available");
    } else if (err == ENOENT || err == ENODEV || err == ENXIO) {
      drm_log("no DRM device at %s; check --drm-device or use --nested / "
              "--no-output",
              st->device);
    } else {
      drm_log("use --nested / --no-output if this device cannot be opened");
    }
    goto fail;
  }

  if (drmGetNodeTypeFromFd(st->fd) == DRM_NODE_RENDER) {
    drm_log("%s is a DRM render node; KMS output needs a card node such as "
            "/dev/dri/card0 (use --drm-device, or --nested / --no-output)",
            st->device);
    goto fail;
  }

  if (drmSetMaster(st->fd) != 0) {
    int err = errno;
    if (err == EACCES || err == EPERM) {
      drm_log("cannot become DRM master on %s: %s", st->device,
              strerror(err));
      drm_log("DRM access needs video/render permissions (video/render group "
              "or a udev rule), and another compositor may already hold "
              "master; fix permissions or use --nested / --no-output");
    } else if (err == EBUSY) {
      drm_log("cannot become DRM master on %s: %s", st->device,
              strerror(err));
      drm_log("another compositor or Android display stack holds DRM master; "
              "Lws does not stop it; use a free DRM device (--drm-device) or "
              "--nested / --no-output");
    } else if (err == EINVAL) {
      /* Kernels before the EBUSY change report EINVAL when another master
       * exists (common on Android 10), or when the node is not KMS capable. */
      drm_log("cannot become DRM master on %s: %s", st->device,
              strerror(err));
      drm_log("another compositor or Android display stack may hold DRM "
              "master (older kernels report EINVAL), or this node is not "
              "KMS-capable; Lws does not stop other display stacks; use a "
              "free DRM device (--drm-device) or --nested / --no-output");
    } else {
      drm_log("cannot become DRM master on %s: %s; use --nested / --no-output "
              "if this device cannot be driven",
              st->device, strerror(err));
    }
    goto fail;
  }
  st->master = true;

  int univ_ret = drmSetClientCap(st->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  atomic_ret = drmSetClientCap(st->fd, DRM_CLIENT_CAP_ATOMIC, 1);
  st->atomic = (atomic_ret == 0);
  drm_dbg(st, "client caps: universal planes %s, atomic %s",
          univ_ret == 0 ? "on" : "unavailable",
          st->atomic ? "on" : "unavailable");

  res = drmModeGetResources(st->fd);
  if (!res) {
    int err = errno;
    if (err == EACCES || err == EPERM) {
      drm_log("cannot query KMS resources on %s: %s", st->device,
              strerror(err));
      drm_log("DRM access needs video/render permissions; use --nested / "
              "--no-output if access is not available");
    } else {
      drm_log("cannot query KMS resources on %s: %s (the node must be a "
              "KMS-capable card node; use --nested / --no-output if it is "
              "not)",
              st->device, strerror(err ? err : EIO));
    }
    goto fail;
  }
  if (res->count_connectors <= 0 || res->count_crtcs <= 0 ||
      res->count_encoders <= 0) {
    drm_log("%s exposes no KMS connectors/CRTCs/encoders; use --nested / "
            "--no-output",
            st->device);
    goto fail;
  }

  char conn_name[64] = {0};
  if (!drm_pick_connector(st, res, config->drm_connector, &conn, conn_name,
                          sizeof(conn_name)))
    goto fail;
  drm_dbg(st, "selected connector %s (id %u, type %u id %u)", conn_name,
          (unsigned)conn->connector_id, (unsigned)conn->connector_type,
          (unsigned)conn->connector_type_id);

  drmModeModeInfo mode;
  if (!drm_pick_mode(st, conn, conn_name, config->drm_mode, &mode))
    goto fail;

  if (!drm_pick_crtc(st, res, conn, &crtc_id, &encoder_id, &crtc_index))
    goto fail;

  st->connector_id = conn->connector_id;
  st->encoder_id = encoder_id;
  st->crtc_id = crtc_id;
  st->crtc_index = crtc_index;
  st->mode = mode;

  char mode_desc[96];
  drm_mode_desc(&mode, mode_desc, sizeof(mode_desc));

  if (mode.hdisplay == 0 || mode.vdisplay == 0) {
    drm_log("selected mode %s has an invalid size", mode_desc);
    goto fail;
  }
  if (mode.hdisplay > DRM_MAX_OUTPUT_DIM ||
      mode.vdisplay > DRM_MAX_OUTPUT_DIM ||
      (int64_t)mode.hdisplay * (int64_t)mode.vdisplay >
          DRM_MAX_OUTPUT_PIXELS) {
    drm_log("mode %s on %s is too large for Lws's software canvas (limit "
            "%dx%d and 8192x8192 pixels)",
            mode_desc, conn_name, DRM_MAX_OUTPUT_DIM, DRM_MAX_OUTPUT_DIM);
    goto fail;
  }
  st->width = (int)mode.hdisplay;
  st->height = (int)mode.vdisplay;

  drm_log("using %s: connector %s (id %u), mode %s, encoder %u, crtc %u",
          st->device, conn_name, (unsigned)st->connector_id, mode_desc,
          (unsigned)st->encoder_id, (unsigned)st->crtc_id);

  st->stage =
      calloc((size_t)st->width * (size_t)st->height, sizeof(uint32_t));
  if (!st->stage) {
    drm_log("out of memory allocating the %dx%d staging buffer", st->width,
            st->height);
    goto fail;
  }

  for (int i = 0; i < DRM_BACKEND_BUFFERS; i++) {
    if (!drm_buffer_create(st, &st->buffers[i], st->width, st->height))
      goto fail;
  }

  if (!drm_initial_modeset(st))
    goto fail;
  drm_cursor_init(st);

  if (st->atomic_used)
    drm_log("initial modeset on %s via atomic KMS (connector %s, crtc %u)",
            st->device, conn_name, (unsigned)st->crtc_id);
  else
    drm_log("initial modeset on %s via legacy drmModeSetCrtc (atomic KMS %s; "
            "connector %s, crtc %u)",
            st->device,
            atomic_ret == 0 ? "failed" : "unavailable", conn_name,
            (unsigned)st->crtc_id);

  backend->ctx = st;
  backend->name = "drm";
  backend->fd = st->fd;
  backend->width = st->width;
  backend->height = st->height;
  backend->attach = drm_attach;
  backend->detach = drm_detach;
  backend->present = drm_present;
  backend->destroy = drm_destroy;
  backend->scanout_dmabufs = drm_scanout_dmabufs;
  backend->capture_prepare = drm_capture_prepare;
  backend->update_cursor = drm_update_cursor;
  backend->dmabuf_surface_gone = drm_dmabuf_surface_gone;
  ok = true;

fail:
  if (res)
    drmModeFreeResources(res);
  if (conn)
    drmModeFreeConnector(conn);
  if (!ok) {
    drm_release_state(st, st->front >= 0);
    backend->ctx = NULL;
    backend->fd = -1;
    backend->width = 0;
    backend->height = 0;
    backend->attach = NULL;
    backend->detach = NULL;
    backend->present = NULL;
    backend->destroy = NULL;
  }
  return ok;
}
