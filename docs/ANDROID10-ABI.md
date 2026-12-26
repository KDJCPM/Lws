# Android 10 SurfaceFlinger ABI used by Lws

Lws is pure C, so it cannot include AOSP's C++ headers or link `libgui.so` at
build time. `src/android_display.c` resolves the private Android 10 ABI at
runtime with `dlopen()`/`dlsym()` and calls the functions through the Itanium
C++ ABI (AArch64). Only Android 10's `libgui.so` (VNDK v29) was checked.

## Symbols checked

Against `platform/prebuilts/vndk/v29/arm64/arch-arm64-armv8-a/shared/vndk-core/libgui.so`
(Android 10 VNDK v29, `SONAME libgui.so`):

| Symbol | Purpose |
|---|---|
| `_ZN7android21SurfaceComposerClient10getDefaultEv` | `sp<SurfaceComposerClient>` singleton (returned via x8 sret) |
| `_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7String8EjjiPNS_2spINS_14SurfaceControlEEEjPS5_NS_13LayerMetadataE` | create the root layer; returns `status_t`, `w,h,format,flags,parent,metadata` |
| `_ZNK7android14SurfaceControl10getSurfaceEv` | `sp<Surface>` for the layer (returned via x8 sret) |
| `_ZN7android13LayerMetadataC1Ev` | default-construct empty `LayerMetadata` |
| `_ZN7android7String8C1EPKc` (from `libutils.so`) | construct layer name `String8` |

`libandroid.so` provides the C `ANativeWindow_*` functions resolved by the
same module: `ANativeWindow_acquire`, `ANativeWindow_release`,
`ANativeWindow_lock`, `ANativeWindow_unlockAndPost`.

`libbinder_ndk.so`'s `ABinderProcess_startThreadPool` is called best-effort
before creating the layer (skipped if the symbol is absent).

## Layer z-order: rebuilding `SurfaceComposerClient::Transaction`

`createSurfaceChecked` alone is not enough for a visible takeover on a booted
phone. AOSP Android 10 assigns wallpaper `z=11000` and app windows `z=21000`
(`APPLICATION_LAYER = 2`, `2*10000 + 1000`), and `LayerVector` sorts by
`layerStack`, then `z`, then sequence and draws low-to-high. A fresh root
layer has `z=0`, so it sits at the bottom behind the wallpaper and launcher.
The old Java helper explicitly called `setLayer(layer, Integer.MAX_VALUE - 1)`
and `show` in a `Transaction`, then `apply()`.

Android 10's `Transaction()` default constructor is `= default` inline and the
library exports no out-of-line default constructor. It does export the
`Transaction` vtable and every method, and the exact empty-object layout is
observable in `libgui10.so`:

- the inlined default constructor inside `SurfaceControl::destroy()`
  (`_ZN7android14SurfaceControl7destroyEv`);
- the copy constructor `Transaction(Transaction const&)`
  (`_ZN7android21SurfaceComposerClient11TransactionC1ERKS1_`);
- `Transaction::apply()` reading `mStatus` at `+0xb8`.

`android_display.c` therefore builds a 0xc0-byte `Transaction` object in
aligned storage and calls the exported methods. Layout used (VNDK v29):

| Offset | Member / action |
|---|---|
| `+0x00` | vptr = `_ZTVN7android21SurfaceComposerClient11TransactionE + 0x10` (vtable +0x10 is D1, +0x18 is D0) |
| `+0x08` | `mComposerStates`: empty libc++ `unordered_map` (zeros; `max_load_factor = 1.0f` at `+0x28`) |
| `+0x30` | `mDisplayStates`: `SortedVector<DisplayState>` (0x28 bytes); call `_ZN7android16SortedVectorImplC2Emj(this, 0x48, 0)`, then set vptr to `_ZTVN7android12SortedVectorINS_12DisplayStateEEE + 0x10` |
| `+0x58` | `mListenerCallbacks`: empty `unordered_map` (zeros; `max_load_factor = 1.0f` at `+0x78`) |
| `+0x80` | `mForceSynchronous`, `mTransactionNestCount`, `mAnimation`, `mEarlyWakeup`, `mContainsBuffer` (all zero) |
| `+0x90` | `mDesiredPresentTime = -1` |
| `+0x98` | `mInputWindowCommands` (all zero) |
| `+0xb8` | `mStatus = 0` |

Then:

1. `Transaction::setLayer(&tx, &sp<SurfaceControl>, 0x7ffffffe)` (`INT_MAX - 1`;
   same z as the old Java helper);
2. `Transaction::show(&tx, &sp<SurfaceControl>)` (clears `eLayerHidden`);
3. `Transaction::apply(&tx, false)` (asynchronous, like Zygone's Java
   `apply()`; synchronous apply can wait up to 5 s per commit in
   SurfaceFlinger while no frame is being committed);
4. destroy through the vtable's D1 entry (complete-object destructor, does not
   free the raw storage).

If any of those symbols is missing on a ROM, the raise is skipped with an
always-visible `lws: android: warning: ...` and the layer stays at `z=0`. If
`apply` returns an error, `lws_android_display_open()` fails rather than
pretending the screen was taken over. The relevant exported symbols in VNDK v29 `libgui.so`:

| Symbol | Purpose |
|---|---|
| `_ZTVN7android21SurfaceComposerClient11TransactionE` | Transaction vtable (D1 at +0x10, D0 at +0x18) |
| `_ZTVN7android12SortedVectorINS_12DisplayStateEEE` | mDisplayStates vtable |
| `_ZN7android16SortedVectorImplC2Emj` (from `libutils.so`) | construct mDisplayStates base |
| `_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi` | set z |
| `_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2spINS_14SurfaceControlEEE` | clear hidden |
| `_ZN7android21SurfaceComposerClient11Transaction5applyEb` | apply |

`Layer` defaults (AOSP Android 10 `Layer.cpp`): `z=0`, `layerStack=0`,
`flags=0`, colour alpha 1.0. Root uid 0 passes
`SurfaceFlinger::callingThreadHasUnscopedSurfaceFlingerAccess()`;
`PermissionCache::checkPermission` ends in
`ActivityManager.checkComponentPermission`, which returns
`PERMISSION_GRANTED` for `appId == ROOT_UID (0)` or `SYSTEM_UID` (Android 10
`ActivityManager.java` lines 3732-3738), so `addToCurrentState` is true.

## Binder pre-checks

Before `getDefault()`, Lws calls `AServiceManager_checkService("SurfaceFlinger")`
when `libbinder_ndk.so` exports it. A null result fails open with a clear error,
because libgui's own `ComposerService::connectLocked()` would otherwise retry
`getService("SurfaceFlinger")` forever. If `libbinder_ndk.so` or the symbol is
absent the check is skipped.

Lws also probes `/dev/binder` and `/dev/binderfs/binder` and prints an advisory
warning if neither can be opened. Android 10 `ProcessState` defaults to
`/dev/binder` and aborts if it cannot open it, but the probe is not fatal so a
ROM with a different binder path can still be attempted. `libbinder`'s
`ProcessState::self()`/`startThreadPool()` are resolved as a fallback for the
binder thread pool if `ABinderProcess_startThreadPool` is missing.

## Surface and ANativeWindow

`createSurfaceChecked` creates a BufferQueue layer (`flags = 0` ->
`eFXSurfaceBufferQueue`) with default buffer geometry `w x h` and
`PIXEL_FORMAT_RGBA_8888`; `SurfaceControl::getSurface()` returns the
`Surface` whose `ANativeWindow` subobject sits at offset 16 in Android 10
(`ANativeObjectBase<ANativeWindow, Surface, RefBase>`). Lws scans offsets
`{16, 8, 0, 24}` for the `'_wnd'` magic before using it and never calls
`ANativeWindow_setBuffersGeometry` (known to crash some vendor windows).

## Risk

This is a private, unsupported ABI. It is expected to work on AOSP-like
Android 10 builds and may break on ROMs that rewrite `libgui.so`. The module
logs which library/symbol/step failed so the failure can be diagnosed on the
device. Android 11+ changed the interface and is out of scope (Lws is built for
Android 10 / API 29 only).
