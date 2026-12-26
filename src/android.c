/* The compositor inside app_process: runs liblws.so against the SurfaceFlinger
 * layer that java/lws/Screen.java created and presents through ANativeWindow.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Screen.java calls serve(Surface, listenFd, controlFd, width, height,
 * inputFds) once. The launcher has already bound the sockets, unpacked the
 * payload, probed/grabbed input devices and prepared any screenshot or record
 * paths; the options that are not part of that fixed argument list arrive as
 * environment variables set by src/launcher.c for this child only.
 */
#include "lws.h"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TAG "lws"
#define DEFAULT_RUNTIME_DIR "/data/local/lws"
#define DEFAULT_SOCKET_NAME "wayland-0"
#define DEFAULT_RECORD_FPS 30

/* Logs to both logcat (tag "lws") and stderr, which the launcher's terminal
 * sees. Formatting first keeps both copies identical and lets us call the
 * plain __android_log_print(). */
static void alog(int priority, const char *fmt, ...) {
  char message[1024];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(message, sizeof(message), fmt, ap);
  va_end(ap);
  if (n < 0)
    return;
  __android_log_print(priority, TAG, "%s", message);
  fprintf(stderr, "lws: %s\n", message);
  fflush(stderr);
}

static const char *env_nonempty(const char *name) {
  const char *value = getenv(name);
  return value && *value ? value : NULL;
}

/* Parses a non-negative decimal environment variable; fallback on anything
 * unexpected, so a bad environment cannot make the helper misbehave. */
static int env_int(const char *name, int fallback) {
  const char *value = env_nonempty(name);
  if (!value)
    return fallback;
  char *end = NULL;
  errno = 0;
  const long number = strtol(value, &end, 10);
  if (errno || !end || *end || number < 0 || number > 1000000)
    return fallback;
  return (int)number;
}

static bool env_flag(const char *name) {
  const char *value = env_nonempty(name);
  return value && strcmp(value, "0") != 0 && strcmp(value, "false") != 0;
}

JNIEXPORT jboolean JNICALL Java_lws_Screen_serve(
    JNIEnv *env, jclass screen, jobject surface, jint listen_fd,
    jint control_fd, jint width, jint height, jintArray input_fds) {
  (void)screen;
  struct lws_config config;
  struct lws_platform platform;
  memset(&config, 0, sizeof(config));
  memset(&platform, 0, sizeof(platform));

  ANativeWindow *window = NULL;
  struct lws *lws = NULL;
  int *fds = NULL;
  jsize input_count = 0;
  char *own_socket_path = NULL;
  char *own_control_path = NULL;
  bool handed_to_compositor = false;
  jboolean result = JNI_FALSE;

  if (!surface) {
    alog(ANDROID_LOG_ERROR, "serve() was called without a Surface");
    return JNI_FALSE;
  }
  if (listen_fd < 0) {
    alog(ANDROID_LOG_ERROR, "no Wayland listen fd (got %d)", (int)listen_fd);
    return JNI_FALSE;
  }
  if (width < 1 || height < 1 || width > 16384 || height > 16384) {
    alog(ANDROID_LOG_ERROR, "invalid output size %dx%d", (int)width,
         (int)height);
    return JNI_FALSE;
  }

  if (input_fds) {
    input_count = (*env)->GetArrayLength(env, input_fds);
    if (input_count < 0 || input_count > LWS_MAX_INPUTS) {
      alog(ANDROID_LOG_ERROR, "too many input fds: %d (max %d)",
           (int)input_count, LWS_MAX_INPUTS);
      return JNI_FALSE;
    }
    if (input_count > 0) {
      fds = malloc(sizeof(int) * (size_t)input_count);
      if (!fds) {
        alog(ANDROID_LOG_ERROR, "out of memory for %d input fds",
             (int)input_count);
        return JNI_FALSE;
      }
      jint *elements = (*env)->GetIntArrayElements(env, input_fds, NULL);
      if (!elements) {
        alog(ANDROID_LOG_ERROR, "cannot read the input fd array");
        free(fds);
        fds = NULL;
        return JNI_FALSE;
      }
      for (jsize i = 0; i < input_count; i++)
        fds[i] = (int)elements[i];
      (*env)->ReleaseIntArrayElements(env, input_fds, elements, JNI_ABORT);
    }
  }

  window = ANativeWindow_fromSurface(env, surface);
  if (!window) {
    alog(ANDROID_LOG_ERROR, "ANativeWindow_fromSurface failed");
    goto out;
  }
  /* The compositor draws RGBA_8888 premultiplied pixels; the layer was built
   * with the same format and size by Screen.java. */
  if (ANativeWindow_setBuffersGeometry(window, width, height,
                                       WINDOW_FORMAT_RGBA_8888) != 0) {
    alog(ANDROID_LOG_ERROR,
         "ANativeWindow_setBuffersGeometry(%dx%d, RGBA_8888) failed",
         (int)width, (int)height);
    goto out;
  }

  config.no_output = false;
  config.width = (int)width;
  config.height = (int)height;

  /* launcher.c sets these for this child; the fallbacks keep a manually
   * launched helper working too. */
  const char *runtime = env_nonempty("XDG_RUNTIME_DIR");
  if (!runtime)
    runtime = DEFAULT_RUNTIME_DIR;
  const char *socket_name = env_nonempty("WAYLAND_DISPLAY");
  if (!socket_name)
    socket_name = DEFAULT_SOCKET_NAME;
  config.runtime_dir = runtime;
  config.socket_name = socket_name;
  const char *socket_path = env_nonempty("LWS_SOCKET_PATH");
  if (socket_path) {
    own_socket_path = lws_strdup(socket_path);
  } else if (strchr(socket_name, '/')) {
    own_socket_path = lws_strdup(socket_name);
  } else {
    own_socket_path = lws_strdup_printf("%s/%s", runtime, socket_name);
  }
  if (!own_socket_path) {
    alog(ANDROID_LOG_ERROR, "out of memory resolving the socket path");
    goto out;
  }
  config.socket_path = own_socket_path;

  const char *control_path = env_nonempty("LWS_CONTROL_PATH");
  if (!control_path)
    control_path = env_nonempty("LWS_CONTROL");
  if (control_path) {
    own_control_path = lws_strdup(control_path);
    if (!own_control_path) {
      alog(ANDROID_LOG_ERROR, "out of memory resolving the control path");
      goto out;
    }
    config.control = own_control_path;
    config.control_path = own_control_path;
  }

  config.screenshot = env_nonempty("LWS_SCREENSHOT");
  config.record_dir = env_nonempty("LWS_RECORD_DIR");
  config.record_fps = env_int("LWS_RECORD_FPS", DEFAULT_RECORD_FPS);
  if (config.record_fps < 1)
    config.record_fps = DEFAULT_RECORD_FPS;
  config.exit_after = env_int("LWS_EXIT_AFTER", 0);
  config.verbose = env_flag("LWS_VERBOSE");
  config.no_cursor = env_flag("LWS_NO_CURSOR");
  config.grab = false; /* the launcher already grabbed the devices it owns */

  lws_log_set_verbose(config.verbose);

  platform.native_window = window;
  platform.listen_fd = (int)listen_fd;
  platform.control_fd = (int)control_fd;
  platform.input_count = (int)input_count;
  for (jsize i = 0; i < input_count; i++)
    platform.input_fds[i] = fds[i];

  alog(ANDROID_LOG_INFO,
       "starting compositor %dx%d (listen fd %d, control fd %d, %d input%s)",
       (int)width, (int)height, (int)listen_fd, (int)control_fd,
       (int)input_count, input_count == 1 ? "" : "s");

  /* From here on lws_create() owns the platform fds, whether it succeeds or
   * fails; we only keep the Java-side window reference. */
  handed_to_compositor = true;
  lws = lws_create(&config, &platform);
  if (!lws) {
    alog(ANDROID_LOG_ERROR, "lws_create failed");
    goto out;
  }
  const int code = lws_run(lws);
  lws_destroy(lws);
  lws = NULL;
  if (code == 0) {
    alog(ANDROID_LOG_INFO, "compositor stopped cleanly");
    result = JNI_TRUE;
  } else {
    alog(ANDROID_LOG_ERROR, "compositor exited with code %d", code);
  }

out:
  if (!handed_to_compositor) {
    /* We failed before handing anything over: close what we were given. */
    for (jsize i = 0; i < input_count; i++)
      if (fds[i] >= 0)
        close(fds[i]);
    if (listen_fd >= 0)
      close((int)listen_fd);
    if (control_fd >= 0)
      close((int)control_fd);
  }
  if (window)
    ANativeWindow_release(window);
  free(fds);
  free(own_socket_path);
  free(own_control_path);
  return result;
}
