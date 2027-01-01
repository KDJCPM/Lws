# 验证记录（v0.13.0：P1-2 线性 dmabuf CPU/GPU z 序回退，partial）

本页记录 Lws **v0.13.0** 的构建与测试证据。v0.13.0 在 v0.12.0 的硬件光标与
v0.8.0 的 DRM 直扫基础上，为嵌套 GPU 直通增加 z 序回退：当表面树中 CPU 内容
位于 LINEAR dmabuf 之上时，移除父 GPU 子表面、把线性 dmabuf 软件导入 CPU image
并按树自底向上合成；tiled/压缩 dmabuf 不能读回，仍保留 GPU 路径。**P1-2 仍为
部分完成**：无 EGL/GBM 零拷贝混合合成；P0-2 剩余项仍未完成。

**v0.13.0 新增**：

- `lws_dmabuf_software_importable()` 判定 LINEAR RGB/YUV 与 plane 数；
  `collect_visible_dmabufs()` 按自底向上顺序追踪 CPU 内容是否位于 dmabuf 之上；
  `lws_repaint_now()` 在嵌套 GPU 后端且全部 dmabuf 可软件导入时：
  `sync_dmabufs(NULL,0)` 移除父 GPU 子表面 → `lws_surface_fallback_software()`
  物化各 dmabuf → CPU 合成；日志
  `dmabuf: CPU content above linear GPU surface; falling back to software
  composition for z-order`（限频）。
- 全屏 GPU 遮挡优化保持（CPU 仅在其下方时仍走 GPU 快路径）；DRM/headless 本来
  即 CPU 合成，不受影响；tiled/压缩 dmabuf 仍保留 GPU 路径（限制）。
- 新增 `tests/test_zorder.c`（shm 红顶 + dmabuf 绿子表面 @200,150 400x300 +
  shm 蓝子表面 @320,220 160x120，位于 dmabuf 之上）与 `tests/zorder-smoke.sh`
  （headless A → nested B → 客户端；截图断言重叠处 (400,280) 为蓝、仅 dmabuf
  处为绿）；纳入 CI test job。
- 版本 0.13.0；README/BACKENDS/DESIGN/VERIFICATION 更新。

**v0.12.0（历史）**：P0-2 硬件光标 CPU+直扫。以下保留历史数据：

**v0.12.0 新增**：

- 硬件光标双模式：`backend->update_cursor` 在 `lws_repaint_now()` 开头调用；
  DRM `drm_cursor_update()` 不再要求 `direct.active`，CPU 合成与直扫均显示
  cursor plane；`lws->hw_cursor` 抑制 canvas 软件光标；`drm_capture_prepare`
  临时清除 `hw_cursor` 让捕获叠加软件光标；`drm_present`/`drm_direct_retire`
  不再隐藏 cursor plane。
- VM 测试：`drm-scanout-smoke.sh` 对直扫客户端 control `move 256 192`（断言
  `hardware cursor shown at 255,191`）与 CPU 回退客户端 `move 768 576`（断言
  `hardware cursor shown at 767,575`）都检查 cursor plane 更新；直扫、screencopy
  像素与回退 release 继续通过。
- 版本 0.12.0；README/BACKENDS/DESIGN/VERIFICATION 更新。

**v0.11.0（历史）**：直扫硬件光标平面（partial）。**v0.10.0（历史）**：P2-1
DRM 直扫捕获合并（部分完成）。以下保留历史数据：

**v0.10.0 新增**：

- `capture_prepare` 后端钩子：`lws_capture_screenshot()` 与 `wlr-screencopy`
  `copy_frame()` 合成前调用；DRM 后端把 `st->direct` 的 LINEAR dmabuf 通过
  `lws_surface_capture_direct()` 软件物化到表面 image（不释放直扫 buffer），
  因此截图/screencopy 与直扫可见画面一致；`--screenshot` 命名/格式不变。
- `tests/test_dmabuf_direct.c` 新增 `--screencopy`：直扫与回退客户端都请求
  `wlr-screencopy`，读取四色象限并逐点断言（`SCREENCOPY OK`）；扫描脚本在 VM
  中同时检查 `direct scanout:`、`SCREENCOPY OK`、回退 release 与截图非空。
- 保留 v0.9.0 YUV 软件导入、v0.8.0 DRM 直扫/回退、v0.7.0 显式同步、v0.6.0
  dmabuf v4/feedback/父容器全部能力。

**v0.9.0（历史）**：P1-1 线性 YUV/多平面软件导入（部分完成）。以下保留历史数据：

- 软件导入（`surface_import_dmabuf_software`）：32 位 RGB 单 plane；YUYV/UYVY
  打包 4:2:2 单 plane；NV12/NV21 双平面（每 plane 独立 fd/offset/stride）；
  YUV420/YVU420/YUV422/YVU422 三平面；BT.601 limited range 转 Lws canvas；
  stride/offset/map 上限校验；`buffer_transform` 生效。
- 软件 feedback 与导入集合一致：`g_sw_formats` 12 个 LINEAR 格式；所有广告
  格式均能以正确 plane 数创建；未广告格式/modifier 在 `create_immed` 阶段报
  `invalid_wl_buffer`；软件导入拒绝时按 surface 限频记录
  `dmabuf: software import rejected ...`（不崩溃）。
- 测试：`tests/test_dmabuf_yuv.c` + `tests/dmabuf-yuv-smoke.sh`（NV12/YUYV
  四色象限截图逐点断言；12 格式 feedback 一致性；tiled modifier protocol error
  后 Lws 存活）；纳入 CI test job。
- 保留 v0.8.0 DRM 直扫/回退、v0.7.0 P0-1 显式同步、v0.6.0 dmabuf v4/feedback/
  父容器全部能力。

**v0.8.0（历史）**：P0-2 直扫/回退（部分完成）。**v0.7.0**：P0-1 显式同步。
**v0.6.0**：dmabuf v4/feedback/父容器。以下保留历史数据。

**v0.8.0 新增**：

- DRM 后端 `scanout_dmabufs`：单一全屏顶层 dmabuf（无 CPU 内容/子表面/多窗口）
  时，`drmPrimeFDToHandle` + `drmModeAddFB2` 创建 KMS FB，`drmModePageFlip`
  直接上屏；page flip 完成释放旧 buffer、signal release point、驱动
  `lws_gpu_frame_done`；显式同步 acquire 在导入前等待。
- 任一步失败（memfd/不可导入 dmabuf、FB 创建失败、page flip 失败、几何不匹配）
  时自动回退 `lws_surface_fallback_software()` + CPU 合成；CPU flip 会 retire
  正在扫描的 direct buffer，避免黑屏/UAF。
- QEMU virtio-gpu VM 实测：1024x768 **XRGB8888** virtio-gpu dmabuf 直扫成功；
  memfd dmabuf 记录 `direct scanout unavailable: cannot import dmabuf` 并回退
  CPU，客户端 buffer 被 release；ARGB8888 virtio dmabuf 的 page flip 被 KMS
  拒绝，同样走回退且正常显示。
- 新增 `tests/test_dmabuf_direct.c`、`tests/drm-scanout-smoke.sh`、
  `scripts/drm-standalone-test.sh`；`scripts/drm-vm-test.sh` 在 DRM VM 中串联
  `drm syncobj smoke` + `drm scanout smoke` + 原有 atomic/page flip/截图。
- 仍保留 v0.7.0 P0-1 显式同步与 v0.6.0 dmabuf v4/feedback/父容器能力。

**v0.7.0（历史）**：P0-1 显式同步。**v0.6.0（历史）**：dmabuf v4 feedback、
完整 dmabuf / 父链 / headless 软件父容器。以下保留历史数据。

**v0.7.0 新增**：

- `wp_linux_drm_syncobj_v1` v1：`import_timeline`、`get_surface`、acquire/release
  timeline point；timeline/surface 对象销毁与 inert 语义；完整 protocol error
  （`invalid_timeline`、`surface_exists`、`no_buffer`、`no_acquire_point`、
  `no_release_point`、`conflicting_points`、`unsupported_buffer`、`no_surface`）；
- 仅对 linux-dmabuf buffer 启用；只 attach 之外的 damage/frame commit 不改变当前
  buffer 的同步点；timeline 协议对象销毁不取消已提交点；
- 软件导入路径在拷贝前等待 acquire、拷贝后 signal release；嵌套 GPU 直通在无
  syncobj 父时等待 acquire、在父 buffer release 时 signal release；父暴露
  `wp_linux_drm_syncobj_v1` 时把 timeline fd 与点转发到父 GPU 表面；
- DRM 设备不满足 `DRM_CAP_SYNCOBJ_TIMELINE`（本容器 Adreno/msm 渲染节点）或
  父未提供时**不广告**该全局（与 wlroots 一致），隐式同步客户端无感；
- 新增 `tests/test_drm_syncobj.c` + `tests/drm-syncobj-smoke.sh`，并在 QEMU
  virtio-gpu DRM VM（`scripts/drm-vm-test.sh`）中运行：direct 软件导入 + 8 类
  protocol error + headless A → nested Lws B 父转发链。

**v0.6.0（历史）**：`zwp_linux_dmabuf_v1` v4、完整 feedback、顶层/子表面
dmabuf、父链与 headless 软件父容器。以下保留 v0.6.0 的能力与数据：

- `zwp_linux_dmabuf_v1` 从 v3 升至 **v4**；完整实现
  `zwp_linux_dmabuf_feedback_v1` 全套事件（`main_device`、`format_table`、
  `tranche_target_device`/`tranche_flags`/`tranche_formats`/`tranche_done`、
  `done`）以及 default 与 **per-surface feedback**；
- 只广告**有效显式 modifier**：`DRM_FORMAT_MOD_INVALID` 不再出现在 v4
  feedback（或 legacy v3 modifier 事件）中；旧客户端发送隐式 modifier 时兼容
  转发/尝试软件映射；
- **完整 dmabuf**：顶层与递归子表面、多 plane/每 plane 独立 fd、按表面树
  定位/裁剪缩放的父 GPU 子表面、帧回调与 release 转发、全屏 GPU 遮挡时跳过 CPU
  underlay；
- 无 GPU 父合成器时提供 linear RGB 的 **软件 dmabuf 导入**，使 Lws 在 DRM/
  headless/非 dmabuf 父环境下也能接受 dmabuf 并作为嵌套合成器的**父容器**；
- `weston → Lws A → Lws B → vkmark` 父链实测继续使用 Adreno 829 硬件渲染。

**分支策略**：`legacy` 分支保留 v0.5.0 状态（`44fc2c5`，与 `v0.5.0` tag 一致）；
`main` 承载 v0.6.0 的 dmabuf v4/feedback/父容器改造。

没有 root 检查、没有 SurfaceFlinger/composer 停止、没有 `libgui`/`libandroid`/
Java；Android 10 包仍是标准无 root Wayland 合成器。

## 构建与包

- 工作流：[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)
- **Android 10 ARM64 包**（`debian:trixie` + NDK r27c）：
  `make android` → `dist/lws-v0.13.0-android10-arm64.tar.gz`
- **Linux ARM64 包**（`debian:bookworm` + `gcc-aarch64-linux-gnu`，glibc 2.36 基线）：
  `make linux` → `dist/lws-v0.13.0-linux-arm64.tar.gz`
- 包结构不变：`lws/bin/lws`（RUNPATH `$ORIGIN/../lib`）+ `lws/lib/{liblws.so,
  libwayland-server.so, libwayland-client.so, libdrm.so*, libffi.so*}`；
  无 Android 显示库/Java。两个 build job 运行
  [`scripts/verify-package.sh`](../scripts/verify-package.sh)。
- v0.4.0/0.4.1/0.5.0/0.6.0/0.7.0/0.8.0/0.9.0/0.10.0/0.11.0/0.12.0/0.13.0 新增协议/代码都在 `liblws.so` 内，不增加外部依赖；新 XML 来自
  wayland-protocols（MIT，`protocols/COPYING-wayland-protocols`）；核心
  `wl_data_device_manager` 来自 `third_party/wayland/wayland.xml`。

当前发布：[v0.13.0](https://github.com/KDJCPM/Lws/releases/tag/v0.13.0)（SHA 见文末）。

## v0.6.0 目标与实现（dmabuf v4 feedback + 父容器）

用户要求：创建 `legacy` 分支保存当前 `main`，然后在 `main` 上把
`zwp_linux_dmabuf_v1` 从 v3 提升到 v4、加入 `zwp_linux_dmabuf_feedback_v1`
全套事件与 surface feedback、保证 modifier 有效，并支持完整 dmabuf，使 Lws
自身也能作为嵌套合成器的父容器。

实现要点（代码位于 `src/dmabuf.c`、`src/wayland_backend.c`、`src/compositor.c`、
`src/surface.c`、`src/backend.h`）：

1. **服务端 v4 + feedback**：所有后端暴露 `zwp_linux_dmabuf_v1` v4（向客户端
   最高绑定 v4；协议 XML vendored 为 v5，但 v5 仅收紧错误语义，Lws 不声明
   v5）。`get_default_feedback` 与 `get_surface_feedback` 创建
   `zwp_linux_dmabuf_feedback_v1` 对象并立即发送完整事件流；surface feedback
   在 wl_surface 销毁后变 inert 但保留到客户端 destroy；父 feedback 变化时
   `lws_dmabuf_feedback_changed()` 向所有存活反馈对象重发。
   `format_table` 使用独立匿名临时文件（每个 feedback 发送新 fd，客户端
   `mmap(PROT_READ, MAP_PRIVATE)`）。
2. **Valid modifier**：格式表/tranche 过滤 `DRM_FORMAT_MOD_INVALID` 并去重，
   只发送显式有效 modifier；确保非空 tranche 且至少一个 tranche 的
   `target_device == main_device`。v3 绑定仅收到有效 format/modifier 事件；
   v3 旧客户端（如 `weston-simple-dmabuf-egl`）发送隐式 INVALID 时兼容：
   原样转发给父合成器（由父推导有效 modifier）或尝试软件映射。
3. **父 feedback 客户端**：嵌套后端对父 `zwp_linux_dmabuf_v1` 最高绑定 v4，
   绑定后请求 default feedback，创建自身 toplevel 后请求 surface feedback，
   解析 format table、main/target device、tranche flags 与 16-bit 索引；父为
   v3 时收集 legacy 事件并合成 v4 feedback（main device 取父值或本机 render
   node）。父链 A→B 时 B 收到 A 的 v4 反馈（`parent dmabuf feedback: 38
   formats, 1 tranches, main 57984`）。
4. **完整 dmabuf**：`lws_dmabuf_buffer` 保存每 plane 独立 fd（最多 4）；
   `params.add` 校验 modifier 一致；`gpu_view_import` 按 plane 转发 fd。可见
   dmabuf 表面（顶层 + 递归子表面）由 `collect_visible_dmabufs()` 收集为
   `lws_dmabuf_view`，`sync_dmabufs()` 为每个表面创建/复用父 GPU 子表面，应用
   位置、viewport 裁剪/缩放和表面树 z 序；父帧回调按表面分发 frame callback 与
   presentation，父 buffer release 转发为客户端 release；`dmabuf_surface_gone`
   在表面释放前移除视图，避免回调 UAF。全屏 GPU 视图遮挡时跳过 CPU underlay，
   但非 dmabuf underlay 的 frame callback 仍由父帧驱动。
5. **软件 dmabuf 导入**：DRM/headless/非 dmabuf 父环境暴露
   `ARGB8888/XRGB8888/ABGR8888/XBGR8888 + LINEAR` 的 v4 feedback；提交时
   `mmap` 单 plane dmabuf，转换为 Lws `0xAABBGGRR`，应用 buffer transform，
   复制后立即 release；dimensions/stride/offset/map size 均做上限校验。
   因此 headless A 也可作为嵌套 Lws B 的父容器（B 的 dmabuf 经 A 软件导入）。
6. **测试与脚本**：`tests/test_dmabuf_feedback.c`（v4 全套事件/surface
   feedback/表索引/有效 modifier/legacy 事件为 0）、`tests/test_dmabuf_sw.c`
   （软件导入四色象限 + release）、`tests/dmabuf-feedback-smoke.sh`（headless
   软件 + headless A→B 父链 + 可选 weston GL 硬件）、
   `scripts/gpu-chain-test.sh`（weston→A→B→vkmark 硬件父链 + 概览隐藏/恢复）。

### v0.6.0 本地验证结果

环境：aarch64 Ubuntu 24.04 容器；Adreno 829 (`/dev/dri/renderD128`) + Mesa 27
turnip（Vulkan）+ 系统 Mesa 25 llvmpipe 作为 weston GL 父合成器（GL 仅用于导入
dmabuf）。

**协议/主机回归（全部通过）**：

| 测试 | 结果 |
|---|---|
| `tests/run-tests.sh host` | **569 checks PASS** |
| `tests/protocol-smoke.sh` | **25 interfaces**，全 PASS |
| `tests/compat-smoke.sh` | 剪贴板/primary/foot/grim/constraints/DnD 全 PASS，无协议错误 |
| `tests/dmabuf-feedback-smoke.sh` | headless 软件 feedback + 四色象限 + release PASS；headless A→B 父链 PASS；嵌套硬件 feedback PASS |

`tests/dmabuf-feedback-smoke.sh` 实际输出：

```
== dmabuf v4 feedback smoke ==
dmabuf-feedback-test: OK version=4 legacy=0 default(table=4 tranches=1 main=0xe280) surface(table=4 tranches=1 main=0xe280)
PASS headless software dmabuf import (800x600, quadrants correct)
PASS nested Lws parent + software dmabuf import (800x600, quadrants correct)
PASS headless software dmabuf feedback
dmabuf-feedback-test: OK version=4 legacy=0 default(table=38 tranches=1 main=0xe280) surface(table=38 tranches=1 main=0xe280)
PASS nested hardware dmabuf feedback
dmabuf feedback smoke: PASS
```

`wayland-info` 在嵌套硬件 Lws 上看到的 v4 输出（节选；38 个有效 pair，全部
LINEAR；没有 `INVALID`）：

```
interface: 'zwp_linux_dmabuf_v1',                        version:  4, name: 18
	main device: 0xE280
	tranche
		target device: 0xE280
		flags: none
		formats (fourcc) and modifiers (names):
		0x48344241 = 'AB4H'; 0x0000000000000000 = LINEAR
		...
		0x34325241 = 'AR24'; 0x0000000000000000 = LINEAR
```

headless 软件 feedback 为 4 个 LINEAR RGB 格式，main/target 同样指向本机
render node（`0xe280`）。

**真实 Adreno 829 GPU 回归（v0.6.0 最终构建）**：

| 场景 | 命令/脚本 | 结果 |
|---|---|---|
| 直接 v4 feedback 硬件直通 | `scripts/gpu-vkmark-test.sh` | Adreno 829，`FPS: 12043`，父截图 `unique=935 nonblack=48485/615600` |
| legacy implicit v3 客户端 | `scripts/gpu-nested-test.sh` | `weston-simple-dmabuf-egl` PASS；visible `unique=69632 nonblack=146969/480000`，overview `unique=1369` |
| Lws 作为父容器父链 | `scripts/gpu-chain-test.sh` | `weston → Lws A → Lws B → vkmark` PASS；Adreno 829，`FPS: 8456`；A 概览隐藏/恢复、客户端存活；父截图 visible `unique=935 nonblack=62466/615600`、overview `unique=1043`、restored `unique=935 nonblack=38060/615600` |
| headless 软件 dmabuf | 手动 `vkmark -b vertex` 连 headless | Adreno 829，`FPS: 803`；Lws 截图 `unique=219 nonblack=36999/800x600` |
| headless A → nested B → vkmark | 手动两级 Lws | Adreno 829，`FPS: 602`；A 截图 `unique=219 nonblack=36967/800x600` |
| legacy implicit 客户端两级父链 | `weston-simple-dmabuf-egl` 连 B（B 连 A，A 连 weston） | 客户端存活，无协议错误，父截图 `unique=69304 nonblack=122820/800x600` |

父链截图（`weston → A → B → vkmark`）与 headless 软件 dmabuf 截图：

| 父链 GPU 可见 | Lws A 概览（GPU 隐藏） |
|---|---|
| ![父链 GPU](screenshot-chain-visible.png) | ![父链概览](screenshot-chain-overview.png) |

| headless 软件导入 vkmark | headless A → B 四色测试图 |
|---|---|
| ![软件 dmabuf](screenshot-soft-dmabuf.png) | ![软件父链](screenshot-soft-chain.png) |

**边界**：硬件零拷贝仍要求嵌套后端 + 支持 dmabuf v3/v4 的父合成器；DRM/
headless/非 dmabuf 父只做 linear 单 plane 32-bit RGB 软件导入，不支持
tiled/压缩/YUV 或多 plane 软件导入；GPU 子表面恒在 CPU canvas 之上（CPU 内容
叠在 GPU 之上的任意 z 序不支持）；未实现 direct KMS scanout、显式同步
（`wp_linux_drm_syncobj_v1`）、客户端自定义 tranche 重排；CPU
`--screenshot`/`--record` 包含软件导入 dmabuf，但不包含父合成器直接显示的 GPU
画面。`weston-simple-dmabuf-egl` 的隐式 modifier 兼容路径会原样转发给父
合成器；v4 feedback 本身绝不广告 INVALID modifier。

## v0.13.0：P1-2 线性 dmabuf z 序回退验证

**Host（headless A → nested B → 混合 shm/dmabuf 客户端）**：

```
== dmabuf z-order fallback smoke ==
PASS z-order nested fallback (800x600, blue child above dmabuf)
z-order smoke: PASS
```

- A：headless Lws（dv4 软件 feedback + subcompositor，800x600）；B：nested Lws
  绑定 A 的 dmabuf v4（`GPU dmabuf pass-through ready`）。
- 客户端：红色 shm 顶层（800x600）、绿色 dmabuf 子表面（400x300 @200,150）、
  蓝色 shm 子表面（160x120 @320,220，创建顺序在 dmabuf 之后 = 在其上）。
- 旧行为：B 的 GPU 子表面在 A 中位于 B 顶层 shm 之上 → 重叠区域 (400,280) 为
  绿；新行为：B 检测 CPU 内容在 dmabuf 之上，记录
  `falling back to software composition for z-order`，移除父 GPU 子表面并软件
  合成 → 截图 (50,50) 红、(250,180) 绿、(400,280) **蓝**、(560,400) 绿，
  全部断言通过；A/B 日志无协议错误。
- 回归：`gpu-chain-test.sh`（weston→A→B→vkmark）PASS（Adreno 829，8277 FPS，
  overview/restore 正常）；说明全屏 GPU 遮挡快路径未被 z 序回退影响。
- Host 套件：569 checks PASS、25 interfaces、compat PASS、dmabuf feedback
  （`table=12`）PASS、YUV smoke PASS；CI 新增 z-order smoke 步骤。

**P1-2 未完成/边界**：

- 仅 LINEAR RGB/YUV dmabuf 可软件回退；tiled/压缩 dmabuf 不能读回，仍保留
  “GPU 子表面在 CPU 之上”的旧行为（文档已明确）。
- 回退为 CPU 软件合成（非零拷贝）；未实现基于 EGL/GBM 的任意 GPU/CPU 交错
  零拷贝合成。
- P0-2 剩余：libinput/libseat、多输出/热插拔、VT switch、每输出变换；P2-1
  父链 GPU 直显捕获/多输出捕获/`--record` 直扫帧；P1-1 tiled/压缩零拷贝；
  P2-2 判定不实现。

## v0.12.0：P0-2 硬件光标双模式验证

**QEMU virtio-gpu VM**（`tests/drm-scanout-smoke.sh`）：

```
=== DRM VM: scanout smoke ===
SCANOUT_EXIT=0
== drm scanout smoke ==
-- direct scanout (virtio-gpu dmabuf)
dmabuf-direct-test: READY mode=virtio-gpu released=0
-- CPU fallback (memfd dmabuf, KMS cannot import)
dmabuf-direct-test: READY mode=memfd released=1
drm scanout smoke: PASS (direct KMS scanout + hardware cursor + screencopy merge + CPU fallback; screenshot 31971 bytes)
```

- 直扫模式：control `move 256 192` → 日志 `hardware cursor shown at 255,191`；
  `drmModeSetCursor2`/`drmModeMoveCursor` 成功；screencopy 仍 `SCREENCOPY OK`。
- CPU 回退模式：control `move 768 576` → 日志 `hardware cursor shown at 767,575`；
  说明常规 CPU 合成下 cursor plane 也随指针更新（此前仅直扫模式）；
  `SCREENCOPY OK mode=memfd` 且 `released=1`。
- 捕获：`capture_prepare` 临时清除 `hw_cursor` 并叠加软件光标，因此直扫/回退
  的 screencopy 均包含可见指针；cursor plane 本身不参与 screencopy。
- DRM Lws 正常 `LWS_EXIT=0`；syncobj smoke + A→B 父链继续通过。

**Host 回归**：569 checks PASS、25 interfaces、compat PASS、dmabuf feedback
（`table=12`）PASS、YUV smoke PASS；Adreno 829 vkmark PASS（本次运行 5.1k/3.9k
FPS，较此前 11-14k 低，嵌套路径未改动，疑似环境/GPU 波动；不以该次数据作
性能结论）。

**未完成（P0-2 及之后）**：libinput/libseat、多 connector/多输出、热插拔、
VT switch、每输出缩放/旋转；无 overlay/EGL；直扫仅单顶层 LINEAR dmabuf；
P1-2 任意 z 序、P1-1 tiled/压缩零拷贝、P2-1 父链 GPU 直显捕获/多输出捕获/
`--record` 直扫帧未实现；P2-2 判定不实现。

## v0.11.0：P0-2 硬件光标平面验证

**QEMU virtio-gpu VM**（`tests/drm-scanout-smoke.sh`）：

```
=== DRM VM: scanout smoke ===
SCANOUT_EXIT=0
== drm scanout smoke ==
-- direct scanout (virtio-gpu dmabuf)
dmabuf-direct-test: READY mode=virtio-gpu released=0
-- CPU fallback (memfd dmabuf, KMS cannot import)
dmabuf-direct-test: READY mode=memfd released=1
drm scanout smoke: PASS (direct KMS scanout + hardware cursor + screencopy merge + CPU fallback; screenshot 31985 bytes)
```

- VM `wayland-info` 之外通过 `/tmp/planeprobe` 确认 virtio-gpu 有 cursor plane
  （type=2，ARGB8888）；Lws 启动日志出现 `hardware cursor plane: 64x64 ARGB8888`。
- 直扫客户端通过 control socket `move 256 192` 移动指针；Lws verbose 日志出现
  `hardware cursor shown at 255,191`（hotspot 1,1）→ `drmModeSetCursor2` +
  `drmModeMoveCursor` 成功；随后 screencopy 仍读回四色象限
  （`SCREENCOPY OK mode=virtio-gpu`），回退客户端亦 `SCREENCOPY OK` 且
  `released=1`，DRM Lws 正常退出。
- 光标位图由 `lws_cursor_bitmap()` 复用软件光标多边形绘制（白色填充、黑色描边、
  4x4 超采样），DRM 写入时 R/B 交换为 KMS ARGB8888；大小 64x64，hotspot=(1,1)。
- 隐藏条件：CPU present（`drm_present` 开始）、overview、`--no-cursor`、
  pointer lock、直扫 retire/销毁；此时 canvas 软件光标接管。

**Host 回归**：569 checks PASS、25 interfaces、compat PASS、dmabuf feedback
（`table=12`）PASS、YUV smoke PASS；Adreno 829 vkmark 11810 FPS（隐式路径）。

**未完成（P0-2 及之后）**：

- CPU 合成模式的硬件光标未实现（仍画进 CPU canvas；仅 direct scanout 用 cursor
  plane）；无 overlay/EGL 合成。
- libinput/libseat、多 connector/多输出、热插拔、VT switch、每输出缩放/旋转仍未
  实现；直扫仅单顶层 LINEAR dmabuf；P1-2 任意 z 序未实现；P2-1 父链 GPU 直显
  捕获/多输出捕获/`--record` 直扫帧未实现；P1-1 tiled/压缩零拷贝未实现。
- 未在真实独立 GPU 上验证 cursor plane 与直扫组合；VM virtio-gpu 已验证
  cursor plane 初始化与移动。

## v0.10.0：P2-1 DRM 直扫捕获合并验证

**QEMU virtio-gpu VM**（`scripts/drm-vm-test.sh` 中 `tests/drm-scanout-smoke.sh`）：

```
=== DRM VM: scanout smoke ===
SCANOUT_EXIT=0
== drm scanout smoke ==
-- direct scanout (virtio-gpu dmabuf)
dmabuf-direct-test: READY mode=virtio-gpu released=0
-- CPU fallback (memfd dmabuf, KMS cannot import)
dmabuf-direct-test: READY mode=memfd released=1
drm scanout smoke: PASS (direct KMS scanout + screencopy merge + CPU fallback; screenshot 31707 bytes)
```

脚本对直扫与回退两个客户端分别断言：
- Lws 日志 `direct scanout:`（virtio-gpu XRGB8888 1024x768 dmabuf）与
  `direct scanout unavailable: cannot import dmabuf`（memfd → CPU 回退）；
- 直扫客户端 `wlr-screencopy` 读取 1024x768 输出，四色象限（红/绿/蓝/白）逐点
  正确，日志 `SCREENCOPY OK mode=virtio-gpu`；这证明 `capture_prepare` 把直扫
  内容合并进了捕获结果（此前该路径会得到空白/CPU 旧画面）；
- CPU 回退客户端 `SCREENCOPY OK mode=memfd` 且 `released=1`；
- 回退后 DRM 仍正常 atomic modeset/page flip/退出。
- `--record`（1 fps）：direct 客户端在场时录制的 `frame-000000.png` 为
  31,714 字节（空白/纯 CPU 帧会压缩到几 KB），脚本断言 `> 10000` 字节；说明
  `lws_capture_screenshot()` → `capture_prepare` 的直扫合并同样作用于 record
  路径（v0.13.0 的 VM 运行中验证）。

**Host 回归**：569 checks PASS、25 interfaces、compat PASS、dmabuf feedback
（`table=12`）PASS、YUV smoke PASS；Adreno 829 隐式路径未受捕获改动影响
（v0.9.0 基线 vkmark 12426 / chain 9010 FPS）。

**P2-1 未完成项（如实记录）**：

- 父链 `weston → Lws A → Lws B → GPU` 中由父合成器直接显示的 GPU 内容仍不在
  Lws 的截图/screencopy 中；没有可移植的父回读路径（父可能不提供 screencopy，
  tiled/压缩 dmabuf 也不能软件读取）。
- 多输出捕获未实现（当前单输出/单 CRTC，不存在按输出或合并语义）。
- `--record` 已通过 `lws_capture_screenshot()` 合并 DRM 直扫 LINEAR 内容
  （VM 验证 frame-000000.png 31,714 字节）；overview/隐藏后捕获 CPU 合成结果。
- 未在真实独立 GPU 上验证直扫 + 高清视频捕获性能；VM 用 1024x768 四色象限。
- P0-2 剩余（libinput/libseat、多输出/热插拔、VT switch、硬件光标）与 P1-2
  任意 z 序仍未完成。

## v0.9.0：P1-1 YUV/多平面软件导入验证

**Host 回归 + 新测试**：

| 测试 | 结果 |
|---|---|
| `tests/run-tests.sh host` | **569 PASS** |
| `tests/protocol-smoke.sh` | **25 interfaces PASS** |
| `tests/compat-smoke.sh` | PASS |
| `tests/dmabuf-feedback-smoke.sh` | PASS；headless 软件 feedback `table=12`（原 4），嵌套硬件仍 `table=38` |
| `tests/dmabuf-yuv-smoke.sh` | **PASS**（详见下） |
| `scripts/gpu-vkmark-test.sh` | PASS，Adreno 829，**12426 FPS** |
| `scripts/gpu-chain-test.sh` | PASS，weston→A→B→vkmark，**9010 FPS**；overview/restore 正常 |

`tests/dmabuf-yuv-smoke.sh` 实际输出：

```
== dmabuf YUV software import smoke ==
PASS nv12 software import (800x600, BT.601 quadrants correct)
dmabuf-yuv-test: READY format=nv12 feedback=12
dmabuf-yuv-test: OK format=nv12
PASS yuyv software import (800x600, BT.601 quadrants correct)
dmabuf-yuv-test: READY format=yuyv feedback=12
dmabuf-yuv-test: OK format=yuyv
[destroyed object]: error 7: could not create dmabuf wl_buffer
dmabuf-yuv-test: unsupported-format protocol error OK
dmabuf YUV smoke: PASS (NV12 + YUYV quadrants, 12-format feedback consistency, unsupported-modifier error)
```

- headless Lws 800x600 的 default/surface feedback 均为 `table=12`（4 RGB +
  8 YUV，全部 LINEAR、无 INVALID、无重复）；客户端遍历每个广告格式，以正确
  plane 数（RGB/YUYV=1、NV12/NV21=2、YUV420/422=3）调用 `create_immed`，全部
  成功 → feedback 与实际接受能力一致；
- NV12（2 个独立 memfd plane）与 YUYV（打包 1 plane）全屏 buffer 的 BT.601
  四色象限经 Lws 截图逐点断言：红/绿/蓝/白均正确（容忍压缩/舍入）；转换代码
  位于 `src/surface.c`，无 GPU 驱动硬编码；
- 未广告的 tiled modifier（`0x0100000000000001`）`create_immed` 触发
  `invalid_wl_buffer` protocol error，仅断开该客户端；Lws 继续存活并可退出；
- 软件拒绝日志路径：未支持格式/modifier 的 attach 会在 `src/surface.c` 以
  `dmabuf: software import rejected ...` 限频记录（tiled 在创建阶段已先拒绝，
  该日志用于 legacy/隐式或软件不支持但协议接受的组合）。

**未完成（P1-1 及之后）**：

- tiled/压缩 modifier 的“支持的 modifier 零拷贝”未实现；当前是明确拒绝 + 日志，
  无对应 GPU 驱动能力表查询（不硬编码驱动，仅 LINEAR RGB/YUV 软件支持）。
- `wp_linux_dmabuf_feedback_v1` 软件 tranche 精确反映 12 个 LINEAR 格式；硬件
  仍转发父 feedback（38 格式），不做驱动能力探测。
- P0-2 剩余：libinput/libseat、多输出/热插拔、VT switch、硬件光标、每输出
  变换；P1-2 任意 z 序、P2-1 捕获合并未实现；P2-2 判定不实现。
- 未做真实视频客户端（mpv/GStreamer）端到端测试；BT.601 limited range 与
  NV12/YUYV 已通过确定性客户端与截图验证。

## v0.8.0：P0-2 DRM direct scanout / 回退验证

环境：aarch64 容器无可用 KMS card（仅 Adreno renderD128，无 syncobj）；真实
DRM/KMS 验证在 QEMU virtio-gpu VM（`scripts/drm-vm-test.sh`）中完成。

**QEMU virtio-gpu VM**（`tests/drm-scanout-smoke.sh` + `tests/drm-syncobj-smoke.sh`）：

```
=== DRM VM: syncobj smoke ===
... basic/repeat/destroy-timeline + 8 protocol errors + A->B chain ...
drm syncobj smoke: PASS ...
drm syncobj smoke: PASS chain ...
=== DRM VM: scanout smoke ===
SCANOUT_EXIT=0
== drm scanout smoke ==
-- direct scanout (virtio-gpu dmabuf)
dmabuf-direct-test: READY mode=virtio-gpu released=0
-- CPU fallback (memfd dmabuf, KMS cannot import)
dmabuf-direct-test: READY mode=memfd released=1
drm scanout smoke: PASS (direct KMS scanout + CPU fallback; screenshot 31707 bytes)
=== DRM VM: lws ===
... atomic modeset, page flip, LWS_EXIT=0, /tmp/drm.png 31707 bytes ...
DRM VM test: PASS (atomic/legacy modeset + page flip + screenshot + clean exit + syncobj smoke + scanout smoke)
```

说明：direct 客户端 `released=0` 是因为严格语义下 buffer 仍在 primary plane
扫描，直到被替换/退出才 release（backend 持有引用并 signal release point）；
fallback 客户端 `released=1` 证明软件导入后按预期释放。Lws 日志包含
`direct scanout: 1024x768 format 0x34325258 ...` 和
`direct scanout unavailable: cannot import dmabuf ...; falling back to CPU
composition`；VM 内核日志无 virtio-gpu 错误。ARGB8888 尝试被 page flip EINVAL
拒绝后回退 CPU（额外覆盖失败回退），随后 XRGB8888 直扫成功。之后常规 DRM Lws
仍取得 master、atomic modeset、page flip、退出截图 31,707 字节。

**Host 回归（v0.8.0 改动后）**：

| 测试 | 结果 |
|---|---|
| `tests/run-tests.sh host` | **569 PASS** |
| `tests/protocol-smoke.sh` | **25 interfaces PASS** |
| `tests/compat-smoke.sh` | PASS |
| `tests/dmabuf-feedback-smoke.sh` | PASS |
| `scripts/gpu-vkmark-test.sh`（Adreno 829） | PASS，**14348 FPS** |
| `scripts/gpu-chain-test.sh`（weston→A→B→vkmark） | PASS，Adreno 829，6364 FPS；overview/restore 正常 |
| `scripts/drm-vm-test.sh` | PASS，含 syncobj smoke + scanout smoke |

**P0-2 未完成项（如实记录，不宣称 P0 全部完成）**：

- 未采用 libinput/libseat：仍为直接 open DRM card + `drmSetMaster` + 现有
  `/dev/input` evdev/内置 US keymap；无 logind/seat 集成。
- 仅单 connector/单 CRTC/单输出；无多输出枚举、无热插拔监控。
- 无 VT switch 暂停/恢复（DRM master 丢失不自动重新获取）。
- 无硬件光标平面；direct scanout 期间软件光标不显示。
- 无每输出独立缩放/旋转；无 EGL/GL 合成器；多窗口/遮挡/overview 仍走 CPU。
- 未在真实独立 GPU 上做 vkmark 全屏直扫帧率对比（容器无 card 节点）；VM 只
  验证了直扫路径与回退正确性，无 GPU 合成帧率对照。
- P1-1（多 plane/YUV 软件导入、modifier 校验）、P1-2（任意 GPU/CPU z 序）、
  P2-1（GPU 直显捕获合并）未实现；P2-2 判定收益不足，不实现（仅转发父反馈）。

## v0.7.0：P0-1 显式同步验证

环境：aarch64 Ubuntu 24.04 容器。Adreno 829 的 `/dev/dri/renderD128` 不支持
timeline syncobj（`DRM_CAP_SYNCOBJ_TIMELINE=0`、`drmSyncobjCreate` 返回 `EOPNOTSUPP`），
因此显式同步的协议/软件/父链验证在 **QEMU virtio-gpu VM** 中完成（VM 的 card0
支持 timeline syncobj）；本地真实 GPU 路径仍回归隐式同步的 vkmark/EGL/父链。

**本地（host）回归**：

| 测试 | 结果 |
|---|---|
| `tests/run-tests.sh host` | **569 checks PASS** |
| `tests/protocol-smoke.sh` | **25 interfaces PASS**（宿主机无 syncobj，按预期不出现第 26 个） |
| `tests/compat-smoke.sh` | PASS |
| `tests/dmabuf-feedback-smoke.sh` | PASS（headless 软件/父链/硬件 feedback） |
| `tests/drm-syncobj-smoke.sh` | **SKIP**（renderD128 无 timeline syncobj），日志明确打印 `wp_linux_drm_syncobj_v1 not advertised` |
| `scripts/gpu-vkmark-test.sh` / `gpu-nested-test.sh` / `gpu-chain-test.sh` | 见 v0.6.0 基线，v0.7.0 回归通过（隐式同步不变） |

**QEMU virtio-gpu DRM VM**（`scripts/drm-vm-test.sh`，VM 内运行
`tests/drm-syncobj-smoke.sh`，同时验证 DRM atomic/page flip/截图）：

```
== drm syncobj smoke ==
probe: DRM_CAP_SYNCOBJ_TIMELINE=1 create=1
-- basic
drm-syncobj-test: basic OK (wait_ms=720)
-- repeat-import
drm-syncobj-test: repeat-import OK (wait_ms=551)
-- destroy-timeline
drm-syncobj-test: destroy-timeline OK (wait_ms=384)
-- invalid-timeline
wp_linux_drm_syncobj_manager_v1#8: error 1: failed to import drm_syncobj timeline
drm-syncobj-test: invalid-timeline OK (protocol error)
-- surface-exists
... error 0: wp_linux_drm_syncobj_surface_v1 already created for this surface
-- no-buffer
... error 3: acquire point set but no buffer attached
-- no-acquire
... error 4: buffer attached but no acquire point set
-- no-release
... error 5: buffer attached but no release point set
-- conflicting
... error 6: acquire and release points conflict
-- unsupported
... error 2: only linux-dmabuf buffers support explicit synchronization
-- no-surface
... error 1: the associated wl_surface was destroyed
== drm syncobj smoke: parent chain ==
drm-syncobj-test: basic OK (wait_ms=5)
drm syncobj smoke: PASS (basic/repeat/destroy-timeline + 8 protocol errors; screenshot 19598 bytes)
drm syncobj smoke: PASS chain (A -> B -> client; parent forward; screenshot 19598 bytes)
```

- `basic` 的 acquire point 由线程延迟 350 ms signal；Lws 在软件导入前等待，
  客户端 commit roundtrip 实测 `wait_ms≈720 ms`（包含连接/configure 噪声，
  `>= 250 ms` 断言通过），随后 release point 被 Lws signal；
- `repeat-import` 用两个独立 `wp_linux_drm_syncobj_timeline_v1` 对象分别设置
  acquire/release；`destroy-timeline` 在 commit 前销毁 timeline 协议对象，已提交
  点仍有效；
- 8 类 protocol error 各自只断开对应客户端；之后 Lws 仍存活，SIGTERM 退出截图
  19,598 字节非空；
- 父链：headless Lws A 作为父（card0 syncobj + dmabuf v4 软件 + subcompositor）
  → nested Lws B（绑定 A 的 syncobj 并转发）→ 同步客户端；B 日志确认
  `parent explicit sync available`，A 的软件导入路径等待 acquire/signal release，
  客户端 `basic OK`、A 退出截图非空，A/B 日志均无 `error in client communication`；
- VM 内 DRM Lws 随后仍可取得 master、atomic modeset、page flip、`LWS_EXIT=0`、
  截图 31,707 字节。

**未验证/边界**：本容器没有可用的、同时支持 timeline syncobj 与 GPU 的 DRM
card 节点，因此未做“Mesa 27/Vulkan 显式同步 + 真实 GPU”的实测；协议、软件导入
与 A→B 父转发在 virtio-gpu VM 已实测。Adreno/msm 不支持 timeline syncobj 时
Lws 按 wlroots 规则不广告全局，客户端回退隐式同步；`vkmark`/EGL 旧隐式 fence
路径回归通过。父转发在父为 Lws（VM 内 A）时验证；weston 13 不提供新 syncobj
协议，因此本地 weston 父链走“父 buffer release 桥接”的隐式路径。

## 用户报告的问题与修复

用户环境：Android/Termux + 父 Wayland 合成器（`wayland-0`，经 `../wayland` 脚本
加载 Adreno/KGSL 环境），Lws 以嵌套方式运行（`lws-0`）。
`WAYLAND_DISPLAY=lws-0 bash ../wayland vkmark` 时：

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
只剩使用 `wl_shm` 的 llvmpipe 设备可用。

v0.4.0 的修复：

- 嵌套后端以 **v3** 绑定父合成器的 `zwp_linux_dmabuf_v1`，收集父合成器支持的
  `(format, modifier)`，并在 Lws 自己的 server 上暴露 `zwp_linux_dmabuf_v1` v3；
- 客户端 dmabuf 经父合成器再次导入为 `wl_buffer`，挂在 Lws 主表面上方的父
  `wl_subsurface`（可用父 `wp_viewporter` 缩放），零拷贝显示；
- 父 `wl_surface.frame` 驱动客户端 frame callback 与 `wp_presentation` feedback；
  父 `wl_buffer.release` 转发为客户端 `wl_buffer.release`；
- 概览/切换/最小化时隐藏 GPU 子表面，恢复 CPU canvas；退出概览后重新导入当前
  dmabuf；
- 父不支持 dmabuf 时 Lws 不暴露 dmabuf，客户端回退 `wl_shm`；DRM/headless 不变。

v0.4.0 还修复了：`surface->image` 被误用作“有内容/可映射”导致 dmabuf 窗口不
映射（新增 `surface->has_content`）；复用 buffer 后 `release_sent` 未重置导致
`All buffers busy`；frame callback 过快导致 buffer 全部 in-flight（改为父帧回调
驱动）。

**v0.4.1 修复（真实 Adreno 测试发现）**：`zwp_linux_buffer_params_v1.create_immed`
成功后被 Lws server 提前销毁，而客户端（Mesa WSI）按协议在 `create_immed` 后
立即发送 `params.destroy()`，导致 Lws 报 `invalid object 23`、`vkmark` 得到
`ErrorOutOfDateKHR`。修复为：`create` 与 `create_immed` 的 params 对象都保留到
客户端 `destroy` 再释放。`weston-simple-dmabuf-egl` 走的是传统 `create` 路径，
所以 v0.4.0 的本地 GPU 脚本没有暴露该问题；`scripts/gpu-vkmark-test.sh` 现在
覆盖 `create_immed` 路径。

**v0.5.0 用户报告与修复**：`WAYLAND_DISPLAY=.../lws-0 foot` 报
`err: wayland.c:1853: no clipboard available (wl_data_device_manager not implemented by server)`。
新增 `src/data_device.c`（`wl_data_device_manager` v3 + primary selection）后该
错误消失（foot 仅剩未实现 text-input 的 IME 提示）。实现过程中修复了两个真实
互操作问题：

1. `wl_data_offer` 的 `data_offer`/`enter` 事件必须先于 `wl_data_offer.offer`；
   否则 `wl-paste` 会把未知对象的事件丢弃甚至崩溃。
2. 转发 `wl_data_offer.receive` 的 fd 时，服务端必须关闭请求 fd（libwayland 会
   为出站事件 dup 一个）；不关闭会让 Lws 持有管道写端，`wl-paste`/`cat` 永远
   等不到 EOF 而挂起。
3. `foot` 退出时先销毁 `wl_surface` 再销毁 `wp_viewport`；按 viewporter 协议，
   合成器必须保留 `wp_viewport` 对象直到客户端 destroy（此前 Lws 提前销毁，
   foot 报 `invalid object 23`）。现在 surface 销毁只解除关联，后续请求报
   `no_surface`。
4. 选区 offer 按协议跟随键盘焦点发送；`wl-clipboard` 的 `wl-paste` 会创建临时
   popup 面取得焦点，因此不能向未聚焦客户端提前发送 selection。

## 自动化测试：四遍完整套件（569 项）

测试 job 对同一份纯 C 代码运行四遍完整 [`tests/suite.py`](../tests/suite.py)：

| 运行 | 被测二进制 | 环境 | 结果 |
|---|---|---|---|
| host headless | `output/host/lws/bin/lws` | x86-64 主机 | **569 checks PASS** |
| host nested | `output/host/lws/bin/lws --backend=wayland` | 父 `weston --backend=headless`（1080×570），CI 无 GPU；本地另跑过 `--renderer=gl`（dmabuf 父） | **569 checks PASS** |
| Android 10 ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L` + Android 10 bionic sysroot | **569 checks PASS** |
| Linux ARM64 包 | 解压的 `lws/bin/lws` | `qemu-aarch64-static -L /usr/aarch64-linux-gnu` | **569 checks PASS** |

本地（aarch64 Ubuntu 24.04 容器）v0.4.0 阶段实跑：host headless **569 PASS**；
父 weston headless（pixman）嵌套 **569 PASS**；父 weston GL（暴露 dmabuf）嵌套
**569 PASS**（dmabuf global 被暴露时 wl_shm 测试客户端不受影响）。v0.4.1 的
改动仅在 `src/dmabuf.c` 的 `create_immed` 参数对象生命周期，不涉及 569 套件路径；
CI 会重新跑四遍。

CI 最近一次全绿：**v0.5.0 tag 运行
[52072397787](https://github.com/KDJCPM/Lws/actions/runs/52072397787)**
（提交 `5ae59c2d989d`）：build-android、build-linux、drm-smoke、test、release
全部成功；test job 日志中 `ALL TESTS PASSED (569 checks)` 出现 4 次，协议冒烟
`protocol smoke: PASS`、桌面兼容冒烟 `compat smoke: PASS`，Android/Linux 包测试
通过。此前修复兼容冒烟 grep 的 main 运行
[52071986248](https://github.com/KDJCPM/Lws/actions/runs/52071986248) 也全绿；
首次 main 运行 [52071323866](https://github.com/KDJCPM/Lws/actions/runs/52071323866)
在 compat 阶段失败：Debian trixie 的 weston 客户端 `WAYLAND_DEBUG` 输出对象格式为
`#`（本地 Ubuntu 为 `@`），而断言只匹配 `@`；实际 `confined()`/`locked()`/
`relative_motion()` 事件都已出现。已改为匹配 `[@#]`。

## 协议冒烟测试（CI + 本地）

[`tests/protocol-smoke.sh`](../tests/protocol-smoke.sh) 在本机与 CI 运行：

```
== protocol smoke ==
PASS globals (25 interfaces)
protocol-test: OK fractional=120 token=lws-1-1 single_pixel=1 content=1 tearing=1 cursor=1 presentation=1 clock=1 subsurf=1
protocol-test: READY inhibit=1 idle=1
protocol-test: RELEASED key1=1
protocol-test: INHIBIT_OK key1=1 key2=0 leave=1 idle=1
PASS single-pixel + shm subsurface/viewporter (red=448000, green=32000, child at 20,30 200x160)
PASS subsurf client rendered
PASS scaler client rendered
PASS presentation client rendered
PASS simple-shm client rendered
PASS subsurfaces render (nonblack=480000/480000, unique=4215)
PASS viewporter render (red=276019, blue=190160, unique=190)
PASS presentation render (nonblack=384971/480000, unique=1578)
PASS simple-shm render (nonblack=480000/480000, unique=3269)
PASS presentation feedback timings present
protocol smoke: PASS
```

覆盖：

- `wayland-info`：`wl_subcompositor`、`wp_viewporter`、`wp_presentation`、
  `wp_fractional_scale_manager_v1`、`wp_cursor_shape_manager_v1`、
  `wp_single_pixel_buffer_manager_v1`、`wp_content_type_manager_v1`、
  `wp_tearing_control_manager_v1`、`zxdg_output_manager_v1`、
  `xdg_activation_v1`、`wl_data_device_manager` v3、
  `zwp_primary_selection_device_manager_v1`、`zwp_relative_pointer_manager_v1`、
  `zwp_pointer_constraints_v1`、`zwp_keyboard_shortcuts_inhibit_manager_v1`、
  `zwp_idle_inhibit_manager_v1`、`zwlr_screencopy_manager_v1`、
  `zwp_linux_dmabuf_v1` 等 **25 个 interface**（headless）；
- **[`tests/test_protocols.c`](../tests/test_protocols.c)**：
  - `wp_single_pixel_buffer_manager_v1` 红色 1×1 buffer 铺满输出；
  - `wl_subcompositor` 子表面（shm 绿色）+ `wp_viewporter`
    `set_source(0,0,100,80)`/`set_destination(200,160)` 在 (20,30) 精确渲染
    200×160 绿色；父表面红色其余区域：448000 红 + 32000 绿（=200×160）；
  - `wp_presentation` 收到 `presented`（clock id 1）；
  - `wp_fractional_scale` preferred_scale 120；`wp_content_type`、
    `wp_tearing_control`、`wp_cursor_shape`、`xdg_activation` 无协议错误；
  - `zwp_keyboard_shortcuts_inhibit_manager_v1`：inhibitor active 时 control
    发送 `Ctrl+End`，客户端收到 `KEY_END` 且 Lws 不进入概览；客户端释放
    inhibitor 后再次 `Ctrl+End`，Lws 进入概览并向客户端发送 `wl_keyboard.leave`，
    客户端未收到第二次按键（`INHIBIT_OK key1=1 key2=0 leave=1 idle=1`）；
    `zwp_idle_inhibit_manager_v1` 创建 inhibitor 无协议错误；
- 真实 weston 客户端：`weston-subsurfaces`（递归子表面，见
  [screenshot-subsurfaces.png](screenshot-subsurfaces.png)）、`weston-scaler`
  （viewporter，见 [screenshot-scaler.png](screenshot-scaler.png)）、
  `weston-presentation-shm`（timing 行 `f2p` + 截图）、`weston-simple-shm`；
  另手动运行 `weston-terminal`。
- 本地 `wayland-info` 在嵌套（父 weston GL）下额外显示
  `zwp_linux_dmabuf_v1 version 3`、76 个 format/modifier 组合。

## 桌面兼容测试（v0.5.0，本地）

[`tests/compat-smoke.sh`](../tests/compat-smoke.sh) 在 headless Lws 上运行真实工具
（`foot`、`wl-clipboard`、`grim`、`weston-constraints`、`weston-dnd`、
`weston-simple-shm`），每次断言 Lws 日志无 `error in client communication` /
`invalid object`：

```
== desktop compatibility smoke ==
PASS wl_data_device_manager clipboard and primary selection round trip
PASS foot connects, copies and pastes through the Lws clipboard
PASS grim/wlr-screencopy (800x600, unique=3269)
PASS pointer constraints (confine/lock) and relative pointer motion
PASS drag-and-drop (drop area pixels 0 -> 1244)
PASS no client protocol errors
compat smoke: PASS
```

具体覆盖：

| 工具/协议 | 验证内容 | 结果 |
|---|---|---|
| `wl-copy` → `wl-paste` | `wl_data_device_manager` 剪贴板（UTF-8 `lws-clipboard-文字`）与 `wl_data_source.send` fd 转发/EOF | PASS |
| `wl-copy --primary` → `wl-paste --primary` | `zwp_primary_selection_device_manager_v1`（`lws-primary-文字`） | PASS |
| `foot` | 终端连接、启动、`wl-copy`/`wl-paste` 子进程在 foot 焦点下复制/粘贴；无 `no clipboard available` | PASS（仅 text-input 未实现的 IME 提示） |
| `grim` + `weston-simple-shm` | `wlr-screencopy` v3 `capture_output`/`copy` 到 wl_shm，800×600、3269 色；见 [screenshot-screencopy.png](screenshot-screencopy.png) | PASS |
| `weston-constraints` | control 点击产生 `confined()`→`locked()`，锁定后移动产生 `relative_motion(120,60)`；无协议错误 | PASS |
| `weston-dnd` | 真实 DnD：`start_drag` → `set_actions(3,2)` → `accept`/`target` → `action(2)` → `drop()` → `receive` → `send` → `finish()` → `dnd_finished()`；MOVE 将花朵从源网格移到落点，落点非黑像素 0→1244；见 [screenshot-dnd.png](screenshot-dnd.png) | PASS |

实现要点与边界见 [`BACKENDS.md`](BACKENDS.md)：选区 offer 按核心协议跟随键盘
焦点；DnD 图标不渲染、仅 Lws 表面之间；pointer constraints 按 pointer focus
激活、lock 隐藏软件光标并转发 relative motion；screencopy 只捕获 CPU canvas
（父合成器直接显示的 GPU dmabuf 不在其中）；`zwp_idle_inhibit` 接受对象但 Lws
没有自动 idle/息屏计时器。

## 真实 Adreno 829 GPU 验证（v0.4.1，容器）

本节使用用户提供的 `wayland` GPU 启动脚本和
`mesa-for-android-container_27.0.0-devel-20261129-r1_ubuntu_rolling_arm64.tar.gz`
驱动包，在容器内复现并验证了用户报告的 `vkmark` -> Adreno 场景。

### 容器环境说明

- GPU 节点：`/dev/dri/renderD128`（`msm_drm`，Adreno 829）与 `/dev/kgsl-3d0`。
- 驱动包中的 Mesa 27 **Vulkan**（turnip）可与当前 Ubuntu 24.04 glibc 2.39 配合：
  它需要 `libdisplay-info.so.3`、带 `wl_fixes` 的 Wayland client（≥1.24）以及
  `libtva_drm_shim_wayland.so`（把 libdrm ioctl 转到 KGSL）。
- Mesa 27 的 EGL/gallium 需要 `GLIBC_2.43`/`libLLVM.so.22.1`，本容器 24.04 无法
  加载；因此父合成器使用系统 Mesa 25（weston `--renderer=gl`，llvmpipe GL）来
  导入/显示 dmabuf，客户端 `vkmark` 使用 Mesa 27 turnip + shim 在 Adreno 上渲染。
- 本次测试额外准备（均在 `/opt/mesa27` 或临时目录，不进入 Lws 包）：
  - `libdisplay-info` 0.3.0 编译安装到 `/opt/mesa27`；
  - Wayland 1.26.0 的 `libwayland-client.so.0` 安装到 `/opt/mesa27`；
  - Mesa 27 的 `libvulkan_freedreno.so` 与 `libtva_drm_shim_wayland.so`；
  - 父 weston 监听 `$HOME/Wayland/wayland-0`（与 `wayland` 脚本的
    `XDG_RUNTIME_DIR=$HOME/Wayland` 一致）；Lws 监听同目录的 `lws-0`。
- `vkmark` 运行环境：
  ```
  LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libtva_drm_shim_wayland.so
  LD_LIBRARY_PATH=/opt/mesa27/lib/aarch64-linux-gnu
  VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/freedreno_icd.json
  WAYLAND_DISPLAY=lws-0 bash ../wayland vkmark
  ```
  （`../wayland` 即用户提供的脚本：`TURNIP_KMD=kgsl`、`FD_FORCE_KGSL=1`、
  `GALLIUM_DRIVER=freedreno`、`EGL_PLATFORM=surfaceless`、
  `XDG_RUNTIME_DIR=$HOME/Wayland` 等。）

### 对照结果

| 场景 | Device | 结果 |
|---|---|---|
| 直连父合成器 `wayland-0` | Adreno (TM) 829 | `[vertex] FPS: 15631`，Score 15631（`-b vertex`） |
| v0.4.0 连 `lws-0`（未修复 `create_immed`） | Adreno (TM) 829 | `wl_display error: invalid object 23`，`ErrorOutOfDateKHR`，Score 0 |
| **v0.4.1 连 `lws-0`** | **Adreno (TM) 829** | `[vertex] FPS: 12590`，Score 12590（`-b vertex`）；`--run-forever` 多次 8k–11k FPS、Score 10185；默认 `vkmark`（两个 vertex 场景）Score 3515（device-local true 5366 FPS / false 1664 FPS）；发布包回归脚本 `FPS: 13742` |
| v0.3.0 连 `lws-0`（用户报告） | llvmpipe | Score 128 |

v0.4.1 的 `vkmark` 轨迹（Mesa WSI）显示：`create_params` → `add(fd,0,0,3328,0,0)`
→ `create_immed(wl_buffer, 800, 600, XRGB8888)` → `params.destroy()` 被 Lws 正确
处理；Lws 作为父合成器客户端执行 `wl_subcompositor.get_subsurface`、
`zwp_linux_dmabuf_v1.create_params/add/create_immed`、`wp_viewport.set_source/
set_destination`、`wl_surface.attach/commit`；父合成器截图显示 vkmark 的 3D 模型
（见 [screenshot-vkmark-adreno.png](screenshot-vkmark-adreno.png)）。在 vkmark
运行中发送 `Ctrl+End`，GPU 子表面隐藏、父截图显示 Lws 概览（任务
`vkmark 2017.08`，见 [screenshot-vkmark-overview.png](screenshot-vkmark-overview.png)）；
`Enter` 返回后 GPU 画面恢复。

自动化回归：

- `scripts/gpu-vkmark-test.sh`（`LWS_WAYLAND_WRAPPER=/path/wayland`）：
  ```
  PASS vkmark still running through dmabuf pass-through
      Device Name:    Adreno (TM) 829
  [vertex] <default>: FPS: 11756 FrameTime: 0.085 ms
                                     vkmark Score: 11756
  PASS parent screenshot: unique=1173 nonblack=83228/615600
  gpu vkmark test: PASS
  ```
  脚本断言：Lws 启用 GPU 直通、`vkmark` 选中 Adreno/turnip（拒绝 llvmpipe）、
  无 `invalid object`/`ErrorOutOfDate`/WSI 异常、父截图包含 GPU 画面。
- `scripts/gpu-nested-test.sh`（v0.4.0 阶段即通过，v0.4.1 复测通过；覆盖传统
  `create` 路径 + `weston-simple-dmabuf-egl`）：
  ```
  PASS GPU client still alive while displaying via dmabuf
  overview: ok
  PASS parent screenshots: visible unique=69393 nonblack=147194/480000; overview unique=1351
  gpu nested test: PASS
  ```
- 两个 GPU 客户端（两个 `weston-simple-dmabuf-egl`）经概览切换：均存活，父截图
  显示所选客户端 GPU 画面。

### 尚未覆盖的 GPU 范围

- 物理 Android msm 面板（与 v0.3 相同）和 Android 10 包上的 GPU 直通；
- 父合成器为 labwc/KWin（本次用 weston 13 + 系统 Mesa 25 GL 作父）；它们同样
  提供 dmabuf v3+ 与 subcompositor，但未在本机安装；
- 父合成器自身的 EGL/GBM 硬件渲染（Mesa 27 EGL 需要 glibc 2.43/LLVM 22.1，本
  容器无法加载；父 weston 使用 llvmpipe GL 导入 dmabuf，Lws 的 dmabuf 转发与
  显示链路与硬件无关）；
- dmabuf 子表面、dmabuf feedback v4+、显式同步、DRM 后端 GPU/direct scanout。

## DRM/KMS 真实内核路径（CI）

`drm-smoke` job 在 QEMU `virtio-gpu-pci` VM 的真实 `/dev/dri/card0` 上运行 host
构建：atomic modeset、dumb buffer、page flip、截图、`LWS_EXIT=0`。v0.4.0 tag
运行日志：

```
lws: drm: initial modeset on /dev/dri/card0 via atomic KMS (connector Virtual-1, crtc 36)
lws: drm: page flip complete: buffer 1 is scanning out
LWS_EXIT=0
DRM VM test: PASS (atomic/legacy modeset + page flip + screenshot + clean exit)
```

DRM backend 未改动；v0.4.1 CI 会重新运行该 job。

## 本地测试环境说明与诚实边界

- 本机为 aarch64 Ubuntu 24.04 容器，CPU 宿主为 Android 16 内核（msm_drm）；
  有 `/dev/dri/renderD128`、`/dev/kgsl-3d0`（无 card0）。因此可以真实运行 GL/
  dmabuf 父合成器、真实 Adreno turnip Vulkan 客户端和协议客户端；不能运行物理
  Android msm DRM（无 card0）。
- 真实 Adreno 测试需要容器内额外准备 Mesa 27 Vulkan + `tva` shim + Wayland 1.26
  + `libdisplay-info`（见上）；这不是 Lws 发布包的一部分。用户 Termux 环境已有
  自己的 Adreno/Mesa 配置，只需替换 Lws 二进制为 v0.6.0。
- 本地 `make host` 构建 host 版用于测试；Android/Linux ARM64 发布包由 CI 交叉
  构建并在 qemu 中测试。
- 嵌套父合成器不是 labwc/KWin，而是 weston 13；`wl_subcompositor`、dmabuf、
  `wp_viewporter` 等均为标准协议，weston 与 wlroots/KWin 实现一致。
- `--screenshot`/`--record` 不包含父合成器直接显示的 GPU 画面；GPU 验证使用
  父合成器截图（`weston --debug` + `weston-screenshooter`）。

## 未实现/限制（v0.13.0）

- DRM/headless 默认 CPU 软件合成（dumb + wl_shm）；dmabuf 软件导入支持线性
  RGB 与线性 YUV（YUYV/UYVY、NV12/NV21、平面 4:2:0/4:2:2，BT.601），多 plane/
  独立 fd 可导入。DRM 后端对单一全屏顶层 LINEAR dmabuf 尝试 KMS direct scanout，
  失败回退 CPU；tiled/压缩/YUV 4:4:4 不支持，创建阶段拒绝/记录日志。screencopy
  只捕获 CPU canvas（含软件导入 dmabuf）；父合成器直接显示与 DRM 直扫的 GPU
  dmabuf 不在截图/录屏中（P2-1 部分：DRM 直扫 LINEAR 捕获已合并；父链 GPU
  直显、`--record` 直扫帧与多输出捕获未实现）。
- P0-2 剩余：libinput/libseat、多输出/connector、热插拔、VT switch、硬件光标
  平面、每输出缩放/旋转；无 EGL/GL 合成器，多窗口/遮挡/overview 走 CPU。
- 硬件 dmabuf 直通仅嵌套后端 + dmabuf v3/v4 父合成器；支持顶层/子表面、
  多 plane/多 fd、v4 feedback；无客户端 tranche 重排。CPU 内容位于 LINEAR
  dmabuf 之上时回退软件合成（P1-2 partial）；tiled/压缩 GPU 子表面仍恒在 CPU
  canvas 之上。
- 显式同步仅对 linux-dmabuf 生效；DRM 设备无 timeline syncobj 时/父未提供时
  不广告；CPU 导入的 acquire 等待有 2 秒上限（超时记录后继续，避免死锁）；
  父转发在父为 Lws（VM 内验证）时路径已跑通，weston 13 等旧父走 buffer release
  桥接；直接 DRM scanout 上的显式同步尚未实现（属于 P0-2）。
- 桌面协议已实现：`wl_data_device_manager` v3（剪贴板 + 基础 DnD，无拖拽图标、
  仅 Lws 表面间）、primary selection、`zwp_pointer_constraints_v1`（lock/confine，
  region/hint 忽略）、`zwp_relative_pointer_manager_v1`、
  `zwp_keyboard_shortcuts_inhibit_manager_v1`、`zwp_idle_inhibit_manager_v1`
  （无 idle 计时器）、`zwlr_screencopy_manager_v1` v3（CPU canvas、无 dmabuf/
  y-invert）。
- 未实现：输入法（text-input/input-method）、layer-shell、Xwayland、tablet-v2、
  output-management、foreign-toplevel（wlr/ext）、data-control（wlr/ext；
  `wl-clipboard` 已通过 core data-device 工作）、idle-notify、gamma、
  session-lock、export-dmabuf、virtual keyboard/pointer。
- `wl_subcompositor` 同步子表面按立即生效处理；`wp_fractional_scale` 固定 120；
  `wp_cursor_shape` 只接受请求，光标仍是 Lws 软件箭头。
- 其余同 v0.3.0：单输出/单窗口、无旋转、嵌套固定尺寸、evdev + 内置 US keymap、
  `xdg_popup` 占位、物理 Android msm DRM 未验证、不恢复其他合成器 CRTC/FB。

## 发布

- Release：[v0.13.0](https://github.com/KDJCPM/Lws/releases/tag/v0.13.0)
- PR：[#7](https://github.com/KDJCPM/Lws/pull/7)（`feat/p1-2-zorder-linear`）；合并
  提交 `55ca0a88eb4a`；PR CI 运行
  [53082555498](https://github.com/KDJCPM/Lws/actions/runs/53082555498) 全绿。
- Tag 运行：
  [53082972255](https://github.com/KDJCPM/Lws/actions/runs/53082972255)
  （`55ca0a88eb4a`）：build-android、build-linux、drm-smoke、test、release 全部
  成功（新增 z-order smoke CI 步骤通过）。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.13.0 (55ca0a88eb4a)`）：
  - `lws-v0.13.0-linux-arm64.tar.gz` — 8,444,897 字节，SHA-256
    `19318f660a6dfa14dea682ebfedbc8018a7696211d1af2898588ddd2cce56f5a`
  - `lws-v0.13.0-android10-arm64.tar.gz` — 8,430,479 字节，SHA-256
    `be6949138dd73a9ec4304b22fc7019694074477ef457102c1978cf09be0d0448`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.13.0。
- v0.12.0 历史发布：[v0.12.0](https://github.com/KDJCPM/Lws/releases/tag/v0.12.0)
- PR：[#6](https://github.com/KDJCPM/Lws/pull/6)（`feat/p0-2-hw-cursor-cpu`）；合并
  提交 `21f707244f3b`；PR CI 运行
  [53079976008](https://github.com/KDJCPM/Lws/actions/runs/53079976008) 全绿。
- Tag 运行：
  [53080407035](https://github.com/KDJCPM/Lws/actions/runs/53080407035)
  （`21f707244f3b`）：build-android、build-linux、drm-smoke、test、release 全部
  成功。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.12.0 (21f707244f3b)`）：
  - `lws-v0.12.0-linux-arm64.tar.gz` — 8,442,823 字节，SHA-256
    `4929a3be920e1806b990dc2a0dfdbb4a2bdbf2bdc76c5a31887bb8753266fbe1`
  - `lws-v0.12.0-android10-arm64.tar.gz` — 8,429,542 字节，SHA-256
    `b9ea9ca9e6c80823949ba0081e9d74c5d0e54845b290192bf6341f505ce610d4`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.12.0。
- v0.11.0 历史发布：[v0.11.0](https://github.com/KDJCPM/Lws/releases/tag/v0.11.0)
- PR：[#5](https://github.com/KDJCPM/Lws/pull/5)（`feat/p0-2-hw-cursor`）；合并
  提交 `e51cad210a98`；PR CI 运行
  [53077454137](https://github.com/KDJCPM/Lws/actions/runs/53077454137) 全绿。
- Tag 运行：
  [53077871970](https://github.com/KDJCPM/Lws/actions/runs/53077871970)
  （`e51cad210a98`）：build-android、build-linux、drm-smoke、test、release 全部
  成功。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.11.0 (e51cad210a98)`）：
  - `lws-v0.11.0-linux-arm64.tar.gz` — 8,445,102 字节，SHA-256
    `d089f2df71cf999a6625bd8f90cd7b6c52dd00ea1820b4e8968eb8985289968e`
  - `lws-v0.11.0-android10-arm64.tar.gz` — 8,430,879 字节，SHA-256
    `5930450fa0de05e4cc19a206757678aa255fe374c30b752bb75a749b9ffd23c3`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.11.0。
- v0.10.0 历史发布：[v0.10.0](https://github.com/KDJCPM/Lws/releases/tag/v0.10.0)
- PR：[#4](https://github.com/KDJCPM/Lws/pull/4)（`feat/p2-1-direct-capture`）；合并
  提交 `2c89b65dd274`；PR CI 运行
  [53074525702](https://github.com/KDJCPM/Lws/actions/runs/53074525702) 全绿。
- Tag 运行：
  [53074955133](https://github.com/KDJCPM/Lws/actions/runs/53074955133)
  （`2c89b65dd274`）：build-android、build-linux、drm-smoke、test、release 全部
  成功。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.10.0 (2c89b65dd274)`）：
  - `lws-v0.10.0-linux-arm64.tar.gz` — 8,440,772 字节，SHA-256
    `9fd1a346f491b870122c2398e8f84d70a34fb79b90e06846409108b3f9f853d9`
  - `lws-v0.10.0-android10-arm64.tar.gz` — 8,428,960 字节，SHA-256
    `5c3a385eb33ec0317e855e06a6e90f92aefd9f11f987b8ec6512bf07b19e9bcb`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.10.0（含 P2-1 未完成项与边界）。
- v0.9.0 历史发布：[v0.9.0](https://github.com/KDJCPM/Lws/releases/tag/v0.9.0)
- PR：[#3](https://github.com/KDJCPM/Lws/pull/3)（`feat/p1-1-yuv-software`）；合并
  提交 `19879d421f45`；PR CI 运行
  [53064621942](https://github.com/KDJCPM/Lws/actions/runs/53064621942) 全绿。
- Tag 运行：
  [53065064584](https://github.com/KDJCPM/Lws/actions/runs/53065064584)
  （`19879d421f45`）：build-android、build-linux、drm-smoke、test、release 全部
  成功（CI 中新增 dmabuf YUV smoke 步骤通过）。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.9.0 (19879d421f45)`）：
  - `lws-v0.9.0-linux-arm64.tar.gz` — 8,440,836 字节，SHA-256
    `51c3c2f6639b8882906ce5b54edbd179e7df492234f9ffd61f34fe942c0b15fc`
  - `lws-v0.9.0-android10-arm64.tar.gz` — 8,428,785 字节，SHA-256
    `083fccb192b28d50428133b79bfbab2383edf69c07a47a1d2e27c294cade8ec8`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.9.0（含 P1-1 未完成项与边界）。
- v0.8.0 历史发布：[v0.8.0](https://github.com/KDJCPM/Lws/releases/tag/v0.8.0)
- PR：[#2](https://github.com/KDJCPM/Lws/pull/2)（`feat/p0-2-drm-scanout`）；合并
  提交 `d1873bb53db9`；PR CI 运行
  [53061704219](https://github.com/KDJCPM/Lws/actions/runs/53061704219) 全绿
  （DRM VM 同时通过 syncobj + scanout smoke）。
- Tag 运行：
  [53062352306](https://github.com/KDJCPM/Lws/actions/runs/53062352306)
  （`d1873bb53db9`）：build-android、build-linux、drm-smoke、test、release 全部
  成功。
- Assets（Release 下载校验；Linux 包 `--version` = `Lws 0.8.0 (d1873bb53db9)`）：
  - `lws-v0.8.0-linux-arm64.tar.gz` — 8,439,616 字节，SHA-256
    `5699e9face33d8a675c70fb8dd89aeb3aacc8e79b680f2c689fc27c49d9c42a2`
  - `lws-v0.8.0-android10-arm64.tar.gz` — 8,426,720 字节，SHA-256
    `85ce9ec7949af360199292dfdbd4f5d56dae10c35da287e54f1ce4bf700efc0b`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.8.0（含 P0-2 未完成项与边界）。
- v0.7.0 历史发布：[v0.7.0](https://github.com/KDJCPM/Lws/releases/tag/v0.7.0)
- PR：[#1](https://github.com/KDJCPM/Lws/pull/1)（`feat/p0-1-syncobj`）；合并提交
  `271d602c6038`；PR CI 运行
  [53057717972](https://github.com/KDJCPM/Lws/actions/runs/53057717972) 全绿（含
  DRM VM 显式同步 smoke）。
- Tag 运行：
  [53058146876](https://github.com/KDJCPM/Lws/actions/runs/53058146876)
  （`271d602c6038`）：build-android、build-linux、drm-smoke、test、release 全部
  成功；DRM VM 同时通过 atomic/page flip/截图 + `drm syncobj smoke: PASS` +
  `PASS chain`。
- Assets（从 Release 下载校验；Linux 包 `--version` = `Lws 0.7.0 (271d602c6038)`）：
  - `lws-v0.7.0-linux-arm64.tar.gz` — 8,438,803 字节，SHA-256
    `e5a3b0f9eedd46be25321000b37b8ecb29f40f8259406e7e584884775c728694`
  - `lws-v0.7.0-android10-arm64.tar.gz` — 8,425,441 字节，SHA-256
    `8243a639773f5d787681cfa7b0c5db43cf51c232f63aca263d70c004881ad485`
  - `SHA256SUMS`、`CHANGELOG.md` 已更新为 v0.7.0 的显式同步说明与上述 SHA。
- v0.6.0 历史发布：[v0.6.0](https://github.com/KDJCPM/Lws/releases/tag/v0.6.0)
- 分支：`legacy` = `44fc2c5`（v0.5.0 状态，保留）；`main` = v0.6.0 改造。
- Main 全绿：运行 [52098095190](https://github.com/KDJCPM/Lws/actions/runs/52098095190)
  （提交 `19cabde9baa2`）：build-android、build-linux、drm-smoke、test 全部成功；
  test job 的 dmabuf feedback 步骤实跑通过（headless 软件 feedback/导入 + headless
  A→B 父链 + weston GL 硬件 feedback，`dmabuf feedback smoke: PASS`）。
- Tag 运行：
  [52098689905](https://github.com/KDJCPM/Lws/actions/runs/52098689905)
  （提交 `19cabde9baa2`）：build-android、build-linux、drm-smoke、test、
  release 全部成功；4×569 检查、协议冒烟（25 interfaces）、桌面兼容冒烟、
  dmabuf feedback 冒烟、DRM VM 均通过。
- Assets（均从 Release 下载并用 `sha256sum -c` 校验通过）：
  - `lws-v0.6.0-linux-arm64.tar.gz` — 8,432,920 字节，SHA-256
    `193213015ffda3e2d9ae895721df524243b611277689f0add7795e6c10271ad4`
  - `lws-v0.6.0-android10-arm64.tar.gz` — 8,419,570 字节，SHA-256
    `7fbf23486edaaba0df7b048c4c08f63dc9e4a95b2f67648af710ebddd4c98de5`
  - `SHA256SUMS`、`CHANGELOG.md`
- 发布资产本地复核（aarch64 Ubuntu 24.04 容器；Linux 包可原生运行）：
  - 下载两包并 `sha256sum -c SHA256SUMS` → 两个包均 OK；
  - Linux 包 `--version` → `Lws 0.6.0 (19cabde9baa2)`；用发布 Linux 包运行
    `tests/run-tests.sh host` → **569 PASS**；`tests/dmabuf-feedback-smoke.sh`
    → **PASS**（headless 软件 feedback + 四色象限 + release、headless A→B
    父链、嵌套硬件 38 formats/1 tranche）；`tests/compat-smoke.sh` → **PASS**；
    Android 包由 CI 的 qemu + Android 10 bionic 测试通过；
  - **Linux 发布包 + Adreno 829 + Mesa 27 turnip + `wayland` 脚本**：
    `scripts/gpu-vkmark-test.sh` PASS — `Device Name: Adreno (TM) 829`，
    `[vertex] FPS: 11519`，父截图 `unique=902 nonblack=48322/615600`；
    `scripts/gpu-chain-test.sh` PASS — `weston → Lws A → Lws B → vkmark`，
    Adreno 829，`FPS: 8292`，A 概览隐藏/恢复、客户端存活；父截图 visible
    `unique=1172 nonblack=95875/615600`、overview `unique=1209`、restored
    `unique=1172 nonblack=71908/615600`；
  - 发布正文与 `CHANGELOG.md` 已更新为 v0.6.0 的 dmabuf v4/feedback/父容器说明、
    迁移（`legacy` 分支）和上述 SHA。
- 历史发布：
  - v0.5.0：[release](https://github.com/KDJCPM/Lws/releases/tag/v0.5.0)，
    tag 运行 [52072397787](https://github.com/KDJCPM/Lws/actions/runs/52072397787)
    （`5ae59c2d989d`）；Linux 8,425,695 字节 SHA
    `744ce23b43118a0a50ccf955c9829107b2479f23ce05d518e78574ac266ac190`，
    Android 8,412,667 字节 SHA
    `2e8f8cf5c53e3858cc4ac444e91ffacf76de634c3d616807a9f03d5b5e4819a0`；
    `legacy` 分支当前指向同一 v0.5.0 提交 `44fc2c5`。
  - v0.4.1：[release](https://github.com/KDJCPM/Lws/releases/tag/v0.4.1)，
    tag 运行 [52064339492](https://github.com/KDJCPM/Lws/actions/runs/52064339492)
    （`b40f63e9d966`）；Linux 8,413,948 字节 SHA
    `ee2c0a4d970a685d7ad161a03828f72ce3ebc6ab77aadf707f69f1b9d2cb2504`，Android
    8,401,449 字节 SHA
    `16909aed68b01c6441777434ed99984f4d77460c33db397c78031169e8c099ba`。v0.4.1 的
    GPU/create_immed 修复与 Adreno 验证数据保留在本页“真实 Adreno 829 GPU 验证”
    一节。
