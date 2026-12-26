/* Pure C Android display backend: a root SurfaceFlinger layer and its
 * ANativeWindow, created directly through the Android 10 (API 29 / VNDK v29)
 * libgui ABI.  No Java, no app_process, no JNI, no C++ sources.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The implementation lives in android_display.c and is only built for the
 * Android target.  The header itself only needs <stdbool.h> and <stdint.h>, so
 * main.c and output.c can include it without pulling in Android headers.
 *
 * Usage:
 *
 *   struct lws_android_display display;
 *   memset(&display, 0, sizeof(display));
 *   if (!lws_android_display_open(&display, 0, 0, verbose))
 *     ... error already logged ...
 *   // display.width / display.height are the resolved output size.
 *   // Pass &display to the compositor; output.c calls present() with it.
 *   lws_android_display_present(&display, pixels, width, height, stride);
 *   lws_android_display_close(&display);
 *
 * Android system libraries (libandroid/libnativewindow, libgui, libutils,
 * libbinder_ndk/libbinder) are loaded with dlopen() at open time; the program
 * does not link -landroid.  Root (effective uid 0) is required.
 */
#ifndef LWS_ANDROID_DISPLAY_H
#define LWS_ANDROID_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

/* Opaque Android display handle.  Zero-initialise it before the first open();
 * all members are private to android_display.c except width/height, which are
 * the layer's resolved geometry after a successful open. */
struct lws_android_display {
  void *window; /* internal: ANativeWindow* acquired for this layer */
  int width;    /* layer / output width in pixels */
  int height;   /* layer / output height in pixels */
  void *impl;   /* private state owned by android_display.c */
};

/* Resolve the panel's natural output size without touching the display.
 *
 * Tries, in order:
 *   1. `/system/bin/wm size` (fork/exec; the last WxH in its output wins, so
 *      an Override size takes precedence over the Physical size),
 *   2. `/sys/class/graphics/fb0/virtual_size`,
 *   3. the first usable mode in `/sys/class/drm/<connector>/modes`,
 *   4. 1080x2400.
 *
 * Always fills both outputs on success.  Returns 0 on success, -1 if either
 * pointer is NULL.  Safe to call before any display library is loaded; it
 * forks/execs, so call it before starting threads. */
int lws_android_display_query_size(int *width, int *height);

/* Create a root SurfaceFlinger layer of width x height in RGBA_8888 format
 * (name "lws", flags 0, parent NULL) and acquire its ANativeWindow.
 *
 * If width or height is <= 0, the missing dimension(s) are resolved with
 * lws_android_display_query_size(); 0,0 therefore means "use the panel size".
 * On success display->window, display->width, display->height and
 * display->impl are set and the caller owns the handle until close().
 *
 * Requires effective uid 0 (root).  Logs every resolved library/symbol and
 * step to stderr when `verbose` is true; errors are always logged to stderr
 * with a "lws: android: " prefix and a reason.  Returns false on any failure
 * (not root, binder/libgui unavailable, missing symbol, SurfaceFlinger
 * refused, or an unexpected Surface layout) and leaves *display zeroed.
 *
 * On Android 10 createSurfaceChecked adds a root layer to mCurrentState for
 * root callers.  The new layer defaults to z=0/layerStack=0/flags=0, which is
 * below the launcher and wallpaper (WindowManager uses z>=11000), so open()
 * also raises it above the system UI with a best-effort Transaction built
 * from the Android 10 libgui ABI (see android_display.c).  If that ABI is not
 * available on a ROM, the layer is left at z=0. */
bool lws_android_display_open(struct lws_android_display *display, int width,
                              int height, bool verbose);

/* Present one frame: lock the layer's ANativeWindow buffer, validate its
 * dimensions/stride/format, copy `width` x `height` RGBA pixels (memory order
 * R,G,B,A, premultiplied; `stride` is the source row stride in pixels), then
 * unlockAndPost.  Returns false and logs (rate-limited) on failure.
 *
 * `pixels` is borrowed for the duration of the call.  This function does not
 * call ANativeWindow_setBuffersGeometry; the layer geometry and RGBA_8888
 * format are set when the layer is created. */
bool lws_android_display_present(struct lws_android_display *display,
                                 const uint32_t *pixels, int width, int height,
                                 int stride);

/* Release the layer's ANativeWindow reference, disconnect the buffer producer
 * and drop the wake lock.  Safe on a zeroed or already-closed handle, and
 * idempotent.  The SurfaceControl/Surface references are intentionally held
 * until the process exits (main() closes the display just before returning),
 * at which point SurfaceFlinger removes the layer. */
void lws_android_display_close(struct lws_android_display *display);

#endif /* LWS_ANDROID_DISPLAY_H */
