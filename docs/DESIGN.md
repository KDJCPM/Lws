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
    Lws exposes `zwp_linux_dmabuf_v1` v4 + `zwp_linux_dmabuf_feedback_v1` to
    its clients and forwards top-level/subsurface dmabufs to parent GPU
    subsurfaces (zero-copy); parent feedback/tranches are forwarded or compiled
    with valid explicit modifiers. Without such a parent (DRM/headless too),
    Lws exposes linear-RGB v4 feedback and software-imports dmabufs into the
    CPU canvas, so it can still act as the parent container for a nested
    compositor. UI/overview remain CPU-composited.
    For a single fullscreen top-level LINEAR dmabuf the DRM backend also tries
    KMS direct scanout (with automatic CPU software-import fallback).
      Software dmabuf import covers linear RGB and linear YUV (packed YUYV/UYVY,
    NV12/NV21, planar YUV420/YVU420/YUV422/YVU422 in BT.601 limited range);
    tiled/compressed/4:4:4 buffers are rejected with a rate-limited log.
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
| Nested Wayland output + input forwarding + parent v4 feedback + multi-surface GPU dmabuf pass-through | `src/wayland_backend.c` |
| `zwp_linux_dmabuf_v1` v4 + `zwp_linux_dmabuf_feedback_v1` server, valid-modifier snapshots, multi-plane ownership, software RGB import | `src/dmabuf.c`, `src/dmabuf.h`, `src/surface.c` |
| `wp_linux_drm_syncobj_v1` explicit sync server, timeline wait/signal, parent forwarding bridge | `src/syncobj.c`, `src/syncobj.h`, `src/wayland_backend.c` |
| Software dmabuf import: 32-bit RGB, packed YUYV/UYVY, NV12/NV21, planar YUV420/422 (BT.601), rejection logging | `src/surface.c`, `src/dmabuf.c` |
| `wl_subcompositor` and subsurface tree | `src/subcompositor.c` |
| `wp_viewporter` crop/scale | `src/viewporter.c` |
| presentation, fractional-scale, cursor-shape, single-pixel, content-type, tearing-control, xdg-output, xdg-activation | `src/extra_protocols.c`, `src/extra_protocols.h` |
| `wl_data_device_manager` clipboard/DnD + primary selection | `src/data_device.c` |
| pointer constraints, relative pointer, shortcuts/idle inhibit | `src/pointer_ext.c` |
| `wlr-screencopy` | `src/screencopy.c` |
| Seat, keyboard/pointer/touch, keymap, focus | `src/seat.c` |
| Recent-tasks UI, renderer, fonts, cursor | `src/overview.c`, `src/render.c`, `src/text.c` |
| Wayland test clients, protocol/compat/dmabuf smoke, GPU/chain smoke and integration tests | `tests/test_window.c`, `tests/test_protocols.c`, `tests/test_dmabuf_feedback.c`, `tests/test_dmabuf_sw.c`, `tests/test_drm_syncobj.c`, `tests/drm-syncobj-smoke.sh`, `tests/protocol-smoke.sh`, `tests/compat-smoke.sh`, `tests/dmabuf-feedback-smoke.sh`, `tests/suite.py`, `tests/run-tests.sh`, `scripts/gpu-nested-test.sh`, `scripts/gpu-vkmark-test.sh`, `scripts/gpu-chain-test.sh` |

## Backends and lifecycle

`struct lws_backend` (`src/backend.h`) is opened by `main.c` before
`lws_create()`: `open()` fills `width/height`, `fd`, and callbacks
`attach/detach/present/destroy`, plus optional dmabuf fields
`dmabuf_supported/dmabuf_formats/dmabuf_format_count/dmabuf_feedback`,
`sync_dmabufs(views,count)` (reconcile all visible dmabuf surfaces as parent GPU
subsurfaces), `scanout_dmabufs(views,count)` (DRM direct KMS scanout attempt),
`dmabuf_surface_gone(surface)`, `capture_prepare()` (materialize DRM direct
scanout for capture) and `syncobj_parent_supported` (parent exposes
`wp_linux_drm_syncobj_v1`).
`compositor.c` stores it, calls `attach(backend, lws)` after the
seat/input/listen sockets exist and before the first frame, and calls `detach()`
in `lws_destroy_common()` before destroying the event loop. `main.c` calls
`destroy()` after `lws_destroy()`.

- DRM: `fd` is the card node; `attach` adds it to the compositor's
  `wl_event_loop`, the callback runs `drmHandleEvent` and queued flips;
  `present` copies canvas → dumb buffer, submits a page flip, coalesces while
  busy. `scanout_dmabufs` is offered an eligible fullscreen top-level dmabuf:
  it imports the fd with `drmPrimeFDToHandle` + `drmModeAddFB2` and page-flips
  the KMS FB directly; flip completion releases/signals the previous buffer and
  calls `lws_gpu_frame_done`. On any failure it returns false and the
  compositor runs `lws_surface_fallback_software()` + CPU present (a CPU flip
  retires the direct buffer). The direct scanout hook is only used when a
  single top-level dmabuf covers the output with no CPU content. During direct
  scanout the DRM backend drives the hardware cursor plane with a 64x64 ARGB
  arrow bitmap (`drmModeSetCursor2`/`drmModeMoveCursor`); the same plane is used
  in CPU composition. `lws->hw_cursor` suppresses the canvas software cursor
  while the plane is active; `--no-cursor`, pointer lock, plane-unavailable and
  teardown fall back to the software cursor. Capture temporarily clears
  `hw_cursor` so the captured frame overlays the software cursor at the same
  hotspot (the KMS cursor plane is not part of screencopy).
- Nested: `fd` is the parent Wayland connection; the callback dispatches parent
  events in the same `wl_event_loop`; `present` commits a free shm buffer or
  stages the frame until `wl_buffer.release`; input listeners call
  `lws_input_*()`. The backend binds the parent's dmabuf up to v4, requests
  default/surface feedback, and keeps a `dmabuf_feedback` snapshot. On each
  repaint, `lws_repaint_now()` collects every visible dmabuf surface (top-level
  and subsurface tree) into `lws_dmabuf_view`s and calls `sync_dmabufs()`, which
  creates/imports/positions parent GPU subsurfaces and forwards frame callbacks;
  parent release goes through `lws_dmabuf_parent_released()`. A full-output GPU
  view hides the CPU canvas, so the CPU render/present is skipped for that frame
  (but non-dmabuf underlay callbacks are still paced from parent frames); when
  the overview is open or the window is hidden, `sync_dmabufs(NULL,0)` detaches
  everything and the CPU canvas is shown. `dmabuf_surface_gone()` drops views
  before a surface is freed. If the parent exposes
  `wp_linux_drm_syncobj_v1`, the backend forwards explicit-sync points on the
  parent GPU surface; otherwise it waits the acquire point before import and
  signals release when the parent releases the buffer.
- Headless/DRM/software: no `sync_dmabufs`; dmabuf surfaces are imported into
  `surface->image` by `surface_import_dmabuf_software()` (linear RGB only) and
  released immediately; v4 feedback advertises the matching LINEAR pairs.
- Headless: `backend == NULL`; `output.c` treats the canvas as the output.

Details and ABI/format notes are in [`BACKENDS.md`](BACKENDS.md).

## Wayland globals

- `wl_compositor` v4: surfaces, regions (no-op), frame callbacks, shm +
  (nested GPU) dmabuf, plus `wl_subcompositor` trees.
- `wl_subcompositor` v1: subsurface tree (position, place above/below,
  sync/desync, destroy); shm children are composited recursively by the CPU
  renderer; dmabuf children are not passed through.
- `zwp_linux_dmabuf_v1` v4 + `zwp_linux_dmabuf_feedback_v1`: advertised on every
  backend. Feedback objects send main_device, format_table, tranche target/flags/
  formats/done and done; only valid explicit modifiers are advertised. Nested
  hardware forwards/compiles parent feedback and passes top-level + subsurface
  dmabufs through zero-copy (multi-plane/multi-fd); DRM/headless use a
  linear-RGB software import. `DRM_FORMAT_MOD_INVALID` is accepted from legacy
  clients for compatibility but never advertised.
- `wp_linux_drm_syncobj_v1` v1: explicit sync for linux-dmabuf buffers. The
  global is advertised when a local DRM device passes the syncobj timeline
  probe or the nested parent exposes the protocol. `src/syncobj.c` owns manager/
  timeline/surface objects and validates pending points at commit; committed
  points ride on `lws_surface.sync_commit`. Software import waits acquire and
  signals release; nested pass-through forwards to a capable parent or bridges
  on parent buffer release. Bounded waits avoid fence deadlocks.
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
`wp_viewporter` crop/scale per surface; software-imported dmabufs become normal
`surface->image` entries. Frame callbacks and `wp_presentation` feedback for
non-dmabuf visible tree surfaces are delivered on CPU presentation; dmabuf
surfaces are paced by the parent GPU frame callback
(`lws_gpu_frame_done()`), which also paces non-dmabuf underlay callbacks when a
full-output GPU view hides the CPU canvas. `--screenshot` captures the CPU
canvas on exit/SIGUSR1 (software-imported dmabuf included; parent-displayed GPU
content excluded); `--record` writes CPU frames at `--record-fps`.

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
asserting the Lws log has no client protocol errors. `tests/dmabuf-feedback-smoke.sh`
validates v4 default/surface feedback events and valid modifiers on headless
software dmabuf, exercises software dmabuf import + release with a screenshot,
runs a nested Lws B as a parent chain (A headless → B) and, when weston GL
provides dmabuf, repeats the feedback test on the hardware path.
`tests/drm-syncobj-smoke.sh` runs inside the QEMU virtio-gpu DRM VM (the host
Adreno/msm render node lacks timeline syncobj and SKIPs): basic acquire wait +
release, repeat import, timeline destruction, 8 protocol-error cases and a
headless Lws A → nested Lws B parent-forwarding chain.
`tests/drm-scanout-smoke.sh` also runs in that VM: a fullscreen virtio-gpu
XRGB8888 dmabuf must trigger `direct scanout:` and page-flip release; control
`move` injections must make Lws show the hardware cursor plane in direct mode
(`hardware cursor shown at 255,191`) and in CPU-fallback mode
(`767,575`); a memfd
dmabuf must log `direct scanout unavailable` and fall back to software import,
release the client buffer, and keep the DRM output working. Both clients also
request `wlr-screencopy` and assert the BT.601-style red/green/blue/white
quadrants (`SCREENCOPY OK`), covering the direct-scanout capture merge and the
CPU-fallback capture path.
Capture of DRM direct scanout: `lws_capture_screenshot()` and
`wlr-screencopy`'s `copy_frame()` call `backend->capture_prepare()` before
composing; the DRM backend re-imports the active direct LINEAR dmabuf into its
surface image without releasing it, so the captured pixels match the visible
output. `--record` uses `lws_capture_screenshot()` and therefore merges direct
LINEAR content too; parent-displayed nested GPU content is still excluded.
`tests/zorder-smoke.sh` runs in the host test job: headless A → nested B → a
client with a red shm top-level, a green dmabuf subsurface and a blue shm
subsurface above it. B must log the z-order fallback, remove its parent GPU
subsurfaces and software-compose the tree; A's screenshot must show blue over
green at the overlap. Tiled/compressed dmabufs cannot take this fallback.
`tests/dmabuf-yuv-smoke.sh` runs in the host test job: headless Lws advertises 12
LINEAR software formats; every advertised format must be accepted with the right
plane count (NV12/NV21 2 planes, YUV420/422 3 planes, packed 1 plane); NV12 and
YUYV fullscreen BT.601 quadrants are screenshot-asserted; an unadvertised tiled
modifier must raise a protocol error without killing Lws.
`scripts/gpu-nested-test.sh` reproduces GPU
dmabuf pass-through using a parent weston GL renderer and
`weston-simple-dmabuf-egl` (legacy dmabuf `create` path); it needs a DRM
render node and is run locally on GPU-capable hosts (CI has no GPU).
`scripts/gpu-vkmark-test.sh` runs real `vkmark` through a supplied Wayland/GPU
launcher (`LWS_WAYLAND_WRAPPER`) and asserts a hardware device (e.g. Adreno),
no WSI/protocol errors and GPU content in the parent screenshot; this covers
Mesa's `create_immed` path. `scripts/gpu-chain-test.sh` runs
`weston → Lws A → Lws B → vkmark`, checks B receives A's v4 feedback, captures
the parent's visible/overview/restored frames and asserts the GPU client stays
alive across A's overview. CI runs the 569-check suite four ways:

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
compositor); hardware dmabuf pass-through requires the nested backend and a
parent with dmabuf v3/v4 + subcompositor (top-level and subsurface, multi-plane;
DRM/headless software-import linear RGB; DRM direct-scans only a single
fullscreen top-level LINEAR dmabuf; no tiled/compressed/YUV software import);
GPU subsurfaces always sit above the Lws CPU canvas; CPU screenshots/recording
exclude parent-displayed and direct-scanned GPU content;
single output/window; no rotation, window move/resize; `xdg_popup` stub;
fixed-size nested window; built-in US keymap and evdev input (no libinput); DRM
support depends on the kernel/KMS driver (msm dumb/atomic/pageflip is not tested
on physical Android hardware); no state restoration of another compositor's
CRTC. Explicit sync (`wp_linux_drm_syncobj_v1`) is advertised only when the
DRM device supports timeline syncobj (or a parent exposes it) and supports
linux-dmabuf only. DRM direct scanout covers only a single fullscreen top-level
LINEAR dmabuf; libinput/libseat, multi-output, hotplug, VT switch, hardware
and per-output transform are not implemented (P0-2 gaps). The hardware cursor
plane covers CPU and direct scanout (software fallback). P1-1 software
import covers linear RGB + linear YUV (packed/semi-planar/planar 4:2:0/4:2:2);
tiled/compressed/4:4:4 formats are rejected with a log, not imported or
zero-copy composited. P1-2 arbitrary GPU/CPU z-order and P2-1 GPU capture are
not implemented. Protocols not implemented: IME/text-input,
layer-shell, Xwayland, foreign-toplevel, data-control, idle-notify,
output-management, gamma, session-lock, export-dmabuf, tablet-v2, virtual
keyboard/pointer.
