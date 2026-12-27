/* Lws entry point: CLI, output backend selection, sockets, input and run loop.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include "backend.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *backend_env_default(void) {
  const char *env = getenv("LWS_BACKEND");
  return env && *env ? env : NULL;
}

static void usage(FILE *to) {
  fprintf(
      to,
      "Lws " LWS_VERSION " - a standard Wayland compositor (DRM/KMS, nested Wayland, headless)\n"
      "\n"
      "Usage: bin/lws [options]\n"
      "\n"
      "Run it from the extracted package so lib/ sits next to bin/ (RUNPATH\n"
      "$ORIGIN/../lib). Backends:\n"
      "  drm      Standard Linux DRM/KMS output via libdrm + software composition\n"
      "           (default). Owns one connector/CRTC like labwc/KWin; no root\n"
      "           check and no SurfaceFlinger/libgui. Needs access to /dev/dri/card*\n"
      "           and a free display (DRM master), e.g. on Linux or in a Linux\n"
      "           container/chroot with the display handed over; --drm-device,\n"
      "           --drm-connector and --drm-mode select the output.\n"
      "  wayland  Nested Wayland client: embed Lws as an xdg_toplevel inside\n"
      "           another compositor (labwc/KWin/weston), like WLR_BACKENDS=wayland.\n"
      "           Parent comes from $WAYLAND_DISPLAY (or --parent-display); Lws's\n"
      "           own clients connect to the child socket printed on startup.\n"
      "           No root or DRM needed; parent input is forwarded.\n"
      "  headless --no-output: compose in memory only; no display or root needed.\n"
      "\n"
      "Select with --backend NAME, --nested, --no-output, or LWS_BACKEND=wayland\n"
      "(env also accepts drm/headless).\n"
      "\n"
      "Window model:\n"
      "  Every xdg_toplevel is fullscreen and undecorated. Opening a window\n"
      "  minimizes the previous one. Ctrl+End opens recent tasks immediately:\n"
      "  arrow keys select, Enter activates, Esc leaves, click/tap a cell\n"
      "  activates, click/tap its top-right x closes it, drag or wheel scrolls.\n"
      "\n"
      "Options:\n"
      "  --backend NAME           drm (default), wayland, headless\n"
      "  --nested                 Alias for --backend=wayland\n"
      "  --no-output              Alias for --backend=headless\n"
      "  --parent-display NAME    Parent Wayland socket for --backend=wayland\n"
      "                           (default $WAYLAND_DISPLAY; env\n"
      "                           LWS_PARENT_WAYLAND_DISPLAY also works)\n"
      "  --size WxH               Window/output size. Headless default 1080x570;\n"
      "                           nested default 1080x570; DRM uses the KMS mode\n"
      "  --width N --height N     Output size split in two options\n"
      "  --drm-device PATH        DRM card node (default /dev/dri/card0)\n"
      "  --drm-connector NAME     Connector name (exact or substring, e.g. DSI-1)\n"
      "  --drm-mode MODE          KMS mode WxH or WxH@R (default: preferred)\n"
      "  --socket NAME            Child Wayland socket name (default wayland-0;\n"
      "                           nested default lws-0 so it does not collide\n"
      "                           with the parent's socket)\n"
      "  --runtime-dir DIR        Directory holding the child socket (default\n"
      "                           $XDG_RUNTIME_DIR, otherwise /tmp/lws-UID)\n"
      "  --control PATH           Automation socket (status, key, click, touch,\n"
      "                           swipe, screenshot, exit)\n"
      "  --screenshot FILE        Write a PNG on exit and on SIGUSR1\n"
      "  --record DIR             Write PNG frames while running\n"
      "  --record-fps N           Record frame rate (default 30)\n"
      "  --evdev PATH             Input device (repeatable). DRM probes evdev by\n"
      "                           default; nested/headless only use evdev when\n"
      "                           explicitly given\n"
      "  --grab / --no-grab       EVIOCGRAB devices; default on for DRM only\n"
      "  --no-cursor              Do not draw the software pointer\n"
      "  --exit-after SECONDS     Stop after this long (0 = never)\n"
      "  -v, --verbose            More logging\n"
      "  -h, --help               Show this help\n"
      "  -V, --version            Show the version\n"
      "\n"
      "Examples:\n"
      "  LWS_BACKEND=wayland bin/lws                  # nested inside labwc/KWin/weston\n"
      "  bin/lws --backend=wayland --size 1080x570    # same, explicit\n"
      "  bin/lws --drm-device /dev/dri/card0          # standard KMS output\n"
      "  bin/lws --no-output --control /tmp/lws.ctl   # headless automation\n"
      "  XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=lws-0 foot\n");
}

struct cli {
  struct lws_config config;
  bool width_set, height_set;
  bool backend_set;
  bool nested_set;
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

static int parse_backend_name(const char *name, enum lws_backend_kind *out) {
  if (!name || !*name)
    return -1;
  if (!strcmp(name, "drm") || !strcmp(name, "kms"))
    *out = LWS_BACKEND_DRM;
  else if (!strcmp(name, "wayland") || !strcmp(name, "nested"))
    *out = LWS_BACKEND_WAYLAND;
  else if (!strcmp(name, "headless") || !strcmp(name, "none"))
    *out = LWS_BACKEND_HEADLESS;
  else
    return -1;
  return 0;
}

static int parse_cli(int argc, char **argv, struct cli *cli) {
  enum {
    OPT_BACKEND = 1000,
    OPT_NO_OUTPUT,
    OPT_NESTED,
    OPT_PARENT_DISPLAY,
    OPT_WIDTH,
    OPT_HEIGHT,
    OPT_SIZE,
    OPT_DRM_DEVICE,
    OPT_DRM_CONNECTOR,
    OPT_DRM_MODE,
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
      {"backend", required_argument, NULL, OPT_BACKEND},
      {"no-output", no_argument, NULL, OPT_NO_OUTPUT},
      {"nested", no_argument, NULL, OPT_NESTED},
      {"parent-display", required_argument, NULL, OPT_PARENT_DISPLAY},
      {"width", required_argument, NULL, OPT_WIDTH},
      {"height", required_argument, NULL, OPT_HEIGHT},
      {"size", required_argument, NULL, OPT_SIZE},
      {"drm-device", required_argument, NULL, OPT_DRM_DEVICE},
      {"drm", required_argument, NULL, OPT_DRM_DEVICE},
      {"drm-connector", required_argument, NULL, OPT_DRM_CONNECTOR},
      {"drm-mode", required_argument, NULL, OPT_DRM_MODE},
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
  cli->config.backend = LWS_BACKEND_DRM;
  cli->config.record_fps = 30;
  int option;
  opterr = 0;
  while ((option = getopt_long(argc, argv, "hvV", options, NULL)) != -1) {
    switch (option) {
    case OPT_BACKEND:
      if (parse_backend_name(optarg, &cli->config.backend) != 0) {
        fprintf(stderr,
                "lws: --backend must be drm, wayland or headless\n");
        return -1;
      }
      cli->backend_set = true;
      break;
    case OPT_NO_OUTPUT:
      cli->config.backend = LWS_BACKEND_HEADLESS;
      cli->backend_set = true;
      break;
    case OPT_NESTED:
      cli->config.backend = LWS_BACKEND_WAYLAND;
      cli->backend_set = true;
      cli->nested_set = true;
      break;
    case OPT_PARENT_DISPLAY:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --parent-display needs a socket name\n");
        return -1;
      }
      cli->config.parent_display = optarg;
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
    case OPT_DRM_DEVICE:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --drm-device needs a path\n");
        return -1;
      }
      cli->config.drm_device = optarg;
      break;
    case OPT_DRM_CONNECTOR:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --drm-connector needs a name\n");
        return -1;
      }
      cli->config.drm_connector = optarg;
      break;
    case OPT_DRM_MODE:
      if (!optarg || !*optarg) {
        fprintf(stderr, "lws: --drm-mode needs WxH or WxH@R\n");
        return -1;
      }
      cli->config.drm_mode = optarg;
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
  if (!cli->backend_set) {
    const char *env = backend_env_default();
    if (env) {
      if (parse_backend_name(env, &cli->config.backend) != 0) {
        fprintf(stderr,
                "lws: LWS_BACKEND must be drm, wayland or headless (got '%s')\n",
                env);
        return -1;
      }
    } else {
      cli->config.backend = LWS_BACKEND_DRM;
    }
  }
  if (!cli->config.parent_display) {
    const char *env = getenv("LWS_PARENT_WAYLAND_DISPLAY");
    if (env && *env)
      cli->config.parent_display = env;
  }
  if (!cli->config.socket_name) {
    cli->config.socket_name =
        cli->config.backend == LWS_BACKEND_WAYLAND ? "lws-0" : "wayland-0";
  }
  if (cli->config.backend == LWS_BACKEND_HEADLESS) {
    if (!cli->width_set) {
      cli->config.width = 1080;
      cli->config.height = 570;
    }
  } else if (cli->config.backend == LWS_BACKEND_WAYLAND) {
    if (!cli->width_set) {
      cli->config.width = 1080;
      cli->config.height = 570;
    }
  } else {
    /* DRM uses the connector's mode; --size is ignored. */
    if (!cli->width_set) {
      cli->config.width = 0;
      cli->config.height = 0;
    }
  }
  if (cli->config.backend == LWS_BACKEND_DRM) {
    if (!cli->config.grab_set)
      cli->config.grab = true;
  } else if (!cli->config.grab_set) {
    cli->config.grab = false;
  }
  cli->config.no_output = cli->config.backend == LWS_BACKEND_HEADLESS;
  if (cli->config.record_fps < 1)
    cli->config.record_fps = 30;
  return 0;
}

static int run_compositor(struct lws_config *config,
                          struct lws_backend *backend) {
  if (!config->socket_name || !*config->socket_name)
    config->socket_name = "wayland-0";

  char *runtime = NULL;
  if (lws_make_runtime_dir(config->runtime_dir, &runtime) < 0)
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
  int input_count = 0;
  const bool use_evdev =
      config->evdev_count > 0 || config->backend == LWS_BACKEND_DRM;
  if (use_evdev)
    input_count = lws_probe_inputs(config, input_fds, LWS_MAX_INPUTS);
  if (input_count < 0)
    input_count = 0;

  struct lws_platform platform;
  memset(&platform, 0, sizeof(platform));
  platform.backend = backend;
  platform.listen_fd = listen_fd;
  platform.control_fd = control_fd;
  platform.input_count = input_count;
  memcpy(platform.input_fds, input_fds,
         sizeof(int) * (size_t)platform.input_count);

  struct lws_config cfg = *config;
  cfg.runtime_dir = runtime;
  cfg.socket_path = socket_path;
  cfg.control_path = control_path;
  lws_log_set_verbose(config->verbose);

  struct lws *lws = lws_create(&cfg, &platform);
  if (!lws) {
    fprintf(stderr, "lws: could not create the compositor\n");
    lws_unlink_quiet(socket_path);
    lws_unlink_quiet(control_path);
    free(control_path);
    free(socket_path);
    free(runtime);
    return 1;
  }

  printf("Lws " LWS_VERSION " %s %dx%d\n",
         backend ? backend->name : "headless", config->width, config->height);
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
  struct lws_backend backend;
  memset(&backend, 0, sizeof(backend));
  bool have_backend = false;

  switch (config->backend) {
  case LWS_BACKEND_DRM:
    if (!lws_drm_backend_open(&backend, config)) {
      fprintf(stderr,
              "lws: cannot open the DRM/KMS output. Lws is a standard "
              "compositor: it does not stop SurfaceFlinger/Android services "
              "and needs a free DRM device; use --backend=wayland (nested) or "
              "--no-output if no KMS output is available.\n");
      return 1;
    }
    have_backend = true;
    break;
  case LWS_BACKEND_WAYLAND:
    if (!lws_wayland_backend_open(&backend, config)) {
      fprintf(stderr,
              "lws: cannot start the nested Wayland backend. Run inside a "
              "Wayland session (set WAYLAND_DISPLAY or --parent-display), or "
              "use --backend=drm / --no-output.\n");
      return 1;
    }
    have_backend = true;
    break;
  case LWS_BACKEND_HEADLESS:
    break;
  }

  if (have_backend) {
    config->width = backend.width;
    config->height = backend.height;
  }

  const int code = run_compositor(config, have_backend ? &backend : NULL);
  if (have_backend && backend.destroy)
    backend.destroy(&backend);
  return code;
}
