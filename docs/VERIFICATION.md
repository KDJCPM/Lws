# 验证记录（v0.4.0：GPU/dmabuf 直通 + 标准协议扩展）

本页记录 Lws **v0.4.0** 的构建与测试证据。v0.4.0 在 v0.3.0 的标准后端
（DRM/KMS、嵌套 Wayland、headless）之上增加：

- **嵌套 GPU/dmabuf 直通**：连接 `lws-0` 的 Vulkan/EGL/GBM 客户端不再被迫走
  llvmpipe/软件渲染；dmabuf 经父合成器零拷贝显示。
- **标准协议**：`wl_subcompositor`、`wp_viewporter`、`zwp_linux_dmabuf_v1` v3、
  `wp_presentation`、`wp_fractional_scale_manager_v1`、
  `wp_cursor_shape_manager_v1`、`wp_single_pixel_buffer_manager_v1`、
  `wp_content_type_manager_v1`、`wp_tearing_control_manager_v1`、
  `zxdg_output_manager_v1` v3、`xdg_activation_v1`。

没有 root 检查、没有 SurfaceFlinger/composer 停止、没有 `libgui`/`libandroid`/
Java；Android 10 包仍是标准无 root Wayland 合成器。

## 构建与包

- 工作流：[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)
- **Android 10 ARM64 包**（`debian:trixie` + NDK r27c）：
  `make android` → `dist/lws-v0.4.0-android10-arm64.tar.gz`
- **Linux ARM64 包**（`debian:bookworm` + `gcc-aarch64-linux-gnu`，glibc 2.36 基线）：
  `make linux` → `dist/lws-v0.4.0-linux-arm64.tar.gz`
- 包结构不变：`lws/bin/lws`（RUNPATH `$ORIGIN/../lib`）+ `lws/lib/{liblws.so,
  libwayland-server.so, libwayland-client.so, libdrm.so*, libffi.so*}`；
  无 Android 显示库/Java。
- 两个 build job 继续运行 [`scripts/verify-package.sh`](../scripts/verify-package.sh)
  检查 ELF、RUNPATH、`NEEDED`、随包依赖和禁止项。
- v0.4.0 新增的 `wl_subcompositor`、dmabuf、viewporter、presentation 等代码都在
  `liblws.so` 内，不增加新的外部依赖。`third_party` 新增的 XML 仅用于生成协议
  代码（MIT，`protocols/COPYING-wayland-protocols`）。

当前发布：[v0.4.0](https://github.com/KDJCPM/Lws/releases/tag/v0.4.0)（SHA 见文末）。

## 用户报告的问题与修复

用户环境：Termux/Android + 父 Wayland 合成器（`wayland-0`），Lws 以嵌套方式运行
（`lws-0`）。`WAYLAND_DISPLAY=lws-0 bash ../wayland vkmark` 时：

```
Device Name: llvmpipe (LLVM 21.1.8, 128 bits)   vkmark Score: 128
```

而直接连父合成器 `wayland-0` 时：

```
Device Name: Adreno (TM) 829                   vkmark Score: 10629
```

根因：v0.3.0 的 Lws 只向客户端暴露 `wl_shm`，没有 `zwp_linux_dmabuf_v1`。Mesa
Vulkan Wayland WSI 对硬件设备（`wsi_device->sw == false`）使用
`WSI_WL_BUFFER_NATIVE`，要求 compositor 提供 `zwp_linux_dmabuf_v1` **v3+**
（`wsi_common_wayland.c`：`version >= 3` 才绑定，硬件路径
`assert(display->wl_dmabuf)`）；没有它时硬件设备无法创建 Wayland swapchain，
只剩使用 `wl_shm` 的 llvmpipe 软件设备可用。

修复（v0.4.0）：

- 嵌套后端以 **v3** 绑定父合成器的 `zwp_linux_dmabuf_v1`，收集父合成器支持的
  `(format, modifier)`，并在 Lws 自己的 server 上暴露 `zwp_linux_dmabuf_v1` v3；
- 客户端 dmabuf 经父合成器再次导入为 `wl_buffer`，挂在 Lws 主表面上方的父
  `wl_subsurface`（可用父 `wp_viewporter` 缩放），零拷贝显示；
- 父 `wl_surface.frame` 驱动客户端 frame callback 与 `wp_presentation` feedback；
  父 `wl_buffer.release` 转发为客户端 `wl_buffer.release`；
- 概览/切换/最小化时隐藏 GPU 子表面，恢复 CPU canvas（概览、shm 客户端、光标）；
  退出概览后重新导入当前 dmabuf；
- wl_shm 客户端、CPU 截图/录屏、DRM/headless 行为不变；父不支持 dmabuf 时 Lws
  不暴露 dmabuf，客户端回退 `wl_shm`。

另修复了过程中发现的问题：

- `lws_surface_commit()` 之前用 `surface->image != NULL` 判断"有内容/可映射"，
  dmabuf 没有 CPU image 导致窗口不映射；新增 `surface->has_content`。
- dmabuf 被客户端重新 attach（收到 release 后复用）时没有重置 `release_sent`，
  导致后续 release 不再发送，`weston-simple-dmabuf-egl` 报
  `All buffers busy at redraw(). Server bug?`；已重置并在 `GPU pass-through`
  测试中回归。
- 嵌套 GPU 帧最初立即回 frame callback，快于父合成器释放 buffer，导致 4 个
  buffer 全部 in-flight；改为父帧回调驱动后，客户端稳定运行（5 s 无
  `All buffers busy`）。

## 自动化测试：四遍完整套件（569 项）

测试 job 对同一份纯 C 代码运行四遍完整 [`tests/suite.py`](../tests/suite.py)：

| 运行 | 被测二进制 | 环境 | 结果 |
|---|---|---|---|
| host headless | `output/host/lws/bin/lws` | x86-64 主机 | **569 checks PASS** |
| host nested | `output/host/lws/bin/lws --backend=wayland` | 父 `weston --backend=headless`（1080×570），CI 为 pixman；本地另跑过 `--renderer=gl`（dmabuf 父） | **569 checks PASS** |
| Android 10 ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L` + Android 10 bionic sysroot | **569 checks PASS** |
| Linux ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L /usr/aarch64-linux-gnu` | **569 checks PASS** |

CI 最近一次全绿：**v0.4.0 tag 运行
[52057307595](https://github.com/KDJCPM/Lws/actions/runs/52057307595)**（提交
`4e770f1f4fcc`）：build-android、build-linux、drm-smoke、test、release 全部
成功；test job 日志中 `ALL TESTS PASSED (569 checks)` 出现 4 次，协议冒烟
`protocol smoke: PASS`，Android/Linux 包测试均通过。分支运行
[52056853253](https://github.com/KDJCPM/Lws/actions/runs/52056853253) 同样全绿。

本地（aarch64 Ubuntu 24.04 容器）实跑：

- `tests/run-tests.sh host output/host/lws/bin/lws` → **ALL TESTS PASSED (569
  checks)**；
- 父 `weston --backend=headless`（pixman）嵌套 → **569 PASS**；
- 父 `weston --backend=headless --renderer=gl`（暴露 dmabuf）嵌套 → **569 PASS**
  （验证 dmabuf global 被暴露时 wl_shm 测试客户端不受影响）。

## 协议冒烟测试（CI + 本地）

[`tests/protocol-smoke.sh`](../tests/protocol-smoke.sh) 在本机与 CI 运行：

```
== protocol smoke ==
PASS globals (17 interfaces)
protocol-test: OK fractional=120 token=lws-1-1 single_pixel=1 content=1 tearing=1 cursor=1 presentation=1 clock=1 subsurf=1
PASS single-pixel + shm subsurface/viewporter (red=448000, green=32000, child at 20,30 200x160)
PASS subsurf client rendered
PASS scaler client rendered
PASS presentation client rendered
PASS simple-shm client rendered
PASS subsurfaces render (nonblack=480000/480000, unique=11448)
PASS viewporter render (red=276019, blue=190160, unique=190)
PASS presentation render (nonblack=385028/480000, unique=1066)
PASS simple-shm render (nonblack=480000/480000, unique=3269)
PASS presentation feedback timings present
protocol smoke: PASS
```

覆盖内容：

- `wayland-info`：`wl_subcompositor`、`wp_viewporter`、`wp_presentation`、
  `wp_fractional_scale_manager_v1`、`wp_cursor_shape_manager_v1`、
  `wp_single_pixel_buffer_manager_v1`、`wp_content_type_manager_v1`、
  `wp_tearing_control_manager_v1`、`zxdg_output_manager_v1`、
  `xdg_activation_v1` 等 17 个 interface（headless）；
- **[`tests/test_protocols.c`](../tests/test_protocols.c)**：
  - `wp_single_pixel_buffer_manager_v1` 1×1 红色 buffer 铺满输出；
  - `wl_subcompositor` 子表面（shm 绿色）+ `wp_viewporter`
    `set_source(0,0,100,80)` / `set_destination(200,160)`，在 (20,30) 精确渲染
    200×160 绿色；父表面红色其余区域：截图为 448000 红 + 32000 绿（=200×160）；
  - `wp_presentation` 收到 `presented`（clock id 1）；
  - `wp_fractional_scale` 收到 preferred_scale 120；
  - `wp_content_type`、`wp_tearing_control`、`wp_cursor_shape`（pointer）、
    `xdg_activation`（token done + activate）均无协议错误。
- 真实 weston 客户端：`weston-subsurfaces`（递归子表面，截图见
  [screenshot-subsurfaces.png](screenshot-subsurfaces.png)）、`weston-scaler`
  （viewporter，红/蓝像素断言见 [screenshot-scaler.png](screenshot-scaler.png)）、
  `weston-presentation-shm`（输出 timing 行 `f2p` 并截图）、
  `weston-simple-shm`；另手动运行 `weston-terminal`（xdg-shell + wl_shm）。
- 本地 `wayland-info` 在嵌套（父 weston GL）下额外显示
  `zwp_linux_dmabuf_v1 version 3`、76 个 format/modifier 组合。

## GPU/dmabuf 直通（本地真实 GL/dmabuf 父合成器）

本地环境：aarch64 Ubuntu 24.04 容器，Mesa 25.2，`/dev/dri/renderD128`（Adreno），
weston 13；父合成器用 `weston --backend=headless --renderer=gl --debug`。

### 修复前复现

- v0.3.0 Linux 包嵌套在父 weston GL 下，运行 `weston-simple-egl`：客户端
  `libEGL warning: failed to get driver name ... ZINK ... failed to create dri2
  screen`，最终使用 `wl_shm`（没有 `zwp_linux_dmabuf_v1`）。
- `vkmark` 在本地只有 llvmpipe 设备可用，软件渲染可运行（vertex 148 FPS，仅作为
  无回归冒烟）；Adreno/turnip 硬件路径见下节说明。

### 修复后

- 启动日志：
  ```
  lws: wayland: GPU dmabuf pass-through ready (76 format/modifier combinations)
  lws: dmabuf: zwp_linux_dmabuf_v1 v3 exposed (76 format/modifier combinations from parent)
  ```
- 客户端 `weston-simple-dmabuf-egl`（4 个 256×256 dmabuf，`ARGB8888`）轨迹：
  - Lws 作为父合成器客户端发出：
    `wl_subcompositor.get_subsurface`、`zwp_linux_dmabuf_v1.create_params`、
    `add`、`create_immed`、`wl_surface.attach`（GPU 子表面）、`wp_viewport`
    `set_source/set_destination`、`wl_surface.commit`；
  - 父合成器 `wl_buffer.release` → Lws 转发客户端 `wl_buffer.release`；
  - 客户端 frame callback 按父帧节奏到达；连续运行 5 s 无 `All buffers busy`。
- [`scripts/gpu-nested-test.sh`](../scripts/gpu-nested-test.sh) 自动化回归：
  ```
  PASS GPU client still alive while displaying via dmabuf
  overview: ok
  PASS parent screenshots: visible unique=66274 nonblack=117330/480000; overview unique=1077
  gpu nested test: PASS
  ```
  - “visible”截图由 **父合成器** 截取：桌面时钟/面板之下显示 GPU 客户端的多彩渐变
    dmabuf 内容（见 [screenshot-gpu.png](screenshot-gpu.png)），证明画面确实经
    父 GPU 子表面显示，而不是 Lws 的 CPU canvas（Lws 在 GPU 直通帧不渲染 CPU）；
  - 发送 `Ctrl+End` 后，GPU 子表面隐藏，父截图显示 Lws CPU 概览（见
    [screenshot-gpu-overview.png](screenshot-gpu-overview.png)），任务标题为
    `simple-dmabuf-egl`；
  - 退出概览后 GPU 画面恢复。
- 两个 GPU 客户端（先后启动两个 `weston-simple-dmabuf-egl`）测试：`Ctrl+End` →
  选择第一个 → 进入；两客户端全程存活，父截图显示第一个客户端的 GPU 画面，
  无协议错误。
- 同一测试中 Lws 主表面仍保持映射/提交（CPU canvas 位于 GPU 子表面下方），父合成器
  输入仍以 Lws toplevel 为目标；`wayland-info` 可见 dmabuf。

### 关于 Adreno Vulkan（vkmark）

本容器里 freedreno Vulkan ICD 无法初始化（`/dev/kgsl-3d0` 不可用），
`vulkaninfo`/`vkmark` 只枚举到 llvmpipe，因此**没有在本机直接复现 Adreno 上的
vkmark 硬件分数**。已做的验证是：

- 从 Mesa 源码确认硬件 Vulkan WSI 必须绑定 `zwp_linux_dmabuf_v1` v3+，且
  `create_immed`/format/modifier 路径；Lws 现在正好提供这些；
- 用同样走 dmabuf 的 `weston-simple-dmabuf-egl` 验证了
  Lws server → 父 compositor 导入 → 父 GPU 子表面显示 → release/frame 全链路；
- 用户环境（Adreno/turnip + 父合成器）需重新运行 `WAYLAND_DISPLAY=lws-0
  bash ../wayland vkmark` 确认；预期会看到 `Adreno (TM) 829` 而不是
  `llvmpipe`。若仍为 llvmpipe，请提供 Lws 启动日志（是否出现
  `GPU dmabuf pass-through ready`）和 `wayland-info` 输出。

### GPU 测试未覆盖

- 物理 Android msm 面板（与 v0.3 相同）与 Android 10 包上的 GPU 直通；
- 父合成器为 labwc/KWin（本次用 weston 13 GL 作为父）；它们同样提供 dmabuf v3+
  与 subcompositor，但未在本机安装；
- dmabuf 子表面、dmabuf feedback v4+、显式同步、DRM 后端 GPU/direct scanout；
- 物理 Adreno Vulkan（见上）。

## DRM/KMS 真实内核路径（CI）

`drm-smoke` job 在 QEMU `virtio-gpu-pci` VM 的真实 `/dev/dri/card0` 上运行 host
构建：atomic modeset、dumb buffer、page flip、截图、`LWS_EXIT=0`。v0.4.0 tag
运行（[52057307595](https://github.com/KDJCPM/Lws/actions/runs/52057307595)）
日志：

```
lws: drm: initial modeset on /dev/dri/card0 via atomic KMS (connector Virtual-1, crtc 36)
lws: drm: page flip complete: buffer 1 is scanning out
LWS_EXIT=0
DRM VM test: PASS (atomic/legacy modeset + page flip + screenshot + clean exit)
```

DRM backend 本身未改动；compositor 仅新增 dmabuf/extra 生命周期的清理。

## 本地测试环境说明与诚实边界

- 本机为 aarch64 Ubuntu 24.04 容器，有 Mesa/weston 13、`/dev/dri/renderD128`
  （无 card0）；因此可以真实运行 GL/dmabuf 父合成器、dmabuf 客户端和协议客户端，
  但不能运行物理 Android msm DRM，也不能运行 Adreno Vulkan（见上）。
- 本地 `make host` 构建了 host 版用于测试；Android/Linux ARM64 发布包仍由 CI
  交叉构建并在 qemu 中测试（v0.3.0 的 4×569 结果见上一版记录/git 历史）。
- 嵌套父合成器不是 labwc/KWin，而是 weston 13；`wl_subcompositor`、dmabuf、
  `wp_viewporter` 等均为标准协议，weston 与 wlroots/KWin 实现一致。
- `--screenshot`/`--record` 不包含父合成器直接显示的 GPU 画面，这是设计边界；
  协议测试中的像素断言因此使用 CPU/shm 画面或父合成器截图（GPU 测试）。

## 未实现/限制（v0.4.0）

- DRM/headless 后端仍为 CPU 软件合成（dumb + wl_shm），不暴露 dmabuf；无直接
  scanout。
- dmabuf 仅嵌套、仅顶层表面；无 dmabuf 子表面、dmabuf feedback、显式同步；
  CPU 截图/录屏不含 GPU 画面。
- 未实现：`wl_data_device_manager`（剪贴板/DnD）、输入法、layer-shell、Xwayland、
  pointer constraints/relative pointer、tablet-v2、output-management、screencopy、
  idle-inhibit、gamma、foreign-toplevel。
- `wl_subcompositor` 的同步子表面按立即生效处理；`wp_fractional_scale` 固定 120；
  `wp_cursor_shape` 只接受请求，光标仍是 Lws 软件箭头。
- 其余同 v0.3.0：单输出/单窗口、无旋转、嵌套固定尺寸、evdev + 内置 US keymap、
  `xdg_popup` 占位、物理 Android msm DRM 未验证、不恢复其他合成器 CRTC/FB。

## 发布

- Release：[v0.4.0](https://github.com/KDJCPM/Lws/releases/tag/v0.4.0)
- Tag 运行：
  [52057307595](https://github.com/KDJCPM/Lws/actions/runs/52057307595)
  （提交 `4e770f1f4fcc`）：build-android、build-linux、drm-smoke、test、
  release 全部成功；4×569 检查、协议冒烟、DRM VM 均通过。
- Assets（均从 Release 下载并用 `sha256sum -c` 校验通过）：
  - `lws-v0.4.0-linux-arm64.tar.gz` — 8,414,018 字节，SHA-256
    `dd143ba725901e26f76dc234eba0525d172e50f1c66edf0702bffde2ccbb4dbb`
  - `lws-v0.4.0-android10-arm64.tar.gz` — 8,401,582 字节，SHA-256
    `6adab609aafc5b43b56df8a1de4dd8e9554bd8e062bd045bef61905b16be2c11`
  - `SHA256SUMS`、`CHANGELOG.md`
- 发布资产本地复核：
  - Linux 包 `--version` → `Lws 0.4.0 (4e770f1f4fcc)`；Android 包在
    qemu + Android 10 bionic 下 → `Lws 0.4.0 (4e770f1f4fcc)`；
  - Linux 包原生 headless 截图、Android 包 qemu headless 截图正常；
  - 用 **Linux 发布包**重跑 `scripts/gpu-nested-test.sh`：PASS（父截图 visible
    unique=65728、nonblack=117086/480000；overview unique=1091）；
  - 用 **Linux 发布包**重跑 `tests/protocol-smoke.sh`：PASS（17 globals、
    single-pixel+subsurface/viewporter 精确像素、weston 客户端、presentation
    feedback）；`tests/test-protocols` 链接 host 版客户端、连接发布包 Lws。
  - 发布正文与 `CHANGELOG.md` 已更新为 v0.4.0 的 GPU/协议说明和上述 SHA。
