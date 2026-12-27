# Standard display backends

Lws v0.3.0 is a standard Wayland compositor. It has no SurfaceFlinger/libgui
code, does not require root, and never stops Android services. Display output
comes from one of three backends selected with `--backend` (or `LWS_BACKEND`):

| Backend | Env / flag | Needs | Use case |
|---|---|---|---|
| DRM/KMS | default; `--backend=drm` | `/dev/dri/card*` read/write, free DRM master, a mode | Linux desktop, VM, Linux container/chroot on Android after the display is handed over externally |
| Nested Wayland | `--backend=wayland`, `--nested`, `LWS_BACKEND=wayland` | parent Wayland display (`WAYLAND_DISPLAY` / `--parent-display`) | unprivileged embedding in labwc/KWin/weston; `WLR_BACKENDS=wayland` equivalent |
| Headless | `--no-output`, `--backend=headless` | nothing | offscreen composition, screenshots, recording, CI |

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
   `xdg_wm_base` (up to v3, ping→pong), `wl_seat` (up to v7). Required globals
   missing → fail.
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

## Headless backend

`--no-output` allocates the CPU canvas at `--size` (default 1080x570) and does
not open any display, DRM or input device (unless `--evdev`). The Wayland
server, control socket, screenshots and recording are fully functional.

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

- **Software composition**: CPU canvas, dumb buffers, no GBM/EGL/GPU, no
  hardware cursor/overlay; high resolutions/refresh rates are CPU-heavy.
- **DRM driver differences**: dumb buffers, atomic KMS and page flip support
  varies on Android msm/vendor kernels. Lws uses standard libdrm APIs and logs
  each step; unsupported dumb buffers or atomic are reported (legacy fallback
  exists for modeset, pageflip fallback uses `drmModeSetCrtc`). Leftover HWC
  state is cleared by disabling active planes in the initial atomic request (or
  legacy plane disable). Not yet tested on a physical Android msm panel.
- **Single output/window**: no multi-monitor, rotation, window move/resize;
  `xdg_popup` is a stub; no dmabuf/subsurface/clipboard/IME/layer-shell/
  Xwayland; clients use `wl_shm` only.
- **Nested window fixed size**: `--size` sets min/max; parent resizes are not
  applied to the canvas (restart with another size).
- **Input**: standard evdev + built-in US XKB keymap; no libinput gestures;
  no runtime hotplug; nested mode relies on the parent forwarding input.
- **No Android integration**: Lws is not an Android app/service and does not
  touch SurfaceFlinger; on Android it runs as a normal Linux/Wayland program.
