/* Lws: wl_seat, keyboard/pointer/touch routing, focus and the recent-tasks
 * shortcut.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/memfd.h>
#include <math.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Defaults for the memfd/seal constants in case an old libc header lacks
 * them; Android 10 has no memfd_create() wrapper, so the syscall is used. */
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif
#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif

/* The US XKB keymap from src/us.xkb, NUL terminated for XKB_V1. */
__asm__(".section .rodata\n"
        ".global lws_seat_keymap, lws_seat_keymap_end\n"
        "lws_seat_keymap: .incbin \"src/us.xkb\"\n"
        ".byte 0\n"
        "lws_seat_keymap_end:\n"
        ".previous\n");
extern const char lws_seat_keymap[];
extern const char lws_seat_keymap_end[];

/* Modifier masks as defined by XKB for this keymap. */
enum {
  MOD_SHIFT = 1u << 0,
  MOD_LOCK = 1u << 1,
  MOD_CONTROL = 1u << 2,
  MOD_ALT = 1u << 3, /* Mod1 */
  MOD_SUPER = 1u << 6, /* Mod4 */
};

/* keycodes and buttons are 10-bit evdev values (KEY_MAX is 0x2ff). */
#define SEAT_BITS 1024
#define SEAT_WORDS (SEAT_BITS / 32)
#define SEAT_TOUCHES 16

/* Per-compositor seat state that has no home in struct lws. Lws runs one
 * compositor per process; lws_seat_init() resets this completely.
 *
 * keys_down (in struct lws) holds the keys the focused client believes are
 * down: normal-mode presses forwarded to it, plus modifier keys pressed while
 * recent tasks is open (so an enter after leaving advertises a consistent
 * state). swallowed_keys holds presses that were consumed by Lws (the
 * Ctrl+End key and non-modifier keys pressed while recent tasks is open);
 * their matching release is swallowed too.
 *
 * Pointer buttons follow the same split: buttons_client are presses forwarded
 * to the focused client, buttons_swallow are presses consumed by the recent
 * tasks UI (or presses whose client lost focus before the release). If focus
 * is lost while a forwarded button is down its press moves to buttons_swallow
 * so the release is never delivered to a different client. buttons_down is
 * the physical state behind lws->pointer_button_down. */
struct seat_state {
  bool ready;
  int keymap_fd;
  uint32_t swallowed_keys[SEAT_WORDS];
  uint32_t buttons_down[SEAT_WORDS];
  uint32_t buttons_client[SEAT_WORDS];
  uint32_t buttons_swallow[SEAT_WORDS];
};

static struct seat_state seat_state = {.keymap_fd = -1};

/* ---- small helpers -------------------------------------------------------- */

static bool bits_get(const uint32_t *bits, uint32_t n) {
  return (bits[n / 32] >> (n % 32)) & 1u;
}

static void bits_set(uint32_t *bits, uint32_t n, bool on) {
  if (on)
    bits[n / 32] |= 1u << (n % 32);
  else
    bits[n / 32] &= ~(1u << (n % 32));
}

static bool bits_any(const uint32_t *bits, size_t words) {
  for (size_t i = 0; i < words; i++)
    if (bits[i])
      return true;
  return false;
}

static double clamp_coord(double v, int size) {
  const double max = size > 1 ? (double)(size - 1) : 0.0;
  if (!(v >= 0.0)) /* also catches NaN */
    return 0.0;
  return v > max ? max : v;
}

static uint32_t next_serial(struct lws *lws) {
  return wl_display_next_serial(lws->display);
}

static uint32_t input_time(void) {
  return (uint32_t)lws_now_ms();
}

static bool key_is_down(const struct lws *lws, uint32_t code) {
  return bits_get(lws->keys_down, code);
}

static bool key_is_swallowed(const struct lws *lws, uint32_t code) {
  return bits_get(seat_state.swallowed_keys, code);
}

/* Physically down as far as the seat is concerned: either the client knows
 * about the press or Lws swallowed it. */
static bool key_was_down(const struct lws *lws, uint32_t code) {
  return key_is_down(lws, code) || key_is_swallowed(lws, code);
}

static void keyboard_update_modifiers(struct lws *lws) {
  lws->ctrl_down =
      key_is_down(lws, KEY_LEFTCTRL) || key_is_down(lws, KEY_RIGHTCTRL);
  lws->shift_down =
      key_is_down(lws, KEY_LEFTSHIFT) || key_is_down(lws, KEY_RIGHTSHIFT);
  lws->alt_down =
      key_is_down(lws, KEY_LEFTALT) || key_is_down(lws, KEY_RIGHTALT);
  lws->super_down =
      key_is_down(lws, KEY_LEFTMETA) || key_is_down(lws, KEY_RIGHTMETA);
}

static bool key_is_modifier(uint32_t code) {
  switch (code) {
  case KEY_LEFTSHIFT:
  case KEY_RIGHTSHIFT:
  case KEY_LEFTCTRL:
  case KEY_RIGHTCTRL:
  case KEY_LEFTALT:
  case KEY_RIGHTALT:
  case KEY_LEFTMETA:
  case KEY_RIGHTMETA:
  case KEY_CAPSLOCK:
    return true;
  default:
    return false;
  }
}

static uint32_t mods_depressed(const struct lws *lws) {
  uint32_t mods = 0;
  if (lws->shift_down)
    mods |= MOD_SHIFT;
  if (lws->ctrl_down)
    mods |= MOD_CONTROL;
  if (lws->alt_down)
    mods |= MOD_ALT;
  if (lws->super_down)
    mods |= MOD_SUPER;
  return mods;
}

static uint32_t mods_locked(const struct lws *lws) {
  return lws->capslock ? MOD_LOCK : 0;
}

/* The surface keyboard/pointer/touch focus should follow: the active window
 * while it is really shown, and nothing while recent tasks or no window is
 * shown. Core sets mapped/dead/destroyed before calling focus refresh. */
static struct wl_resource *focus_surface(const struct lws *lws) {
  const struct lws_toplevel *t = lws->active;
  if (lws->overview || !t || !t->mapped || t->dead || !t->surface ||
      t->surface->destroyed || !t->surface->resource)
    return NULL;
  return t->surface->resource;
}

/* ---- keymap --------------------------------------------------------------- */

static size_t keymap_size(void) {
  return (size_t)(lws_seat_keymap_end - lws_seat_keymap);
}

/* A memfd holding the keymap, sealed when the kernel supports it. Android 10
 * has no memfd_create() in libc, so use the raw syscall. */
static int keymap_file(bool seal) {
  const size_t size = keymap_size();
  const int fd = (int)syscall(__NR_memfd_create, "lws-keymap",
                              MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0)
    return -1;
  size_t done = 0;
  while (done < size) {
    const ssize_t n = write(fd, lws_seat_keymap + done, size - done);
    if (n > 0) {
      done += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    close(fd);
    return -1;
  }
  if (seal) {
    /* F_SEAL_FUTURE_WRITE needs Linux 5.1; F_SEAL_WRITE is enough when it is
     * not there (the memfd has never been mapped, so it can be sealed). */
    int r = fcntl(fd, F_ADD_SEALS,
                  F_SEAL_FUTURE_WRITE | F_SEAL_SHRINK | F_SEAL_GROW |
                      F_SEAL_SEAL);
    if (r != 0)
      r = fcntl(fd, F_ADD_SEALS,
                F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
    if (r != 0)
      r = fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
    if (r != 0) {
      close(fd);
      return -1;
    }
  }
  return fd;
}

/* ---- keyboard events ------------------------------------------------------ */

static void keyboard_fill_keys(const struct lws *lws, struct wl_array *keys) {
  for (uint32_t code = 0; code < SEAT_BITS; code++) {
    if (!key_is_down(lws, code))
      continue;
    uint32_t *slot = wl_array_add(keys, sizeof(*slot));
    if (slot)
      *slot = code; /* Wayland wl_keyboard.key is the Linux evdev code */
  }
}

static void keyboard_send_modifiers_client(struct lws *lws,
                                           struct wl_client *client) {
  if (!client)
    return;
  const uint32_t serial = next_serial(lws);
  const uint32_t depressed = mods_depressed(lws);
  const uint32_t locked = mods_locked(lws);
  struct wl_resource *k;
  wl_resource_for_each(k, &lws->keyboard_resources) {
    if (wl_resource_get_client(k) != client)
      continue;
    wl_keyboard_send_modifiers(k, serial, depressed, 0, locked, 0);
  }
}

static void keyboard_send_modifiers(struct lws *lws) {
  if (!lws->keyboard_focus)
    return;
  keyboard_send_modifiers_client(lws,
                                 wl_resource_get_client(lws->keyboard_focus));
}

static void keyboard_send_enter(struct lws *lws, struct wl_resource *surface) {
  struct wl_client *client = wl_resource_get_client(surface);
  struct wl_array keys;
  wl_array_init(&keys);
  keyboard_fill_keys(lws, &keys);
  const uint32_t serial = next_serial(lws);
  struct wl_resource *k;
  wl_resource_for_each(k, &lws->keyboard_resources) {
    if (wl_resource_get_client(k) != client)
      continue;
    wl_keyboard_send_enter(k, serial, surface, &keys);
  }
  wl_array_release(&keys);
  /* The protocol requires a modifiers event after every enter. */
  keyboard_send_modifiers_client(lws, client);
}

/* Enter for a keyboard resource created while its client already has focus. */
static void keyboard_send_enter_one(struct lws *lws, struct wl_resource *k,
                                    struct wl_resource *surface) {
  struct wl_array keys;
  wl_array_init(&keys);
  keyboard_fill_keys(lws, &keys);
  wl_keyboard_send_enter(k, next_serial(lws), surface, &keys);
  wl_array_release(&keys);
  wl_keyboard_send_modifiers(k, next_serial(lws), mods_depressed(lws), 0,
                             mods_locked(lws), 0);
}

static void keyboard_send_leave(struct lws *lws, struct wl_resource *surface) {
  struct wl_client *client = wl_resource_get_client(surface);
  const uint32_t serial = next_serial(lws);
  struct wl_resource *k;
  wl_resource_for_each(k, &lws->keyboard_resources) {
    if (wl_resource_get_client(k) != client)
      continue;
    wl_keyboard_send_leave(k, serial, surface);
  }
}

static void keyboard_send_key(struct lws *lws, uint32_t code, bool pressed) {
  if (!lws->keyboard_focus)
    return;
  struct wl_client *client = wl_resource_get_client(lws->keyboard_focus);
  const uint32_t serial = next_serial(lws);
  const uint32_t time = input_time();
  const uint32_t state =
      pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
  struct wl_resource *k;
  wl_resource_for_each(k, &lws->keyboard_resources) {
    if (wl_resource_get_client(k) != client)
      continue;
    wl_keyboard_send_key(k, serial, time, code, state);
  }
}

/* ---- pointer events ------------------------------------------------------- */

static void pointer_send_frame_client(struct lws *lws,
                                      struct wl_client *client) {
  if (!client)
    return;
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION)
      wl_pointer_send_frame(p);
  }
}

/* A forwarded button whose client loses pointer focus never gets a release:
 * move the press to the swallowed set so its release is dropped as well. */
static void pointer_buttons_focus_lost(void) {
  for (size_t i = 0; i < SEAT_WORDS; i++) {
    seat_state.buttons_swallow[i] |= seat_state.buttons_client[i];
    seat_state.buttons_client[i] = 0;
  }
}

static void pointer_send_enter_one(struct lws *lws, struct wl_resource *p,
                                   struct wl_resource *surface) {
  wl_pointer_send_enter(p, next_serial(lws), surface,
                        wl_fixed_from_double(lws->pointer_x),
                        wl_fixed_from_double(lws->pointer_y));
  if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION)
    wl_pointer_send_frame(p);
}

static void pointer_send_enter(struct lws *lws, struct wl_resource *surface) {
  struct wl_client *client = wl_resource_get_client(surface);
  const uint32_t serial = next_serial(lws);
  const wl_fixed_t x = wl_fixed_from_double(lws->pointer_x);
  const wl_fixed_t y = wl_fixed_from_double(lws->pointer_y);
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    wl_pointer_send_enter(p, serial, surface, x, y);
  }
  pointer_send_frame_client(lws, client);
}

static void pointer_send_leave(struct lws *lws, struct wl_resource *surface) {
  struct wl_client *client = wl_resource_get_client(surface);
  const uint32_t serial = next_serial(lws);
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    wl_pointer_send_leave(p, serial, surface);
  }
  pointer_send_frame_client(lws, client);
  pointer_buttons_focus_lost();
}

static void pointer_send_motion(struct lws *lws) {
  if (!lws->pointer_focus)
    return;
  struct wl_client *client = wl_resource_get_client(lws->pointer_focus);
  const uint32_t time = input_time();
  const wl_fixed_t x = wl_fixed_from_double(lws->pointer_x);
  const wl_fixed_t y = wl_fixed_from_double(lws->pointer_y);
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    wl_pointer_send_motion(p, time, x, y);
  }
  pointer_send_frame_client(lws, client);
}

static void pointer_send_button(struct lws *lws, uint32_t button,
                                bool pressed) {
  if (!lws->pointer_focus)
    return;
  struct wl_client *client = wl_resource_get_client(lws->pointer_focus);
  const uint32_t serial = next_serial(lws);
  const uint32_t time = input_time();
  const uint32_t state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                 : WL_POINTER_BUTTON_STATE_RELEASED;
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    wl_pointer_send_button(p, serial, time, button, state);
    /* button events carry the same serial; the frame below closes the group */
  }
  pointer_send_frame_client(lws, client);
}

/* Wheel notches: input.c/control pass 15.0 per notch, positive = down. */
static void pointer_send_axis(struct lws *lws, double delta) {
  if (!lws->pointer_focus)
    return;
  struct wl_client *client = wl_resource_get_client(lws->pointer_focus);
  const uint32_t time = input_time();
  int steps = (int)lround(delta / 15.0);
  if (steps == 0)
    steps = delta > 0 ? 1 : -1;
  const wl_fixed_t value = wl_fixed_from_double(delta);
  struct wl_resource *p;
  wl_resource_for_each(p, &lws->pointer_resources) {
    if (wl_resource_get_client(p) != client)
      continue;
    const int version = wl_resource_get_version(p);
    if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
      wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_WHEEL);
    if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
      wl_pointer_send_axis_discrete(p, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                    steps);
    wl_pointer_send_axis(p, time, WL_POINTER_AXIS_VERTICAL_SCROLL, value);
  }
  pointer_send_frame_client(lws, client);
}

/* ---- touch events --------------------------------------------------------- */

static int touch_index(const struct lws *lws, int32_t id) {
  for (int i = 0; i < lws->touch_count && i < SEAT_TOUCHES; i++)
    if (lws->touch_ids[i] == id)
      return i;
  return -1;
}

static void touch_add(struct lws *lws, int32_t id) {
  if (lws->touch_count < 0 || lws->touch_count >= SEAT_TOUCHES)
    return;
  lws->touch_ids[lws->touch_count++] = id;
}

static void touch_remove(struct lws *lws, int32_t id) {
  const int i = touch_index(lws, id);
  if (i < 0)
    return;
  lws->touch_ids[i] = lws->touch_ids[lws->touch_count - 1];
  lws->touch_count--;
  lws->touch_ids[lws->touch_count] = 0;
}

static void touch_send_frame_client(struct lws *lws, struct wl_client *client) {
  if (!client)
    return;
  struct wl_resource *t;
  wl_resource_for_each(t, &lws->touch_resources) {
    if (wl_resource_get_client(t) != client)
      continue;
    if (wl_resource_get_version(t) < WL_TOUCH_FRAME_SINCE_VERSION)
      continue;
    wl_touch_send_frame(t);
  }
}

/* Take back every active touch point. No frame follows a cancel. */
static void touch_cancel(struct lws *lws) {
  if (lws->touch_focus && lws->touch_count > 0) {
    struct wl_client *client = wl_resource_get_client(lws->touch_focus);
    struct wl_resource *t;
    wl_resource_for_each(t, &lws->touch_resources) {
      if (wl_resource_get_client(t) != client)
        continue;
      if (wl_resource_get_version(t) < WL_TOUCH_CANCEL_SINCE_VERSION)
        continue;
      wl_touch_send_cancel(t);
    }
  }
  lws->touch_count = 0;
  memset(lws->touch_ids, 0, sizeof(lws->touch_ids));
  lws->touch_focus = NULL;
}

/* ---- focus ---------------------------------------------------------------- */

void lws_focus_refresh(struct lws *lws) {
  if (!lws || !seat_state.ready)
    return;

  struct wl_resource *want = focus_surface(lws);

  if (lws->keyboard_focus != want) {
    if (lws->keyboard_focus)
      keyboard_send_leave(lws, lws->keyboard_focus);
    lws->keyboard_focus = want;
    if (want)
      keyboard_send_enter(lws, want);
  }

  /* The pointer only enters when it is visible; a touchscreen is not a
   * pointer. */
  struct wl_resource *want_pointer =
      (want && lws->pointer_visible) ? want : NULL;
  if (lws->pointer_focus != want_pointer) {
    if (lws->pointer_focus)
      pointer_send_leave(lws, lws->pointer_focus);
    lws->pointer_focus = want_pointer;
    if (want_pointer)
      pointer_send_enter(lws, want_pointer);
  }

  /* Touches target the surface they went down on; a focus change cancels
   * them instead of moving them. */
  if (lws->touch_count <= 0) {
    lws->touch_focus = NULL;
  } else if (lws->touch_focus != want) {
    touch_cancel(lws);
  }

  lws_data_device_focus_changed(lws);
  lws_pointer_ext_focus_changed(lws);
}

void lws_seat_surface_gone(struct lws *lws, struct lws_surface *surface) {
  if (!lws || !surface || !seat_state.ready)
    return;
  struct wl_resource *res = surface->resource;
  if (!res)
    return;
  /* The surface resource is still valid here (core calls us before freeing
   * it), so a leave for it is safe: clients discard events for destroyed
   * objects. Core has already marked the surface destroyed and moved
   * lws->active, so a later focus refresh cannot pick it again. */
  if (lws->keyboard_focus == res) {
    keyboard_send_leave(lws, res);
    lws->keyboard_focus = NULL;
  }
  if (lws->pointer_focus == res) {
    pointer_send_leave(lws, res);
    lws->pointer_focus = NULL;
  }
  if (lws->touch_focus == res)
    touch_cancel(lws);
  lws_pointer_ext_surface_gone(lws, surface);
  lws_pointer_ext_focus_changed(lws);
  lws_data_device_focus_changed(lws);
}

/* ---- keyboard input (evdev) ----------------------------------------------- */

void lws_input_key(struct lws *lws, uint32_t code, bool pressed) {
  if (!lws || !seat_state.ready || code >= SEAT_BITS)
    return;
  lws_focus_refresh(lws);

  const bool was_down = key_was_down(lws, code);

  /* Ctrl+End enters or leaves recent tasks on the initial press only. The End
   * press (and its release, and repeats) never reach a client. Ctrl itself is
   * tracked like any other modifier so a client that gains focus while Ctrl is
   * still held learns about it through its enter/modifiers events.
   * A client holding zwp_keyboard_shortcuts_inhibit receives the shortcut. */
  const bool shortcuts_inhibited =
      !lws->overview && lws->active && lws->active->surface &&
      lws->active->surface->shortcuts_inhibited;
  if (!shortcuts_inhibited && code == KEY_END && pressed && !was_down &&
      lws->ctrl_down) {
    bits_set(seat_state.swallowed_keys, code, true);
    if (lws->overview)
      lws_overview_leave(lws, true);
    else
      lws_overview_enter(lws);
    lws_focus_refresh(lws);
    return;
  }

  if (lws->overview) {
    if (pressed) {
      if (key_is_modifier(code) || key_is_down(lws, code)) {
        /* Modifiers are tracked even though no client has focus, so the
         * enter sent on leaving overview carries the right keys and mods.
         * Keys already held before overview stay in keys_down; their release
         * will be forwarded if focus has returned by then. */
        if (key_is_modifier(code)) {
          bits_set(seat_state.swallowed_keys, code, false);
          if (!key_is_down(lws, code)) {
            bits_set(lws->keys_down, code, true);
            if (code == KEY_CAPSLOCK)
              lws->capslock = !lws->capslock;
            keyboard_update_modifiers(lws);
          }
        }
      } else {
        /* Swallowed press: not in keys_down, so enter does not advertise it
         * and its release is swallowed as well. */
        bits_set(seat_state.swallowed_keys, code, true);
      }
      /* UI consumes releases; repeats and presses are routed on press. */
      lws_overview_key(lws, code, true);
      lws_focus_refresh(lws); /* UI may have left overview (Esc/Enter) */
    } else {
      if (key_is_swallowed(lws, code))
        bits_set(seat_state.swallowed_keys, code, false);
      if (key_is_down(lws, code)) {
        bits_set(lws->keys_down, code, false);
        keyboard_update_modifiers(lws);
      }
      /* No focus while overview is shown: swallow the release. */
    }
    return;
  }

  if (!pressed) {
    if (key_is_swallowed(lws, code)) {
      bits_set(seat_state.swallowed_keys, code, false);
      /* A swallowed press never entered keys_down; drop its release. */
      if (!key_is_down(lws, code))
        return;
    }
    if (!key_is_down(lws, code))
      return;
    const uint32_t before_dep = mods_depressed(lws);
    const uint32_t before_lock = mods_locked(lws);
    bits_set(lws->keys_down, code, false);
    keyboard_update_modifiers(lws);
    keyboard_send_key(lws, code, false);
    if (before_dep != mods_depressed(lws) || before_lock != mods_locked(lws))
      keyboard_send_modifiers(lws);
    return;
  }

  if (key_is_swallowed(lws, code))
    return; /* repeat of a press the client never saw */
  if (key_is_down(lws, code)) {
    /* Auto-repeat of a key the client already has down. */
    keyboard_send_key(lws, code, true);
    return;
  }

  const uint32_t before_dep = mods_depressed(lws);
  const uint32_t before_lock = mods_locked(lws);
  bits_set(lws->keys_down, code, true);
  if (code == KEY_CAPSLOCK)
    lws->capslock = !lws->capslock;
  keyboard_update_modifiers(lws);
  keyboard_send_key(lws, code, true);
  if (before_dep != mods_depressed(lws) || before_lock != mods_locked(lws))
    keyboard_send_modifiers(lws);
}

/* ---- pointer input -------------------------------------------------------- */

static void pointer_motion_common(struct lws *lws, double dx, double dy) {
  lws_focus_refresh(lws);
  lws_data_device_pointer_motion(lws);
  if (lws_pointer_ext_locked(lws)) {
    /* Pointer lock: no absolute motion is delivered and the software cursor is
     * hidden (render.c). The raw pointer position still advances so successive
     * absolute input events (e.g. from a nested parent) produce correct
     * relative deltas, and the cursor reappears where the pointer would be. */
    lws_pointer_ext_motion(lws, dx, dy);
    lws_schedule_repaint(lws);
    return;
  }
  if (lws->overview)
    lws_overview_pointer_motion(lws, lws->pointer_x, lws->pointer_y);
  else
    pointer_send_motion(lws);
  lws_pointer_ext_motion(lws, dx, dy);
  /* The software cursor follows pointer_x/y; make sure it is redrawn. */
  lws_schedule_repaint(lws);
}

void lws_input_pointer_motion(struct lws *lws, double dx, double dy) {
  if (!lws || !seat_state.ready)
    return;
  double nx = clamp_coord(lws->pointer_x + dx, lws->output.width);
  double ny = clamp_coord(lws->pointer_y + dy, lws->output.height);
  double rdx = nx - lws->pointer_x;
  double rdy = ny - lws->pointer_y;
  lws->pointer_x = nx;
  lws->pointer_y = ny;
  lws->pointer_visible = true;
  pointer_motion_common(lws, rdx, rdy);
}

void lws_input_pointer_motion_abs(struct lws *lws, double x, double y) {
  if (!lws || !seat_state.ready)
    return;
  double nx = clamp_coord(x, lws->output.width);
  double ny = clamp_coord(y, lws->output.height);
  double rdx = nx - lws->pointer_x;
  double rdy = ny - lws->pointer_y;
  lws->pointer_x = nx;
  lws->pointer_y = ny;
  lws->pointer_visible = true;
  pointer_motion_common(lws, rdx, rdy);
}

void lws_input_pointer_button(struct lws *lws, uint32_t button, bool pressed) {
  if (!lws || !seat_state.ready)
    return;
  const bool track = button < SEAT_BITS;
  if (track)
    bits_set(seat_state.buttons_down, button, pressed);
  lws->pointer_button_down = bits_any(seat_state.buttons_down, SEAT_WORDS);
  /* Any pointer event means a mouse (or the control socket) is driving the
   * software cursor. Axis events deliberately do not do this. */
  if (pressed)
    lws->pointer_visible = true;
  /* The button may reveal the cursor or change overview selection; coalesced. */
  lws_schedule_repaint(lws);
  lws_focus_refresh(lws);
  if (lws_data_device_pointer_button(lws, button, pressed)) {
    /* The DnD grab consumed the button. Forget the press/release bookkeeping
     * so the next click after the drag is forwarded normally. */
    if (track) {
      bits_set(seat_state.buttons_client, button, false);
      bits_set(seat_state.buttons_swallow, button, false);
    }
    return;
  }

  if (lws->overview) {
    if (track) {
      if (pressed) {
        /* Press consumed by recent tasks; its release is consumed too even
         * if the press leaves overview (a click on a cell). */
        bits_set(seat_state.buttons_swallow, button, true);
        bits_set(seat_state.buttons_client, button, false);
      } else {
        bits_set(seat_state.buttons_swallow, button, false);
        bits_set(seat_state.buttons_client, button, false);
      }
    }
    lws_overview_pointer_button(lws, button, pressed);
    if (pressed)
      lws_focus_refresh(lws); /* UI may have left overview on press */
    return;
  }

  if (!pressed) {
    if (track && bits_get(seat_state.buttons_swallow, button)) {
      bits_set(seat_state.buttons_swallow, button, false);
      return;
    }
    if (track) {
      if (!bits_get(seat_state.buttons_client, button))
        return; /* release of a press that never reached a client */
      bits_set(seat_state.buttons_client, button, false);
    }
    pointer_send_button(lws, button, false);
    return;
  }

  if (track && (bits_get(seat_state.buttons_swallow, button) ||
                bits_get(seat_state.buttons_client, button)))
    return; /* duplicate/repeat of a press already handled */
  if (!lws->pointer_focus)
    return; /* no client to tell; physical state is still tracked */
  if (track)
    bits_set(seat_state.buttons_client, button, true);
  pointer_send_button(lws, button, true);
}

void lws_input_pointer_axis(struct lws *lws, double delta) {
  if (!lws || !seat_state.ready || delta == 0.0)
    return;
  lws_focus_refresh(lws);
  if (lws->overview)
    lws_overview_pointer_axis(lws, delta);
  else
    pointer_send_axis(lws, delta);
  /* Overview scrolling and any cursor/state change are repainted from here;
   * lws_schedule_repaint coalesces calls. */
  lws_schedule_repaint(lws);
}

/* ---- touch input ---------------------------------------------------------- */

void lws_input_touch_down(struct lws *lws, int32_t id, double x, double y) {
  if (!lws || !seat_state.ready)
    return;
  x = clamp_coord(x, lws->output.width);
  y = clamp_coord(y, lws->output.height);
  lws_focus_refresh(lws);
  if (lws->overview) {
    lws_overview_touch_down(lws, id, x, y);
    return;
  }
  if (touch_index(lws, id) >= 0)
    return; /* duplicate down for an active point */
  struct wl_resource *target = focus_surface(lws);
  if (!target)
    return;
  if (lws->touch_count >= SEAT_TOUCHES)
    return;
  if (lws->touch_focus != target) {
    if (lws->touch_count > 0)
      touch_cancel(lws);
    lws->touch_focus = target;
  }
  touch_add(lws, id);
  struct wl_client *client = wl_resource_get_client(target);
  const uint32_t serial = next_serial(lws);
  const uint32_t time = input_time();
  const wl_fixed_t fx = wl_fixed_from_double(x);
  const wl_fixed_t fy = wl_fixed_from_double(y);
  struct wl_resource *t;
  wl_resource_for_each(t, &lws->touch_resources) {
    if (wl_resource_get_client(t) != client)
      continue;
    wl_touch_send_down(t, serial, time, target, id, fx, fy);
  }
  touch_send_frame_client(lws, client);
}

void lws_input_touch_motion(struct lws *lws, int32_t id, double x, double y) {
  if (!lws || !seat_state.ready)
    return;
  x = clamp_coord(x, lws->output.width);
  y = clamp_coord(y, lws->output.height);
  lws_focus_refresh(lws);
  if (lws->overview) {
    lws_overview_touch_motion(lws, id, x, y);
    return;
  }
  if (touch_index(lws, id) < 0)
    return;
  struct wl_resource *target = lws->touch_focus;
  if (!target)
    return;
  struct wl_client *client = wl_resource_get_client(target);
  const uint32_t time = input_time();
  const wl_fixed_t fx = wl_fixed_from_double(x);
  const wl_fixed_t fy = wl_fixed_from_double(y);
  struct wl_resource *t;
  wl_resource_for_each(t, &lws->touch_resources) {
    if (wl_resource_get_client(t) != client)
      continue;
    wl_touch_send_motion(t, time, id, fx, fy);
  }
  touch_send_frame_client(lws, client);
}

void lws_input_touch_up(struct lws *lws, int32_t id) {
  if (!lws || !seat_state.ready)
    return;
  lws_focus_refresh(lws);
  if (lws->overview) {
    lws_overview_touch_up(lws, id);
    lws_focus_refresh(lws); /* a tap may have left overview */
    return;
  }
  if (touch_index(lws, id) < 0)
    return;
  struct wl_resource *target = lws->touch_focus;
  if (!target) {
    touch_remove(lws, id);
    return;
  }
  struct wl_client *client = wl_resource_get_client(target);
  const uint32_t serial = next_serial(lws);
  const uint32_t time = input_time();
  struct wl_resource *t;
  wl_resource_for_each(t, &lws->touch_resources) {
    if (wl_resource_get_client(t) != client)
      continue;
    wl_touch_send_up(t, serial, time, id);
  }
  touch_send_frame_client(lws, client);
  touch_remove(lws, id);
  if (lws->touch_count <= 0)
    lws->touch_focus = NULL;
}

/* ---- wl_seat / wl_pointer / wl_keyboard / wl_touch resources -------------- */

static void pointer_set_cursor(struct wl_client *client,
                               struct wl_resource *resource, uint32_t serial,
                               struct wl_resource *surface, int32_t hotspot_x,
                               int32_t hotspot_y) {
  /* Lws draws its own software arrow after the first pointer event; client
   * cursor surfaces are not rendered. Ignore the request completely. */
  (void)client;
  (void)resource;
  (void)serial;
  (void)surface;
  (void)hotspot_x;
  (void)hotspot_y;
}

static void pointer_release(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void pointer_gone(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release,
};

static void get_pointer(struct wl_client *client, struct wl_resource *seat,
                        uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(seat);
  if (!lws)
    return;
  struct wl_resource *p = wl_resource_create(
      client, &wl_pointer_interface, wl_resource_get_version(seat), id);
  if (!p) {
    wl_resource_post_no_memory(seat);
    return;
  }
  wl_resource_set_implementation(p, &pointer_impl, lws, pointer_gone);
  wl_list_insert(&lws->pointer_resources, wl_resource_get_link(p));
  /* A pointer bound while its client already has a visible pointer focus must
   * be brought up to date immediately. */
  if (lws->pointer_visible && lws->pointer_focus &&
      wl_resource_get_client(lws->pointer_focus) == client)
    pointer_send_enter_one(lws, p, lws->pointer_focus);
}

static void keyboard_release(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void keyboard_gone(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

static const struct wl_keyboard_interface keyboard_impl = {
    .release = keyboard_release,
};

static void get_keyboard(struct wl_client *client, struct wl_resource *seat,
                         uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(seat);
  if (!lws)
    return;
  struct wl_resource *k = wl_resource_create(
      client, &wl_keyboard_interface, wl_resource_get_version(seat), id);
  if (!k) {
    wl_resource_post_no_memory(seat);
    return;
  }
  int fd = seat_state.keymap_fd;
  bool own_fd = false;
  if (fd < 0) {
    /* Fallback for kernels that cannot seal a shared memfd: one unsealed memfd
     * per keyboard resource. */
    fd = keymap_file(false);
    own_fd = true;
  }
  if (fd < 0) {
    lws_log(lws, "seat: cannot create keymap memfd");
    wl_resource_destroy(k);
    wl_resource_post_no_memory(seat);
    return;
  }
  wl_resource_set_implementation(k, &keyboard_impl, lws, keyboard_gone);
  wl_list_insert(&lws->keyboard_resources, wl_resource_get_link(k));
  /* keymap and repeat_info are sent even while unfocused. */
  wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                          (uint32_t)keymap_size());
  if (own_fd)
    close(fd);
  if (wl_resource_get_version(k) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
    wl_keyboard_send_repeat_info(k, 25, 500);
  if (lws->keyboard_focus &&
      wl_resource_get_client(lws->keyboard_focus) == client)
    keyboard_send_enter_one(lws, k, lws->keyboard_focus);
}

static void touch_release(struct wl_client *client,
                          struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void touch_gone(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

static const struct wl_touch_interface touch_impl = {
    .release = touch_release,
};

static void get_touch(struct wl_client *client, struct wl_resource *seat,
                      uint32_t id) {
  struct lws *lws = wl_resource_get_user_data(seat);
  if (!lws)
    return;
  struct wl_resource *t = wl_resource_create(
      client, &wl_touch_interface, wl_resource_get_version(seat), id);
  if (!t) {
    wl_resource_post_no_memory(seat);
    return;
  }
  wl_resource_set_implementation(t, &touch_impl, lws, touch_gone);
  wl_list_insert(&lws->touch_resources, wl_resource_get_link(t));
}

static void seat_release(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = get_pointer,
    .get_keyboard = get_keyboard,
    .get_touch = get_touch,
    .release = seat_release,
};

static void seat_bind(struct wl_client *client, void *data, uint32_t version,
                      uint32_t id) {
  struct lws *lws = data;
  struct wl_resource *seat =
      wl_resource_create(client, &wl_seat_interface, (int)version, id);
  if (!seat) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(seat, &seat_impl, lws, NULL);
  /* The protocol says name comes first, then capabilities. */
  if (version >= WL_SEAT_NAME_SINCE_VERSION)
    wl_seat_send_name(seat, "seat0");
  wl_seat_send_capabilities(seat, WL_SEAT_CAPABILITY_POINTER |
                                      WL_SEAT_CAPABILITY_KEYBOARD |
                                      WL_SEAT_CAPABILITY_TOUCH);
}

/* ---- init / teardown ------------------------------------------------------ */

void lws_seat_init(struct lws *lws) {
  if (!lws)
    return;
  if (seat_state.keymap_fd >= 0)
    close(seat_state.keymap_fd);
  memset(&seat_state, 0, sizeof(seat_state));
  seat_state.keymap_fd = -1;

  memset(lws->keys_down, 0, sizeof(lws->keys_down));
  memset(lws->touch_ids, 0, sizeof(lws->touch_ids));
  lws->ctrl_down = lws->shift_down = lws->alt_down = lws->super_down = false;
  lws->capslock = false;
  lws->keyboard_focus = NULL;
  lws->pointer_focus = NULL;
  lws->touch_focus = NULL;
  lws->touch_count = 0;
  lws->pointer_button_down = false;
  lws->pointer_visible = false;
  if (lws->output.width > 0)
    lws->pointer_x = lws->output.width / 2.0;
  if (lws->output.height > 0)
    lws->pointer_y = lws->output.height / 2.0;

  /* One sealed memfd shared by every keyboard resource. */
  seat_state.keymap_fd = keymap_file(true);
  if (seat_state.keymap_fd < 0)
    lws_log(lws, "seat: no sealed keymap fd; using per-client keymaps");

  seat_state.ready = true;
  lws->wl_seat = wl_global_create(lws->display, &wl_seat_interface, 5, lws,
                                  seat_bind);
  if (!lws->wl_seat)
    lws_log(lws, "seat: failed to create wl_seat global");
}

void lws_seat_destroy(struct lws *lws) {
  if (!lws)
    return;
  /* Never touch the resource lists here: libwayland destroys the resources
   * afterwards and their destroy callbacks unlink themselves. Focus pointers
   * are only cleared so no late path can send to a dying resource. */
  seat_state.ready = false;
  if (seat_state.keymap_fd >= 0) {
    close(seat_state.keymap_fd);
    seat_state.keymap_fd = -1;
  }
  memset(&seat_state, 0, sizeof(seat_state));
  seat_state.keymap_fd = -1;
  seat_state.ready = false;

  lws->keyboard_focus = NULL;
  lws->pointer_focus = NULL;
  lws->touch_focus = NULL;
  lws->touch_count = 0;
  memset(lws->touch_ids, 0, sizeof(lws->touch_ids));
  memset(lws->keys_down, 0, sizeof(lws->keys_down));
  lws->ctrl_down = lws->shift_down = lws->alt_down = lws->super_down = false;
  lws->capslock = false;
  lws->pointer_button_down = false;
}
