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

## Why no `SurfaceComposerClient::Transaction`?

On Android 10, `SurfaceComposerClient::Transaction()` is `= default` in the
header and the library exports only the copy constructor
(`_ZN7android21SurfaceComposerClient11TransactionC1ERKS1_`), not a default
constructor. Therefore the layer is created with AOSP defaults instead:

- `Layer` constructor (`services/surfaceflinger/Layer.cpp`, Android 10):
  `z = 0`, `layerStack = 0`, `flags = 0` (not hidden), colour alpha 1.0.
- `SurfaceFlinger::callingThreadHasUnscopedSurfaceFlingerAccess()` grants
  access to uid `AID_GRAPHICS` (1003), `AID_SYSTEM` (1000), or a caller with
  `ACCESS_SURFACE_FLINGER`. `PermissionCache::checkPermission` ends in
  `ActivityManager.checkComponentPermission`, which returns
  `PERMISSION_GRANTED` for `appId == ROOT_UID (0)` or `SYSTEM_UID` (Android 10
  `ActivityManager.java` lines 3732-3738). Root therefore gets
  `addToCurrentState == true`, and the root layer is visible without a
  transaction.
- `createSurfaceChecked` creates a BufferQueue layer (`flags = 0` ->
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
