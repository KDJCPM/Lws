# Lws design and module contracts

Lws is a pure-C, standard Wayland compositor delivered as two dynamic-chain
packages:

- **Linux ARM64** (`bin/lws` + `lib/`): glibc 2.36+; runs on Linux and in Linux
  containers/chroots on Android like labwc/KWin;
- **Android 10 ARM64** (`bin/lws` + `lib/`): bionic dynamic package; a normal
  Wayland compositor, **not** an Android app and **not** a SurfaceFlinger/Layer
  client.

Both use RUNPATH `$ORIGIN/../lib`; every non-platform-C-runtime dependency
(`liblws`, `libdrm`, `libwayland-server`, `libwayland-client`, `libffi`) is
bundled. There is no Java/dex/JNI/`app_process`, no `libgui`/`libandroid`, no
root check, and no stopping of SurfaceFlinger or Android services.

## Behaviour contract

- One output, one active window. Every mapped `xdg_toplevel` is fullscreen,
  undecorated and covers the output; clients are configured with the output
  size and `xdg_toplevel` states `activated | fullscreen`.
- Opening a new window minimizes the previous one. Only the active window is
  visible; other mapped windows are minimized.
- `Ctrl+End` enters recent tasks immediately, no animation; `Esc` leaves
  without switching; `Enter`/`Ctrl+End` activates the selection.
- Recent tasks: dark background, `strftime` clock/date, 4-column grid, rules
  and border, circular icon + title + top-right close `×`; scaling follows
  width (1080x570 reference layout).
- Icons: `xdg_toplevel_icon_v1` shm buffers (nearest target size), else initial
  letter on an A–Z colour circle; Han titles use pinyin initials from
  `src/cjk_initial.h`.
- Input: `Ctrl+End`, arrows, Enter, Esc; mouse click/tap cell or `×`; wheel /
  touch-drag scroll; 500 ms fallback remove on close; evdev for DRM, parent
  Wayland seat for nested, control socket for automation.
- Output backends:
  - **DRM/KMS** (default): standard libdrm KMS output; atomic modeset with
    legacy fallback; two dumb buffers (XRGB8888) + page flips with staging
    coalescing; no root check; never stops another display stack.
  - **Nested Wayland**: `xdg_toplevel` inside a parent compositor (labwc/KWin/
    weston), `wl_shm` ARGB8888 double buffering, parent input forwarded into
    the seat; fixed `--size` min/max. Equivalent of `WLR_BACKENDS=wayland`.
    When the parent exposes `zwp_linux_dmabuf_v1` v3+ and `wl_subcompositor`,
    Lws also exposes `zwp_linux_dmabuf_v1` to its clients and forwards their
    dmabufs to a parent GPU subsurface (zero-copy hardware rendering); the
    parent frame callback paces client frame callbacks and parent buffer
    release is forwarded to the client. UI/overview remain CPU-composited.
  - **Headless**: `--no-output`, CPU canvas only.
- `--no-output` / nested never require root, DRM, or `/dev/input` (unless
  `--evdev`); DRM uses only the permissions of the opened card/input nodes.
- Standard Wayland keyboard semantics: `wl_keyboard.key` carries the Linux
  evdev scancode (same as weston/wlroots/labwc; clients add XKB +8). Lws's own
  `wl_keyboard` output and nested input conversion follow that.

## Module ownership

| Area | Files |
|---|---|
| CLI, backend selection, sockets, evdev/control, docs, build/CI | `src/lws.h`, `src/backend.h`, `src/main.c`, `src/util.c`, `src/input.c`, `src/probe.c`, `Makefile`, `.github/`, `scripts/`, `README.md`, `docs/` |
| Wayland core, surfaces, MRU windows, xdg-shell, icon, decoration | `src/compositor.c`, `src/surface.c`, `src/xdg.c`, `src/output.c` |
| DRM/KMS output + page flip | `src/drm.c` |
| Nested Wayland output + input forwarding + GPU dmabuf pass-through | `src/wayland_backend.c` |
| `zwp_linux_dmabuf_v1` server objects + dmabuf ownership/release | `src/dmabuf.c`, `src/dmabuf.h` |
| `wl_subcompositor` and subsurface tree | `src/subcompositor.c` |
| `wp_viewporter` crop/scale | `src/viewporter.c` |
| presentation, fractional-scale, cursor-shape, single-pixel, content-type, tearing-control, xdg-output, xdg-activation | `src/extra_protocols.c`, `src/extra_protocols.h` |
| `wl_data_device_manager` clipboard/DnD + primary selection | `src/data_device.c` |
| pointer constraints, relative pointer, shortcuts/idle inhibit | `src/pointer_ext.c` |
| `wlr-screencopy` | `src/screencopy.c` |
| Seat, keyboard/pointer/touch, keymap, focus | `src/seat.c` |
| Recent-tasks UI, renderer, fonts, cursor | `src/overview.c`, `src/render.c`, `src/text.c` |
| Wayland test clients, protocol/compat smoke, GPU smoke and integration tests | `tests/test_window.c`, `tests/test_protocols.c`, `tests/protocol-smoke.sh`, `tests/compat-smoke.sh`, `tests/suite.py`, `tests/run-tests.sh`, `scripts/gpu-nested-test.sh`, `scripts/gpu-vkmark-test.sh` |

## Backends and lifecycle

`struct lws_backend` (`src/backend.h`) is opened by `main.c` before
`lws_create()`: `open()` fills `width/height`, `fd`, and callbacks
`attach/detach/present/destroy`, plus optional GPU fields
`dmabuf_supported/dmabuf_formats/dmabuf_format_count/show_dmabuf/hide_dmabuf`.
`compositor.c` stores it, calls `attach(backend, lws)` after the
seat/input/listen sockets exist and before the first frame, and calls `detach()`
in `lws_destroy_common()` before destroying the event loop. `main.c` calls
`destroy()` after `lws_destroy()`.

- DRM: `fd` is the card node; `attach` adds it to the compositor's
  `wl_event_loop`, the callback runs `drmHandleEvent` and queued flips;
  `present` copies canvas → dumb buffer, submits a page flip, coalesces while
  busy.
- Nested: `fd` is the parent Wayland connection; the callback dispatches parent
  events in the same `wl_event_loop`; `present` commits a free shm buffer or
  stages the frame until `wl_buffer.release`; input listeners call
  `lws_input_*()`. When a visible toplevel has a dmabuf, `lws_repaint_now()`
  calls `show_dmabuf()` instead of `present()`; `hide_dmabuf()` restores the CPU
  canvas for overview/shm windows. Parent release callbacks go through
  `lws_dmabuf_parent_released()`; parent frame callbacks call
  `lws_gpu_frame_done()` to release client frame callbacks and presentation
  feedback.
- Headless: `backend == NULL`; `output.c` treats the canvas as the output.

Details and ABI/format notes are in [`BACKENDS.md`](BACKENDS.md).

## Wayland globals

- `wl_compositor` v4: surfaces, regions (no-op), frame callbacks, shm +
  (nested GPU) dmabuf, plus `wl_subcompositor` trees.
- `wl_subcompositor` v1: subsurface tree (position, place above/below,
  sync/desync, destroy); shm children are composited recursively by the CPU
  renderer; dmabuf children are not passed through.
- `zwp_linux_dmabuf_v1` v3: only when the nested parent supports dmabuf v3+ and
  subcompositor; format/modifier list is proxied from the parent; top-level
  dmabufs are passed through zero-copy.
- `wp_viewporter` v1: source crop + destination scale, applied by the CPU tree
  renderer; parent viewporter scales dmabuf top-levels to the output.
- `wl_output` v4: geometry, mode (output size), scale 1, done, name/description.
- `wl_seat` v7: keyboard (XKB keymap `us.xkb`), pointer, touch; modifiers and
  enter state.
- `xdg_wm_base` v2/3: xdg_surface/xdg_toplevel, configure/close; minimal
  xdg_popup (immediate done, no rendering).
- `zxdg_decoration_manager_v1`: server-side decorations (clients should not
  draw CSD).
- `xdg_toplevel_icon_v1`: shm icon buffers, manager v1.
- `wp_presentation` v1, `wp_fractional_scale_manager_v1` v1,
  `wp_cursor_shape_manager_v1` v1, `wp_single_pixel_buffer_manager_v1` v1,
  `wp_content_type_manager_v1` v1, `wp_tearing_control_manager_v1` v1,
  `zxdg_output_manager_v1` v3, `xdg_activation_v1` v1.
- `wl_data_device_manager` v3: clipboard + basic DnD (copy/move/ask, no icon,
  internal surfaces); `zwp_primary_selection_device_manager_v1` v1. Selection
  offers follow keyboard focus; sources/offers/selection are refcounted so
  client destruction cannot leave dangling pointers or unbounded leaks.
- `zwp_pointer_constraints_v1` (lock/confine, focus-driven active events,
  oneshot defunct), `zwp_relative_pointer_manager_v1` (delta events),
  `zwp_keyboard_shortcuts_inhibit_manager_v1` (Ctrl+End forwarding while
  focused inhibitor active), `zwp_idle_inhibit_manager_v1` (accepted).
- `zwlr_screencopy_manager_v1` v3 (CPU canvas, region, copy_with_damage,
  XRGB8888 wl_shm only).
- `wl_data_device_manager`/input/screencopy state is destroyed after clients
  are gone and before the display/output teardown (`lws_destroy_common`).

Window states and focus follow the behaviour contract; a window that ignores
`xdg_toplevel.close` is removed from the task list after 500 ms.

## Rendering

`src/render.c` paints a CPU RGBA canvas (`0xAABBGGRR` memory order,
premultiplied) with stb_truetype (Noto Sans SC + DejaVu embedded) and
RoundRect geometry; `render.c` also writes PNG via stb_image_write. The backend
converts to its native format (XRGB8888 for DRM; ARGB8888 for wl_shm). The
desktop renderer walks the active surface's `wl_subcompositor` tree and applies
`wp_viewporter` crop/scale per surface. Frame callbacks for the visible toplevel
are delivered when a CPU frame is rendered, or when the parent presents a GPU
dmabuf frame (`lws_gpu_frame_done()`). `--screenshot` captures the CPU canvas on
exit/SIGUSR1 (not parent-displayed dmabuf content); `--record` writes CPU frames
at `--record-fps`.

## Control socket

`--control PATH` binds AF_UNIX stream (0600); commands: `status`, `list`,
`key`, `click`, `move`, `pointerdown`, `pointerup`, `scroll`, `touch
down/move/up`, `swipe`, `screenshot`, `exit`, `ping`. `pointerdown`/`pointerup`
hold/release BTN_LEFT for deterministic DnD tests. `status` indexes the MRU task
list (`-1` when none).

## Testing

`tests/run-tests.sh` runs `tests/suite.py` in `host` or `qemu` mode; the suite
starts Lws, drives the control socket, runs `test-window` clients, and asserts
status and screenshots. `tests/protocol-smoke.sh` checks the advertised globals
with `wayland-info`, runs `test-protocols` (single-pixel, content-type, tearing,
fractional-scale, cursor-shape, xdg-activation, presentation, subcompositor +
viewporter on shm, keyboard-shortcuts/idle inhibit end to end) and stock weston
clients (subsurfaces, scaler, presentation, simple-shm) with pixel assertions.
`tests/compat-smoke.sh` uses real desktop tools: wl-clipboard clipboard/primary
round trips, foot, grim/wlr-screencopy, weston-constraints (lock/confine +
relative motion) and weston-dnd (MOVE, data transfer + drop-area pixels), while
asserting the Lws log has no client protocol errors. `scripts/gpu-nested-test.sh` reproduces GPU
dmabuf pass-through using a parent weston GL renderer and
`weston-simple-dmabuf-egl` (legacy dmabuf `create` path); it needs a DRM
render node and is run locally on GPU-capable hosts (CI has no GPU).
`scripts/gpu-vkmark-test.sh` runs real `vkmark` through a supplied Wayland/GPU
launcher (`LWS_WAYLAND_WRAPPER`) and asserts a hardware device (e.g. Adreno),
no WSI/protocol errors and GPU content in the parent screenshot; this covers
Mesa's `create_immed` path. CI runs the 569-check suite four ways:

1. host, headless;
2. host, nested (`LWS_TEST_BACKEND=nested`) inside `weston --backend=headless`;
3. Android 10 ARM64 package under `qemu-aarch64-static` + bionic sysroot;
4. Linux ARM64 package under `qemu-aarch64-static` + cross glibc sysroot.

The CI `drm-smoke` job boots a small Linux VM with QEMU `virtio-gpu-pci` and
runs the host build against `/dev/dri/card0` to exercise real KMS atomic
modeset + page flip. Release packages are built by CI; the host build can be
compiled locally for development and tests (`make host`).

## Packaging

- Android: `output/android10-arm64` → `dist/lws-v<version>-android10-arm64.tar.gz`;
- Linux: `output/linux-arm64` → `dist/lws-v<version>-linux-arm64.tar.gz`;
- Tar root is `lws/{bin,lib}`; `scripts/verify-package.sh` checks ELF, RUNPATH,
  bundled dependencies and absence of Android display libraries/Java files.

## Limitations

CPU composition for DRM/headless and for all shm/UI content (no EGL/GBM
compositor); nested dmabuf pass-through only (top-level only, parent must
provide dmabuf v3+ and subcompositor; no direct scanout on DRM, explicit sync,
dmabuf feedback or dmabuf subsurfaces); CPU screenshots/recording exclude
parent-displayed GPU content; single output/window; no rotation, window
move/resize; `xdg_popup` stub; fixed-size nested window; built-in US keymap and
evdev input (no libinput); DRM support depends on the kernel/KMS driver (msm
dumb/atomic/pageflip is not tested on physical Android hardware); no state
restoration of another compositor's CRTC. Protocols not implemented: clipboard/
DnD, IME/text-input, layer-shell, Xwayland, pointer constraints/relative
pointer, tablet-v2, output-management, screencopy, idle-inhibit, gamma,
foreign-toplevel.
MD
