/* The Android side of the default backend: prepare sockets, payload and input
 * devices as root, then run the screen helper as uid 1000 under app_process.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Lws cannot create a SurfaceFlinger layer from a static executable, so the
 * default Android output forks a small Java helper (java/lws/Screen.java) with
 * liblws.so, exactly as Zygone does. This launcher owns everything that needs
 * root: the Wayland and control sockets, the payload directory, the writable
 * screenshot/record locations and the grabbed input devices. It hands the
 * listening sockets and input fds to the helper as fds 4, 5 and 6.., waits for
 * it, forwards signals, and cleans up the sockets afterwards.
 */
#include "lws.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define APP_PROCESS "/system/bin/app_process"
#define PAYLOAD_DIR "/data/local/lws"
#define DEFAULT_RUNTIME_DIR "/data/local/lws"
#define FALLBACK_WIDTH 1080
#define FALLBACK_HEIGHT 2400
#define AID_SYSTEM 1000
#define AID_GRAPHICS 1003

/* As Zygone sets it: wm, settings and app_process are found through the system
 * PATH, not through whatever shell started us. */
#define ANDROID_PATH                                                           \
  "/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:"       \
  "/system_ext/bin:/system/bin:/system/xbin:/odm/bin:/vendor/bin:/vendor/xbin"

/* Signal flags set by the handlers and consumed by the wait loop. */
static volatile sig_atomic_t term_requested;
static volatile sig_atomic_t usr1_requested;

static void handle_term(int sig) {
  (void)sig;
  term_requested = 1;
}

static void handle_usr1(int sig) {
  (void)sig;
  usr1_requested = 1;
}

/* SIGINT, SIGTERM and SIGHUP all stop the helper with SIGTERM; SIGUSR1 asks it
 * for a screenshot. No SA_RESTART: waitpid() returns EINTR so the loop can
 * forward the signal promptly. */
static void install_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sa.sa_handler = handle_term;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  sa.sa_handler = handle_usr1;
  sigaction(SIGUSR1, &sa, NULL);
}

/* Children must start with clean signal dispositions: main() ignores SIGPIPE,
 * and our handlers must not survive exec into app_process or wm. */
static void reset_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = SIG_DFL;
  const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2,
                         SIGPIPE, SIGCHLD};
  for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
    sigaction(signals[i], &sa, NULL);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, NULL);
}

/* Closes every descriptor >= 3 except those in keep[]. Used in forked children
 * before exec, so no parent socket or input device leaks into app_process. */
static void close_except(const int *keep, int keep_count) {
  DIR *dir = opendir("/proc/self/fd");
  if (dir) {
    const int dir_fd = dirfd(dir);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
      const int fd = atoi(entry->d_name);
      if (fd < 3 || fd == dir_fd)
        continue;
      bool wanted = false;
      for (int i = 0; i < keep_count; i++) {
        if (keep[i] == fd) {
          wanted = true;
          break;
        }
      }
      if (!wanted)
        close(fd);
    }
    closedir(dir);
    return;
  }
  /* A bare chroot may have no /proc; 1024 covers the fds we can create. */
  for (int fd = 3; fd < 1024; fd++) {
    bool wanted = false;
    for (int i = 0; i < keep_count; i++) {
      if (keep[i] == fd) {
        wanted = true;
        break;
      }
    }
    if (!wanted)
      close(fd);
  }
}

/* Parses the last WxH in text, so "Override size" wins over "Physical size". */
static bool last_size(const char *text, int *width, int *height) {
  int best_w = 0, best_h = 0;
  for (const char *p = text; p && *p; p++) {
    if (*p != 'x' && *p != 'X')
      continue;
    if (p == text || !(p[1] >= '0' && p[1] <= '9'))
      continue;
    const char *begin = p;
    while (begin > text && begin[-1] >= '0' && begin[-1] <= '9')
      begin--;
    if (begin == p)
      continue;
    const char *end = p + 1;
    while (*end >= '0' && *end <= '9')
      end++;
    int w = 0, h = 0;
    bool ok = true;
    for (const char *q = begin; q < p; q++) {
      if (w > 100000) {
        ok = false;
        break;
      }
      w = w * 10 + (*q - '0');
    }
    for (const char *q = p + 1; q < end; q++) {
      if (h > 100000) {
        ok = false;
        break;
      }
      h = h * 10 + (*q - '0');
    }
    if (ok && w > 0 && h > 0) {
      best_w = w;
      best_h = h;
    }
  }
  if (best_w < 1 || best_h < 1)
    return false;
  *width = best_w;
  *height = best_h;
  return true;
}

/* Runs "wm size" and returns the size Android draws at. Our own fork/exec
 * rather than popen(): musl's popen() hardcodes /bin/sh, which Android 10 does
 * not have (the shell is /system/bin/sh), and wm is a real executable anyway. */
static bool query_wm_size(int *width, int *height) {
  int pipe_fd[2];
  if (pipe2(pipe_fd, O_CLOEXEC) < 0) {
    fprintf(stderr, "lws: cannot query the screen size: pipe: %s\n",
            strerror(errno));
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "lws: cannot query the screen size: fork: %s\n",
            strerror(errno));
    close(pipe_fd[0]);
    close(pipe_fd[1]);
    return false;
  }
  if (pid == 0) {
    const int devnull_in = open("/dev/null", O_RDONLY);
    const int devnull_err = open("/dev/null", O_WRONLY);
    if (devnull_in >= 0) {
      dup2(devnull_in, STDIN_FILENO);
      if (devnull_in > 2)
        close(devnull_in);
    }
    if (devnull_err >= 0) {
      dup2(devnull_err, STDERR_FILENO);
      if (devnull_err > 2)
        close(devnull_err);
    }
    dup2(pipe_fd[1], STDOUT_FILENO);
    close_except(NULL, 0);
    reset_signals();
    execl("/system/bin/wm", "wm", "size", (char *)NULL);
    execlp("wm", "wm", "size", (char *)NULL);
    _exit(127);
  }
  close(pipe_fd[1]);
  char out[512];
  size_t used = 0;
  for (;;) {
    const ssize_t n = read(pipe_fd[0], out + used, sizeof(out) - 1 - used);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (n == 0)
      break;
    used += (size_t)n;
    if (used >= sizeof(out) - 1)
      break; /* wm size is two short lines; anything longer is not it */
  }
  close(pipe_fd[0]);
  out[used] = '\0';
  int status = 0;
  bool waited = false;
  for (;;) {
    const pid_t w = waitpid(pid, &status, 0);
    if (w == pid) {
      waited = true;
      break;
    }
    if (w < 0 && errno == EINTR)
      continue;
    break;
  }
  if (!waited || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    return false;
  if (!last_size(out, width, height))
    return false;
  return true;
}

/* Makes path writable by the system-uid helper: creates missing parents, then
 * touches the file and gives it mode 0666 if it was absent or root-only. */
static void prepare_screenshot(const char *path) {
  if (!path || !*path)
    return;
  const char *slash = strrchr(path, '/');
  if (slash && slash > path) {
    char *parent = lws_strdup_printf("%.*s", (int)(slash - path), path);
    if (!parent) {
      fprintf(stderr, "lws: warning: out of memory preparing %s\n", path);
      return;
    }
    if (parent[0] && !lws_mkdir_p(parent, 0755)) {
      fprintf(stderr, "lws: warning: cannot create %s for screenshot: %s\n",
              parent, strerror(errno));
      free(parent);
      return;
    }
    free(parent);
  }
  const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
  if (fd < 0) {
    fprintf(stderr, "lws: warning: cannot prepare screenshot %s: %s\n", path,
            strerror(errno));
    return;
  }
  if (fchmod(fd, 0666) < 0)
    fprintf(stderr, "lws: warning: cannot make screenshot %s writable: %s\n",
            path, strerror(errno));
  close(fd);
}

static void prepare_record_dir(const char *dir) {
  if (!dir || !*dir)
    return;
  if (!lws_mkdir_p(dir, 0777)) {
    fprintf(stderr, "lws: warning: cannot create record directory %s: %s\n",
            dir, strerror(errno));
    return;
  }
  if (chmod(dir, 0777) < 0)
    fprintf(stderr, "lws: warning: cannot make record directory %s writable: "
                    "%s\n",
            dir, strerror(errno));
}

/* Runs in the forked child. Never returns: execv() replaces the process, and
 * any failure is reported on stderr and ends with _exit(127). */
static void run_child(pid_t parent_pid, const struct lws_config *config,
                      const char *jar, const char *runtime,
                      const char *socket_name, const char *socket_path,
                      const char *control_path, int listen_fd, int control_fd,
                      int width, int height, const int *input_fds,
                      int input_count) {
  const pid_t parent = getppid();
  if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
    perror("lws: prctl(PR_SET_PDEATHSIG)");
  /* The parent may have died between fork() and prctl(). */
  if (getppid() != parent || parent != parent_pid)
    _exit(1);

  /* Move every fd we keep out of the way first: a source fd could itself be
   * 4, 5 or one of the 6+i targets. F_DUPFD copies without CLOEXEC. */
  int high[2 + LWS_MAX_INPUTS];
  int high_count = 0;
  high[high_count] = fcntl(listen_fd, F_DUPFD, 10);
  if (high[high_count] < 0) {
    perror("lws: dup listen fd");
    _exit(127);
  }
  high_count++;
  if (control_fd >= 0) {
    high[high_count] = fcntl(control_fd, F_DUPFD, 10);
    if (high[high_count] < 0) {
      perror("lws: dup control fd");
      _exit(127);
    }
    high_count++;
  }
  for (int i = 0; i < input_count; i++) {
    high[high_count] = fcntl(input_fds[i], F_DUPFD, 10);
    if (high[high_count] < 0) {
      perror("lws: dup input fd");
      _exit(127);
    }
    high_count++;
  }

  if (dup2(high[0], 4) < 0) {
    perror("lws: dup2 listen fd to 4");
    _exit(127);
  }
  int next = 1;
  if (control_fd >= 0) {
    if (dup2(high[next++], 5) < 0) {
      perror("lws: dup2 control fd to 5");
      _exit(127);
    }
  }
  for (int i = 0; i < input_count; i++) {
    if (dup2(high[next++], 6 + i) < 0) {
      perror("lws: dup2 input fd");
      _exit(127);
    }
  }

  int keep[2 + LWS_MAX_INPUTS];
  int keep_count = 0;
  keep[keep_count++] = 4;
  if (control_fd >= 0)
    keep[keep_count++] = 5;
  for (int i = 0; i < input_count; i++)
    keep[keep_count++] = 6 + i;
  close_except(keep, keep_count);

  reset_signals();

  /* The screen process reads fds and sockets from us; it is not root. */
  const gid_t groups[] = {AID_GRAPHICS};
  if (setgroups(1, groups) < 0 ||
      setresgid(AID_SYSTEM, AID_SYSTEM, AID_SYSTEM) < 0 ||
      setresuid(AID_SYSTEM, AID_SYSTEM, AID_SYSTEM) < 0) {
    fprintf(stderr, "lws: cannot become uid %d: %s\n", AID_SYSTEM,
            strerror(errno));
    _exit(127);
  }

  /* Everything the compositor needs from the command line travels in the
   * environment: Screen.java's argv is fixed, and the child builds its
   * lws_config from these in android.c. */
  if (setenv("CLASSPATH", jar, 1) < 0)
    perror("lws: setenv CLASSPATH");
  if (setenv("XDG_RUNTIME_DIR", runtime, 1) < 0)
    perror("lws: setenv XDG_RUNTIME_DIR");
  if (setenv("WAYLAND_DISPLAY", socket_name, 1) < 0)
    perror("lws: setenv WAYLAND_DISPLAY");
  if (setenv("LWS_SOCKET_PATH", socket_path, 1) < 0)
    perror("lws: setenv LWS_SOCKET_PATH");
  if (control_path && *control_path) {
    if (setenv("LWS_CONTROL_PATH", control_path, 1) < 0)
      perror("lws: setenv LWS_CONTROL_PATH");
  } else {
    unsetenv("LWS_CONTROL_PATH");
  }
  /* Optional options are unset when absent, so a stale LWS_* variable in the
   * launching shell cannot turn into a screenshot path or flag for the child. */
  if (config->screenshot && *config->screenshot) {
    if (setenv("LWS_SCREENSHOT", config->screenshot, 1) < 0)
      perror("lws: setenv LWS_SCREENSHOT");
  } else {
    unsetenv("LWS_SCREENSHOT");
  }
  if (config->record_dir && *config->record_dir) {
    if (setenv("LWS_RECORD_DIR", config->record_dir, 1) < 0)
      perror("lws: setenv LWS_RECORD_DIR");
  } else {
    unsetenv("LWS_RECORD_DIR");
  }
  if (config->record_fps > 0) {
    char number[16];
    snprintf(number, sizeof(number), "%d", config->record_fps);
    if (setenv("LWS_RECORD_FPS", number, 1) < 0)
      perror("lws: setenv LWS_RECORD_FPS");
  } else {
    unsetenv("LWS_RECORD_FPS");
  }
  if (config->exit_after > 0) {
    char number[16];
    snprintf(number, sizeof(number), "%d", config->exit_after);
    if (setenv("LWS_EXIT_AFTER", number, 1) < 0)
      perror("lws: setenv LWS_EXIT_AFTER");
  } else {
    unsetenv("LWS_EXIT_AFTER");
  }
  if (config->verbose) {
    if (setenv("LWS_VERBOSE", "1", 1) < 0)
      perror("lws: setenv LWS_VERBOSE");
  } else {
    unsetenv("LWS_VERBOSE");
  }
  if (config->no_cursor) {
    if (setenv("LWS_NO_CURSOR", "1", 1) < 0)
      perror("lws: setenv LWS_NO_CURSOR");
  } else {
    unsetenv("LWS_NO_CURSOR");
  }

  /* app_process / lws.Screen LIB 4 CONTROL W H COUNT 6 7 ...; args[0] is LIB,
   * args[1] the listen fd, args[2] the control fd (or -1), args[3..5] the
   * size and input count, and args[6..] the input fds. */
  char control_arg[16], width_arg[16], height_arg[16], count_arg[16];
  char fd_args[LWS_MAX_INPUTS][16];
  snprintf(control_arg, sizeof(control_arg), "%d",
           control_fd >= 0 ? 5 : -1);
  snprintf(width_arg, sizeof(width_arg), "%d", width);
  snprintf(height_arg, sizeof(height_arg), "%d", height);
  snprintf(count_arg, sizeof(count_arg), "%d", input_count);
  char *argv[3 + 6 + LWS_MAX_INPUTS + 1];
  int argc = 0;
  argv[argc++] = "app_process";
  argv[argc++] = "/";
  argv[argc++] = "lws.Screen";
  argv[argc++] = (char *)jar;
  argv[argc++] = "4";
  argv[argc++] = control_arg;
  argv[argc++] = width_arg;
  argv[argc++] = height_arg;
  argv[argc++] = count_arg;
  for (int i = 0; i < input_count; i++) {
    snprintf(fd_args[i], sizeof(fd_args[i]), "%d", 6 + i);
    argv[argc++] = fd_args[i];
  }
  argv[argc] = NULL;

  execv(APP_PROCESS, argv);
  perror("lws: " APP_PROCESS);
  _exit(127);
}

int lws_android_launcher(const struct lws_config *config) {
  if (!config) {
    fprintf(stderr, "lws: internal error: no configuration\n");
    return 1;
  }
  if (config->no_output) {
    fprintf(stderr, "lws: internal error: the Android launcher was called "
                    "with --no-output\n");
    return 1;
  }

  install_handlers();

  /* Hardware access, the SurfaceFlinger layer and /data/local/lws all need
   * root, as does grabbing input devices away from Android. */
  if (geteuid() != 0) {
    fprintf(stderr,
            "lws: the Android output needs root (uid 0) to create the "
            "SurfaceFlinger layer, bind sockets and grab input.\n"
            "Run lws as root, or use --no-output for headless composition.\n");
    return 1;
  }
  if (access(APP_PROCESS, X_OK) != 0) {
    fprintf(stderr,
            "lws: " APP_PROCESS " is missing or not executable; the Android "
            "screen helper cannot start.\n"
            "This does not look like Android 10, or the system image is "
            "incomplete. Use --no-output to compose headlessly.\n");
    return 1;
  }

  /* Never run Android tools or app_process through the caller's environment. */
  if (setenv("PATH", ANDROID_PATH, 1) < 0)
    perror("lws: setenv PATH");
  unsetenv("LD_PRELOAD");
  unsetenv("LD_LIBRARY_PATH");

  int width = config->width;
  int height = config->height;
  bool size_known = false;
  if (width > 0 && height > 0) {
    size_known = true;
  } else if (width > 0 || height > 0) {
    fprintf(stderr, "lws: warning: only one of --width/--height was given; "
                    "asking Android for the screen size\n");
  }
  if (!size_known) {
    if (query_wm_size(&width, &height)) {
      size_known = true;
    } else {
      fprintf(stderr,
              "lws: warning: cannot read the screen size with 'wm size'; "
              "using %dx%d\n",
              FALLBACK_WIDTH, FALLBACK_HEIGHT);
      width = FALLBACK_WIDTH;
      height = FALLBACK_HEIGHT;
    }
  }
  if (width < 1 || height < 1 || width > 16384 || height > 16384) {
    fprintf(stderr, "lws: invalid output size %dx%d\n", width, height);
    return 1;
  }
  if (term_requested) {
    fprintf(stderr, "lws: interrupted before the screen helper started\n");
    return 0;
  }

  const char *socket_name =
      config->socket_name && *config->socket_name ? config->socket_name
                                                  : "wayland-0";
  const char *wanted_runtime = config->runtime_dir;
  if (!wanted_runtime || !*wanted_runtime)
    wanted_runtime = getenv("XDG_RUNTIME_DIR");
  if (!wanted_runtime || !*wanted_runtime)
    wanted_runtime = DEFAULT_RUNTIME_DIR;

  int ret = 1;
  char *runtime = NULL;
  char *socket_path = NULL;
  char *control_path = NULL;
  char *jar = NULL;
  char *lib = NULL;
  int listen_fd = -1;
  int control_fd = -1;
  int input_fds[LWS_MAX_INPUTS];
  int input_count = 0;
  bool parent_closed = false;

  const bool runtime_existed = access(wanted_runtime, F_OK) == 0;
  if (lws_make_runtime_dir(wanted_runtime, &runtime) < 0) {
    fprintf(stderr, "lws: cannot create runtime directory %s: %s\n",
            wanted_runtime, strerror(errno));
    goto out;
  }
  /* Only fix the mode when we created the directory: the process umask may
   * have removed the traversal bit that uid 1000 needs. A directory the user
   * chose keeps its permissions. */
  if (!runtime_existed && chmod(runtime, 0755) < 0)
    fprintf(stderr, "lws: warning: cannot chmod %s: %s\n", runtime,
            strerror(errno));

  listen_fd = lws_bind_wayland(runtime, socket_name, &socket_path);
  if (listen_fd < 0) {
    fprintf(stderr, "lws: cannot bind Wayland socket %s in %s: %s\n",
            socket_name, runtime, strerror(errno));
    goto out;
  }

  if (config->control && *config->control) {
    control_fd = lws_bind_control(config->control);
    if (control_fd < 0) {
      fprintf(stderr, "lws: cannot bind control socket %s: %s\n",
              config->control, strerror(errno));
      goto out;
    }
    control_path = lws_strdup(config->control);
    if (!control_path) {
      fprintf(stderr, "lws: out of memory\n");
      goto out;
    }
  }

  /* The payload always lives in /data/local/lws, where uid 1000 can read it. */
  if (!lws_payload_unpack(PAYLOAD_DIR, &jar, &lib)) {
    fprintf(stderr, "lws: cannot unpack the screen payload into %s\n",
            PAYLOAD_DIR);
    goto out;
  }

  /* The helper runs as uid 1000; everything it writes must be prepared while
   * we are still root. */
  prepare_screenshot(config->screenshot);
  prepare_record_dir(config->record_dir);

  memset(input_fds, 0, sizeof(input_fds));
  input_count = lws_probe_inputs(config, input_fds, LWS_MAX_INPUTS);
  if (input_count < 0)
    input_count = 0;
  if (input_count == 0)
    fprintf(stderr,
            "lws: warning: no input devices found; pass --evdev PATH or check "
            "/dev/input (the control socket still works)\n");

  if (term_requested) {
    fprintf(stderr, "lws: interrupted before the screen helper started\n");
    ret = 0;
    goto out;
  }

  const pid_t parent_pid = getpid();
  const pid_t child = fork();
  if (child < 0) {
    fprintf(stderr, "lws: fork: %s\n", strerror(errno));
    goto out;
  }
  if (child == 0) {
    run_child(parent_pid, config, jar, runtime, socket_name, socket_path,
              control_path, listen_fd, control_fd, width, height, input_fds,
              input_count);
    _exit(127);
  }

  /* The child has its own copies at 4, 5 and 6..; close ours. */
  const int probed_inputs = input_count;
  close(listen_fd);
  listen_fd = -1;
  if (control_fd >= 0) {
    close(control_fd);
    control_fd = -1;
  }
  for (int i = 0; i < input_count; i++)
    close(input_fds[i]);
  input_count = 0;
  parent_closed = true;

  printf("Lws " LWS_VERSION " Android %dx%d\n", width, height);
  printf("Wayland socket: %s\n", socket_path);
  if (control_path)
    printf("Control socket: %s\n", control_path);
  printf("Lws running: WAYLAND_DISPLAY=%s XDG_RUNTIME_DIR=%s\n", socket_name,
         runtime);
  printf("socket: %s\n", socket_path);
  printf("payload: %s, %s\n", jar, lib);
  printf("input: %d device(s), %s\n", probed_inputs,
         config->grab ? "grabbed" : "not grabbed");
  fflush(stdout);

  int status = 0;
  bool reaped = false;
  bool asked_stop = false;
  for (;;) {
    if (term_requested) {
      term_requested = 0;
      if (!reaped) {
        asked_stop = true;
        if (kill(child, SIGTERM) < 0 && errno != ESRCH)
          fprintf(stderr, "lws: cannot forward SIGTERM to the screen helper: "
                          "%s\n",
                  strerror(errno));
      }
    }
    if (usr1_requested) {
      usr1_requested = 0;
      /* Never forward SIGUSR1 once the child is gone. */
      if (!reaped && kill(child, SIGUSR1) < 0 && errno != ESRCH)
        fprintf(stderr, "lws: cannot forward SIGUSR1 to the screen helper: "
                        "%s\n",
                strerror(errno));
    }
    const pid_t waited = waitpid(child, &status, 0);
    if (waited == child) {
      reaped = true;
      break;
    }
    if (waited < 0 && errno == EINTR)
      continue;
    if (waited < 0) {
      fprintf(stderr, "lws: waitpid: %s\n", strerror(errno));
      break;
    }
  }

  if (reaped) {
    if (WIFEXITED(status)) {
      ret = WEXITSTATUS(status);
      if (ret == 127 && !asked_stop)
        fprintf(stderr,
                "lws: the screen helper did not start (%s exited 127)\n",
                APP_PROCESS);
      else if (asked_stop && ret == 128 + SIGTERM)
        ret = 0;
    } else if (WIFSIGNALED(status)) {
      const int sig = WTERMSIG(status);
      if (asked_stop && (sig == SIGTERM || sig == SIGINT || sig == SIGHUP))
        ret = 0;
      else
        ret = 128 + sig;
      if (!asked_stop)
        fprintf(stderr, "lws: the screen helper was killed by signal %d\n",
                sig);
    } else {
      ret = 1;
    }
  } else {
    ret = 1;
    if (!reaped) {
      /* waitpid failed; do not leave the helper running behind us. */
      kill(child, SIGTERM);
      waitpid(child, NULL, 0);
    }
  }

out:
  if (!parent_closed) {
    if (listen_fd >= 0)
      close(listen_fd);
    if (control_fd >= 0)
      close(control_fd);
    for (int i = 0; i < input_count; i++)
      close(input_fds[i]);
  }
  lws_unlink_quiet(socket_path);
  lws_unlink_quiet(control_path);
  free(control_path);
  free(socket_path);
  free(jar);
  free(lib);
  free(runtime);
  return ret;
}
