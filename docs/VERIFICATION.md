# 验证记录（v0.3.0：标准 DRM/KMS + 嵌套 Wayland）

本页记录 Lws **v0.3.0** 的构建与测试证据。所有 Lws 编译都在 GitHub Actions 中完成，
没有在本机编译 Lws。v0.3.0 删除了 v0.2.0 的 Android SurfaceFlinger/libgui 路径，
改为标准纯 C 后端：

- **DRM/KMS**（libdrm + dumb buffers + page flip，软件合成）
- **嵌套 Wayland**（`WLR_BACKENDS=wayland` 风格；由父 Wayland 合成器提供表面与
  输入）
- **Headless**（`--no-output`）

没有任何 root 检查、`stop surfaceflinger`/composer、`libgui`/`libandroid`/`libbinder`
行为；Android 10 包也不再需要 root。

## 构建产物

- 工作流：[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)
- **Android 10 ARM64 包**（`debian:trixie` + NDK r27c）：
  `make android` → `dist/lws-v0.3.0-android10-arm64.tar.gz`
- **Linux ARM64 包**（`debian:bookworm` + `gcc-aarch64-linux-gnu`，glibc 2.36 基线）：
  `make linux` → `dist/lws-v0.3.0-linux-arm64.tar.gz`
- 两个包结构相同：
  ```
  lws/bin/lws                    AArch64 动态 ELF；RUNPATH=$ORIGIN/../lib
  lws/lib/liblws.so
  lws/lib/libwayland-server.so
  lws/lib/libwayland-client.so
  lws/lib/libdrm.so*             Android: libdrm.so；Linux: libdrm.so.2*
  lws/lib/libffi.so*             Android: libffi.so；Linux: libffi.so.8*
  ```
- 两个 build job 都运行 [`scripts/verify-package.sh`](../scripts/verify-package.sh)：
  - AArch64、动态链接、Android 包 `interpreter /system/bin/linker64` + `for Android 29`；
    Linux 包 `interpreter /lib/ld-linux-aarch64.so.1`；
  - `bin/lws` 的 `RUNPATH` 是 `$ORIGIN/../lib`，`liblws`/`libwayland-*` 是 `$ORIGIN`；
  - `bin/lws` 需要 `liblws.so`、`libwayland-server.so`、`libwayland-client.so`、
    `libdrm.so*`、`libffi.so*`；
  - 除平台 C 运行时（Android `libc/libm/libdl`；Linux glibc 的
    `libc/libm/libdl/libpthread/libgcc_s/ld-linux`）外，每个 `NEEDED` 都在 `lib/`；
  - 包内没有 `.jar/.dex/.apk/.class`，也没有 `libgui`/`libandroid`/`libutils`/
    `libbinder`。

当前发布：[v0.3.0](https://github.com/KDJCPM/Lws/releases/tag/v0.3.0)。发布 tar 及
SHA-256 见文末「发布」。

## 自动化测试：四遍完整套件

测试 job 对同一份纯 C 代码运行四遍完整 [`tests/suite.py`](../tests/suite.py)。

| 运行 | 被测二进制 | 环境 | 结果 |
|---|---|---|---|
| host headless | `output/host/lws/bin/lws` | x86-64 主机，原生 | **569 checks PASS** |
| host nested | `output/host/lws/bin/lws --backend=wayland` | 父合成器 `weston --backend=headless`（1080×570），父输入/输出经由嵌套后端 | **569 checks PASS** |
| Android 10 ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L` + Android 10 bionic sysroot（linker64/libc/libm/libdl） | **569 checks PASS** |
| Linux ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L /usr/aarch64-linux-gnu`（cross glibc） | **569 checks PASS** |

最近一次全绿运行：v0.3.0 tag 运行
[52039883014](https://github.com/KDJCPM/Lws/actions/runs/52039883014)
（提交 `180bc929b969`；build-android、build-linux、drm-smoke、test、release 全部
成功）。测试通过控制 socket 注入键盘、鼠标、触摸事件，用 Pillow 对截图逐像素断言，
覆盖：

| 编号 | 内容 |
|---|---|
| T1 | 空最近任务 1080×570 布局、背景、边框、网格、时钟/日期、无 `×`。 |
| T2 | `原神`/`hmcl`/`foot` MRU、首字母 F/H/Y 与配色、新窗口最小化旧窗口、方向键、`Enter`、`Esc`、`Ctrl+End`。 |
| T3 | `xdg_toplevel_icon_v1` 纯色/图案图标覆盖首字母；无图标回退 (`N`)；退出截图。 |
| T4 | 点击 `×` 关闭、关闭当前窗口后的选择/活动窗口、500 ms 兜底移除。 |
| T5 | 1080×300 下 6 个窗口的触摸上滑/方向键自动滚动/`Esc`/触摸点击/滚轮。 |
| T6 | 时钟每秒变化。 |
| T7 | 控制 socket `exit` 后退出码 0，`--screenshot` 写出 PNG。 |

嵌套运行使用真实 `weston --backend=headless` 作为父合成器；Lws 以
`--backend=wayland --parent-display ...` 作为 Wayland 客户端连接，父输出/输入不可
绕过。测试客户端始终连接 Lws 自己打印的子 socket。

## DRM/KMS 真实内核路径测试（CI + 本地）

CI `drm-smoke` job 在干净 Debian trixie 容器里：

1. `make host` 构建包含真实 DRM 后端的 host 包；
2. 用 QEMU `virtio-gpu-pci` + Linux 内核 + busybox initramfs 启动一个小 VM；
3. 在 VM 的 `/dev/dri/card0` 上运行 `/lws/bin/lws --drm-mode 1024x768 -v`。

CI 日志（`lws-drm-vm-log` artifact）显示：

```
lws: drm: client caps: universal planes on, atomic on
lws: drm: selected connector Virtual-1 (id 37, type 15 id 1)
lws: drm: using /dev/dri/card0: connector Virtual-1 (id 37), mode 1024x768@60, encoder 38, crtc 36
lws: drm: dumb buffer: handle 1, fb 42, pitch 4096, size 3145728
lws: drm: dumb buffer: handle 2, fb 44, pitch 4096, size 3145728
lws: drm: primary plane for CRTC 36: 32
lws: drm: atomic modeset committed: connector 37, crtc 36, primary plane 32, 0 leftover plane(s) disabled
lws: drm: initial modeset on /dev/dri/card0 via atomic KMS (connector Virtual-1, crtc 36)
lws: drm: watching DRM fd 3 in the compositor event loop
Lws 0.3.0 drm 1024x768
lws: drm: page flip queued: buffer 1 (fb 44)
lws: drm: page flip complete: buffer 1 is scanning out
LWS_EXIT=0
DRM VM test: PASS (atomic/legacy modeset + page flip + screenshot + clean exit)
```

同一测试在本地用 **Linux ARM64 包**和 aarch64 `virtio-gpu` VM 也通过（提交
`24959a4`）。这验证的是真实内核 KMS：atomic modeset、dumb buffer 创建/映射、FB
创建、primary plane 绑定、page flip 事件、截图、退出清理；不是 mock。

DRM backend 还做了去仓库的 mock libdrm 状态机测试（18 个场景）：connector/模式
选择、atomic 失败回退 legacy、page flip 失败回退 SetCrtc、AddFB→AddFB2、render
node/EBUSY/EACCES/EINVAL 诊断、present-before-attach、连续两帧在 flip 中合并且不
写正在扫描的 buffer、flip 结束后提交 staged 帧、错误尺寸拒绝、destroy 计数等。

## 嵌套 Wayland 输入转发与键盘语义（本地验证）

用三个 Lws 实例链（父 headless → 子 nested → 孙 nested）验证父→子输入转发：

- 子进入最近任务后，向**父**控制 socket 发送 `key enter`：子的 `overview` 由 1
  变回 0、活动任务恢复——证明 `wl_keyboard.key` 转发到 Lws seat；
- 向父控制 socket 发送 `click 135 210`（子网格第一个格子）：子退出最近任务并进入
  该任务——证明 `wl_pointer` enter/motion/button 转发；
- 过程中发现并修复了 Lws 的 Wayland 键盘语义偏差：`wl_keyboard.key` 必须是
  **Linux evdev scancode**（weston/wlroots/labwc 与 Wayland 规范如此，客户端自己
  +8 转 XKB），旧代码发送 `evdev+8`。v0.3.0 的 `seat.c` 输出与
  `wayland_backend.c` 输入都改为 evdev scancode；上面测试在 `24959a4` 包上通过。
  嵌套模式下从 `weston` 等标准父合成器收到按键时也不再错误地减 8。

另外在本地 aarch64 Ubuntu 容器用 Linux ARM64 包验证：

- `bin/lws --version` → `Lws 0.3.0 (24959a4a486a)`（证明 RUNPATH 找到包内库）；
- 原生 `--no-output` 截图正常；
- 在本地 `weston --backend=headless` 中 `--backend=wayland --parent-display ...`
  正常建立嵌套窗口并写出 1080×570 截图；
- 多实例链输入转发如上。

## 未能在本环境验证的部分

- **真实 Android 手机的 msm/厂商 KMS**：没有可用 card 节点（容器内只有
  renderD128，且 card0 被 device cgroup 拒绝；当前 Android 16 设备的
  SurfaceFlinger/HWC 仍持有显示）。因此 DRM backend 只在 `virtio-gpu`（QEMU）
  的真实内核 KMS 上验证；Android msm 的 dumb buffer/atomic/page flip 以及
  HWC 遗留状态清理尚未在物理 Android 面板上测试。失败时 Lws 会打印具体步骤
  （dumb/atomic/SetCrtc/pageflip；支持 legacy fallback）。
- **Android 10 包的嵌套/DRM 实际运行**：Android 包与 Linux 包同源、同一套后端；
  CI 在 qemu + Android 10 bionic 下跑的是 headless 全套件。嵌套/DRM 运行在 Linux
  ARM64 包上验证；Android 包若遇到可用父 Wayland 或空闲 DRM 节点，走同一代码。
- **父合成器为 labwc/KWin**：嵌套在 `weston` 与 Lws 父实例下验证；labwc/KWin 未在
  本环境安装。它们遵循标准 `xdg-shell`+`wl_shm`+`wl_seat`，Lws 只用这些标准接口。
- **Android 面板接管流程**：Lws 不实现“停 SurfaceFlinger/composer”；按设计由外部
  （例如 droid-drm-takeover 流程）把显示栈交给 Linux 容器/Chroot，然后以普通
  `video`/`input` 组权限运行 Linux ARM64 包。本环境没有在真机上执行该交接。
- **硬件性能**：软件合成 + dumb buffer；未测高分辨率/高刷/大动画性能。
- **限制**：单输出/单窗口、无旋转、无 dmabuf/subsurface/clipboard/IME/layer-shell/
  Xwayland、`xdg_popup` 占位、嵌套固定尺寸、evdev + 内置 US keymap（无 libinput）
  等，见 [BACKENDS.md](BACKENDS.md)。

## 发布

- Release：[v0.3.0](https://github.com/KDJCPM/Lws/releases/tag/v0.3.0)
- Tag 运行：
  [52039883014](https://github.com/KDJCPM/Lws/actions/runs/52039883014)
  （提交 `180bc929b969`）：build-android、build-linux、drm-smoke、test、release
  全部成功。
- Assets（均从 Release 下载并用 `sha256sum -c` 校验通过）：
  - `lws-v0.3.0-linux-arm64.tar.gz` — 8,401,364 字节，SHA-256
    `6b18fe9b22ee5f8733c41d80b1d63ede529372d857c6abc8c2fd71141b4cfa66`
  - `lws-v0.3.0-android10-arm64.tar.gz` — 8,388,590 字节，SHA-256
    `77e968a3931503dfbe0dd7547d254299e3fbb498d1806b09c94c491820d1de0f`
  - `SHA256SUMS`、`CHANGELOG.md`
