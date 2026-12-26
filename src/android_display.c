/* Pure C Android display path: create a root SurfaceFlinger layer through the
 * Android 10 (API 29 / VNDK v29) libgui ABI and present pixels through the
 * layer's ANativeWindow.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * No Java, no app_process, no JNI, no C++ sources.  Every Android system
 * library is resolved with dlopen()/dlsym() so the executable has no
 * DT_NEEDED on libandroid/libgui/libutils/libbinder*; only libdl/libc/libm
 * are used.
 *
 * Why root works (AOSP Android 10):
 *   SurfaceFlinger::createLayer() adds the new layer to mCurrentState when
 *   callingThreadHasUnscopedSurfaceFlingerAccess() is true
 *   (services/surfaceflinger/SurfaceFlinger.cpp).  That helper accepts
 *   AID_GRAPHICS/AID_SYSTEM or the ACCESS_SURFACE_FLINGER permission through
 *   PermissionCache::checkPermission(), and PermissionCache returns true for
 *   uid 0 ("root and ourselves is always okay",
 *   libs/binder/PermissionCache.cpp).  A root process therefore passes the
 *   check.  The old Java helper dropped to uid 1000/gid 1003 because it ran
 *   under app_process; a root C process does not need to.
 *
 * Layer z-order (why a Transaction is still needed):
 *   createLayer() with addToCurrentState=true adds the layer to
 *   mCurrentState, and a fresh layer defaults to z=0, layerStack=0 and
 *   flags=0 (not hidden).  But Android 10 WindowManager gives the wallpaper
 *   z=11000 and app windows z=21000 (APPLICATION_LAYER 2 * 10000 + 1000),
 *   and LayerVector sorts by layerStack, then z, then sequence, drawing low z
 *   first.  A z=0 layer is therefore at the bottom, behind the launcher,
 *   wallpaper and system bars; the old Java helper raised it with
 *   Transaction::setLayer(layer, Integer.MAX_VALUE - 1).  createSurface
 *   alone does not give a visible screen takeover.
 *
 *   Android 10 libgui exports no out-of-line default
 *   SurfaceComposerClient::Transaction constructor (only the copy
 *   constructor, setLayer/show/apply and the exported vtable
 *   _ZTVN7android21SurfaceComposerClient11TransactionE).  The default
 *   constructor is `= default` inline, and its exact layout is visible in
 *   libgui10.so's SurfaceControl::destroy() (which constructs one) and in the
 *   copy constructor.  raise_layer() rebuilds that empty Transaction (its
 *   vtable, two empty unordered_maps, an empty SortedVector<DisplayState>,
 *   mDesiredPresentTime=-1 and mStatus=0), calls the exported
 *   setLayer/show/apply, and destroys it through the vtable's complete-object
 *   destructor.  If any of those symbols is missing on a ROM, the raise is
 *   skipped and the layer stays at z=0 (best effort) instead of failing.
 *
 * ABI notes (AArch64, AAPCS64):
 *   - Functions returning android::sp<T> return a non-trivial C++ object
 *     through the indirect result pointer in x8.  A C struct larger than 16
 *     bytes is also returned through x8, so `struct lws_sp_result` (64 bytes)
 *     is ABI-compatible; the sp's single pointer lands in ptr[0].  This is
 *     used for SurfaceComposerClient::getDefault() and
 *     SurfaceControl::getSurface().
 *   - createSurfaceChecked()'s LayerMetadata argument is a non-trivial C++
 *     object passed by value, which the Itanium ABI passes as a pointer to a
 *     caller-owned copy (the 9th argument, on the stack).  We pass a zeroed,
 *     16-byte-aligned 512-byte buffer initialised by the platform's
 *     LayerMetadata default constructor.  (Verified by disassembling the
 *     Android 10 wrapper SurfaceComposerClient::createSurface(), which moves
 *     the object and passes its address as the 9th argument.)
 *   - android::Surface derives from ANativeObjectBase<ANativeWindow, Surface,
 *     RefBase>.  On Android 10 the dynamic RefBase base occupies offset 0 and
 *     the ANativeWindow subobject starts at offset 16 (verified: the
 *     libgui10.so Surface constructor stores the '_wnd' magic at [this+16]).
 *     We scan {16,8,0,24} and verify the android_native_base_t magic
 *     0x5f776e64 before touching the window.
 */
#include "android_display.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__ANDROID__)
#include <android/native_window.h>
#else
/* Minimal AOSP Android 10 layout so this file can also be built for the host
 * test binary; the Android target uses the NDK's <android/native_window.h>. */
typedef struct ANativeWindow ANativeWindow;
typedef struct ARect {
  int32_t left, top, right, bottom;
} ARect;
typedef struct ANativeWindow_Buffer {
  int32_t width;
  int32_t height;
  int32_t stride;
  int32_t format;
  void *bits;
  uint32_t reserved[6];
} ANativeWindow_Buffer;
#endif

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(void (*)(void)) == sizeof(void *),
               "function and data pointers must have the same size");
#endif

#define LWS_ANDROID_LAYER_NAME "lws"
#define LWS_ANDROID_DEFAULT_WIDTH 1080
#define LWS_ANDROID_DEFAULT_HEIGHT 2400
#define LWS_ANDROID_MAX_DIMENSION 16384
#define LWS_ANDROID_MAX_PIXELS ((int64_t)8192 * 8192)

/* ANativeWindow formats: AHardwareBuffer / PixelFormat values on Android 10. */
#define LWS_ANDROID_FORMAT_RGBA_8888 1
#define LWS_ANDROID_FORMAT_RGBX_8888 2
#define LWS_ANDROID_FORMAT_BGRA_8888 5

/* android_native_base_t::magic, the first field of every ANativeWindow
 * ('_wnd' in memory on little-endian). */
#define LWS_ANDROID_NATIVE_WINDOW_MAGIC 0x5f776e64u

#define LWS_ANDROID_WM_PATH "/system/bin/wm"
#define LWS_ANDROID_WM_TIMEOUT_MS 3000
#define LWS_ANDROID_WAKE_LOCK_PATH "/sys/power/wake_lock"
#define LWS_ANDROID_WAKE_UNLOCK_PATH "/sys/power/wake_unlock"
#define LWS_ANDROID_WAKE_LOCK_NAME "lws"

/* Same top z-order the old Java helper used (Integer.MAX_VALUE - 1). */
#define LWS_ANDROID_TOP_Z 0x7ffffffe

/* ------------------------------------------------------------------------- */
/* Logging                                                                   */
/* ------------------------------------------------------------------------- */

static void log_verbose(bool verbose, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void log_error(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

static void log_verbose(bool verbose, const char *fmt, ...) {
  if (!verbose)
    return;
  va_list args;
  va_start(args, fmt);
  fputs("lws: android: ", stderr);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
  va_end(args);
  fflush(stderr);
}

static void log_error(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  fputs("lws: android: ", stderr);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
  va_end(args);
  fflush(stderr);
}

/* A short interpretation of Android status_t / errno values we may see. */
static const char *status_hint(int32_t status) {
  switch (status) {
    case 0:
      return "ok";
    case -1:
      return "permission denied";
    case -2:
      return "not found";
    case -12:
      return "out of memory";
    case -13:
      return "access denied (SELinux/binder)";
    case -19:
      return "not initialised (client not connected to SurfaceFlinger)";
    case -22:
      return "invalid argument";
    case -32:
      return "dead object (SurfaceFlinger died or is unreachable)";
    case -38:
      return "invalid operation";
    case -110:
      return "timed out";
    default:
      return "error";
  }
}

/* ------------------------------------------------------------------------- */
/* Platform handle and resolved functions                                    */
/* ------------------------------------------------------------------------- */

/* A value returned by a function whose real return type is android::sp<T>.
 * Declaring the return type as this non-trivial-in-C++-size struct (64 bytes,
 * > 16) makes the compiler pass the hidden result pointer in x8, exactly like
 * the platform's sp<T> return does.  ptr[0] receives the raw T*.  The
 * remaining words are slack and the storage is kept alive for the process
 * lifetime (we never drop these references). */
struct lws_sp_result {
  void *ptr[8];
};

typedef void (*lws_fn_acquire)(ANativeWindow *window);
typedef void (*lws_fn_release)(ANativeWindow *window);
typedef int32_t (*lws_fn_lock)(ANativeWindow *window,
                               ANativeWindow_Buffer *buffer, ARect *dirty);
typedef int32_t (*lws_fn_unlock_and_post)(ANativeWindow *window);

typedef struct lws_sp_result (*lws_fn_get_default)(void);
typedef int32_t (*lws_fn_init_check)(void *client);
typedef int32_t (*lws_fn_create_checked)(void *client, const void *name,
                                         uint32_t width, uint32_t height,
                                         int32_t format, void *out_control_sp,
                                         uint32_t flags, void *parent,
                                         void *metadata);
typedef struct lws_sp_result (*lws_fn_get_surface)(void *control);
typedef int32_t (*lws_fn_validate)(void *control);
typedef void (*lws_fn_disconnect)(void *control);
typedef void (*lws_fn_metadata_ctor)(void *metadata);

typedef void (*lws_fn_string8_ctor)(void *string8, const char *text);
typedef void (*lws_fn_string8_dtor)(void *string8);

typedef void (*lws_fn_start_pool)(void);
typedef void (*lws_fn_start_thread_pool)(void *process_state);
typedef void (*lws_fn_dec_strong)(void *binder);
typedef void *(*lws_fn_check_service)(const char *name);

/* Android 10 Transaction ABI used only to raise the layer above the system
 * UI; see raise_layer(). */
typedef void (*lws_fn_sorted_vector_ctor)(void *self, size_t item_size,
                                          uint32_t flags);
typedef void *(*lws_fn_tx_set_layer)(void *transaction,
                                     const void *control_sp, int32_t z);
typedef void *(*lws_fn_tx_show)(void *transaction, const void *control_sp);
typedef int32_t (*lws_fn_tx_apply)(void *transaction, bool synchronous);
typedef void (*lws_fn_tx_destructor)(void *transaction);

struct lws_android_impl {
  bool verbose;

  /* Loaded libraries (kept open for the process lifetime). */
  void *android_handle;
  void *gui_handle;
  void *utils_handle;
  void *binder_ndk_handle;
  void *binder_handle;

  /* libandroid/libnativewindow. */
  lws_fn_acquire acquire;
  lws_fn_release release;
  lws_fn_lock lock;
  lws_fn_unlock_and_post unlock_and_post;

  /* libgui: Android 10 VNDK v29 SurfaceFlinger ABI. */
  lws_fn_get_default get_default;
  lws_fn_init_check init_check;
  lws_fn_create_checked create_checked;
  lws_fn_validate validate;
  lws_fn_disconnect disconnect;
  lws_fn_get_surface get_surface;
  lws_fn_metadata_ctor metadata_ctor;

  /* Optional Android 10 Transaction ABI used to raise the layer above the
   * system UI (see raise_layer).  All of these must resolve together. */
  void *txn_vtable;
  void *display_states_vtable;
  lws_fn_sorted_vector_ctor sorted_vector_ctor;
  lws_fn_tx_set_layer tx_set_layer;
  lws_fn_tx_show tx_show;
  lws_fn_tx_apply tx_apply;

  /* libutils. */
  lws_fn_string8_ctor string8_ctor;
  lws_fn_string8_dtor string8_dtor;

  /* Binder thread pool / service manager helpers (best effort). */
  lws_fn_start_pool start_pool;
  lws_fn_check_service check_service;
  lws_fn_dec_strong dec_strong;
  lws_fn_get_default process_state_self;
  lws_fn_start_thread_pool start_thread_pool;

  /* Owned platform objects and references.  These are deliberately retained
   * until the process exits; releasing them manually would require the hidden
   * sp token and could block on SurfaceFlinger during close(). */
  struct lws_sp_result client_sp;
  struct lws_sp_result surface_sp;
  void *control; /* SurfaceControl*, referenced by control_sp */
  void *surface; /* android::Surface*, referenced by surface_sp */
  ANativeWindow *window;

  bool window_acquired;
  bool wake_lock_held;
  bool binder_pool_started;

  /* present() diagnostics. */
  bool present_logged;
  bool bgra_warned;
  unsigned present_failures;

  /* Raw storage for objects whose real layout lives in libgui/libutils. */
  unsigned char string8[128] __attribute__((aligned(16)));
  unsigned char metadata[512] __attribute__((aligned(16)));
  struct lws_sp_result control_sp;
  unsigned char transaction[512] __attribute__((aligned(16)));
  bool string8_constructed;
};

/* ------------------------------------------------------------------------- */
/* Size discovery                                                            */
/* ------------------------------------------------------------------------- */

static bool size_valid(long width, long height) {
  if (width <= 0 || height <= 0)
    return false;
  if (width > LWS_ANDROID_MAX_DIMENSION ||
      height > LWS_ANDROID_MAX_DIMENSION)
    return false;
  return (int64_t)width * (int64_t)height <= LWS_ANDROID_MAX_PIXELS;
}

/* Scans text for "<digits>x<digits>" pairs.  With take_last=false the first
 * usable pair is returned; with take_last=true the last usable pair wins (so
 * a WindowManager "Override size" overrides the "Physical size"). */
static bool parse_wxh(const char *text, bool take_last, int *width,
                      int *height) {
  if (!text || !width || !height)
    return false;
  bool found = false;
  long result_w = 0;
  long result_h = 0;
  const char *cursor = text;
  while (*cursor != '\0') {
    if (*cursor < '0' || *cursor > '9') {
      cursor++;
      continue;
    }
    char *end_w = NULL;
    const long w = strtol(cursor, &end_w, 10);
    if (end_w == cursor) {
      cursor++;
      continue;
    }
    if (*end_w != 'x' && *end_w != 'X') {
      cursor = end_w;
      continue;
    }
    const char *height_start = end_w + 1;
    if (*height_start < '0' || *height_start > '9') {
      cursor = height_start;
      continue;
    }
    char *end_h = NULL;
    const long h = strtol(height_start, &end_h, 10);
    if (end_h == height_start) {
      cursor = height_start;
      continue;
    }
    if (size_valid(w, h)) {
      result_w = w;
      result_h = h;
      found = true;
      if (!take_last)
        break;
    }
    cursor = end_h;
  }
  if (!found)
    return false;
  *width = (int)result_w;
  *height = (int)result_h;
  return true;
}

static bool read_text_file(const char *path, char *buffer, size_t size) {
  if (!path || !buffer || size < 2)
    return false;
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0)
    return false;
  size_t used = 0;
  while (used + 1 < size) {
    const ssize_t n = read(fd, buffer + used, size - 1 - used);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (n == 0)
      break;
    used += (size_t)n;
  }
  close(fd);
  buffer[used] = '\0';
  return used > 0;
}

static bool read_fb0_size(int *width, int *height) {
  char text[128];
  if (!read_text_file("/sys/class/graphics/fb0/virtual_size", text,
                      sizeof(text)))
    return false;
  long w = 0;
  long h = 0;
  if (sscanf(text, "%ld,%ld", &w, &h) == 2 && size_valid(w, h)) {
    *width = (int)w;
    *height = (int)h;
    return true;
  }
  return parse_wxh(text, false, width, height);
}

/* Fallback: the first usable mode of the first DRM connector that has a
 * `modes` file (e.g. /sys/class/drm/card0-DSI-1/modes -> "1080x2400"). */
static bool read_drm_size(int *width, int *height) {
  DIR *dir = opendir("/sys/class/drm");
  if (!dir)
    return false;
  bool found = false;
  struct dirent *entry;
  while (!found && (entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] == '.')
      continue;
    char path[512];
    const int n = snprintf(path, sizeof(path), "/sys/class/drm/%s/modes",
                           entry->d_name);
    if (n <= 0 || (size_t)n >= sizeof(path))
      continue;
    char text[1024];
    if (!read_text_file(path, text, sizeof(text)))
      continue;
    found = parse_wxh(text, false, width, height);
  }
  closedir(dir);
  return found;
}

/* Runs `/system/bin/wm size` with a bounded wait and parses the last WxH from
 * its stdout.  fork/exec + pipe is used instead of popen so the child can be
 * killed on timeout and its stderr kept off our terminal. */
static bool read_wm_size(int *width, int *height, bool verbose) {
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) {
    log_verbose(verbose, "wm size: pipe() failed: %s", strerror(errno));
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    log_verbose(verbose, "wm size: fork() failed: %s", strerror(errno));
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    return false;
  }
  if (pid == 0) {
    /* Child: stdout to the pipe, stderr to /dev/null. */
    const int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO)
        close(devnull);
    }
    (void)dup2(pipe_fds[1], STDOUT_FILENO);
    if (pipe_fds[1] != STDOUT_FILENO)
      close(pipe_fds[1]);
    if (pipe_fds[0] != STDIN_FILENO && pipe_fds[0] != STDOUT_FILENO &&
        pipe_fds[0] != STDERR_FILENO)
      close(pipe_fds[0]);
    execl(LWS_ANDROID_WM_PATH, "wm", "size", (char *)NULL);
    _exit(127);
  }

  close(pipe_fds[1]);
  char output[1024];
  size_t used = 0;
  bool timed_out = false;
  struct timespec start;
  (void)clock_gettime(CLOCK_MONOTONIC, &start);
  while (used + 1 < sizeof(output)) {
    struct pollfd pfd;
    pfd.fd = pipe_fds[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    const int ready = poll(&pfd, 1, 500);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (ready == 0) {
      struct timespec now;
      (void)clock_gettime(CLOCK_MONOTONIC, &now);
      const long elapsed_ms =
          (now.tv_sec - start.tv_sec) * 1000L +
          (now.tv_nsec - start.tv_nsec) / 1000000L;
      if (elapsed_ms >= LWS_ANDROID_WM_TIMEOUT_MS) {
        timed_out = true;
        break;
      }
      continue;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0)
      continue;
    const ssize_t n = read(pipe_fds[0], output + used, sizeof(output) - 1 - used);
    if (n > 0) {
      used += (size_t)n;
      continue;
    }
    if (n == 0)
      break;
    if (errno == EINTR)
      continue;
    break;
  }
  output[used] = '\0';
  close(pipe_fds[0]);
  if (timed_out) {
    log_verbose(verbose, "wm size: timed out after %d ms",
                LWS_ANDROID_WM_TIMEOUT_MS);
    (void)kill(pid, SIGKILL);
  }
  int child_status = 0;
  while (waitpid(pid, &child_status, 0) < 0) {
    if (errno != EINTR)
      break;
  }
  if (timed_out)
    return false;
  if (!parse_wxh(output, true, width, height)) {
    log_verbose(verbose, "wm size: no usable WxH in its output");
    return false;
  }
  return true;
}

static void query_size_resolve(int *width, int *height, bool verbose) {
  int w = 0;
  int h = 0;
  if (read_wm_size(&w, &h, verbose)) {
    log_verbose(verbose, "size: wm size -> %dx%d", w, h);
    *width = w;
    *height = h;
    return;
  }
  if (read_fb0_size(&w, &h)) {
    log_verbose(verbose, "size: fb0 virtual_size -> %dx%d", w, h);
    *width = w;
    *height = h;
    return;
  }
  if (read_drm_size(&w, &h)) {
    log_verbose(verbose, "size: drm modes -> %dx%d", w, h);
    *width = w;
    *height = h;
    return;
  }
  *width = LWS_ANDROID_DEFAULT_WIDTH;
  *height = LWS_ANDROID_DEFAULT_HEIGHT;
  log_verbose(verbose, "size: no panel size found; using default %dx%d",
              *width, *height);
}

int lws_android_display_query_size(int *width, int *height) {
  if (!width || !height)
    return -1;
  query_size_resolve(width, height, false);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Wake lock (best effort, non-fatal)                                        */
/* ------------------------------------------------------------------------- */

static int write_sysfs(const char *path, const char *text) {
  int fd;
  do {
    fd = open(path, O_WRONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0)
    return -1;
  const size_t length = strlen(text);
  size_t written = 0;
  int saved = 0;
  while (written < length) {
    const ssize_t n = write(fd, text + written, length - written);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      saved = errno;
      break;
    }
    if (n == 0) {
      saved = EIO;
      break;
    }
    written += (size_t)n;
  }
  close(fd);
  if (written == length)
    return 0;
  errno = saved != 0 ? saved : EIO;
  return -1;
}

static void wake_lock_acquire(struct lws_android_impl *impl) {
  if (write_sysfs(LWS_ANDROID_WAKE_LOCK_PATH, LWS_ANDROID_WAKE_LOCK_NAME) == 0) {
    impl->wake_lock_held = true;
    log_verbose(impl->verbose, "wake lock: acquired '%s'",
                LWS_ANDROID_WAKE_LOCK_NAME);
  } else {
    log_verbose(impl->verbose, "wake lock: not acquired (%s); continuing",
                strerror(errno));
  }
}

static void wake_lock_release(struct lws_android_impl *impl) {
  if (!impl->wake_lock_held)
    return;
  if (write_sysfs(LWS_ANDROID_WAKE_UNLOCK_PATH, LWS_ANDROID_WAKE_LOCK_NAME) ==
      0) {
    log_verbose(impl->verbose, "wake lock: released");
  } else {
    log_verbose(impl->verbose, "wake lock: release failed (%s); continuing",
                strerror(errno));
  }
  impl->wake_lock_held = false;
}

/* ------------------------------------------------------------------------- */
/* Dynamic loading and symbol resolution                                     */
/* ------------------------------------------------------------------------- */

static const char *const kAndroidLibraryNames[] = {
    "libandroid.so",
    "/system/lib64/libandroid.so",
    NULL,
};

static const char *const kNativeWindowLibraryNames[] = {
    "libnativewindow.so",
    "/system/lib64/libnativewindow.so",
    NULL,
};

static const char *const kGuiLibraryNames[] = {
    "libgui.so",
    "/system/lib64/libgui.so",
    "/system_ext/lib64/libgui.so",
    NULL,
};

static const char *const kUtilsLibraryNames[] = {
    "libutils.so",
    "/system/lib64/libutils.so",
    NULL,
};

static const char *const kBinderNdkLibraryNames[] = {
    "libbinder_ndk.so",
    "/system/lib64/libbinder_ndk.so",
    NULL,
};

static const char *const kBinderLibraryNames[] = {
    "libbinder.so",
    "/system/lib64/libbinder.so",
    NULL,
};

/* Resolves a data symbol/function address into a function-pointer variable via
 * memcpy, avoiding object-pointer to function-pointer casts. */
static bool resolve_fn(void *handle, const char *name, void *storage,
                       size_t storage_size) {
  if (!handle || !name || !storage || storage_size != sizeof(void *))
    return false;
  dlerror();
  void *address = dlsym(handle, name);
  if (!address)
    return false;
  memcpy(storage, &address, sizeof(address));
  return true;
}

static void append_missing(char *missing, size_t missing_size,
                           const char *name) {
  if (!missing || missing_size == 0)
    return;
  const size_t used = strlen(missing);
  if (used >= missing_size - 1)
    return;
  (void)snprintf(missing + used, missing_size - used, "%s%s",
                 used != 0 ? ", " : "", name);
}

/* dlopen with RTLD_NOW, falling back to RTLD_LAZY if a dependency has an
 * unresolved symbol that we do not actually call. */
static void *dlopen_candidate(const char *name, bool *used_lazy, char *error,
                              size_t error_size) {
  bool lazy = false;
  void *handle = dlopen(name, RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    lazy = true;
    handle = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
  }
  if (!handle) {
    const char *detail = dlerror();
    if (error && error_size)
      snprintf(error, error_size, "%s: %s", name,
               detail ? detail : "dlopen failed");
    return NULL;
  }
  if (used_lazy)
    *used_lazy = lazy;
  if (error && error_size)
    error[0] = '\0';
  return handle;
}

static void *load_library(const char *const *names, const char *what,
                          bool verbose, char *error, size_t error_size) {
  char last_error[256] = "";
  for (size_t i = 0; names[i] != NULL; i++) {
    bool lazy = false;
    char this_error[256] = "";
    void *handle =
        dlopen_candidate(names[i], &lazy, this_error, sizeof(this_error));
    if (handle) {
      log_verbose(verbose, "%s: loaded %s%s", what, names[i],
                  lazy ? " (RTLD_LAZY)" : "");
      if (error && error_size)
        error[0] = '\0';
      return handle;
    }
    log_verbose(verbose, "%s: %s", what, this_error);
    snprintf(last_error, sizeof(last_error), "%s", this_error);
  }
  if (error && error_size)
    snprintf(error, error_size, "%s", last_error);
  return NULL;
}

static bool load_window_api(struct lws_android_impl *impl, char *error,
                            size_t error_size) {
  const char *const *candidates[] = {kAndroidLibraryNames,
                                     kNativeWindowLibraryNames};
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    char load_error[256] = "";
    void *handle = load_library(candidates[i],
                                i == 0 ? "libandroid" : "libnativewindow",
                                impl->verbose, load_error, sizeof(load_error));
    if (!handle) {
      log_verbose(impl->verbose, "ANativeWindow: %s", load_error);
      continue;
    }
    lws_fn_acquire acquire = NULL;
    lws_fn_release release = NULL;
    lws_fn_lock lock = NULL;
    lws_fn_unlock_and_post unlock = NULL;
    const bool ok =
        resolve_fn(handle, "ANativeWindow_acquire", &acquire,
                   sizeof(acquire)) &&
        resolve_fn(handle, "ANativeWindow_release", &release,
                   sizeof(release)) &&
        resolve_fn(handle, "ANativeWindow_lock", &lock, sizeof(lock)) &&
        resolve_fn(handle, "ANativeWindow_unlockAndPost", &unlock,
                   sizeof(unlock));
    if (!ok) {
      log_verbose(impl->verbose,
                  "ANativeWindow: %s does not export all of "
                  "acquire/release/lock/unlockAndPost",
                  i == 0 ? "libandroid.so" : "libnativewindow.so");
      continue;
    }
    impl->android_handle = handle;
    impl->acquire = acquire;
    impl->release = release;
    impl->lock = lock;
    impl->unlock_and_post = unlock;
    return true;
  }
  snprintf(error, error_size,
           "could not resolve ANativeWindow_acquire/release/lock/unlockAndPost "
           "from libandroid.so or libnativewindow.so");
  return false;
}

static bool load_gui_api(struct lws_android_impl *impl, char *error,
                         size_t error_size) {
  char load_error[256] = "";
  void *gui = load_library(kGuiLibraryNames, "libgui", impl->verbose,
                           load_error, sizeof(load_error));
  if (!gui) {
    snprintf(error, error_size, "cannot load libgui.so: %s", load_error);
    return false;
  }
  impl->gui_handle = gui;

  char missing[512] = "";
  if (!resolve_fn(gui, "_ZN7android21SurfaceComposerClient10getDefaultEv",
                  &impl->get_default, sizeof(impl->get_default)))
    append_missing(missing, sizeof(missing),
                   "_ZN7android21SurfaceComposerClient10getDefaultEv");
  if (!resolve_fn(
          gui,
          "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7Strin"
          "g8EjjiPNS_2spINS_14SurfaceControlEEEjPS5_NS_13LayerMetadataE",
          &impl->create_checked, sizeof(impl->create_checked)))
    append_missing(
        missing, sizeof(missing),
        "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7Strin"
        "g8EjjiPNS_2spINS_14SurfaceControlEEEjPS5_NS_13LayerMetadataE");
  if (!resolve_fn(gui, "_ZNK7android14SurfaceControl10getSurfaceEv",
                  &impl->get_surface, sizeof(impl->get_surface)))
    append_missing(missing, sizeof(missing),
                   "_ZNK7android14SurfaceControl10getSurfaceEv");
  if (!resolve_fn(gui, "_ZN7android13LayerMetadataC1Ev",
                  &impl->metadata_ctor, sizeof(impl->metadata_ctor)) &&
      !resolve_fn(gui, "_ZN7android13LayerMetadataC2Ev",
                  &impl->metadata_ctor, sizeof(impl->metadata_ctor)))
    append_missing(missing, sizeof(missing),
                   "_ZN7android13LayerMetadataC1Ev");
  if (missing[0] != '\0') {
    snprintf(error, error_size,
             "libgui.so is missing required Android 10 (API 29) symbols: %s",
             missing);
    return false;
  }

  if (resolve_fn(gui, "_ZNK7android21SurfaceComposerClient9initCheckEv",
                 &impl->init_check, sizeof(impl->init_check)))
    log_verbose(impl->verbose, "libgui: initCheck resolved");
  if (resolve_fn(gui, "_ZNK7android14SurfaceControl8validateEv",
                 &impl->validate, sizeof(impl->validate)))
    log_verbose(impl->verbose, "libgui: SurfaceControl::validate resolved");
  if (resolve_fn(gui, "_ZN7android14SurfaceControl10disconnectEv",
                 &impl->disconnect, sizeof(impl->disconnect)))
    log_verbose(impl->verbose, "libgui: SurfaceControl::disconnect resolved");
  return true;
}

static bool load_utils_api(struct lws_android_impl *impl, char *error,
                           size_t error_size) {
  char load_error[256] = "";
  void *utils = load_library(kUtilsLibraryNames, "libutils", impl->verbose,
                             load_error, sizeof(load_error));
  if (utils) {
    impl->utils_handle = utils;
  } else {
    log_verbose(impl->verbose,
                "libutils: %s; trying libgui's dependency group for String8",
                load_error);
    utils = impl->gui_handle;
  }
  if (!utils) {
    snprintf(error, error_size,
             "libutils.so is unavailable and libgui.so is not loaded, so "
             "String8 cannot be constructed");
    return false;
  }
  if (!resolve_fn(utils, "_ZN7android7String8C1EPKc", &impl->string8_ctor,
                  sizeof(impl->string8_ctor)) &&
      !resolve_fn(utils, "_ZN7android7String8C2EPKc", &impl->string8_ctor,
                  sizeof(impl->string8_ctor))) {
    snprintf(error, error_size,
             "cannot resolve android::String8::String8(const char*) "
             "(_ZN7android7String8C1EPKc) from libutils.so");
    return false;
  }
  if (!resolve_fn(utils, "_ZN7android7String8D1Ev", &impl->string8_dtor,
                  sizeof(impl->string8_dtor)) &&
      !resolve_fn(utils, "_ZN7android7String8D2Ev", &impl->string8_dtor,
                  sizeof(impl->string8_dtor))) {
    impl->string8_dtor = NULL;
    log_verbose(impl->verbose,
                "libutils: String8 destructor not found; layer name will be "
                "left allocated");
  }
  return true;
}

/* Resolves the Android 10 Transaction pieces used by raise_layer().  The
 * exported vtables and Transaction methods live in libgui; the
 * SortedVectorImpl item-size/flags base constructor is an undefined import in
 * libgui and exported by libutils (with libgui's dependency group as the
 * fallback).  All pieces must resolve together, otherwise the raise is
 * skipped rather than touching an incomplete ABI. */
static void load_transaction_api(struct lws_android_impl *impl) {
  void *gui = impl->gui_handle;
  void *utils = impl->utils_handle ? impl->utils_handle : impl->gui_handle;
  bool ok = true;
  if (!resolve_fn(gui,
                  "_ZTVN7android21SurfaceComposerClient11TransactionE",
                  &impl->txn_vtable, sizeof(impl->txn_vtable)))
    ok = false;
  if (!resolve_fn(gui, "_ZTVN7android12SortedVectorINS_12DisplayStateEEE",
                  &impl->display_states_vtable,
                  sizeof(impl->display_states_vtable)))
    ok = false;
  if (!resolve_fn(utils, "_ZN7android16SortedVectorImplC2Emj",
                  &impl->sorted_vector_ctor,
                  sizeof(impl->sorted_vector_ctor)))
    ok = false;
  if (!resolve_fn(gui,
                  "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKN"
                  "S_2spINS_14SurfaceControlEEEi",
                  &impl->tx_set_layer, sizeof(impl->tx_set_layer)))
    ok = false;
  if (!resolve_fn(gui,
                  "_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2sp"
                  "INS_14SurfaceControlEEE",
                  &impl->tx_show, sizeof(impl->tx_show)))
    ok = false;
  if (!resolve_fn(gui, "_ZN7android21SurfaceComposerClient11Transaction5applyEb",
                  &impl->tx_apply, sizeof(impl->tx_apply)))
    ok = false;
  if (ok)
    log_verbose(impl->verbose,
                "transaction: Android 10 Transaction ABI resolved (layer "
                "z-order raise enabled)");
  else
    log_verbose(impl->verbose,
                "transaction: Android 10 Transaction ABI incomplete; layer "
                "will stay at z=0 (possibly below the system UI)");
}

/* Best effort: binder thread pool and the SurfaceFlinger service pre-check are
 * optional.  The pre-check avoids libgui's infinite reconnect loop when
 * SurfaceFlinger is missing or denied by SELinux. */
static void load_binder_api(struct lws_android_impl *impl) {
  char load_error[256] = "";
  void *ndk = load_library(kBinderNdkLibraryNames, "libbinder_ndk",
                           impl->verbose, load_error, sizeof(load_error));
  if (ndk) {
    impl->binder_ndk_handle = ndk;
    (void)resolve_fn(ndk, "ABinderProcess_startThreadPool", &impl->start_pool,
                     sizeof(impl->start_pool));
    (void)resolve_fn(ndk, "AServiceManager_checkService",
                     &impl->check_service, sizeof(impl->check_service));
    (void)resolve_fn(ndk, "AIBinder_decStrong", &impl->dec_strong,
                     sizeof(impl->dec_strong));
    log_verbose(impl->verbose,
                "libbinder_ndk: startThreadPool=%s checkService=%s decStrong=%s",
                impl->start_pool ? "yes" : "no",
                impl->check_service ? "yes" : "no",
                impl->dec_strong ? "yes" : "no");
  } else {
    log_verbose(impl->verbose, "libbinder_ndk: %s", load_error);
  }

  char binder_error[256] = "";
  void *binder = load_library(kBinderLibraryNames, "libbinder", impl->verbose,
                              binder_error, sizeof(binder_error));
  if (binder) {
    impl->binder_handle = binder;
    (void)resolve_fn(binder, "_ZN7android12ProcessState4selfEv",
                     &impl->process_state_self,
                     sizeof(impl->process_state_self));
    (void)resolve_fn(binder, "_ZN7android12ProcessState13startThreadPoolEv",
                     &impl->start_thread_pool,
                     sizeof(impl->start_thread_pool));
    log_verbose(impl->verbose,
                "libbinder: ProcessState::self=%s startThreadPool=%s",
                impl->process_state_self ? "yes" : "no",
                impl->start_thread_pool ? "yes" : "no");
  } else {
    log_verbose(impl->verbose, "libbinder: %s", binder_error);
  }
}

static void start_binder_pool(struct lws_android_impl *impl) {
  if (impl->start_pool) {
    impl->start_pool();
    impl->binder_pool_started = true;
    log_verbose(impl->verbose,
                "binder: thread pool started via ABinderProcess_startThreadPool");
    return;
  }
  if (impl->process_state_self && impl->start_thread_pool) {
    const struct lws_sp_result state = impl->process_state_self();
    if (state.ptr[0]) {
      impl->start_thread_pool(state.ptr[0]);
      impl->binder_pool_started = true;
      log_verbose(impl->verbose,
                  "binder: thread pool started via "
                  "ProcessState::startThreadPool");
      return;
    }
    log_verbose(impl->verbose, "binder: ProcessState::self() returned null");
  }
  log_verbose(impl->verbose,
              "binder: no thread pool API available; continuing (buffer "
              "callbacks may be delayed)");
}

static bool surfaceflinger_service_available(struct lws_android_impl *impl) {
  if (!impl->check_service) {
    log_verbose(impl->verbose,
                "binder: AServiceManager_checkService unavailable; skipping "
                "the SurfaceFlinger service pre-check");
    return true;
  }
  void *binder = impl->check_service("SurfaceFlinger");
  if (!binder) {
    log_error("SurfaceFlinger is not available through the binder service "
              "manager (service not found or access denied). SurfaceFlinger "
              "must be running and this process must be allowed to talk to "
              "it; run lws as root.");
    return false;
  }
  if (impl->dec_strong)
    impl->dec_strong(binder);
  log_verbose(impl->verbose, "binder: SurfaceFlinger service is present");
  return true;
}

/* Probes the binder device that libbinder's ProcessState::self() is expected
 * to open.  Android 10 ProcessState hardcodes "/dev/binder" (kDefaultDriver)
 * and LOG_ALWAYS_FATAL()s if it cannot be opened, so a warning here gives the
 * user a clear hint before libbinder aborts.  A ROM that uses binderfs (or a
 * different path) may still work, so this probe is only advisory and never
 * fails open() by itself. */
static bool binder_device_accessible(bool verbose) {
  static const char *const kDevices[] = {
      "/dev/binder",
      "/dev/binderfs/binder",
      NULL,
  };
  for (size_t i = 0; kDevices[i] != NULL; i++) {
    const int fd = open(kDevices[i], O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      close(fd);
      log_verbose(verbose, "binder: %s is accessible", kDevices[i]);
      return true;
    }
    log_verbose(verbose, "binder: cannot open %s: %s", kDevices[i],
                strerror(errno));
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* ANativeWindow subobject lookup and teardown                               */
/* ------------------------------------------------------------------------- */

/* android::Surface is not an ANativeWindow: on Android 10 the ANativeWindow
 * subobject starts at +16 (RefBase is at offset 0).  We verify the
 * android_native_base_t magic before returning the pointer. */
static ANativeWindow *find_native_window(void *surface, intptr_t *offset_out) {
  static const intptr_t kOffsets[] = {16, 8, 0, 24};
  if (!surface)
    return NULL;
  for (size_t i = 0; i < sizeof(kOffsets) / sizeof(kOffsets[0]); i++) {
    const intptr_t offset = kOffsets[i];
    uint32_t magic = 0;
    memcpy(&magic, (const unsigned char *)surface + offset, sizeof(magic));
    if (magic == LWS_ANDROID_NATIVE_WINDOW_MAGIC) {
      if (offset_out)
        *offset_out = offset;
      return (ANativeWindow *)((unsigned char *)surface + offset);
    }
  }
  return NULL;
}

/* Releases the ANativeWindow reference, disconnects the buffer producer and
 * drops the wake lock.  The SurfaceControl/Surface sp references are
 * intentionally not released: dropping them manually needs the hidden sp
 * token (the slot address) and would make teardown wait on SurfaceFlinger.
 * The layer is removed when the process exits and SurfaceFlinger drops the
 * client's binder references. */
static void destroy_impl(struct lws_android_impl *impl) {
  if (!impl)
    return;
  if (impl->window_acquired && impl->release && impl->window) {
    impl->release(impl->window);
    impl->window = NULL;
    impl->window_acquired = false;
  }
  if (impl->control && impl->disconnect)
    impl->disconnect(impl->control);
  impl->control = NULL;
  wake_lock_release(impl);
  if (impl->string8_constructed && impl->string8_dtor)
    impl->string8_dtor(impl->string8);
  impl->string8_constructed = false;
  free(impl);
}

/* ------------------------------------------------------------------------- */
/* Layer z-order                                                             */
/* ------------------------------------------------------------------------- */

/* Returns true if the vtable at `vtable` has a non-null first function entry
 * (at +0x10: offset-to-top and typeinfo come first in the Itanium ABI). */
static bool vtable_entry_present(const void *vtable, size_t offset) {
  if (!vtable)
    return false;
  void *entry = NULL;
  memcpy(&entry, (const unsigned char *)vtable + offset, sizeof(entry));
  return entry != NULL;
}

static bool transaction_available(const struct lws_android_impl *impl) {
  return impl->txn_vtable != NULL && impl->display_states_vtable != NULL &&
         impl->sorted_vector_ctor != NULL && impl->tx_set_layer != NULL &&
         impl->tx_show != NULL && impl->tx_apply != NULL &&
         vtable_entry_present(impl->txn_vtable, 16) &&
         vtable_entry_present(impl->display_states_vtable, 16);
}

/* Raises the layer above Android's system UI.
 *
 * Android 10 WindowManager assigns the wallpaper z=11000 and app windows
 * z=21000 (APPLICATION_LAYER 2 * 10000 + 1000); LayerVector sorts by
 * layerStack, then z, then sequence, and SurfaceFlinger draws low z first.
 * A fresh layer at z=0/layerStack=0 is therefore at the bottom, behind the
 * launcher and wallpaper, even though its flags say it is visible.  The old
 * Java helper raised it to Integer.MAX_VALUE - 1 with a Transaction, which
 * Android 10 libgui has no out-of-line default constructor for.
 *
 * The default constructor is `= default` inline, so its ABI layout is fixed
 * by the Android 10 (VNDK v29) headers and observable in libgui10.so:
 *   - SurfaceControl::destroy() contains the inlined default constructor;
 *   - Transaction::Transaction(Transaction const&) builds the same members
 *     and copies the scalars;
 *   - Transaction::apply() reads mStatus at offset 0xb8.
 * Verified object layout (0xc0 bytes, 8/16-byte aligned):
 *   +0x00  vptr = Transaction vtable + 0x10 (vtable symbol is exported; its
 *          +0x10 entry is the complete-object destructor D1, +0x18 is D0)
 *   +0x08  mComposerStates  (libc++ unordered_map, empty: zeros, with
 *                           max_load_factor 1.0f at +0x28)
 *   +0x30  mDisplayStates   (SortedVector<DisplayState>, 0x28 bytes; item
 *                           size 0x48; SortedVectorImpl base ctor then the
 *                           SortedVector<DisplayState> vtable)
 *   +0x58  mListenerCallbacks (unordered_map, empty, max_load 1.0f at +0x78)
 *   +0x80  mForceSynchronous, +0x84 mTransactionNestCount, bools at +0x88
 *   +0x90  mDesiredPresentTime (int64, -1)
 *   +0x98  mInputWindowCommands (empty vector + flags, all zero)
 *   +0xb8  mStatus (int32, 0)
 *
 * We construct this object, call the exported setLayer/show/apply, then
 * destroy it through D1 and zero the buffer.  If any piece of that ABI is
 * missing on a ROM, the raise is skipped and the layer stays at z=0 (best
 * effort).  A failure from apply() is reported as an open failure because the
 * layer would otherwise be hidden behind Android's windows. */
static bool raise_layer(struct lws_android_impl *impl, char *error,
                        size_t error_size) {
  if (!transaction_available(impl)) {
    log_error("warning: Android 10 Transaction ABI is unavailable, so the "
              "layer cannot be raised above the system UI; leaving it at z=0 "
              "(it may be hidden behind Android's windows).");
    return true;
  }

  unsigned char *txn = impl->transaction;
  memset(txn, 0, sizeof(impl->transaction));

  /* vptr = vtable symbol + 0x10 (offset-to-top and typeinfo come first). */
  void *vptr = (void *)((const unsigned char *)impl->txn_vtable + 16);
  memcpy(txn + 0x00, &vptr, sizeof(vptr));

  /* Empty libc++ unordered_maps: max_load_factor 1.0f at +0x28 and +0x78. */
  const float load_factor = 1.0f;
  memcpy(txn + 0x28, &load_factor, sizeof(load_factor));
  memcpy(txn + 0x78, &load_factor, sizeof(load_factor));

  /* mDisplayStates: construct the SortedVectorImpl base at +0x30, then put
   * the derived SortedVector<DisplayState> vtable in place, exactly as the
   * inlined Transaction() default constructor does. */
  impl->sorted_vector_ctor(txn + 0x30, 0x48u, 0u);
  void *display_states_vptr =
      (void *)((const unsigned char *)impl->display_states_vtable + 16);
  memcpy(txn + 0x30, &display_states_vptr, sizeof(display_states_vptr));

  /* mDesiredPresentTime = -1; mStatus at +0xb8 stays 0 from the memset. */
  const int64_t desired_present_time = -1;
  memcpy(txn + 0x90, &desired_present_time, sizeof(desired_present_time));

  /* control_sp's first word is the sp<SurfaceControl> pointer; setLayer and
   * show take const sp<SurfaceControl>&. */
  impl->tx_set_layer(txn, &impl->control_sp, LWS_ANDROID_TOP_Z);
  impl->tx_show(txn, &impl->control_sp);
  /* Asynchronous apply, like the old Java `Transaction.apply()`: SF updates
   * mCurrentState before setTransactionState returns, and a synchronous apply
   * would additionally wait for the next SF commit (up to 5 s if the panel is
   * off). */
  const int32_t status = impl->tx_apply(txn, false);

  /* Destroy through the vtable's complete-object destructor (D1): it releases
   * the sp references held in the maps and frees their nodes, without
   * freeing our raw buffer. */
  void *destructor_address = NULL;
  memcpy(&destructor_address,
         (const unsigned char *)impl->txn_vtable + 16,
         sizeof(destructor_address));
  if (destructor_address) {
    lws_fn_tx_destructor destroy = NULL;
    memcpy(&destroy, &destructor_address, sizeof(destroy));
    destroy(txn);
  }
  memset(txn, 0, sizeof(impl->transaction));

  if (status != 0) {
    snprintf(error, error_size,
             "SurfaceFlinger refused to raise the layer above the system UI "
             "(Transaction::setLayer(%d)/show/apply returned status %d: %s); "
             "without it the layer would stay behind Android's windows",
             (int)LWS_ANDROID_TOP_Z, (int)status, status_hint(status));
    return false;
  }
  log_verbose(impl->verbose,
              "layer z-order: setLayer(%d) + show applied (status 0)",
              (int)LWS_ANDROID_TOP_Z);
  return true;
}

/* ------------------------------------------------------------------------- */
/* Open                                                                      */
/* ------------------------------------------------------------------------- */

bool lws_android_display_open(struct lws_android_display *display, int width,
                              int height, bool verbose) {
  if (!display)
    return false;
  if (display->impl != NULL) {
    log_error("display handle is already open; close it first");
    return false;
  }
  memset(display, 0, sizeof(*display));

  const uid_t uid = geteuid();
  if (uid != 0) {
    log_error("root is required: effective uid is %lu, but SurfaceFlinger only "
              "grants layer creation to root (or to system/graphics uids). "
              "Run lws as root, or use --no-output for headless composition.",
              (unsigned long)uid);
    return false;
  }

  if (!binder_device_accessible(verbose)) {
    log_error("warning: cannot open /dev/binder or /dev/binderfs/binder; "
              "libbinder's ProcessState may abort when it opens its binder "
              "driver. Continuing anyway.");
  }

  if (width <= 0 || height <= 0) {
    int queried_w = 0;
    int queried_h = 0;
    query_size_resolve(&queried_w, &queried_h, verbose);
    if (width <= 0)
      width = queried_w;
    if (height <= 0)
      height = queried_h;
    log_verbose(verbose, "size: using %dx%d", width, height);
  }
  if (!size_valid(width, height)) {
    log_error("invalid output size %dx%d: width and height must be 1..%d and "
              "the total must not exceed %lld pixels",
              width, height, LWS_ANDROID_MAX_DIMENSION,
              (long long)LWS_ANDROID_MAX_PIXELS);
    return false;
  }

  struct lws_android_impl *impl = calloc(1, sizeof(*impl));
  if (!impl) {
    log_error("out of memory");
    return false;
  }
  impl->verbose = verbose;

  char error[512] = "";
  if (!load_window_api(impl, error, sizeof(error))) {
    log_error("%s", error);
    free(impl);
    return false;
  }
  if (!load_gui_api(impl, error, sizeof(error))) {
    log_error("%s", error);
    free(impl);
    return false;
  }
  if (!load_utils_api(impl, error, sizeof(error))) {
    log_error("%s", error);
    free(impl);
    return false;
  }
  load_transaction_api(impl);
  load_binder_api(impl);

  start_binder_pool(impl);
  if (!surfaceflinger_service_available(impl)) {
    free(impl);
    return false;
  }

  /* SurfaceComposerClient::getDefault() -> sp<SurfaceComposerClient>.  The sp
   * is returned through x8; ptr[0] is the client.  The returned reference is
   * kept for the process lifetime. */
  impl->client_sp = impl->get_default();
  if (!impl->client_sp.ptr[0]) {
    log_error("SurfaceComposerClient::getDefault() returned no client; "
              "SurfaceFlinger may not be running");
    free(impl);
    return false;
  }
  log_verbose(verbose, "SurfaceComposerClient: %p", impl->client_sp.ptr[0]);

  if (impl->init_check) {
    const int32_t status = impl->init_check(impl->client_sp.ptr[0]);
    if (status != 0) {
      log_error("SurfaceComposerClient::initCheck() failed: status %d (%s); "
                "cannot connect to SurfaceFlinger",
                (int)status, status_hint(status));
      free(impl);
      return false;
    }
    log_verbose(verbose, "SurfaceComposerClient: connected (initCheck=0)");
  }

  /* Build the layer name and the (empty) LayerMetadata object with the
   * platform's own constructors; both must stay alive until the layer exists
   * (and the LayerMetadata object is moved from by createSurfaceChecked). */
  memset(impl->string8, 0, sizeof(impl->string8));
  impl->string8_ctor(impl->string8, LWS_ANDROID_LAYER_NAME);
  impl->string8_constructed = true;
  memset(impl->metadata, 0, sizeof(impl->metadata));
  impl->metadata_ctor(impl->metadata);
  log_verbose(verbose, "layer name: '%s'", LWS_ANDROID_LAYER_NAME);

  memset(&impl->control_sp, 0, sizeof(impl->control_sp));
  const int32_t create_status = impl->create_checked(
      impl->client_sp.ptr[0], impl->string8, (uint32_t)width, (uint32_t)height,
      LWS_ANDROID_FORMAT_RGBA_8888, &impl->control_sp, 0u /* flags */,
      NULL /* parent: root layer */, impl->metadata);
  if (create_status != 0) {
    log_error("SurfaceFlinger refused to create the %dx%d layer: "
              "createSurfaceChecked status %d (%s)",
              width, height, (int)create_status,
              status_hint(create_status));
    if (create_status == -1 || create_status == -13)
      log_error("hint: uid 0 normally passes SurfaceFlinger's access check, "
                "so this usually means SELinux/binder denied the transaction; "
                "check the su domain and 'dmesg | grep avc'");
    destroy_impl(impl);
    return false;
  }
  impl->control = impl->control_sp.ptr[0];
  if (!impl->control) {
    log_error("createSurfaceChecked returned success but no SurfaceControl");
    destroy_impl(impl);
    return false;
  }
  log_verbose(verbose,
              "SurfaceControl: %p (%dx%d, RGBA_8888, flags=0, parent=NULL)",
              impl->control, width, height);

  if (impl->validate) {
    const int32_t valid = impl->validate(impl->control);
    if (valid != 0) {
      log_error("SurfaceControl::validate() failed: status %d (%s)",
                (int)valid, status_hint(valid));
      destroy_impl(impl);
      return false;
    }
    log_verbose(verbose, "SurfaceControl: validate=ok");
  }

  /* Raise the layer above the launcher/wallpaper/system bars; without this it
   * would sit at z=0 behind them (see raise_layer). */
  char raise_error[512] = "";
  if (!raise_layer(impl, raise_error, sizeof(raise_error))) {
    log_error("%s", raise_error);
    destroy_impl(impl);
    return false;
  }

  /* SurfaceControl::getSurface() const -> sp<Surface> (again via x8). */
  impl->surface_sp = impl->get_surface(impl->control);
  impl->surface = impl->surface_sp.ptr[0];
  if (!impl->surface) {
    log_error("SurfaceControl::getSurface() returned no Surface");
    destroy_impl(impl);
    return false;
  }
  log_verbose(verbose, "Surface: %p", impl->surface);

  /* Locate and verify the ANativeWindow subobject before acquiring it. */
  intptr_t window_offset = -1;
  impl->window = find_native_window(impl->surface, &window_offset);
  if (!impl->window) {
    log_error("android::Surface at %p does not expose an ANativeWindow "
              "subobject with magic 0x%08x at offsets 16, 8, 0 or 24; this "
              "libgui layout is not the expected Android 10 (API 29) layout",
              impl->surface, (unsigned)LWS_ANDROID_NATIVE_WINDOW_MAGIC);
    destroy_impl(impl);
    return false;
  }
  impl->acquire(impl->window);
  impl->window_acquired = true;
  log_verbose(verbose, "ANativeWindow: %p (Surface offset %ld, magic '_wnd')",
              (void *)impl->window, (long)window_offset);

  wake_lock_acquire(impl);

  display->window = impl->window;
  display->width = width;
  display->height = height;
  display->impl = impl;
  log_verbose(verbose, "display ready: layer '%s' %dx%d", LWS_ANDROID_LAYER_NAME,
              width, height);
  return true;
}

/* ------------------------------------------------------------------------- */
/* Present                                                                   */
/* ------------------------------------------------------------------------- */

static bool present_should_log(struct lws_android_impl *impl) {
  impl->present_failures++;
  return impl->present_failures <= 3 || (impl->present_failures % 300u) == 0;
}

bool lws_android_display_present(struct lws_android_display *display,
                                 const uint32_t *pixels, int width, int height,
                                 int stride) {
  if (!display || !display->impl)
    return false;
  struct lws_android_impl *impl = display->impl;
  if (!impl->window || !impl->lock || !impl->unlock_and_post) {
    log_error("present called without an open display");
    return false;
  }
  if (!pixels || width <= 0 || height <= 0 || stride < width) {
    log_error("present: invalid source (pixels=%p, %dx%d, stride=%d)",
              (const void *)pixels, width, height, stride);
    return false;
  }

  ANativeWindow_Buffer buffer;
  memset(&buffer, 0, sizeof(buffer));
  int32_t status = impl->lock(impl->window, &buffer, NULL);
  if (status != 0) {
    if (present_should_log(impl))
      log_error("ANativeWindow_lock failed: status %d (%s)", (int)status,
                status_hint(status));
    else
      log_verbose(impl->verbose, "ANativeWindow_lock failed: status %d (%s)",
                  (int)status, status_hint(status));
    return false;
  }

  const char *problem = NULL;
  if (!buffer.bits)
    problem = "buffer has no pixel memory";
  else if (buffer.width <= 0 || buffer.height <= 0)
    problem = "buffer has invalid dimensions";
  else if (buffer.stride < buffer.width)
    problem = "buffer stride is smaller than its width";
  else if (buffer.format != LWS_ANDROID_FORMAT_RGBA_8888 &&
           buffer.format != LWS_ANDROID_FORMAT_RGBX_8888 &&
           buffer.format != LWS_ANDROID_FORMAT_BGRA_8888)
    problem = "buffer has an unexpected pixel format";

  if (problem) {
    if (present_should_log(impl))
      log_error("present: %s (buffer %dx%d stride %d format %d)", problem,
                (int)buffer.width, (int)buffer.height, (int)buffer.stride,
                (int)buffer.format);
    else
      log_verbose(impl->verbose,
                  "present: %s (buffer %dx%d stride %d format %d)", problem,
                  (int)buffer.width, (int)buffer.height, (int)buffer.stride,
                  (int)buffer.format);
    const int32_t unres = impl->unlock_and_post(impl->window);
    if (unres != 0)
      log_verbose(impl->verbose,
                  "ANativeWindow_unlockAndPost after a rejected buffer "
                  "failed: status %d (%s)",
                  (int)unres, status_hint(unres));
    return false;
  }

  if (!impl->present_logged) {
    log_verbose(impl->verbose,
                "present: first buffer %dx%d stride %d format %d",
                (int)buffer.width, (int)buffer.height, (int)buffer.stride,
                (int)buffer.format);
    impl->present_logged = true;
  }
  if (buffer.format == LWS_ANDROID_FORMAT_BGRA_8888 && !impl->bgra_warned) {
    log_verbose(impl->verbose,
                "present: buffer is BGRA_8888; swapping red and blue while "
                "copying");
    impl->bgra_warned = true;
  }

  int copy_w = width < buffer.width ? width : buffer.width;
  if (copy_w > buffer.stride)
    copy_w = buffer.stride;
  int copy_h = height < buffer.height ? height : buffer.height;
  if (copy_w > 0 && copy_h > 0) {
    for (int y = 0; y < copy_h; y++) {
      uint32_t *dst = (uint32_t *)buffer.bits +
                      (size_t)y * (size_t)buffer.stride;
      const uint32_t *src = pixels + (size_t)y * (size_t)stride;
      if (buffer.format == LWS_ANDROID_FORMAT_BGRA_8888) {
        for (int x = 0; x < copy_w; x++) {
          const uint32_t p = src[x];
          dst[x] = (p & 0xff00ff00u) | ((p & 0x000000ffu) << 16) |
                   ((p >> 16) & 0x000000ffu);
        }
      } else {
        memcpy(dst, src, (size_t)copy_w * sizeof(uint32_t));
      }
    }
  }

  status = impl->unlock_and_post(impl->window);
  if (status != 0) {
    if (present_should_log(impl))
      log_error("ANativeWindow_unlockAndPost failed: status %d (%s)",
                (int)status, status_hint(status));
    else
      log_verbose(impl->verbose,
                  "ANativeWindow_unlockAndPost failed: status %d (%s)",
                  (int)status, status_hint(status));
    return false;
  }
  impl->present_failures = 0;
  return true;
}

/* ------------------------------------------------------------------------- */
/* Close                                                                     */
/* ------------------------------------------------------------------------- */

void lws_android_display_close(struct lws_android_display *display) {
  if (!display)
    return;
  struct lws_android_impl *impl = display->impl;
  display->impl = NULL;
  display->window = NULL;
  display->width = 0;
  display->height = 0;
  if (!impl)
    return;
  log_verbose(impl->verbose, "closing display");
  destroy_impl(impl);
}
