# Standard display backends

Lws v0.5.0 is a standard Wayland compositor. It has no SurfaceFlinger/libgui
code, does not require root, and never stops Android services. Display output
comes from one of three backends selected with `--backend` (or `LWS_BACKEND`).
On top of the backends Lws exposes a set of standard protocols; in nested mode
with a capable parent it also passes GPU clients' dmabufs through to the parent
compositor (see [GPU/dmabuf pass-through](#gpudmabuf-pass-through-nested-only)).

| Backend | Env / flag | Needs | Use case |
|---|---|---|---|
| DRM/KMS | default; `--backend=drm` | `/dev/dri/card*` read/write, free DRM master, a mode | Linux desktop, VM, Linux container/chroot on Android after the display is handed over externally |
| Nested Wayland | `--backend=wayland`, `--nested`, `LWS_BACKEND=wayland` | parent Wayland display (`WAYLAND_DISPLAY` / `--parent-display`) | unprivileged embedding in labwc/KWin/weston; `WLR_BACKENDS=wayland` equivalent |
| Headless | `--no-output`, `--backend=headless` | nothing | offscreen composition, screenshots, recording, CI |

Protocols exposed (everything except the core globals is optional for clients):

| Protocol | Version | Notes |
|---|---|---|
| `wl_compositor`, `wl_shm`, `wl_seat`, `wl_output`, `wl_subcompositor` | 4 / 2 / 5 / 4 / 1 | core; shm formats XRGB8888/ARGB8888; subsurface tree for shm content |
| `xdg_wm_base`, `xdg_toplevel_icon_manager_v1`, `zxdg_decoration_manager_v1` | 3 / 1 / 1 | fullscreen toplevels, icons, no server-side decorations |
| `wp_viewporter` | 1 | source crop + destination scale for surfaces/subsurfaces (CPU composited) |
| `zwp_linux_dmabuf_v1` | 3 | only in nested mode when the parent supports dmabuf v3+ + subcompositor |
| `wp_presentation` | 1 | `clock_id` (CLOCK_MONOTONIC) + presented/discarded feedback |
| `wp_fractional_scale_manager_v1` | 1 | sends `preferred_scale` 120 (scale 1.0) |
| `wp_cursor_shape_manager_v1` | 1 | accepts pointer shapes; software arrow remains |
| `wp_single_pixel_buffer_manager_v1` | 1 | solid-colour buffers; CPU fill |
| `wp_content_type_manager_v1`, `wp_tearing_control_manager_v1` | 1 | stored as hints (no-op presentation changes) |
| `zxdg_output_manager_v1` | 3 | name LWS-1, description, logical 0,0/output size |
| `xdg_activation_v1` | 1 | tokens + activate mapped to `lws_activate_toplevel()` |

Lws always serves its own Wayland socket (`--socket`), control socket,
screenshots and recording regardless of backend. Clients connect to Lws, not to
the parent compositor in nested mode.

## DRM/KMS backend (`src/drm.c`)

Standard KMS client via libdrm + dumb buffers, comparable in architecture to
the DRM backends of labwc/KWin (software rendering instead of GBM/EGL):

1. Open `--drm-device` (default `/dev/dri/card0`) `O_RDWR|O_CLOEXEC`; reject
   render nodes. No `geteuid()` check.
2. `drmSetMaster()`; errors are reported explicitly:
   - `EACCES`/`EPERM`: permissions (video/render group, udev ACL), or another
     master;
   - `EBUSY`, or `EINVAL` on older kernels (common on Android 10): another
     compositor / Android display stack holds master. **Lws never stops it**;
     use a free DRM device, `--nested`, or `--no-output`.
3. Enable `DRM_CLIENT_CAP_UNIVERSAL_PLANES` and `DRM_CLIENT_CAP_ATOMIC` when
   available.
4. Enumerate connectors/encoders/CRTCs:
   - connector: `--drm-connector` exact, then case-insensitive substring;
     otherwise a connected connector with modes, preferring DSI, eDP, LVDS;
   - mode: `--drm-mode WxH` or `WxH@R` (refresh tolerance 1 Hz, preferred mode
     preferred on ties); otherwise the connector's preferred mode, else the
     first;
   - CRTC: the connector's current encoder if usable, else any encoder for the
     connector, else any encoder that can drive a CRTC.
5. Allocate two dumb buffers with `drmModeCreateDumbBuffer` +
   `drmModeMapDumbBuffer` + `drmModeAddFB(depth 24, bpp 32, XRGB8888)` (falls
   back to `drmModeAddFB2(DRM_FORMAT_XRGB8888)`). The CPU canvas is RGBA in
   memory order; the copy converts to XRGB8888 (R/B swap, alpha dropped).
6. Initial modeset:
   - **Atomic preferred**: look up property IDs by name on connector/CRTC/plane
     (`CRTC_ID`, `ACTIVE`, `MODE_ID`, `FB_ID`, `SRC_*`, `CRTC_*`, `type`),
     create the mode property blob, disable leftover active planes in the same
     request (Android HWC/compositor leftovers), then set connector `CRTC_ID`,
     CRTC `ACTIVE`+`MODE_ID`, and the primary plane's FB/CRTC/SRC/CRTC
     geometry; commit with `DRM_MODE_ATOMIC_ALLOW_MODESET`.
   - **Legacy fallback**: best-effort disable active planes, then
     `drmModeSetCrtc(crtc, fb, 0, 0, &connector, 1, &mode)`.
7. Presentation: two dumb buffers + one in-flight page flip.
   - `drmModePageFlip(fd, crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, state)`; the DRM
     fd is watched in Lws's `wl_event_loop`; `drmHandleEvent()` drives the
     flip-complete callback.
   - A `present()` while a flip is in flight copies the canvas into a staging
     buffer (coalescing); the flip-complete event copies the staged frame into
     the just-freed buffer and submits the next flip. The buffer being scanned
     out is never written, so frames cannot tear.
   - If page flip is rejected, Lws falls back to `drmModeSetCrtc`; if that
     fails too, the output is marked fatal and `present()` returns false.
8. Teardown: detach event source, best-effort `drmModeSetCrtc(..., NULL, 0)`
   to stop scanout, `drmModeRmFB` + `drmModeDestroyDumbBuffer`, drop master,
   close fd. Lws does not try to restore another compositor's CRTC/FB state.

DRM output size is the KMS mode (`--size` is ignored). Input on the DRM backend
comes from the existing evdev path (`/dev/input/event*`, EVIOCGRAB; no root
check, only device permissions).

### Verified in a VM

The CI `drm-smoke` job boots a Linux kernel with QEMU's `virtio-gpu-pci` and
runs the host build of Lws against `/dev/dri/card0` (1024x768): atomic modeset
commits, the first frame flips and completes, `--screenshot` writes a PNG, and
Lws exits cleanly. The same test was run locally on an aarch64 VM with the
Linux ARM64 package; see [VERIFICATION.md](VERIFICATION.md).

### Android devices

On a stock Android device SurfaceFlinger/HWC owns DRM master and the card node
is usually hidden from containers. Lws deliberately does not try to stop
SurfaceFlinger or composer HAL and does not require root. To use a real panel:

- run the **Linux ARM64** package inside a Linux container/chroot and hand the
  display over externally, in the same way KWin/labwc are run on Android
  (e.g. the droid-drm-takeover pattern: stop framework + the composer HAL,
  expose `/dev/dri/card0`, keep the Linux side unprivileged in `video`/`input`
  groups);
- or use the Android 10 ARM64 package on a system where the card node is
  accessible and no master is held;
- otherwise use `--backend=wayland` (nested) or `--no-output`.

Lws never runs `stop`, `setprop`, `setenforce`, or any Android service command.

## Nested Wayland backend (`src/wayland_backend.c`)

This is the `WLR_BACKENDS=wayland` analogue: Lws becomes an ordinary Wayland
client of another compositor and creates an `xdg_toplevel`.

Startup:

1. `wl_display_connect(parent)` where parent is `--parent-display` /
   `LWS_PARENT_WAYLAND_DISPLAY`, else `$WAYLAND_DISPLAY`. Missing parent gives
   a clear error pointing at `--no-output`/`--backend=drm`.
2. Registry: bind `wl_compositor` (up to v4), `wl_shm` (v1),
   `xdg_wm_base` (up to v3, ping→pong), `wl_seat` (up to v7), plus optionally
   `wl_subcompositor` (v1), `zwp_linux_dmabuf_v1` (v3) and `wp_viewporter`
   (v1). Required globals missing → fail. Parent `zwp_linux_dmabuf_v1` format
   and modifier events are collected during an extra roundtrip; if the parent
   sent at least one format/modifier pair and has a subcompositor, the GPU
   pass-through path is enabled.
3. Create `wl_surface` + `xdg_surface` + `xdg_toplevel`; set title `Lws`,
   app_id `lws`; set min/max size to `--size` (default 1080x570) so the parent
   keeps the output fixed; commit and wait (bounded 3 s) for the initial
   `xdg_surface.configure`; ack it and take the configured size (fallback:
   requested). Later resizes are ignored (fixed-size nested window).
4. Allocate two `wl_shm` ARGB8888 buffers (temp file in `$XDG_RUNTIME_DIR` or
   `/tmp`, `mmap`, `wl_shm_create_pool`/`wl_shm_pool_create_buffer`) and a
   staging canvas.

Presentation:

- Lws canvas is RGBA in memory; copying to `WL_SHM_FORMAT_ARGB8888` swaps R/B.
- `present()` copies the frame to a free buffer and commits
  (`wl_surface_attach`, `damage_buffer` when compositor v4+ else `damage`,
  `wl_surface_commit`, `wl_display_flush`). If no buffer is free, the frame is
  coalesced into the staging canvas; `wl_buffer.release` commits the latest
  staged frame. No buffer is written while the parent still owns it.
- The parent connection fd is registered in the same `wl_event_loop` as Lws's
  own Wayland server; the event callback dispatches parent events
  (`wl_display_dispatch` when readable) and flushes writes without blocking the
  child compositor.

Input forwarding (after `attach()` has stored the `struct lws *`):

- `wl_keyboard.key`: **Linux evdev scancode** → `lws_input_key()` directly.
  (Wayland's `wl_keyboard.key` is an evdev scancode; clients add the XKB +8
  offset themselves. Lws's own `wl_keyboard` output was fixed to follow the
  same standard in v0.3.0; the parent keymap is ignored, Lws serves its own
  `us.xkb`.)
- `wl_pointer`: enter/motion → `lws_input_pointer_motion_abs()`; button
  (evdev `BTN_*`) → `lws_input_pointer_button()`; vertical axis: discrete
  steps × 15 px, else the continuous surface value (already pixels) →
  `lws_input_pointer_axis()`.
- `wl_touch`: down/motion/up → `lws_input_touch_down/motion/up()`.
- Coordinates are surface-local, equal to the Lws output size in nested mode,
  and clamped by the seat. Nested mode does not open `/dev/input` unless
  `--evdev` is given explicitly.

Child socket: nested mode defaults to `--socket lws-0` so it does not collide
with the parent's `wayland-0`; clients set `WAYLAND_DISPLAY=lws-0` (or the
chosen name). `--parent-display` / `LWS_PARENT_WAYLAND_DISPLAY` lets a process
whose `WAYLAND_DISPLAY` points at the child still connect to the parent (the CI
nested test uses this).

Teardown: detach event source, destroy frame callbacks/buffers, xdg toplevel,
xdg surface, wl_surface, seat devices, wm_base/shm/compositor/registry,
disconnect display.

## GPU/dmabuf pass-through (nested only)

Goal: a Vulkan/EGL client connected to Lws must keep using the real GPU (e.g.
Adreno/turnip in Termux) instead of falling back to llvmpipe. Mesa's Vulkan
Wayland WSI picks the hardware device and requires a compositor
`zwp_linux_dmabuf_v1` **version >= 3**; without it it only has a software
`wl_shm` path.

Design: the nested backend is a GPU pass-through compositor, not an EGL
compositor. Lws keeps its CPU canvas and UI, and places the active client's
dmabuf in a parent subsurface above that canvas:

1. Lws binds the parent's `zwp_linux_dmabuf_v1` at **v3** (the legacy
   format/modifier event path; v4+ feedback is not used) and records every
   `(format, modifier)` the parent advertises. Lws binds the parent's
   `wl_subcompositor` and optional `wp_viewporter`.
2. Lws exposes its own `zwp_linux_dmabuf_v1` **v3** to its clients, replaying
   exactly the parent's format/modifier pairs. Mesa WSI then chooses a format,
   modifier and plane layout the parent is known to import.
3. Lws's server implements `zwp_linux_dmabuf_v1`/`zwp_linux_buffer_params_v1`
   (`add`, `create`, `create_immed`, `destroy`) and creates its own `wl_buffer`
   objects for dmabufs. A client `wl_surface.attach` of such a buffer does not
   copy pixels: it becomes `surface->dmabuf` and the CPU image is cleared (the
   surface still has `has_content=true` so xdg mapping works). Both the legacy
   `create` + `created` path and the immediate `create_immed` path are
   supported; in both cases the params object stays alive until the client
   sends `destroy` (Mesa's WSI does `create_immed` immediately followed by
   `destroy` — destroying it server-side in `create_immed` causes an
   `invalid object` protocol error, fixed in v0.4.1).
4. When the visible toplevel has a dmabuf, `lws_repaint_now()` asks the nested
   backend to show it and skips the CPU canvas for that frame. The backend:
   - lazily creates a parent `wl_surface` + `wl_subsurface` above the Lws
     toplevel surface (desync, position 0,0), plus a parent `wp_viewport`
     when available;
   - imports the client's dmabuf with the parent's
     `zwp_linux_dmabuf_v1.create_params` + `add` + `create_immed`, using the
     same fd/offset/stride/modifier;
   - attaches that parent `wl_buffer` to the GPU subsurface, optionally sets
     the parent viewport source to the buffer size and destination to the Lws
     output size, damages and commits;
   - requests `wl_surface.frame` on the GPU subsurface and forwards the parent
     frame callback to the Lws client as `lws_surface_send_frame_callbacks()`
     and `wp_presentation` feedback. The parent's `wl_buffer.release` is
     forwarded through `lws_dmabuf_parent_released()` as the client's
     `wl_buffer.release`.
5. Visibility: when the overview is open, the active window is a shm window, or
   the window is minimized/switched away, `hide_dmabuf()` attaches `NULL` to the
   GPU subsurface and Lws renders/presents its CPU canvas (overview, desktop,
   cursor). The current dmabuf stays referenced and is re-imported when the GPU
   window becomes visible again. Overview thumbnails are title/icon only, so no
   CPU readback of GPU content is required.
6. Parent input still targets the Lws toplevel surface (the GPU subsurface is a
   child surface and does not take focus); Lws's own Wayland server continues
   to forward input to its clients unchanged.

Ownership details (`src/dmabuf.c`):

- A dmabuf `wl_buffer` is released to the client only when it is no longer the
  surface's current buffer **and** no parent import is outstanding. The current
  buffer's release is held so it can be re-shown after overview/minimize
  without the client overwriting it.
- When a client re-attaches a previously released buffer, its release state is
  reset (the next release is forwarded again).
- `backend_uses`/`refs` keep the dmabuf object and its fd alive while the parent
  still owns an imported wl_buffer; parent release callbacks may arrive
  asynchronously.
- Teardown order: Lws destroys clients/surfaces, then dmabuf objects, then the
  backend destroys parent proxies/imports without touching already-released
  dmabuf objects.

Scope and caveats:

- GPU pass-through requires a parent with `zwp_linux_dmabuf_v1` v3+ **and**
  `wl_subcompositor` (labwc/KWin/weston satisfy this). If the parent lacks
  either, Lws does not advertise dmabuf; clients use `wl_shm`/software.
- Only **top-level** dmabuf surfaces are passed through. A dmabuf attached to a
  `wl_subsurface` is not displayed (shm subsurfaces are composited by the CPU
  renderer, including viewporter crop/scale).
- Only legacy format/modifier advertisement (dmabuf v3) is supported. Dmabuf
  feedback (v4+), explicit sync, and plane compression layouts with distinct
  per-plane fds are not implemented; Mesa WSI uses a single shared fd for all
  planes, which is what Lws preserves.
- Lws's CPU `--screenshot`/`--record` paths capture the CPU canvas, so a frame
  currently displayed via the parent GPU subsurface is not included. Enter the
  overview (or use a shm client) when capturing.
- Direct DRM/KMS and headless backends do not expose dmabuf; they remain
  software-composited (dumb buffers + wl_shm).
- The parent's GPU import must succeed (same GPU/modifier set); Lws logs a
  warning and returns to the CPU path if `create_immed` fails.
- Verified in the container with **Adreno 829 + Mesa 27 turnip** (Mesa's
  `create_immed` path) using `vkmark` through Lws: `Device Name: Adreno (TM)
  829`, ~10k-12k FPS, and the parent compositor displays the rendered frame;
  see [VERIFICATION.md](VERIFICATION.md) and `scripts/gpu-vkmark-test.sh`.
  `scripts/gpu-nested-test.sh` covers the legacy `create` path with
  `weston-simple-dmabuf-egl` on a parent weston GL renderer.

## Headless backend

`--no-output` allocates the CPU canvas at `--size` (default 1080x570) and does
not open any display, DRM or input device (unless `--evdev`). The Wayland
server, control socket, screenshots and recording are fully functional.

## Subcompositor, viewporter and extra protocols

- **`wl_subcompositor`** (`src/subcompositor.c`): full tree of `wl_subsurface`
  objects attached to surfaces (`get_subsurface`, position, `place_above`/
  `place_below`, sync/desync, destroy). `surface->children` is rendered bottom
  to top above the parent image; child positions are applied on the parent's
  next commit. Recursive children, parent/child destruction and role checks
  (one role per surface, no cycles) are implemented. Synchronized subsurfaces
  are applied immediately (no deferred cache); clients in the test suite
  (`weston-subsurfaces` and `tests/test-protocols`) render correctly.
- **`wp_viewporter`** (`src/viewporter.c`): per-surface viewport with
  double-buffered `set_source` (crop, fixed-point) and `set_destination`
  (scale). The CPU tree renderer crops/resamples via bilinear filtering. For
  dmabuf top-levels the parent viewporter scales the full buffer to the output
  (client viewport on dmabuf is not forwarded).
- **`wp_presentation`** (`src/extra_protocols.c`): `clock_id` CLOCK_MONOTONIC
  on bind; `feedback` objects get `presented` with timestamps, 60 ms refresh,
  frame sequence, or `discarded` when the surface is hidden/destroyed. For GPU
  frames the feedback is sent on the parent frame callback.
- **`wp_fractional_scale_manager_v1`**: one object per surface; sends
  `preferred_scale` 120. Output scale remains 1.
- **`wp_cursor_shape_manager_v1`**, **`wp_content_type_manager_v1`**,
  **`wp_tearing_control_manager_v1`**: accept manager/device creation and
  setter requests; Lws stores content-type/tearing hints (`surface->content_type`,
  `surface->tearing_hint`) and keeps its software arrow.
- **`wp_single_pixel_buffer_manager_v1`**: creates 1x1 wl_buffers from
  32-bit RGBA; `surface.c` recognises them, fills a 1x1 CPU image and releases
  the buffer immediately.
- **`zxdg_output_manager_v1`** v3: logical size/position, name `LWS-1`,
  description, done.
- **`xdg_activation_v1`**: issues tokens through `xdg_activation_token_v1.done`
  and maps `activate(token, surface)` to the matching toplevel via
  `lws_activate_toplevel()` (leaves the overview).
- **Clipboard, drag-and-drop and primary selection** (`src/data_device.c`):
  `wl_data_device_manager` v3 and `zwp_primary_selection_device_manager_v1` v1.
  Sources/offers are refcounted by selection, DnD and client-owned resource
  lifetime; selection offers follow keyboard focus (sent before `enter` and on
  set while focused, cleared on focus loss) as required by the core protocol,
  which is what `foot` and `wl-clipboard` expect. `wl_data_source.send` /
  `zwp_primary_selection_source_v1.send` forward the receiver's fd; the request
  fd is closed in Lws after the event (the event closure owns a dup), so pipes
  see EOF. DnD implements `start_drag`, target `enter`/`motion`/`drop`/`leave`,
  `accept`, `receive`, `set_actions`, `finish`, source `target`/`action`/
  `dnd_drop_performed`/`dnd_finished`/`cancelled`; copy/move/ask is negotiated
  from source/destination masks. The drag icon is ignored and DnD is limited to
  Lws surfaces. `--control` has `pointerdown`/`pointerup` for deterministic
  tests.
- **Pointer constraints and relative pointer** (`src/pointer_ext.c`):
  `zwp_pointer_constraints_v1` lock/confine objects are activated only while
  the pointer focuses their surface (sending `locked`/`confined` and
  `unlocked`/`unconfined`), oneshot constraints become defunct after
  deactivation, and a locked pointer suppresses absolute motion, hides the
  software cursor and delivers deltas through `zwp_relative_pointer_v1`
  (`relative_motion` with hi/lo microsecond timestamps). `set_region` and
  `set_cursor_position_hint` are accepted but not applied; confine is the output
  bounds. The same module implements `zwp_keyboard_shortcuts_inhibit_manager_v1`
  (inhibitors receive `active`/`inactive` with keyboard focus; while active Lws
  forwards `Ctrl+End` to the focused client instead of opening recent tasks) and
  `zwp_idle_inhibit_manager_v1` (objects accepted; Lws has no idle timer/screen
  dimming to inhibit).
- **Screencopy** (`src/screencopy.c`): `zwlr_screencopy_manager_v1` v3
  `capture_output`/`capture_output_region`; frames advertise one XRGB8888
  wl_shm buffer, support `copy`/`copy_with_damage` (full-region damage) and
  return `flags`/`ready` or `failed`. Copy renders the Lws CPU canvas on demand
  (compositing overview, UI and shm clients); parent-displayed GPU dmabufs are
  not part of the canvas. `linux_dmabuf` output and y-invert are not offered.
- **wp_viewporter lifetime**: a destroyed `wl_surface` detaches its
  `wp_viewport` but the compositor keeps the client-owned object alive until
  `wp_viewport.destroy`; requests other than destroy raise `no_surface`, as the
  protocol requires. This fixed `foot`'s surface-then-viewport shutdown sequence
  (`invalid object`).
- `cursor-shape-v1`'s generated request table references
  `zwp_tablet_tool_v2_interface`; Lws does not expose tablet-v2 and provides a
  link-time stub for that symbol (clients cannot call `get_tablet_tool_v2`
  without a tablet tool object).

## Dependency chain

Both release packages are `bin/lws` + `lib/` with `RUNPATH=$ORIGIN/../lib`:

```
bin/lws
 ├─ liblws.so               RUNPATH=$ORIGIN
 │   ├─ libdrm.so*          (no extra deps)
 │   ├─ libwayland-server.so ── libffi
 │   ├─ libwayland-client.so ── libffi
 │   └─ libffi
 ├─ libwayland-server.so
 ├─ libwayland-client.so
 ├─ libdrm.so*
 ├─ libffi
 └─ platform C runtime
```

- Android 10 ARM64 package: only `libc.so`, `libm.so`, `libdl.so` are external
  (bionic); Android display libraries are neither linked nor `dlopen`ed.
- Linux ARM64 package: glibc 2.36 runtime (`libc.so.6`, `libm.so.6`,
  `libdl.so.2`, `libpthread.so.0`, `ld-linux-aarch64.so.1`, `libgcc_s.so.1`)
  is external; everything else is bundled.
- `libdrm` is built from `third_party/libdrm` 2.4.124 via meson for each
  target (unversioned on Android; `libdrm.so.2` on Linux).
- `libwayland-client`/`libwayland-server` are built from `third_party/wayland`
  1.23.1 (full client + server sources; core protocol generated `public-code`
  so the interfaces are exported). `libffi` is built from `third_party/libffi`
  3.4.7.

## Limitations and risks

- **Software composition**: CPU canvas, dumb buffers, no EGL/GBM compositor,
  no hardware cursor/overlay; high resolutions/refresh rates and shm/UI
  composition are CPU-heavy. Only nested dmabuf clients bypass CPU composition
  (via the parent compositor).
- **GPU scope**: nested only, top-level only, parent must expose dmabuf v3+
  and subcompositor; no dmabuf on DRM/headless, no direct scanout, no explicit
  sync, no dmabuf feedback, no dmabuf subsurfaces; CPU screenshots/recording
  exclude parent-displayed GPU content.
- **DRM driver differences**: dumb buffers, atomic KMS and page flip support
  varies on Android msm/vendor kernels. Lws uses standard libdrm APIs and logs
  each step; unsupported dumb buffers or atomic are reported (legacy fallback
  exists for modeset, pageflip fallback uses `drmModeSetCrtc`). Leftover HWC
  state is cleared by disabling active planes in the initial atomic request (or
  legacy plane disable). Not yet tested on a physical Android msm panel.
- **Single output/window**: no multi-monitor, rotation, window move/resize;
  `xdg_popup` is a stub. Not implemented: IME/text-input, layer-shell, Xwayland,
  tablet-v2, output-management, foreign-toplevel (wlr/ext), data-control
  (wlr/ext), idle-notify, gamma, session-lock, export-dmabuf, virtual
  keyboard/pointer. Clipboard/DnD supports core `wl_data_device_manager` v3 +
  primary selection only (no drag icon, internal surfaces only). Pointer
  constraints/relative pointer, keyboard-shortcuts/idle inhibit and
  wlr-screencopy are implemented with the boundaries described above.
  Subsurface sync is immediate; fractional scale is fixed at 120; cursor shapes
  are advisory.
- **Nested window fixed size**: `--size` sets min/max; parent resizes are not
  applied to the canvas (restart with another size).
- **Input**: standard evdev + built-in US XKB keymap; no libinput gestures;
  no runtime hotplug; nested mode relies on the parent forwarding input.
- **No Android integration**: Lws is not an Android app/service and does not
  touch SurfaceFlinger; on Android it runs as a normal Linux/Wayland program.
