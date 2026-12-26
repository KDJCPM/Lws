/* Lws entry point: command line, headless startup, and the Android display.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#ifdef __ANDROID__
#include "android_display.h"
#endif

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *to) {
  fprintf(
      to,
      "Lws " LWS_VERSION " - a standalone Wayland compositor for Android 10 ARM64\n"
      "\n"
      "Usage: bin/lws [options]\n"
      "\n"
      "Run it from the extracted package so lib/ sits next to bin/ (the binary\n"
      "has RUNPATH $ORIGIN/../lib). With no --no-output, lws creates a fullscreen\n"
      "SurfaceFlinger layer directly from C through libgui.so (root is required;\n"
      "Android's UI can keep running underneath). --no-output composes into\n"
      "memory with no display, no root and no Android libraries needed at all.\n"
      "\n"
      "Window model:\n"
      "  Every xdg_toplevel is fullscreen and undecorated. Opening a window\n"
      "  minimizes the previous one. Ctrl+End opens recent tasks immediately:\n"
      "  arrow keys select, Enter activates, Esc leaves, click/tap a cell\n"
      "  activates, click/tap its top-right x closes it, drag or wheel scrolls.\n"
      "\n"
      "Options:\n"
      "  --no-output              Headless backend; no display or root needed\n"
      "  --size WxH               Output size (headless default 1080x570)\n"
      "  --width N --height N     Output size split in two options\n"
      "  --socket NAME            Wayland socket name (default wayland-0)\n"
      "  --runtime-dir DIR        Directory holding the socket (default\n"
      "                           $XDG_RUNTIME_DIR; Android output otherwise\n"
      "                           /data/local/lws; headless otherwise /tmp/lws-UID)\n"
      "  --control PATH           Automation socket (status, key, click, touch,\n"
      "                           swipe, screenshot, exit)\n"
      "  --screenshot FILE        Write a PNG on exit and on SIGUSR1\n"
      "  --record DIR             Write PNG frames while running\n"
      "  --record-fps N           Record frame rate (default 30)\n"
      "  --evdev PATH             Use only this input device (repeatable)\n"
      "  --grab / --no-grab       Grab touch/keyboard/mouse devices; default on\n"
      "                           with the Android output, off headless\n"
      "  --no-cursor              Do not draw the software pointer\n"
      "  --exit-after SECONDS     Stop after this long (0 = never)\n"
      "  -v, --verbose            More logging\n"
      "  -h, --help               Show this help\n"
      "  -V, --version            Show the version\n"
      "\n"
      "Examples:\n"
      "  bin/lws --no-output --size 1080x570 --control /tmp/lws.ctl\n"
      "  bin/lws --no-output --screenshot /tmp/shot.png --exit-after 3\n"
      "  bin/lws                                  # on a rooted Android 10 phone\n"
      "  XDG_RUNTIME_DIR=/data/local/lws WAYLAND_DISPLAY=wayland-0 foot\n"
      "\n"
      "Clients connect to $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY. On Android the\n"
      "default socket is /data/local/lws/wayland-0 (mode 0666), which a\n"
      "container can bind-mount or reach directly.\n");
}

struct cli {
  struct lws_config config;
  bool width_set, height_set;
};

static bool parse_int(const char *s, int *out) {
  if (!s || !*s)
    return false;
  char *end;
  errno = 0;
  long value = strtol(s, &end, 10);
  if (errno || *end || value < -1000000 || value > 1000000)
    return false;
  *out = (int)value;
  return true;
}

static bool parse_size(const char *s, int *w, int *h) {
  int a, b;
  if (!s || sscanf(s, "%dx%d", &a, &b) != 2 || a < 1 || b < 1)
    return false;
  if (a > 16384 || b > 16384 || (int64_t)a * b > 8192LL * 8192LL)
    return false;
  *w = a;
  *h = b;
  return true;
}

static int parse_cli(int argc, char **argv, struct cli *cli) {
  enum {
    OPT_NO_OUTPUT = 1000,
    OPT_WIDTH,
    OPT_HEIGHT,
    OPT_SIZE,
    OPT_SOCKET,
    OPT_RUNTIME_DIR,
    OPT_CONTROL,
    OPT_SCREENSHOT,
    OPT_RECORD,
    OPT_RECORD_FPS,
    OPT_EVDEV,
    OPT_GRAB,
    OPT_NO_GRAB,
    OPT_NO_CURSOR,
    OPT_EXIT_AFTER,
  };
  static const struct option options[] = {
      {"no-output", no_argument, NULL, OPT_NO_OUTPUT},
      {"width", required_argument, NULL, OPT_WIDTH},
      {"height", required_argument, NULL, OPT_HEIGHT},
      {"size", required_argument, NULL, OPT_SIZE},
      {"socket", required_argument, NULL, OPT_SOCKET},
      {"runtime-dir", required_argument, NULL, OPT_RUNTIME_DIR},
      {"control", required_argument, NULL, OPT_CONTROL},
      {"screenshot", required_argument, NULL, OPT_SCREENSHOT},
      {"record", required_argument, NULL, OPT_RECORD},
      {"record-fps", required_argument, NULL, OPT_RECORD_FPS},
      {"evdev", required_argument, NULL, OPT_EVDEV},
      {"grab", no_argument, NULL, OPT_GRAB},
      {"no-grab", no_argument, NULL, OPT_NO_GRAB},
      {"no-cursor", no_argument, NULL, OPT_NO_CURSOR},
      {"exit-after", required_argument, NULL, OPT_EXIT_AFTER},
      {"verbose", no_argument, NULL, 'v'},
      {"help", no_argument, NULL, 'h'},
      {"version", no_argument, NULL, 'V'},
      {NULL, 0, NULL, 0},
  };
  cli->config.socket_name = "wayland-0";
  cli->config.record_fps = 30;
  int option;
  opterr = 0;
  while ((option = getopt_long(argc, argv, "hvV", options, NULL)) != -1) {
    switch (option) {
    case OPT_NO_OUTPUT:
      cli->config.no_output = true;
      break;
    case OPT_WIDTH:
      if (!parse_int(optarg, &cli->config.width) || cli->config.width < 1 ||
          cli->config.width > 16384) {
        fprintf(stderr, "lws: --width needs a positive integer\n");
        return -1;
      }
      cli->width_set = true;
      break;
    case OPT_HEIGHT:
      if (!parse_int(optarg, &cli->config.height) || cli->config.height < 1 ||
          cli->config.height > 16384) {
        fprintf(stderr, "lws: --height needs a positive integer\n");
        return -1;
      }
      cli->height_set = true;
      break;
    case OPT_SIZE:
      if (!parse_size(optarg, &cli->config.width, &cli->config.height)) {
        fprintf(stderr, "lws: --size needs WxH, for example 1080x570\n");
        return -1;
      }
      cli->width_set = cli->height_set = true;
      break;
    case OPT_SOCKET:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --socket needs a name\n");
        return -1;
      }
      cli->config.socket_name = optarg;
      break;
    case OPT_RUNTIME_DIR:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --runtime-dir needs a path\n");
        return -1;
      }
      cli->config.runtime_dir = optarg;
      break;
    case OPT_CONTROL:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --control needs a path\n");
        return -1;
      }
      cli->config.control = optarg;
      break;
    case OPT_SCREENSHOT:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --screenshot needs a path\n");
        return -1;
      }
      cli->config.screenshot = optarg;
      break;
    case OPT_RECORD:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --record needs a directory\n");
        return -1;
      }
      cli->config.record_dir = optarg;
      break;
    case OPT_RECORD_FPS:
      if (!parse_int(optarg, &cli->config.record_fps) ||
          cli->config.record_fps < 1 || cli->config.record_fps > 120) {
        fprintf(stderr, "lws: --record-fps must be 1 to 120\n");
        return -1;
      }
      break;
    case OPT_EVDEV:
      if (cli->config.evdev_count >= LWS_MAX_INPUTS) {
        fprintf(stderr, "lws: too many --evdev devices (max %d)\n",
                LWS_MAX_INPUTS);
        return -1;
      }
      cli->config.evdev[cli->config.evdev_count++] = optarg;
      break;
    case OPT_GRAB:
      cli->config.grab = true;
      cli->config.grab_set = true;
      break;
    case OPT_NO_GRAB:
      cli->config.grab = false;
      cli->config.grab_set = true;
      break;
    case OPT_NO_CURSOR:
      cli->config.no_cursor = true;
      break;
    case OPT_EXIT_AFTER:
      if (!parse_int(optarg, &cli->config.exit_after) ||
          cli->config.exit_after < 0) {
        fprintf(stderr, "lws: --exit-after needs a non-negative number\n");
        return -1;
      }
      break;
    case 'v':
      cli->config.verbose = true;
      break;
    case 'h':
      usage(stdout);
      return 1;
    case 'V':
      printf("Lws " LWS_VERSION " (" LWS_GIT_REV ")\n");
      return 1;
    default:
      if (optopt)
        fprintf(stderr, "lws: unknown option -%c; try --help\n", optopt);
      else
        fprintf(stderr, "lws: unknown option; try --help\n");
      return -1;
    }
  }
  if (optind < argc) {
    fprintf(stderr, "lws: unexpected argument '%s'; try --help\n", argv[optind]);
    return -1;
  }
  if (cli->width_set != cli->height_set) {
    fprintf(stderr, "lws: give both --width and --height, or use --size\n");
    return -1;
  }
  if (!cli->config.socket_name)
    cli->config.socket_name = "wayland-0";
  if (cli->config.record_fps < 1)
    cli->config.record_fps = 30;
  return 0;
}

/* Start one compositor instance on a prepared output (or headless). */
static int run_compositor(struct lws_config *config, void *native_window,
                          const char *mode) {
  if (!config->width && !config->height) {
    config->width = 1080;
    config->height = 570;
  }
  if (!config->socket_name || !*config->socket_name)
    config->socket_name = "wayland-0";

  /* The Android default output falls back to /data/local/lws; headless uses
   * $XDG_RUNTIME_DIR or /tmp/lws-UID through lws_make_runtime_dir(). */
  const char *runtime_pref = config->runtime_dir;
  if ((!runtime_pref || !*runtime_pref) && !config->no_output) {
    runtime_pref = getenv("XDG_RUNTIME_DIR");
    if (!runtime_pref || !*runtime_pref)
      runtime_pref = "/data/local/lws";
  }
  char *runtime = NULL;
  if (lws_make_runtime_dir(runtime_pref, &runtime) < 0)
    return 1;

  char *socket_path = NULL;
  const int listen_fd =
      lws_bind_wayland(runtime, config->socket_name, &socket_path);
  if (listen_fd < 0) {
    fprintf(stderr, "lws: cannot bind Wayland socket in %s: %s\n", runtime,
            strerror(errno));
    free(runtime);
    return 1;
  }

  int control_fd = -1;
  char *control_path = NULL;
  if (config->control) {
    control_fd = lws_bind_control(config->control);
    if (control_fd < 0) {
      fprintf(stderr, "lws: cannot bind control socket %s: %s\n",
              config->control, strerror(errno));
      close(listen_fd);
      lws_unlink_quiet(socket_path);
      free(socket_path);
      free(runtime);
      return 1;
    }
    control_path = lws_strdup(config->control);
  }

  if (config->record_dir)
    lws_mkdir_p(config->record_dir, 0755);

  int input_fds[LWS_MAX_INPUTS];
  const int input_count = lws_probe_inputs(config, input_fds, LWS_MAX_INPUTS);

  struct lws_platform platform;
  memset(&platform, 0, sizeof(platform));
  platform.native_window = native_window;
  platform.listen_fd = listen_fd;
  platform.control_fd = control_fd;
  platform.input_count = input_count < 0 ? 0 : input_count;
  memcpy(platform.input_fds, input_fds,
         sizeof(int) * (size_t)platform.input_count);

  struct lws_config cfg = *config;
  cfg.runtime_dir = runtime;
  cfg.socket_path = socket_path;
  cfg.control_path = control_path;
  lws_log_set_verbose(config->verbose);

  struct lws *lws = lws_create(&cfg, &platform);
  if (!lws) {
    /* lws_create owns every platform fd, even on failure. */
    fprintf(stderr, "lws: could not create the compositor\n");
    lws_unlink_quiet(socket_path);
    lws_unlink_quiet(control_path);
    free(control_path);
    free(socket_path);
    free(runtime);
    return 1;
  }

  printf("Lws " LWS_VERSION " %s %dx%d\n", mode, config->width,
         config->height);
  printf("Wayland socket: %s\n", socket_path);
  if (control_path)
    printf("Control socket: %s\n", control_path);
  fflush(stdout);

  const int code = lws_run(lws);
  lws_destroy(lws);

  lws_unlink_quiet(socket_path);
  lws_unlink_quiet(control_path);
  free(control_path);
  free(socket_path);
  free(runtime);
  return code;
}

int lws_main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);

  struct cli cli;
  memset(&cli, 0, sizeof(cli));
  const int parsed = parse_cli(argc, argv, &cli);
  if (parsed == 1)
    return 0;
  if (parsed < 0)
    return 2;

  struct lws_config *config = &cli.config;

  if (config->no_output) {
    config->grab = config->grab_set ? config->grab : false;
    return run_compositor(config, NULL, "headless");
  }

#ifdef __ANDROID__
  struct lws_android_display display;
  memset(&display, 0, sizeof(display));
  if (!lws_android_display_open(&display, config->width, config->height,
                                config->verbose)) {
    fprintf(stderr,
            "lws: cannot create the Android display layer (see the error above).\n"
            "Run as root on Android 10 ARM64 from the extracted package, or use\n"
            "--no-output for headless composition.\n");
    return 1;
  }
  config->width = display.width;
  config->height = display.height;
  config->grab = config->grab_set ? config->grab : true;

  const int code = run_compositor(config, &display, "android");
  lws_android_display_close(&display);
  return code;
#else
  fprintf(stderr,
          "lws: this build has no Android display backend (it is the host test\n"
          "build). Build the Android 10 ARM64 package with 'make android', or\n"
          "pass --no-output for headless composition.\n");
  return 2;
#endif
}
