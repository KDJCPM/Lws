/* Input device discovery and grabbing, shared by the Android launcher and the
 * headless compositor.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Devices are found either from explicit --evdev paths or by scanning
 * /dev/input/event0..31 and event256..287. Each device is classified from its
 * evdev capabilities exactly as input.c does, so that a device is only handed
 * to the compositor if it will be understood there.
 *
 * When grabbing is requested, a device is taken with EVIOCGRAB only if it has
 * no power or volume keys: those keys belong to Android, and grabbing them
 * would leave no way to wake the phone or turn the volume down outside Lws.
 */
#include "lws.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define BITS (8 * sizeof(unsigned long))
#define CLONE_PHYS "lws"

enum kind {
  KIND_NONE,
  KIND_TOUCHSCREEN,
  KIND_KEYBOARD,
  KIND_MOUSE,
  KIND_TOUCHPAD,
};

struct abilities {
  unsigned long abs[ABS_CNT / BITS + 1];
  unsigned long key[KEY_CNT / BITS + 1];
  unsigned long rel[REL_CNT / BITS + 1];
  unsigned long prop[INPUT_PROP_CNT / BITS + 1];
};

struct probe {
  int *fds;
  int max;
  int count;
  dev_t seen[LWS_MAX_INPUTS];
  int seen_count;
  bool verbose;
  bool grab;
};

static bool has_bit(const unsigned long *bits, unsigned int bit) {
  return (bits[bit / BITS] >> (bit % BITS)) & 1;
}

static struct abilities read_abilities(int fd) {
  struct abilities a;
  memset(&a, 0, sizeof(a));
  ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(a.abs)), a.abs);
  ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(a.key)), a.key);
  ioctl(fd, EVIOCGBIT(EV_REL, sizeof(a.rel)), a.rel);
  ioctl(fd, EVIOCGPROP(sizeof(a.prop)), a.prop);
  return a;
}

static const char *kind_name(enum kind kind) {
  switch (kind) {
  case KIND_TOUCHSCREEN:
    return "touchscreen";
  case KIND_KEYBOARD:
    return "keyboard";
  case KIND_MOUSE:
    return "mouse";
  case KIND_TOUCHPAD:
    return "touchpad";
  default:
    return "unknown";
  }
}

/* The same rules input.c uses to decide what it can drive. A touchscreen may
 * advertise letter keys for gestures, hence the !direct checks. */
static enum kind classify(const struct abilities *a) {
  const bool direct = has_bit(a->prop, INPUT_PROP_DIRECT);
  const bool mt = has_bit(a->abs, ABS_MT_POSITION_X) &&
                  has_bit(a->abs, ABS_MT_POSITION_Y);
  const bool single = has_bit(a->abs, ABS_X) && has_bit(a->abs, ABS_Y) &&
                      has_bit(a->key, BTN_TOUCH);
  if (direct && (mt || single))
    return KIND_TOUCHSCREEN;
  if (has_bit(a->key, BTN_TOOL_FINGER) && !has_bit(a->key, BTN_TOOL_PEN) &&
      !direct && mt)
    return KIND_TOUCHPAD;
  if (has_bit(a->key, KEY_A) && has_bit(a->key, KEY_Z) &&
      has_bit(a->key, KEY_SPACE) && has_bit(a->key, KEY_ENTER) && !direct)
    return KIND_KEYBOARD;
  if (has_bit(a->rel, REL_X) && has_bit(a->rel, REL_Y) &&
      has_bit(a->key, BTN_LEFT))
    return KIND_MOUSE;
  return KIND_NONE;
}

static bool has_android_keys(const struct abilities *a) {
  return has_bit(a->key, KEY_POWER) || has_bit(a->key, KEY_VOLUMEDOWN) ||
         has_bit(a->key, KEY_VOLUMEUP);
}

/* Our own cloned devices (were any ever created) must not be opened twice. */
static bool is_clone(int fd) {
  char phys[32] = {0};
  if (ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys) < 0)
    return false;
  return strcmp(phys, CLONE_PHYS) == 0;
}

static void note(const struct probe *p, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void note(const struct probe *p, const char *fmt, ...) {
  if (!p->verbose)
    return;
  va_list ap;
  va_start(ap, fmt);
  fputs("lws: input: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

static void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("lws: input: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

/* Classifies one open device, grabs it when allowed, and saves its fd. Takes
 * ownership of fd: it is always closed or stored in p->fds. */
static void inspect(struct probe *p, int fd, const char *path) {
  if (is_clone(fd)) {
    note(p, "%s: phys \"%s\", our own clone, ignored", path, CLONE_PHYS);
    close(fd);
    return;
  }
  const struct abilities a = read_abilities(fd);
  const enum kind kind = classify(&a);
  if (kind == KIND_NONE) {
    if (has_android_keys(&a))
      note(p, "%s: power/volume keys only, ignored", path);
    else
      note(p, "%s: not a touchscreen, keyboard, mouse or touchpad, ignored",
           path);
    close(fd);
    return;
  }
  struct stat st;
  if (fstat(fd, &st) == 0) {
    for (int i = 0; i < p->seen_count; i++) {
      if (p->seen[i] == st.st_rdev) {
        note(p, "%s: already opened, ignored", path);
        close(fd);
        return;
      }
    }
  }
  if (p->count >= p->max) {
    warn("%s: too many input devices (max %d), ignored", path, p->max);
    close(fd);
    return;
  }
  bool grabbed = false;
  if (p->grab) {
    if (has_android_keys(&a)) {
      warn("%s (%s): not grabbed; it has power/volume keys", path,
           kind_name(kind));
    } else if (ioctl(fd, EVIOCGRAB, 1) < 0) {
      warn("%s (%s): EVIOCGRAB failed: %s", path, kind_name(kind),
           strerror(errno));
    } else {
      grabbed = true;
    }
  }
  if (p->seen_count < LWS_MAX_INPUTS && fstat(fd, &st) == 0)
    p->seen[p->seen_count++] = st.st_rdev;
  p->fds[p->count++] = fd;
  note(p, "%s: %s, %s", path, kind_name(kind),
       grabbed ? "grabbed" : "not grabbed");
}

int lws_probe_inputs(const struct lws_config *config, int *fds, int max) {
  if (!config || !fds || max <= 0)
    return 0;
  if (max > LWS_MAX_INPUTS)
    max = LWS_MAX_INPUTS;
  struct probe p;
  memset(&p, 0, sizeof(p));
  p.fds = fds;
  p.max = max;
  p.verbose = config->verbose;
  /* main resolves the default: grab on with the Android output, off headless. */
  p.grab = config->grab;

  if (config->evdev_count > 0) {
    /* Explicit paths are used as given; nothing else is scanned. */
    for (int i = 0; i < config->evdev_count && i < LWS_MAX_INPUTS; i++) {
      const char *path = config->evdev[i];
      if (!path || !*path)
        continue;
      const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0) {
        warn("cannot open %s: %s", path, strerror(errno));
        continue;
      }
      const int before = p.count;
      inspect(&p, fd, path);
      if (p.count == before && !p.verbose)
        warn("%s: not a touchscreen, keyboard, mouse or touchpad; ignored",
             path);
      if (p.count >= p.max)
        break;
    }
  } else {
    /* The kernel numbers the first 32 event nodes from 0 and continues at
     * 256; scan both ranges. Missing nodes are normal (ENOENT/ENODEV). */
    for (int i = 0; i < 64 && p.count < p.max; i++) {
      char path[32];
      const int number = i < 32 ? i : 256 + (i - 32);
      snprintf(path, sizeof(path), "/dev/input/event%d", number);
      const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0) {
        if (errno != ENOENT && errno != ENODEV && errno != ENXIO)
          note(&p, "cannot open %s: %s", path, strerror(errno));
        continue;
      }
      inspect(&p, fd, path);
    }
  }
  note(&p, "%d device(s) found, %s", p.count, p.grab ? "grab requested" : "no grab");
  return p.count;
}
