# Standard display backends

Lws v0.13.0 is a standard Wayland compositor. It has no SurfaceFlinger/libgui
code, does not require root, and never stops Android services. Display output
comes from one of three backends selected with `--backend` (or `LWS_BACKEND`).
On top of the backends Lws exposes a set of standard protocols; in nested mode
with a capable parent it also passes GPU clients' dmabufs through to the parent
compositor, and it can itself act as the parent container for another nested
compositor (see [GPU/dmabuf: v4 feedback, pass-through and parent chain](#gpudmabuf-v4-feedback-pass-through-and-parent-chain)).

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
| `zwp_linux_dmabuf_v1` | 4 | v4 feedback; hardware pass-through when nested with a dmabuf-capable parent, otherwise linear RGB/YUV software import |
| `zwp_linux_dmabuf_feedback_v1` | 4 | default + per-surface feedback: format_table, main_device, tranche_target_device/formats/flags/done, done |
| `wp_linux_drm_syncobj_v1` | 1 | explicit sync for linux-dmabuf; advertised only when a DRM device supports timeline syncobj or the nested parent exposes it |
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
   `wl_subcompositor` (v1), `zwp_linux_dmabuf_v1` (up to v4) and
   `wp_viewporter` (v1). Required globals missing → fail. For a v4 parent Lws
   requests default + toplevel-surface `zwp_linux_dmabuf_feedback_v1` and
   compiles its format table/tranches; for a v3 parent it collects legacy
   format/modifier events (filtering `DRM_FORMAT_MOD_INVALID`) and synthesises
   v4 feedback. If the parent has dmabuf + subcompositor and at least one valid
   pair, the GPU pass-through path is enabled.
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

## GPU/dmabuf: v4 feedback, pass-through and parent chain

Goal: a Vulkan/EGL client connected to Lws keeps using the real GPU (e.g.
Adreno/turnip in Termux) instead of llvmpipe, and Lws itself can act as a
dmabuf-capable parent for a nested compositor. Mesa's Vulkan Wayland WSI picks
the hardware device and requires a compositor `zwp_linux_dmabuf_v1` **version
>= 3**; v4 adds `zwp_linux_dmabuf_feedback_v1` so clients can allocate formats,
modifiers and devices the compositor actually accepts.

Lws is a pass-through/software-import compositor, not an EGL compositor. It
keeps its CPU canvas and either forwards dmabuf surfaces to a parent compositor
as GPU subsurfaces or, when no GPU parent exists, imports linear RGB/YUV
dmabufs into the CPU canvas.

### Protocol (server side, `src/dmabuf.c`)

- `zwp_linux_dmabuf_v1` is advertised at **v4** on every backend.
- `get_default_feedback` and `get_surface_feedback` create
  `zwp_linux_dmabuf_feedback_v1` objects. Both send the complete event set:
  `main_device`, `format_table` (16-byte `{format, pad, modifier}` entries in an
  anonymous file), one or more tranches (`tranche_target_device`,
  `tranche_flags`, `tranche_formats` 16-bit table indices, `tranche_done`) and a
  final `done`.
- Surface feedback is tied to its `wl_surface`: when the surface is destroyed
  the feedback object becomes inert (no more events) but remains valid until the
  client destroys it. `lws_dmabuf_feedback_changed()` re-sends feedback to all
  live objects when the parent feedback changes.
- **Valid modifiers**: `DRM_FORMAT_MOD_INVALID` is never advertised in v4
  feedback (nor in legacy v3 modifier events); format tables and tranche indices
  are deduplicated and only contain explicit valid modifiers. Every tranche is
  non-empty and at least one tranche targets `main_device`.
- Legacy clients that bind v3 receive format/modifier events for the same valid
  pairs. Clients that still pass implicit `DRM_FORMAT_MOD_INVALID` (for example
  `weston-simple-dmabuf-egl`) are accepted for compatibility: the implicit
  modifier is forwarded unchanged to the parent compositor, which derives the
  effective modifier, or attempted with a software mapping.
- `zwp_linux_buffer_params_v1.add` stores one fd per plane (up to 4) and rejects
  mismatched modifiers; `create` and `create_immed` validate dimensions, flags,
  planes, format and modifier. The params object stays alive until the client
  destroys it (the v0.4.1 `create_immed` fix).
- Feedback source:
  - nested hardware: compiled from the parent's v4 feedback (parent v3:
    synthesised from valid legacy pairs; main device = parent's main device or
    the machine's first `/dev/dri/renderD*`);
  - no hardware parent (DRM/headless/non-dmabuf parent): a synthetic tranche
    with 12 LINEAR formats — `ARGB8888`, `XRGB8888`, `ABGR8888`, `XBGR8888`,
    `YUYV`, `UYVY`, `NV12`, `NV21`, `YUV420`, `YVU420`, `YUV422`, `YVU422` —
    and main/target device from a render node if present (else 0). The list is
    owned by `g_sw_formats` in `src/dmabuf.c` and is exactly what the software
    importer accepts.

### Nested hardware pass-through (`src/wayland_backend.c`)

1. Lws binds the parent's `zwp_linux_dmabuf_v1` at **v4** when available (else
   v3), its `wl_subcompositor` and optional `wp_viewporter`. For v4 it requests
   default feedback at bind and toplevel-surface feedback after creating its own
   `wl_surface`, compiling both and preferring the surface feedback.
2. Lws exposes its own v4 feedback built from the parent's main device,
   tranches, flags and valid formats/modifiers. A parent-chain
   `weston(v3) → Lws A(v4) → Lws B(v4) → GPU client` therefore preserves
   feedback all the way down.
3. Every visible dmabuf surface in the active window tree is forwarded
   independently: top-levels and recursive subsurface descendants, with
   per-surface position, destination size and viewport source crop. For each
   surface the backend creates a parent `wl_surface` + `wl_subsurface` above the
   Lws toplevel (desync, stacking order matched to the surface tree), imports
   the client's dmabuf with the parent's `zwp_linux_dmabuf_v1.create_params` +
   `add` (one fd per plane) + `create_immed`, sets the parent `wp_viewport`
   source/destination when available, damages and commits.
4. Parent `wl_surface.frame` callbacks are requested per GPU view and forwarded
   to the corresponding Lws surface (`lws_gpu_frame_done()`), which releases
   client frame callbacks and `wp_presentation` feedback for that surface. Non-
   dmabuf CPU surfaces under a full-output GPU view are paced from the same
   parent frame. Parent `wl_buffer.release` is forwarded through
   `lws_dmabuf_parent_released()` as the client's `wl_buffer.release`.
5. Visibility: when the overview is open or the window is hidden, the backend
   reconciles the view list to empty (detaches and destroys parent GPU views)
   and Lws renders/presents its CPU canvas. Removed views destroy their frame
   callback, so no callback can reach a freed surface; surface destruction also
   calls `dmabuf_surface_gone` to drop any view before the structure is freed.
6. CPU underlay: because parent GPU subsurfaces are always above the Lws
   toplevel surface, a GPU view covering the whole output marks the CPU canvas
   as fully hidden and `lws_repaint_now()` skips the CPU render/present for that
   frame. This is what makes the nested chain fast (shm window carrying a
   fullscreen GPU subsurface). If any GPU view fails to import, Lws falls back
   to presenting the CPU canvas.
7. Parent input still targets the Lws toplevel surface; input routing is
   unchanged.

### Software fallback (`src/surface.c`, `src/dmabuf.c`)

When no parent GPU pass-through is active (DRM, headless, or a parent without
dmabuf), Lws exposes v4 feedback for 12 LINEAR formats and imports them into the
CPU canvas (`surface_import_dmabuf_software` in `src/surface.c`):

- 32-bit RGB: `ARGB8888`, `XRGB8888`, `ABGR8888`, `XBGR8888` (1 plane).
- Packed 4:2:2: `YUYV`, `UYVY` (1 plane).
- Semi-planar 4:2:0: `NV12` (Y + interleaved UV), `NV21` (Y + interleaved VU)
  (2 planes, each with its own fd/offset/stride).
- Planar 4:2:0/4:2:2: `YUV420`/`YVU420` and `YUV422`/`YVU422` (3 planes).
- YUV is converted as BT.601 limited range to Lws `0xAABBGGRR`; RGB swaps R/B as
  before. `wl_surface.set_buffer_transform` is applied after conversion.
- Every plane's stride/offset/mapping size is validated (dimension/pixel caps,
  stride bounds, 16 MiB offset cap, 512 MiB map cap); mapping uses
  `mmap(PROT_READ, MAP_SHARED)` per plane. The client buffer is released after
  the copy (and after explicit-sync release signalling when present).
- Tiled/compressed modifiers, YUV 4:4:4 and other formats are rejected: they are
  never advertised in software feedback, `create_immed` with an unadvertised
  format/modifier raises `invalid_wl_buffer`, and a rejected attachment is
  logged once per surface as `dmabuf: software import rejected format ...
  modifier ... planes ...` (no crash; the window stays blank until a supported
  buffer arrives). No GPU-driver-specific hardcoding is used.
- Z-order fallback (`lws_repaint_now`): bottom-to-top traversal detects a CPU
  surface (image/has_content) appearing above a dmabuf view. For the nested GPU
  backend, if every such dmabuf is software-importable (LINEAR RGB/YUV), Lws
  removes the parent GPU subsurfaces (`sync_dmabufs(NULL,0)`), materializes all
  views with `lws_surface_fallback_software()` and composes the tree on the CPU,
  so CPU children above GPU content render correctly (software, not zero-copy).
  Tiled/compressed dmabufs cannot be read back and keep the GPU path; a
  full-output GPU view with only CPU content below it still uses the fast
  full-cover path. Log: `dmabuf: CPU content above linear GPU surface; falling
  back to software composition for z-order`.
- This makes Lws a usable nested-compositor parent on every backend: for example
  headless A → nested Lws B → GPU client with LINEAR dmabufs is displayed by A
  through software import and covered by `tests/dmabuf-feedback-smoke.sh`;
  `tests/dmabuf-yuv-smoke.sh` verifies NV12 and YUYV quadrants plus feedback
  consistency (every advertised format accepted with the right plane count).

### Ownership details

- A dmabuf `wl_buffer` is released to the client only when it is no longer the
  surface's current buffer (or software import has copied it) **and** no parent
  import is outstanding.
- Re-attaching a released buffer resets its release state.
- `backend_uses`/`refs` keep the dmabuf object and its fds alive while the parent
  still owns an imported wl_buffer; release callbacks may arrive asynchronously.
- Teardown order: clients/surfaces are destroyed first (dropping GPU views),
  then dmabuf objects, then the backend destroys parent proxies/imports without
  touching already-released dmabuf objects.

### Scope, caveats and evidence

- Hardware pass-through requires a parent with `zwp_linux_dmabuf_v1` v3/v4 and
  `wl_subcompositor`; v4 feedback is forwarded/compiled, v3 parents get
  synthesised v4 feedback with valid explicit modifiers. Without a GPU parent,
  only linear single-plane RGB dmabufs can be software-imported.
- GPU subsurfaces always render above the Lws CPU canvas; CPU content above a
  GPU subsurface in stacking order is not supported. A full-output GPU view
  hides the CPU underlay.
- Lws's CPU `--screenshot`/`--record` captures software-imported dmabuf content,
  but not frames displayed directly by a parent GPU compositor. Use the parent's
  screenshot tool or the overview for hardware GPU frames.
- Verified in the container with **Adreno 829 + Mesa 27 turnip**:
  - direct `weston(v3) → Lws A(v4) → vkmark`: v4 feedback (38 valid LINEAR
    format/modifier pairs), `Adreno (TM) 829`, ~10k-11k FPS
    (`scripts/gpu-vkmark-test.sh`);
  - `weston → Lws A → Lws B → vkmark`: B receives A's v4 feedback, A forwards
    B's dmabuf subsurface to weston, A overview hides/restores the GPU frame
    (`scripts/gpu-chain-test.sh`);
  - legacy `weston-simple-dmabuf-egl` binding v3 with implicit modifier still
    works through direct and two-level Lws chains;
  - headless `vkmark` via software import (~800 FPS) and headless A → nested B →
    test client (`tests/dmabuf-feedback-smoke.sh`, CI).
- Not implemented: dmabuf compression/tiled/4:4:4 software import (rejected and
  logged), and arbitrary client-driven tranche reordering (parent feedback is
  forwarded as-is). Direct KMS scan-out of a single fullscreen dmabuf is
  implemented in the DRM backend (next section). Explicit sync is implemented
  in `src/syncobj.c` (see below).

## DRM/KMS direct scanout (P0-2, partial)

The DRM backend (`src/drm.c`) has always been a standalone KMS compositor:
it opens `--drm-device`, takes DRM master, picks the first connected
connector/CRTC, performs an atomic modeset (legacy `drmModeSetCrtc` fallback)
and page-flips two XRGB8888 dumb buffers while compositing on the CPU. v0.8.0
adds an optional zero-copy path for a **single fullscreen top-level LINEAR
dmabuf**:

1. `lws_repaint_now()` collects visible dmabuf surfaces as for nested GPU
   pass-through. With a backend `scanout_dmabufs` hook (DRM only), it offers
   direct scanout when there is exactly one view, it covers the whole output,
   there is no CPU content, and the view belongs to the top-level surface
   itself (no shm underlay/children).
2. `drm_scanout_dmabufs()` waits the acquire point if the surface has explicit
   sync, then imports the first plane with `drmPrimeFDToHandle()` on the KMS
   fd, creates a KMS framebuffer (`drmModeAddFB2` for LINEAR, or
   `drmModeAddFB2WithModifiers` for explicit modifiers) and queues
   `drmModePageFlip(..., DRM_MODE_FLIP_EVENT)`. The buffer gets a backend
   reference; the flip completion releases the previous buffer, signals its
   release timeline point, calls `lws_gpu_frame_done()` (frame callbacks +
   presentation) and releases the old dmabuf.
3. If the fd cannot be imported (e.g. an anonymous memfd, or a driver that
   cannot scan out the imported buffer), the FB cannot be created, the page
   flip fails, or the geometry/plane layout does not qualify, the backend
   returns false. The compositor then calls `lws_surface_fallback_software()`
   (software import of the linear RGB buffer, explicit-sync wait/signal,
   client buffer release) and presents the CPU canvas through the normal
   dumb-buffer page flip. A direct buffer is retired automatically when a CPU
   frame is queued; if a page flip fails, the CPU fallback still reaches the
   panel (no black screen).
4. Direct scanout is only active for the single fullscreen top-level case.
   Multi-window, overview/recent-tasks, CPU/shmsub-surface content, unsupported
   formats/modifiers and tiled/compressed/4:4:4 buffers go through the CPU
   fallback; multi-plane linear YUV is software-imported by P1-1, tiled/
   compressed formats are rejected with a log.
   Lws drives the CRTC's hardware cursor plane with a 64x64 ARGB8888
   dumb-buffer arrow bitmap (`drmModeSetCursor2` + `drmModeMoveCursor`)
   whenever the pointer is visible and not locked — in both CPU composition
   and direct scanout. `lws->hw_cursor` makes `lws_render_cursor()` skip the
   software arrow while the plane is active; `--no-cursor`, pointer lock,
   overview, plane-unavailable and teardown fall back to the canvas software
   cursor. Capture (`--screenshot`, control
   `screenshot`, `wlr-screencopy`) calls the backend `capture_prepare` hook,
   which materializes the active direct LINEAR dmabuf into the top-level
   surface image without releasing it, so the composed capture matches the
   visible DRM frame (CPU UI/cursor included). `--record` uses the same
   `lws_capture_screenshot()` path, so its PNG frames also merge the direct
   LINEAR content; parent-displayed nested GPU content remains outside Lws
   capture (P2-1 partial).

Verified in the QEMU virtio-gpu VM by `tests/drm-scanout-smoke.sh` (run from
`scripts/drm-vm-test.sh`): a 1024x768 XRGB8888 dmabuf allocated with
`VIRTGPU_RESOURCE_CREATE` from `card0` is imported and directly scanned out
(`direct scanout:` in the Lws log, page-flip event drives frame release),
while a memfd "dmabuf" logs `direct scanout unavailable: cannot import dmabuf`
and is displayed through the CPU fallback with a client buffer release. The
ARGB8888 variant fell back to CPU (KMS page flip rejected it) and still
displayed, exercising the fallback path. Real-GPU vkmark standalone direct
scanout could not be tested in this container (no free KMS card with Adreno);
that acceptance item remains unverified here.

**Not implemented in P0-2 (documented gaps):** libinput/libseat (direct DRM
master + existing `/dev/input` evdev/keymap are used instead; no logind/seat
integration), multi-connector/multi-output, hotplug, VT switch pause/resume,
per-output rotation/scaling, and direct scanout for
multi-plane/YUV/tiled buffers (these fall back to CPU software import for
supported linear RGB/YUV, or are rejected for tiled/compressed). Capture merges
DRM direct-scanout LINEAR content on demand; parent-displayed GPU capture and
multi-output capture semantics are not implemented. The compositor remains a
single-output, single-window fullscreen model.

## Explicit synchronization (`wp_linux_drm_syncobj_v1`)

Implemented in `src/syncobj.c`; protocol XML is `protocols/linux-drm-syncobj-v1.xml`
(v1, staging). The global is advertised only when a local DRM device supports
`DRM_CAP_SYNCOBJ_TIMELINE` (and a timeline syncobj can actually be created) or
the nested parent exposes `wp_linux_drm_syncobj_v1`, matching wlroots' rule.
On the Adreno/msm render node in this container the capability is absent, so the
global is not advertised and clients keep using implicit synchronization; the
QEMU virtio-gpu `card0` in the DRM VM supports it and exercises the full path.

Protocol behaviour (`src/syncobj.c`):

- `wp_linux_drm_syncobj_manager_v1`: `destroy`, `get_surface(wl_surface)` and
  `import_timeline(fd)`. Importing a non-syncobj fd raises
  `invalid_timeline`; a second `get_surface` on the same surface raises
  `surface_exists`.
- `wp_linux_drm_syncobj_timeline_v1`: imported on a local DRM fd with
  `drmSyncobjFDToHandle`; the original fd is kept for parent forwarding.
  Destroying the protocol object does **not** unset timeline points: pending
  and committed points hold references until they are signalled or the surface
  is destroyed.
- `wp_linux_drm_syncobj_surface_v1`: `set_acquire_point` / `set_release_point`
  and `destroy`. Pending points are validated at `wl_surface.commit()` against
  the attached buffer in protocol order: `no_buffer`, `no_acquire_point`,
  `no_release_point`, `conflicting_points` (same timeline,
  acquire >= release), `unsupported_buffer` (only linux-dmabuf buffers are
  supported; shm/single-pixel with points are rejected). `no_surface` is raised
  if points are set after the wl_surface was destroyed (the object stays inert
  until the client destroys it).
- Points only replace state on commits that attach a buffer (or attach(NULL));
  damage/frame-callback commits keep the current buffer's points. Destroying
  the sync surface object discards pending points but keeps committed ones.
  Surface destruction discards pending points, drops the surface's reference to
  the committed state and signals an unused release point.
- Timeline wait: `drmSyncobjTimelineWait` with `WAIT_FOR_SUBMIT`, an absolute
  `CLOCK_MONOTONIC` deadline and `EINVAL`/`ETIMEDOUT` retries (some drivers,
  including virtio-gpu without a GPU fence, only wait for the next timeline
  point). Acquire waits are bounded (2 s in the compositor); a timed-out fence
  is logged and processing continues rather than deadlocking the event loop.
- Release points are signalled after software import, when the parent releases
  an imported buffer, or when a replaced/destroyed surface drops the last
  reference to an unused commit. Signalling is idempotent.

Paths:

- **Software/CPU import** (DRM/headless/non-dmabuf parent): acquire wait before
  `mmap`/copy, release signal immediately after the copy.
- **Nested GPU pass-through, no syncobj-capable parent** (weston 13 in this
  environment): wait acquire before importing the dmabuf into the parent; sign
  release when the parent releases the imported wl_buffer; also as a fallback
  when a view is removed. This is the "bridge on parent buffer release" path.
- **Nested GPU pass-through with a syncobj-capable parent** (e.g. Lws A as
  parent, or a future labwc/wlroots parent): the nested backend creates a
  `wp_linux_drm_syncobj_surface_v1` for its parent GPU surface, imports the
  client's timeline fds into the parent manager and sets the same
  acquire/release points before committing the parent surface; the parent owns
  wait/signal. Lws still signs release as a backup at parent buffer release and
  at teardown.

Verification: `tests/drm-syncobj-smoke.sh` + `tests/test_drm_syncobj.c` run in
the QEMU virtio-gpu DRM VM (`scripts/drm-vm-test.sh`): direct software-import
basic (350 ms delayed acquire, release observed), repeat-import, timeline
destroyed before commit, 8 protocol-error modes, plus headless Lws A → nested
Lws B → sync client parent forwarding. The host/Adreno environment SKIPs with
an explicit "DRM syncobj timeline unavailable" log because the msm render node
lacks the capability.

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
  forwarded dmabuf surfaces the same committed source/destination viewport is
  applied to the corresponding parent GPU subsurface (top-level dmabufs fill
  the Lws output).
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
- **GPU/dmabuf scope**: hardware pass-through needs the nested backend and a
  parent with dmabuf v3/v4 + subcompositor; top-level and subsurface dmabufs,
  multi-plane/multi-fd and v4 feedback are supported. DRM/headless expose the
  linear RGB/YUV software import path; DRM additionally tries direct KMS
  scanout for a single fullscreen top-level LINEAR dmabuf and falls back to CPU.
  Explicit sync (`wp_linux_drm_syncobj_v1`) requires a DRM device with timeline
  syncobj support (or a parent exposing the protocol); it is not advertised on
  devices without it, and is supported only for linux-dmabuf buffers.
  Tiled/compressed/YUV 4:4:4 software import is not supported (rejected and
  logged). CPU screenshots/screencopy/`--record` merge the DRM direct-scanned
  LINEAR dmabuf on capture; parent-displayed nested GPU content remains outside
  Lws capture.
- **Standalone DRM gaps**: libinput/libseat, multi-output/multi-connector,
  hotplug, VT switch, hardware cursor plane, per-output transform; direct
  scanout only covers the single fullscreen top-level case.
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
