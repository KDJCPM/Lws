# Lws design and module contracts

Lws is a pure-C Wayland compositor packaged for Android 10 ARM64 as
`bin/lws` plus `lib/` (`liblws.so`, `libwayland-server.so`, `libffi.so`).
The executable has RUNPATH `$ORIGIN/../lib`; every non-Android-system
dependency is bundled. It does not need Zygone's daemon, module, app, Java,
dex, JNI, or `app_process`.

Android output is created in-process from pure C: `android_display.c` dlopens
the Android system libraries `libgui.so`, `libutils.so`, `libandroid.so` and
`libbinder_ndk.so`, calls `SurfaceComposerClient::getDefault`,
`createSurfaceChecked`, raises the root layer above the system UI with a
reconstructed Android 10 `Transaction` (`setLayer(INT_MAX-1)`, `show`,
`apply(false)`), then gets `SurfaceControl::getSurface` and presents through
the `ANativeWindow` subobject with `ANativeWindow_lock`/`unlockAndPost`. Only
bionic (`libc`, `libm`, `libdl`) is linked at build time besides the bundled
chain. See `docs/ANDROID10-ABI.md` for the verified private-ABI layout.

## Behaviour contract

- One output, one active window. Every mapped `xdg_toplevel` is fullscreen,
  undecorated, and covers the output. Clients are configured with the output
  size and `xdg_toplevel` states `activated | fullscreen`.
- Opening a new window minimizes the previously active one. Only the active
  window is visible; all others are minimized.
- `Ctrl+End` (raw evdev `KEY_LEFTCTRL`/`KEY_RIGHTCTRL` + `KEY_END`) enters
  recent tasks immediately, with no animation. It does not reach a client.
  `Esc` leaves without switching; `Ctrl+End` again leaves to the selected task.
- Recent tasks: dark `#1a1a1a` background, header clock and date, 4-column
  grid, 2 px `#b0b0b0` rules and border, per-cell circular icon + title + close
  "x" at the top right. Exact geometry follows `a.svg` at 1080x570; other
  output sizes scale with the width and fill the height with 3+ visible rows.
- Icons come from `xdg_toplevel_icon_v1` pixel buffers (prefer shm buffers
  nearest the target size). Without one, the icon is the initial letter on a
  circle whose colour follows `A~Z颜色对照.txt`. Han titles use the pinyin
  initial (`原神` -> Y, `紫薇` -> Z, `冰箱` -> B, etc., from `cjk_initial.h`).
- Clock format `%H:%M:%S`, date `%Y-%m-%d`, both from `strftime(3)` and
  updated once per second while recent tasks is shown.
- Recent tasks input:
  - Arrow keys move selection in the 4-column grid; Enter activates it.
  - Left click / touch tap on a cell enters that window.
  - Left click / touch tap on the cell's top-right "x" closes that window
    (`xdg_toplevel.close`; a 500 ms fallback removes a client that ignores it).
  - Touch drag vertically (or mouse wheel) scrolls the grid.
  - Touch dragging is a scroll; a tap is a click. Mouse click acts on press.
- `--no-output` skips Android entirely: pure headless composition at
  `--size WxH` (default 1080x570), still serving Wayland, with screenshot and
  record facilities. It must work under qemu-aarch64 with only an Android 10
  bionic linker/libc/libm/libdl sysroot.
- Default output on Android: one root process opens the input devices, binds
  the Wayland/control sockets, creates the SurfaceFlinger root layer directly
  from C, runs the compositor, and presents RGBA_8888 pixels through the
  layer's `ANativeWindow`. Root uid 0 passes Android 10's
  `callingThreadHasUnscopedSurfaceFlingerAccess` check; the layer is created
  with AOSP defaults z=0, layerStack=0, flags=0 (visible), which would sit
  below wallpaper (z=11000) and app windows (z=21000). Because Android 10
  libgui has no exported default `Transaction` constructor, `android_display.c`
  reconstructs its inline default layout (vtable + empty maps/SortedVector)
  and calls the exported `setLayer`/`show`/`apply` to put the layer at
  `INT_MAX-1`. Missing Transaction symbols fall back to z=0 with a warning; an
  `apply` failure is a startup failure.
- Only Android 10 (API 29) ARM64 is built. `make` produces
  `output/lws/{bin,lib}` and `dist/lws-v<version>-android10-arm64.tar.gz`;
  there is no 32-bit, x86, APK, jar/dex, Magisk module, or Android 11+ artifact.

## Module ownership

| Area | Files | Owner |
|---|---|---|
| Shared interfaces, CLI, sockets, evdev/control input, docs, build/CI | `src/lws.h`, `src/render.h`, `src/main.c`, `src/util.c`, `src/input.c`, `Makefile`, `.github/`, `scripts/`, `README.md` | lead |
| Wayland core, surface plumbing, windows/MRU, xdg-shell, icon, decoration, output | `src/compositor.c`, `src/surface.c`, `src/xdg.c`, `src/output.c` | core |
| Seat, keyboard/pointer/touch forwarding, keymap, focus | `src/seat.c` | seat |
| Recent-tasks state/render, text/fonts, icons, software cursor | `src/overview.c`, `src/render.c`, `src/text.c` | ui |
| Android direct output, input probe | `src/android_display.c`, `src/android_display.h`, `src/probe.c` | androidc |
| Wayland test client and integration tests | `tests/test_window.c`, `tests/run-tests.sh` | test |

Do not edit files outside your scope; ask the lead for header changes.

## Wayland globals

- `wl_compositor` v4: surfaces, regions (no-op semantics), frame callbacks,
  shm buffers only. Advertise no dmabuf and no subsurfaces.
- `wl_output` v4: geometry, mode (output size), scale 1, done, name/description.
- `wl_seat` v5: keyboard, pointer, touch; XKB keymap (`src/us.xkb`), repeat
  info 25/500. Key events are evdev codes + 8. Always advertise all three
  capabilities.
- `xdg_wm_base` v3: xdg_surface, xdg_toplevel (no popups; get_popup may create
  a no-op object or return a protocol error, see xdg.c notes). Configure
  every toplevel at output size with fullscreen/activated states.
- `xdg_toplevel_icon_manager_v1`: preferred sizes 128 and 256 followed by
  done; `add_buffer` accepts square wl_shm buffers only; copy the pixels and
  choose the closest size at render time. `set_icon` is double buffered until
  the next surface commit; reject mutations after assignment with `immutable`.
- `zxdg_decoration_manager_v1`: server-side decorations; send
  `configure(server_side)` and force server-side mode. No decorations are
  drawn because windows are fullscreen.
- `wl_shm` via `wl_display_init_shm()`; only ARGB8888/XRGB8888 are used.

## Client buffer plumbing

`wl_surface.attach` stores the buffer; `wl_surface.commit` copies a shm buffer
to a private image (converted to RGBA memory order, premultiplied), sends
`wl_buffer.release`, and applies xdg state (title, app_id, icon). The buffer
is not retained. Frame callbacks stay pending while the surface is hidden;
`lws_render_frame()` sends them when the surface is visible. Minimized clients
therefore do not spin at 60 fps. The active client's image is scaled to fill
the output; clients that honor the fullscreen configure match it 1:1.

## Recent-tasks layout (1080x570 reference)

- Background `#1a1a1a`; outer border 2 px `#b0b0b0`; header divider at y=150;
  header height = round(150 * width/1080).
- Four equal columns. Nominal row height = round(140 * width/1080). Visible
  rows = max(1, floor((height - header)/nominal_row)); actual row height fills
  the remaining height. 1080x570 gives 3 rows of 140 px.
- Header: clock 56 px monospace bold, `#f0f0f0`, centred at x=540, baseline
  105; date 18 px monospace, `#b0b0b0`, right edge x=690, baseline 130.
- Each cell (270x140 at reference): circle centre (cell_x+135, cell_y+55),
  radius 38; icon letter 28 px bold, `#222` (light `#e0e0e0` on dark K/X);
  title 18 px Noto Sans SC `#e0e0e0` centred at cell centre, baseline
  cell_y+115, ellipsized to fit; close "x" 20 px bold `#b0b0b0`, right edge
  cell_x+258, baseline cell_y+22. Cell top-right 48x48 is the close hit box.
- Content is clipped to the grid area; header and border stay fixed while the
  grid scrolls. Selection is an inset accent frame (`#5dade2`) and a faint
  light fill, so arrow-key selection is visible.
- Cells are in MRU order. The active window is first. On entering recent tasks
  the active window is selected and scroll is 0. New windows exit recent tasks.

## Input routing

- `lws_input_key`: tracks modifiers and keys_down. Ctrl+End (on initial press,
  not repeat) toggles recent tasks. In recent tasks all keys go to
  `lws_overview_key`; otherwise key events (evdev+8) go to the active client's
  `wl_keyboard` resources.
- Pointer: in recent tasks, motion/button/axis go to overview; otherwise to the
  active client. `wl_pointer.set_cursor` is ignored; Lws draws its own arrow
  after the first pointer event (unless `--no-cursor`).
- Touch: in recent tasks, touches drive scrolling/taps; otherwise they are
  forwarded to the active client. A touchscreen is not a pointer.

## Control socket (automation and tests)

`--control PATH` accepts AF_UNIX stream connections with one command per line and replies one line starting `ok` or
`err`. Commands:

```
status                         -> ok overview=0 active=0 selected=0 tasks=3 scroll=0
list                           -> ok 3 foot|hmcl|原神
key ctrl+end                   -> press+release of modifiers + key
key left|right|up|down|enter|esc|a..z|0..9|tab|space|backspace|delete
click X Y                      -> absolute pointer move + left click
move X Y                       -> absolute pointer move
scroll N                       -> wheel notches (positive down)
touch down X Y | touch move X Y | touch up
swipe X1 Y1 X2 Y2 [steps] [ms] -> touch drag
screenshot PATH                -> write current frame as PNG
exit                           -> stop compositor
```

`status` indices are positions in the MRU task list, `-1` when none. The test
client and `tests/run-tests.sh` use these commands; the control socket is also
useful for headless batch rendering.

## Testing

`tests/run-tests.sh host output/host/lws/bin/lws` runs the suite on the host
package. `tests/run-tests.sh qemu extracted/lws/bin/lws` runs the same suite on
the ARM64 package with `qemu-aarch64-static`, using `LWS_ANDROID_SYSROOT` (a
minimal Android 10 bionic sysroot with `linker64`, `libc.so`, `libm.so`,
`libdl.so`) and `--no-output --size 1080x570`. `test-window` clients connect
over the Wayland socket; the suite drives the control socket and asserts
status, screenshots (pixels), icon fallback/real icon, close, selection, Enter,
touch swipe and clock updates. Screenshots go to `tests/out/` and are uploaded
by CI.

Android default output (SurfaceFlinger/libgui) is not available in CI; CI
verifies the ABI symbol set statically against Android 10 VNDK v29 libgui.so
and runs the same package headless under the Android 10 bionic linker/libc.
