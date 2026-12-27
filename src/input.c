/* Linux evdev input and the line-oriented automation socket.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define BITS (8 * sizeof(unsigned long))
#define MAX_SLOTS 16

static bool bit(const unsigned long *bits, unsigned int n) {
  return (bits[n / BITS] >> (n % BITS)) & 1;
}

enum {
  CAP_TOUCH = 1,
  CAP_KEYBOARD = 2,
  CAP_POINTER = 4,
};

struct input_device {
  struct lws *lws;
  int fd;
  unsigned caps;
  struct wl_event_source *source;
  struct wl_list link;

  /* Touchscreen. mt uses slots; otherwise one finger on slot 0. */
  bool mt;
  int min_x, max_x, min_y, max_y;
  int slot;
  bool active[MAX_SLOTS];
  bool sent[MAX_SLOTS];
  bool moved[MAX_SLOTS];
  int raw_x[MAX_SLOTS], raw_y[MAX_SLOTS];
  bool single_active;
  int pending_x, pending_y; /* motion accumulated for SYN_REPORT */

  /* Relative pointer. */
  double dx, dy, wheel;
  bool need_motion, need_axis;
};

struct lws_input {
  struct lws *lws;
  struct wl_list devices;
};

struct control_conn {
  struct lws *lws;
  int fd;
  struct wl_event_source *source;
  char in[4096];
  size_t in_len;
  bool closing;
  struct wl_list link;
};

struct lws_control {
  struct lws *lws;
  int listen_fd;
  struct wl_event_source *source;
  struct wl_list conns;
};

/* ---- evdev ---------------------------------------------------------------- */

static unsigned device_caps(int fd, int *min_x, int *max_x, int *min_y,
                            int *max_y, bool *mt) {
  unsigned long key[KEY_CNT / BITS + 1] = {0};
  unsigned long abs[ABS_CNT / BITS + 1] = {0};
  unsigned long rel[REL_CNT / BITS + 1] = {0};
  unsigned long prop[INPUT_PROP_CNT / BITS + 1] = {0};
  ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
  ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
  ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel);
  ioctl(fd, EVIOCGPROP(sizeof(prop)), prop);
  const bool direct = bit(prop, INPUT_PROP_DIRECT);
  const bool has_mt = bit(abs, ABS_MT_POSITION_X) &&
                      bit(abs, ABS_MT_POSITION_Y);
  const bool has_single =
      bit(abs, ABS_X) && bit(abs, ABS_Y) && bit(key, BTN_TOUCH);
  const bool mouse = bit(rel, REL_X) && bit(rel, REL_Y) && bit(key, BTN_LEFT);
  const bool touchpad = bit(key, BTN_TOOL_FINGER) && !bit(key, BTN_TOOL_PEN) &&
                        !direct && has_mt;
  const bool keyboard = bit(key, KEY_A) && bit(key, KEY_Z) &&
                        bit(key, KEY_SPACE) && bit(key, KEY_ENTER) && !direct;
  unsigned caps = 0;
  if (direct && (has_mt || has_single)) {
    caps |= CAP_TOUCH;
    *mt = has_mt;
    struct input_absinfo xi, yi;
    const unsigned xc = has_mt ? ABS_MT_POSITION_X : ABS_X;
    const unsigned yc = has_mt ? ABS_MT_POSITION_Y : ABS_Y;
    if (ioctl(fd, EVIOCGABS(xc), &xi) == 0 &&
        ioctl(fd, EVIOCGABS(yc), &yi) == 0 && xi.maximum > xi.minimum &&
        yi.maximum > yi.minimum) {
      *min_x = xi.minimum;
      *max_x = xi.maximum;
      *min_y = yi.minimum;
      *max_y = yi.maximum;
    } else {
      caps &= ~CAP_TOUCH;
    }
  }
  if (mouse || touchpad)
    caps |= CAP_POINTER;
  if (keyboard)
    caps |= CAP_KEYBOARD;
  return caps;
}

static void map_touch(const struct input_device *dev, int raw_x, int raw_y,
                      double *x, double *y) {
  const double w = dev->lws->output.width > 1 ? dev->lws->output.width - 1 : 1;
  const double h = dev->lws->output.height > 1 ? dev->lws->output.height - 1 : 1;
  double nx = (double)(raw_x - dev->min_x) /
              (double)(dev->max_x - dev->min_x);
  double ny = (double)(raw_y - dev->min_y) /
              (double)(dev->max_y - dev->min_y);
  if (nx < 0)
    nx = 0;
  if (nx > 1)
    nx = 1;
  if (ny < 0)
    ny = 0;
  if (ny > 1)
    ny = 1;
  *x = nx * w;
  *y = ny * h;
}

static void touch_report(struct input_device *dev) {
  struct lws *lws = dev->lws;
  for (int i = 0; i < MAX_SLOTS; i++) {
    if (dev->active[i] && !dev->sent[i]) {
      double x, y;
      map_touch(dev, dev->raw_x[i], dev->raw_y[i], &x, &y);
      lws_input_touch_down(lws, i, x, y);
      dev->sent[i] = true;
      dev->moved[i] = false;
    } else if (dev->active[i] && dev->sent[i] && dev->moved[i]) {
      double x, y;
      map_touch(dev, dev->raw_x[i], dev->raw_y[i], &x, &y);
      lws_input_touch_motion(lws, i, x, y);
      dev->moved[i] = false;
    } else if (!dev->active[i] && dev->sent[i]) {
      lws_input_touch_up(lws, i);
      dev->sent[i] = false;
      dev->moved[i] = false;
    }
  }
}

static void pointer_report(struct input_device *dev) {
  if (dev->dx != 0 || dev->dy != 0) {
    lws_input_pointer_motion(dev->lws, dev->dx * 1.5, dev->dy * 1.5);
    dev->dx = dev->dy = 0;
  }
  if (dev->wheel != 0) {
    lws_input_pointer_axis(dev->lws, dev->wheel * 15.0);
    dev->wheel = 0;
  }
}

static void report(struct input_device *dev) {
  if (dev->caps & CAP_TOUCH)
    touch_report(dev);
  if (dev->caps & CAP_POINTER)
    pointer_report(dev);
}

static void touch_slot_change(struct input_device *dev, int value) {
  if (value >= MAX_SLOTS)
    value = MAX_SLOTS - 1;
  if (value < 0)
    value = 0;
  dev->slot = value;
}

static void touch_event(struct input_device *dev, const struct input_event *ev) {
  if (ev->type == EV_ABS) {
    if (dev->mt) {
      switch (ev->code) {
      case ABS_MT_SLOT:
        touch_slot_change(dev, ev->value);
        break;
      case ABS_MT_TRACKING_ID:
        if (ev->value >= 0) {
          dev->active[dev->slot] = true;
          dev->moved[dev->slot] = true;
        } else {
          dev->active[dev->slot] = false;
        }
        break;
      case ABS_MT_POSITION_X:
        dev->raw_x[dev->slot] = ev->value;
        if (dev->active[dev->slot])
          dev->moved[dev->slot] = true;
        break;
      case ABS_MT_POSITION_Y:
        dev->raw_y[dev->slot] = ev->value;
        if (dev->active[dev->slot])
          dev->moved[dev->slot] = true;
        break;
      default:
        break;
      }
    } else {
      if (ev->code == ABS_X) {
        dev->raw_x[0] = ev->value;
        if (dev->active[0])
          dev->moved[0] = true;
      } else if (ev->code == ABS_Y) {
        dev->raw_y[0] = ev->value;
        if (dev->active[0])
          dev->moved[0] = true;
      }
    }
  } else if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
    if (!dev->mt) {
      dev->active[0] = ev->value != 0;
      if (ev->value) {
        dev->moved[0] = true;
        dev->raw_x[0] = dev->pending_x;
        dev->raw_y[0] = dev->pending_y;
      }
    }
  }
}

static void key_event(struct input_device *dev, const struct input_event *ev) {
  const uint32_t code = ev->code;
  const bool pressed = ev->value != 0;
  /* These stay Android's; a grabbed or shared keyboard should not type them
   * into a client either. */
  if (code == KEY_POWER || code == KEY_VOLUMEUP || code == KEY_VOLUMEDOWN ||
      code == KEY_SLEEP || code == KEY_WAKEUP)
    return;
  if (code >= BTN_MISC && code <= BTN_GEAR_UP && (dev->caps & CAP_POINTER)) {
    if (ev->value != 2)
      lws_input_pointer_button(dev->lws, code, pressed);
  } else if (dev->caps & CAP_KEYBOARD) {
    lws_input_key(dev->lws, code, pressed);
  }
}

/* Returns false when the device is gone. */
static bool read_device(struct input_device *dev) {
  struct input_event events[64];
  for (;;) {
    const ssize_t n = read(dev->fd, events, sizeof(events));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return true;
      return false;
    }
    if (n == 0)
      return false;
    const size_t count = (size_t)n / sizeof(events[0]);
    for (size_t i = 0; i < count; i++) {
      const struct input_event *ev = &events[i];
      if (ev->type == EV_SYN) {
        if (ev->code == SYN_REPORT)
          report(dev);
        continue;
      }
      if (ev->type == EV_ABS || (ev->type == EV_KEY && ev->code == BTN_TOUCH)) {
        if (dev->caps & CAP_TOUCH) {
          if (ev->type == EV_ABS)
            dev->pending_x = ev->code == (dev->mt ? ABS_MT_POSITION_X : ABS_X)
                                 ? ev->value
                                 : dev->pending_x;
          if (ev->type == EV_ABS)
            dev->pending_y = ev->code == (dev->mt ? ABS_MT_POSITION_Y : ABS_Y)
                                 ? ev->value
                                 : dev->pending_y;
          touch_event(dev, ev);
          continue;
        }
      }
      if (ev->type == EV_KEY) {
        key_event(dev, ev);
      } else if (ev->type == EV_REL && (dev->caps & CAP_POINTER)) {
        if (ev->code == REL_X)
          dev->dx += ev->value;
        else if (ev->code == REL_Y)
          dev->dy += ev->value;
        else if (ev->code == REL_WHEEL)
          dev->wheel += ev->value;
      }
    }
  }
}

static void device_remove(struct input_device *dev);

static int device_readable(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  struct input_device *dev = data;
  if (!read_device(dev))
    device_remove(dev);
  return 0;
}

static void device_remove(struct input_device *dev) {
  if (!dev)
    return;
  if (dev->source)
    wl_event_source_remove(dev->source);
  wl_list_remove(&dev->link);
  close(dev->fd);
  free(dev);
}

bool lws_input_init(struct lws *lws, const int *fds, int count) {
  struct lws_input *input = calloc(1, sizeof(*input));
  if (!input)
    return false;
  input->lws = lws;
  wl_list_init(&input->devices);
  lws->input_state = input;

  for (int i = 0; i < count; i++) {
    const int fd = fds[i];
    if (fd < 0)
      continue;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int min_x = 0, max_x = 1, min_y = 0, max_y = 1;
    bool mt = false;
    const unsigned caps =
        device_caps(fd, &min_x, &max_x, &min_y, &max_y, &mt);
    if (!caps) {
      if (lws->config.verbose)
        lws_log(lws, "input fd %d is not a touchscreen, keyboard or mouse", fd);
      close(fd);
      continue;
    }
    struct input_device *dev = calloc(1, sizeof(*dev));
    if (!dev) {
      close(fd);
      continue;
    }
    dev->lws = lws;
    dev->fd = fd;
    dev->caps = caps;
    dev->mt = mt;
    dev->min_x = min_x;
    dev->max_x = max_x;
    dev->min_y = min_y;
    dev->max_y = max_y;
    dev->slot = 0;
    dev->source = wl_event_loop_add_fd(lws->loop, fd, WL_EVENT_READABLE,
                                       device_readable, dev);
    if (!dev->source) {
      close(fd);
      free(dev);
      continue;
    }
    wl_list_insert(&input->devices, &dev->link);
    if (lws->config.verbose)
      lws_log(lws, "input fd %d: %s%s%s", fd,
              caps & CAP_TOUCH ? "touch " : "",
              caps & CAP_KEYBOARD ? "keyboard " : "",
              caps & CAP_POINTER ? "pointer" : "");
  }
  return true;
}

void lws_input_destroy(struct lws *lws) {
  struct lws_input *input = lws ? lws->input_state : NULL;
  if (!input)
    return;
  struct input_device *dev, *next;
  wl_list_for_each_safe(dev, next, &input->devices, link) device_remove(dev);
  free(input);
  lws->input_state = NULL;
}

/* ---- control socket ------------------------------------------------------- */

static void control_conn_close(struct control_conn *conn);

static int control_readable(int fd, uint32_t mask, void *data);

static int control_accept(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  struct lws_control *ctl = data;
  for (;;) {
    const int cfd = accept4(ctl->listen_fd, NULL, NULL,
                            SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (cfd < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    /* Be explicit about O_NONBLOCK; some emulators and libcs do not carry
     * the accept4 flag through. */
    const int cflags = fcntl(cfd, F_GETFL);
    if (cflags >= 0)
      fcntl(cfd, F_SETFL, cflags | O_NONBLOCK);
    struct control_conn *conn = calloc(1, sizeof(*conn));
    if (!conn) {
      close(cfd);
      continue;
    }
    conn->lws = ctl->lws;
    conn->fd = cfd;
    conn->source =
        wl_event_loop_add_fd(ctl->lws->loop, cfd, WL_EVENT_READABLE,
                             control_readable, conn);
    if (!conn->source) {
      close(cfd);
      free(conn);
      continue;
    }
    wl_list_insert(&ctl->conns, &conn->link);
  }
  return 0;
}

static bool write_all(int fd, const char *data, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t n = send(fd, data + done, len - done, MSG_NOSIGNAL);
    if (n > 0) {
      done += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd p = {.fd = fd, .events = POLLOUT};
      if (poll(&p, 1, 100) > 0)
        continue;
    }
    return false;
  }
  return true;
}

static void reply(struct control_conn *conn, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void reply(struct control_conn *conn, const char *fmt, ...) {
  char line[2048];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
  va_end(ap);
  if (n < 0)
    n = 0;
  if ((size_t)n > sizeof(line) - 2)
    n = (int)sizeof(line) - 2;
  line[n++] = '\n';
  line[n] = '\0';
  write_all(conn->fd, line, (size_t)n);
}

static const char *task_title(const struct lws_toplevel *t) {
  if (t->title && *t->title)
    return t->title;
  if (t->app_id && *t->app_id)
    return t->app_id;
  return "Untitled";
}

static void sanitize_title(char *dst, size_t room, const char *src) {
  size_t out = 0;
  bool space = false;
  for (const unsigned char *p = (const unsigned char *)src; *p && out + 2 < room;
       p++) {
    if (*p == '|' || *p == '\n' || *p == '\r' || *p == '\t' || *p < 0x20) {
      if (!space && out)
        dst[out++] = ' ';
      space = true;
      continue;
    }
    space = false;
    if (*p >= 0x80) {
      /* Copy UTF-8 sequences whole. */
      int extra = (*p & 0xe0) == 0xc0 ? 1 : (*p & 0xf0) == 0xe0 ? 2
                  : (*p & 0xf8) == 0xf0 ? 3 : 0;
      if (out + (size_t)extra + 2 >= room)
        break;
      dst[out++] = (char)*p;
      for (int i = 0; i < extra; i++) {
        if (!p[1])
          break;
        dst[out++] = (char)*++p;
      }
    } else {
      dst[out++] = (char)*p;
    }
  }
  while (out && dst[out - 1] == ' ')
    out--;
  dst[out] = '\0';
}

static const struct {
  const char *name;
  uint32_t code;
} key_names[] = {
    {"esc", KEY_ESC},       {"escape", KEY_ESC},    {"enter", KEY_ENTER},
    {"return", KEY_ENTER},  {"kpenter", KEY_KPENTER}, {"tab", KEY_TAB},
    {"space", KEY_SPACE},   {"backspace", KEY_BACKSPACE},
    {"delete", KEY_DELETE}, {"del", KEY_DELETE},    {"insert", KEY_INSERT},
    {"home", KEY_HOME},     {"end", KEY_END},       {"pageup", KEY_PAGEUP},
    {"pgup", KEY_PAGEUP},   {"pagedown", KEY_PAGEDOWN}, {"pgdn", KEY_PAGEDOWN},
    {"left", KEY_LEFT},     {"right", KEY_RIGHT},   {"up", KEY_UP},
    {"down", KEY_DOWN},     {"compose", KEY_COMPOSE}, {"menu", KEY_MENU},
    {"a", KEY_A}, {"b", KEY_B}, {"c", KEY_C}, {"d", KEY_D}, {"e", KEY_E},
    {"f", KEY_F}, {"g", KEY_G}, {"h", KEY_H}, {"i", KEY_I}, {"j", KEY_J},
    {"k", KEY_K}, {"l", KEY_L}, {"m", KEY_M}, {"n", KEY_N}, {"o", KEY_O},
    {"p", KEY_P}, {"q", KEY_Q}, {"r", KEY_R}, {"s", KEY_S}, {"t", KEY_T},
    {"u", KEY_U}, {"v", KEY_V}, {"w", KEY_W}, {"x", KEY_X}, {"y", KEY_Y},
    {"z", KEY_Z}, {"0", KEY_0}, {"1", KEY_1}, {"2", KEY_2}, {"3", KEY_3},
    {"4", KEY_4}, {"5", KEY_5}, {"6", KEY_6}, {"7", KEY_7}, {"8", KEY_8},
    {"9", KEY_9}, {"minus", KEY_MINUS}, {"equal", KEY_EQUAL},
    {"leftbrace", KEY_LEFTBRACE}, {"rightbrace", KEY_RIGHTBRACE},
    {"backslash", KEY_BACKSLASH}, {"semicolon", KEY_SEMICOLON},
    {"apostrophe", KEY_APOSTROPHE}, {"grave", KEY_GRAVE},
    {"comma", KEY_COMMA}, {"dot", KEY_DOT}, {"slash", KEY_SLASH},
    {"f1", KEY_F1}, {"f2", KEY_F2}, {"f3", KEY_F3}, {"f4", KEY_F4},
    {"f5", KEY_F5}, {"f6", KEY_F6}, {"f7", KEY_F7}, {"f8", KEY_F8},
    {"f9", KEY_F9}, {"f10", KEY_F10}, {"f11", KEY_F11}, {"f12", KEY_F12},
};

static bool key_code(const char *name, uint32_t *code) {
  char lower[32];
  size_t n = strlen(name);
  if (!n || n >= sizeof(lower))
    return false;
  for (size_t i = 0; i < n; i++)
    lower[i] = (char)tolower((unsigned char)name[i]);
  lower[n] = '\0';
  for (size_t i = 0; i < sizeof(key_names) / sizeof(key_names[0]); i++) {
    if (!strcmp(lower, key_names[i].name)) {
      *code = key_names[i].code;
      return true;
    }
  }
  return false;
}

static bool send_key_combo(struct lws *lws, const char *spec) {
  char copy[128];
  if (!spec || strlen(spec) >= sizeof(copy))
    return false;
  strcpy(copy, spec);
  uint32_t mods[4];
  int nmods = 0;
  char *save = NULL;
  char *tok = strtok_r(copy, "+", &save);
  char *key = NULL;
  while (tok) {
    char *next = strtok_r(NULL, "+", &save);
    if (!next) {
      key = tok;
      break;
    }
    if (!strcmp(tok, "ctrl") || !strcmp(tok, "control"))
      mods[nmods++] = KEY_LEFTCTRL;
    else if (!strcmp(tok, "shift"))
      mods[nmods++] = KEY_LEFTSHIFT;
    else if (!strcmp(tok, "alt"))
      mods[nmods++] = KEY_LEFTALT;
    else if (!strcmp(tok, "super") || !strcmp(tok, "meta") ||
             !strcmp(tok, "logo"))
      mods[nmods++] = KEY_LEFTMETA;
    else
      return false;
    if (nmods >= 4)
      return false;
    tok = next;
  }
  uint32_t code;
  if (!key || !key_code(key, &code))
    return false;
  for (int i = 0; i < nmods; i++)
    lws_input_key(lws, mods[i], true);
  lws_input_key(lws, code, true);
  lws_input_key(lws, code, false);
  for (int i = nmods - 1; i >= 0; i--)
    lws_input_key(lws, mods[i], false);
  return true;
}

static bool parse_double(const char *s, double *out) {
  if (!s || !*s)
    return false;
  char *end;
  errno = 0;
  double v = strtod(s, &end);
  if (errno || end == s)
    return false;
  *out = v;
  return true;
}

static void handle_command(struct control_conn *conn, char *line) {
  struct lws *lws = conn->lws;
  while (*line && isspace((unsigned char)*line))
    line++;
  size_t n = strlen(line);
  while (n && isspace((unsigned char)line[n - 1]))
    line[--n] = '\0';
  if (!n) {
    reply(conn, "ok");
    return;
  }
  if (!strcmp(line, "status")) {
    int tasks = 0, active = -1, selected = -1;
    struct lws_toplevel *t;
    wl_list_for_each(t, &lws->toplevels, link) {
      if (t == lws->active)
        active = tasks;
      if (t == lws->selected)
        selected = tasks;
      tasks++;
    }
    reply(conn, "ok overview=%d active=%d selected=%d tasks=%d scroll=%ld",
          lws->overview ? 1 : 0, active, selected, tasks,
          lround(lws->scroll));
    return;
  }
  if (!strcmp(line, "list")) {
    char titles[1024] = "";
    size_t used = 0;
    int tasks = 0;
    struct lws_toplevel *t;
    wl_list_for_each(t, &lws->toplevels, link) {
      char clean[128];
      sanitize_title(clean, sizeof(clean), task_title(t));
      const int wrote = snprintf(titles + used, sizeof(titles) - used, "%s%s",
                                 tasks ? "|" : "", clean);
      if (wrote < 0 || (size_t)wrote >= sizeof(titles) - used)
        break;
      used += (size_t)wrote;
      tasks++;
    }
    reply(conn, "ok %d%s%s", tasks, tasks ? " " : "", titles);
    return;
  }
  if (!strncmp(line, "key ", 4)) {
    if (send_key_combo(lws, line + 4))
      reply(conn, "ok");
    else
      reply(conn, "err bad key");
    return;
  }
  if (!strcmp(line, "key")) {
    reply(conn, "err key needs a name");
    return;
  }
  if (!strncmp(line, "move ", 5)) {
    double x, y;
    if (sscanf(line + 5, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err move needs X Y");
      return;
    }
    lws_input_pointer_motion_abs(lws, x, y);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "click ", 6)) {
    double x, y;
    if (sscanf(line + 6, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err click needs X Y");
      return;
    }
    lws_input_pointer_motion_abs(lws, x, y);
    lws_input_pointer_button(lws, BTN_LEFT, true);
    lws_input_pointer_button(lws, BTN_LEFT, false);
    reply(conn, "ok");
    return;
  }
  if (!strcmp(line, "pointerdown") || !strncmp(line, "pointerdown ", 12)) {
    double x = lws->pointer_x, y = lws->pointer_y;
    if (line[11] == ' ' && sscanf(line + 12, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err pointerdown needs X Y");
      return;
    }
    lws_input_pointer_motion_abs(lws, x, y);
    lws_input_pointer_button(lws, BTN_LEFT, true);
    reply(conn, "ok");
    return;
  }
  if (!strcmp(line, "pointerup") || !strncmp(line, "pointerup ", 10)) {
    double x = lws->pointer_x, y = lws->pointer_y;
    if (line[9] == ' ' && sscanf(line + 10, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err pointerup needs X Y");
      return;
    }
    lws_input_pointer_motion_abs(lws, x, y);
    lws_input_pointer_button(lws, BTN_LEFT, false);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "scroll ", 7)) {
    double v;
    if (!parse_double(line + 7, &v)) {
      reply(conn, "err scroll needs a number");
      return;
    }
    lws_input_pointer_axis(lws, v * 15.0);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "touch down ", 11)) {
    double x, y;
    if (sscanf(line + 11, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err touch down needs X Y");
      return;
    }
    lws_input_touch_down(lws, 0, x, y);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "touch move ", 11)) {
    double x, y;
    if (sscanf(line + 11, "%lf %lf", &x, &y) != 2) {
      reply(conn, "err touch move needs X Y");
      return;
    }
    lws_input_touch_motion(lws, 0, x, y);
    reply(conn, "ok");
    return;
  }
  if (!strcmp(line, "touch up")) {
    lws_input_touch_up(lws, 0);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "swipe ", 6)) {
    double x1, y1, x2, y2;
    int steps = 10, ms = 15;
    const int got = sscanf(line + 6, "%lf %lf %lf %lf %d %d", &x1, &y1, &x2,
                           &y2, &steps, &ms);
    if (got < 4 || steps < 1 || steps > 200 || ms < 0 || ms > 1000) {
      reply(conn, "err swipe needs X1 Y1 X2 Y2 [steps] [ms]");
      return;
    }
    lws_input_touch_down(lws, 0, x1, y1);
    for (int i = 1; i <= steps; i++) {
      const double f = (double)i / steps;
      lws_input_touch_motion(lws, 0, x1 + (x2 - x1) * f, y1 + (y2 - y1) * f);
      if (ms)
        usleep((useconds_t)ms * 1000);
    }
    lws_input_touch_up(lws, 0);
    reply(conn, "ok");
    return;
  }
  if (!strncmp(line, "screenshot ", 11)) {
    const char *path = line + 11;
    while (*path == ' ')
      path++;
    if (!*path) {
      reply(conn, "err screenshot needs a path");
      return;
    }
    if (lws_capture_screenshot(lws, path))
      reply(conn, "ok");
    else
      reply(conn, "err screenshot failed");
    return;
  }
  if (!strcmp(line, "exit") || !strcmp(line, "quit")) {
    reply(conn, "ok");
    lws_request_exit(lws, 0);
    return;
  }
  if (!strcmp(line, "ping")) {
    reply(conn, "ok");
    return;
  }
  reply(conn, "err unknown command");
}

static int control_readable(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  struct control_conn *conn = data;
  for (;;) {
    if (conn->in_len >= sizeof(conn->in) - 1) {
      reply(conn, "err line too long");
      conn->in_len = 0;
    }
    const ssize_t n = read(conn->fd, conn->in + conn->in_len,
                           sizeof(conn->in) - 1 - conn->in_len);
    if (n > 0) {
      conn->in_len += (size_t)n;
      conn->in[conn->in_len] = '\0';
      for (;;) {
        char *nl = memchr(conn->in, '\n', conn->in_len);
        if (!nl)
          break;
        *nl = '\0';
        const size_t used = (size_t)(nl - conn->in) + 1;
        char line[2048];
        snprintf(line, sizeof(line), "%s", conn->in);
        memmove(conn->in, conn->in + used, conn->in_len - used);
        conn->in_len -= used;
        conn->in[conn->in_len] = '\0';
        handle_command(conn, line);
        if (conn->closing)
          return 0;
      }
      continue;
    }
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != EINTR)) {
      control_conn_close(conn);
      return 0;
    }
    return 0;
  }
}

static void control_conn_close(struct control_conn *conn) {
  if (!conn || conn->closing)
    return;
  conn->closing = true;
  if (conn->source)
    wl_event_source_remove(conn->source);
  wl_list_remove(&conn->link);
  close(conn->fd);
  free(conn);
}

bool lws_control_init(struct lws *lws, int listen_fd) {
  if (listen_fd < 0)
    return true;
  /* accept4()'s flags only affect the accepted socket; the listener itself
   * must be non-blocking or the accept loop would block after the first
   * connection. */
  const int flags = fcntl(listen_fd, F_GETFL);
  if (flags >= 0)
    fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
  struct lws_control *ctl = calloc(1, sizeof(*ctl));
  if (!ctl)
    return false;
  ctl->lws = lws;
  ctl->listen_fd = listen_fd;
  wl_list_init(&ctl->conns);
  ctl->source = wl_event_loop_add_fd(lws->loop, listen_fd, WL_EVENT_READABLE,
                                     control_accept, ctl);
  if (!ctl->source) {
    free(ctl);
    return false;
  }
  lws->control_state = ctl;
  return true;
}

void lws_control_destroy(struct lws *lws) {
  struct lws_control *ctl = lws ? lws->control_state : NULL;
  if (!ctl)
    return;
  struct control_conn *conn, *next;
  wl_list_for_each_safe(conn, next, &ctl->conns, link) control_conn_close(conn);
  if (ctl->source)
    wl_event_source_remove(ctl->source);
  close(ctl->listen_fd);
  free(ctl);
  lws->control_state = NULL;
}
