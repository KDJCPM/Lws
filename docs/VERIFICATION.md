# 验证记录

本页记录 Lws **v0.2.0（纯 C + 完整动态依赖链）** 的构建与测试证据。所有编译都在
GitHub Actions 中完成，没有在本机编译。构建 job 是干净的 `debian:trixie` 容器，
安装 openjdk（仅用于运行 `sdkmanager` 获取 NDK）、Android NDK r27c
（27.2.12479018）和 `wayland-scanner`；不再需要 Android SDK platform/build-tools
或 Java/dex 助手，也不使用 musl 或静态链接。

## 构建产物

- 工作流：[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)
- 构建命令：`make -j android dist`，产出包目录 `output/lws/` 和
  `dist/lws-v0.2.0-android10-arm64.tar.gz`：
  ```
  lws/bin/lws                 18 KB, ELF 64-bit LSB pie, ARM aarch64, Android 29, dynamic
  lws/lib/liblws.so           9.8 MB
  lws/lib/libwayland-server.so 88 KB
  lws/lib/libffi.so           91 KB
  ```
  包内没有 `.jar`、`.dex`、`.apk` 或 Java 源码；`java/`、`src/android.c`、
  `src/launcher.c`、`src/payload.c` 已全部删除。
- 构建 job 的校验步骤逐项通过：
  - `bin/lws` 是 AArch64 动态 ELF，解释器 `/system/bin/linker64`，`for Android 29`；
  - `RUNPATH` 为 **`$ORIGIN/../lib`**；`liblws.so`、`libwayland-server.so` 的
    `RUNPATH` 为 `$ORIGIN`；
  - `bin/lws` 的 `NEEDED` 为 `liblws.so`、`libwayland-server.so`、`libffi.so`、
    `libc.so`；除 `libc.so`/`libm.so`/`libdl.so` 这些 Android 系统库外，其余
    `NEEDED` 全部存在于包的 `lib/`；
  - 包内没有 jar/dex/apk；`SHA256SUMS` 自检通过。
- 当前发布：[v0.2.0](https://github.com/KDJCPM/Lws/releases/tag/v0.2.0)，
  由 tag 运行 [51969562814](https://github.com/KDJCPM/Lws/actions/runs/51969562814)
  （提交 `8b392c0de983`）的 build + test + release 三个 job 产出；发布 tar.gz
  8,228,758 字节，SHA-256 为
  `c23c175f399b555d3e1d629d7fc13cc559a6bf882349ce925c6ca743c3f95526`，与
  Release 附带的 `SHA256SUMS` 一致。下载后实测：
  `sha256sum -c` → `OK`；解包后 `qemu-aarch64-static -L <Android 10 sysroot>
  lws/bin/lws --version` → `Lws 0.2.0 (8b392c0de983)`，`--no-output
  --screenshot` 正常写出 PNG。构建/测试阶段的 `d14efe9` 产物 SHA-256 为
  `4d8d20761b3199db1faa1ac771815b0ba6b50d5d6151d49e1fe28b8f6acc9f16`
  （仅 `src/main.c` 错误提示和文档不同，包内 `LWS_GIT_REV` 因而变化）。

  ```sh
  sha256sum -c SHA256SUMS
  tar -tzf lws-v0.2.0-android10-arm64.tar.gz
  file lws/bin/lws
  readelf -d lws/bin/lws | grep -E 'RUNPATH|NEEDED'
  ```

  实测输出（从 CI artifact 解包后的 d14efe9 产物）：

  ```
  bin/lws: ELF 64-bit LSB pie executable, ARM aarch64, dynamically linked,
           interpreter /system/bin/linker64, for Android 29, stripped
  RUNPATH: [$ORIGIN/../lib]
  NEEDED:  liblws.so, libwayland-server.so, libffi.so, libc.so
  liblws.so RUNPATH [$ORIGIN]; NEEDED libwayland-server.so, libffi.so,
           libm.so, libdl.so, libc.so; SONAME liblws.so
  ```

  （Android 的 libtool 配置不版本化共享库，所以 libffi 是 `libffi.so`，不是
  `libffi.so.8`。）

## 自动化测试

测试 job 对同一份纯 C 代码跑两遍完整测试：

1. **host**：`make host` 构建 x86-64 主机版 `output/host/lws/{bin,lib}`（与 Android
   包相同的 `bin/` + `lib/` 布局和 `$ORIGIN/../lib` RUNPATH），原生运行；
2. **qemu + Android 10 bionic**：下载构建 job 的 ARM64 包，解压为
   `extracted/lws/`，用 `qemu-aarch64-static -L build/android10-sysroot` 运行
   `extracted/lws/bin/lws`。sysroot 由
   [`scripts/fetch-android10-sysroot.sh`](../scripts/fetch-android10-sysroot.sh)
   从 Google 的 Android 10 默认 ARM64 系统镜像（`arm64-v8a-29_r08.zip`）提取
   `/system/bin/linker64` 和 `/system/lib64/{libc.so,libm.so,libdl.so}`。这验证了
   真正交付的 ARM64 包在 Android 10 的 bionic linker/libc 下加载，并通过
   `$ORIGIN/../lib` 找到随包动态库；不是另一份静态构建。

最近一次通过：tag 运行
[51969562814](https://github.com/KDJCPM/Lws/actions/runs/51969562814)
（提交 `8b392c0de983`；同代码的 [51968332287](https://github.com/KDJCPM/Lws/actions/runs/51968332287)
首次验证了 Transaction z 序提升），构建、校验、host 测试、qemu 测试全部成功：

```
PASS T1 ... T7
ALL TESTS PASSED (569 checks)     # host
ALL TESTS PASSED (569 checks)     # ARM64 package under qemu + Android 10 bionic
```

测试通过控制 socket 注入键盘、鼠标和触摸事件，并用 Pillow 对截图逐像素断言。
覆盖内容：

| 编号 | 内容 |
|---|---|
| T1 | 无窗口时 `Ctrl+End` 进入最近任务：1080×570 布局、背景、边框、网格线、时钟/日期墨迹、空单元格无 `×`。 |
| T2 | 从旧到新打开 `原神`/`hmcl`/`foot`：MRU 顺序、首字母回退（F/H/Y 及配色）、新窗口最小化旧窗口、方向键选择与边界、`Enter` 切换、`Esc` 不切换、`Ctrl+End` 切到选中窗口。 |
| T3 | `xdg_toplevel_icon_v1` 的纯色/图案 128×128 图标覆盖首字母圆；无图标窗口仍用首字母 (`N`)；退出截图保持图标。 |
| T4 | 点击 `×` 关闭非当前窗口；关闭当前窗口后选择与活动窗口落到下一个；忽略 `xdg_toplevel.close` 的窗口在约 0.53 s 后被 500 ms 兜底移除，客户端仍存活。 |
| T5 | 1080×300 下 6 个窗口：触摸上滑滚动、滚动钳制、方向键自动滚动（上/下）、`Esc` 回到当前窗口、触摸点击进入指定窗口、鼠标滚轮滚动。 |
| T6 | 最近任务中的时钟区域每秒变化（`strftime` 本地时间），其余布局保持稳定。 |
| T7 | 控制 socket `exit` 后进程退出码为 0，`--screenshot` 在退出时写出可读 PNG。 |

测试截图（`tests/out/`，由 CI 上传为 `lws-test-screenshots`）中的代表帧已更新到
本文档目录（来自本次 ARM64/qemu 运行）：

- [`screenshot.png`](screenshot.png)：`原神`/`hmcl`/`foot` 的最近任务（拼音首字母 +
  配色）。
- [`screenshot-icons.png`](screenshot-icons.png)：`xdg_toplevel_icon_v1` 图案/纯色
  图标与首字母回退。
- [`screenshot-scroll.png`](screenshot-scroll.png)：1080×300 下选中第二行并自动滚动。

另外在本地用下载到的 ARM64 包（`qemu-aarch64-static -L` 加上述最小 sysroot，只
运行不编译）复核：

- `sha256sum -c SHA256SUMS` → `OK`；
- `lws --version` → `Lws 0.2.0 (8b392c0de983)`（证明 RUNPATH 找到了包内
  `liblws.so`/`libwayland-server.so`/`libffi.so`；仅靠 sysroot 里的
  linker/libc/libm/libdl 无法提供这些库）；
- `lws --no-output --size 320x200 --exit-after 1 --screenshot /tmp/lws-local.png`
  正常退出并写出 PNG；
- `readelf -d` 核对 RUNPATH/NEEDED/SONAME（见上）。

## 未能在本环境验证的部分：真机 Android 输出

CI 环境没有 Android 设备或 SurfaceFlinger，因此 **默认 Android 输出路径**
（`createSurfaceChecked` → `Transaction` 提层 → `ANativeWindow_lock`、
`wm size`、`/dev/input` 抓取与 `EVIOCGRAB`、唤醒锁）无法实跑。这部分通过以下方式
核对：

- 用 Android 10 VNDK v29 的 `libgui.so` / `libutils.so` / `libandroid.so` 核对全部符号（`readelf`）：
  `getDefault`、`createSurfaceChecked` 9 参数签名、`SurfaceControl::getSurface`、
  `LayerMetadata`/`String8` 构造、`Surface` 的 `ANativeWindow` 偏移 +16 和
  `'_wnd'` magic、`ANativeWindow_*` 在 `libandroid.so` 的导出。
- 对 `Transaction` 的 vtable（D1/D0）、内联默认构造布局（`SurfaceControl::destroy`
  内的内联构造 + 拷贝构造）、`setLayer`/`show`/`apply` 的字段偏移逐项反汇编核对；
  见 [`ANDROID10-ABI.md`](ANDROID10-ABI.md)。
- 权限：AOSP Android 10 `ActivityManager.checkComponentPermission` 对 root uid 0
  返回 `PERMISSION_GRANTED`，因此 root 进程通过 SurfaceFlinger 的
  `callingThreadHasUnscopedSurfaceFlingerAccess` 检查；`Layer` 默认 z=0 会被
  WindowManager 的壁纸（11000）/应用（21000）遮挡，所以必须用 Transaction 设
  `z=INT_MAX-1`。
- 因此首次在真机运行建议加 `-v`：应看到 `transaction: Android 10 Transaction ABI
  resolved`、`layer z-order: setLayer(2147483646) + show applied`、
  `display ready`；若失败会打印具体缺失符号/库或 `apply` 状态。

其他未验证/限制：

- **旋转**：Android 输出使用面板自然方向，不跟随系统旋转（见 README 限制）。
- **GPU 客户端 / 弹出菜单**：只支持 `wl_shm` 与全屏 toplevel；`xdg_popup` 为
  立即关闭的占位实现，未做真实弹出层。
- **厂商 ROM**：`libgui` / `Transaction` 是私有 ABI；只按 AOSP Android 10 VNDK v29
  核对，改写 ABI 的 ROM 可能失败。Transaction 符号缺失时会警告并退回 z=0；布局
  不同则无法在运行时检测。
