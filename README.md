# Lws

**一个纯 C 的标准 Wayland 合成器：DRM/KMS、嵌套 Wayland、Headless；
支持 GPU 客户端经 dmabuf 直通父合成器与一组常用 Wayland 扩展协议。**

Lws 用标准的 Linux 图形栈接管显示，不再创建 Android SurfaceFlinger 图层，
也不使用 `libgui`、Java、dex、JNI 或 `app_process`：

- **DRM/KMS**（默认）：通过 `libdrm` 直接做 atomic modeset / page flip，dumb buffer
  软件合成，自己拥有 connector/CRTC——和 labwc/KWin 的 DRM 后端是同一类标准做法。
- **嵌套 Wayland**（`--backend=wayland` 或 `LWS_BACKEND=wayland`）：像 labwc 的
  `WLR_BACKENDS=wayland` 一样，把 Lws 作为 `xdg_toplevel` 嵌进另一个 Wayland
  合成器（labwc/KWin/weston），并转发父合成器的键盘、鼠标、触摸输入。
  父合成器支持 `zwp_linux_dmabuf_v1` + `wl_subcompositor` 时，Lws 客户端（Vulkan/
  EGL/GBM 等）通过 **dmabuf 直通** 在 GPU 上渲染并由父合成器零拷贝显示，不再
  被迫回退到 llvmpipe/软件渲染。
- **Headless**（`--no-output`）：只合成到内存，适合离屏、截图、录屏和 CI。

Lws **不要求 root**，不会停止 SurfaceFlinger/composer，也不依赖 Android 私有
显示 ABI。任何需要特权或系统状态的事情（例如在 Android 设备上把面板从 Android
交出来）都由外部环境完成；Lws 本身只用标准设备权限运行，像普通 Linux 合成器
一样。

仓库：<https://github.com/KDJCPM/Lws>  
作者：<https://github.com/KDJCPM>  
发布：[v0.13.0](https://github.com/KDJCPM/Lws/releases/tag/v0.13.0) · CI：[Actions](https://github.com/KDJCPM/Lws/actions)

> **v0.13.0 — P1-2 线性 dmabuf 的 CPU/GPU z 序回退（partial）**：嵌套 GPU 直通
> 发现表面树中有 CPU 内容位于 LINEAR dmabuf 之上时，自动移除父 GPU 子表面并把
> 所有 LINEAR dmabuf 软件导入 CPU image，按表面树自底向上合成，从而在
> `Lws A → Lws B → 混合 shm/dmabuf 客户端` 链路中正确呈现 CPU 子表面压在
> GPU 内容之上（此前 GPU 子表面恒在顶层 CPU 之上）。全屏 GPU 遮挡优化保持；
> tiled/压缩 dmabuf 不能读回，仍保留原 GPU 路径（明确限制）。新增
> `tests/test-zorder.c` + `tests/zorder-smoke.sh`（A→B 嵌套，shm 红顶 + dmabuf
> 绿子表面 + shm 蓝子表面在其上；截图断言重叠处为蓝）并纳入 CI。
> **未完成**：P1-2 的任意外观/零拷贝混合 z 序（需 EGL/GBM 合成）、P0-2 剩余
> （libinput/libseat、多输出/热插拔、VT switch、每输出变换）仍未实现。
>
> **v0.12.0 — P0-2 硬件光标覆盖 CPU + 直扫模式**：DRM 后端在常规 CPU 合成与
> direct scanout 下都使用 64x64 ARGB8888 硬件光标平面（`drmModeSetCursor2`/
> `drmModeMoveCursor`）；`lws_render_cursor()` 在硬件光标活跃时不再把软件箭头
> 画进 canvas。overview、`--no-cursor`、pointer lock、光标 plane 不可用或退出时
> 回退软件光标；`--screenshot`/`wlr-screencopy` 捕获时临时绘制软件光标以包含
> 可见指针（cursor plane 本身不参与 capture）。VM 测试分别验证直扫与 CPU 回退
> 模式的指针移动（`hardware cursor shown at 255,191` / `767,575`），直扫、
> screencopy 像素、回退 release 继续通过。**仍未实现**：libinput/libseat、
> 多输出/热插拔、VT switch、每输出缩放/旋转；P1-2 等仍未完成。
>
> **v0.10.0 — P2-1 DRM 直扫捕获合并（部分完成）**：新增捕获准备钩子：
> `--screenshot`/控制 socket 截图与 `wlr-screencopy` 在合成前把当前 DRM direct
> scanout 的 LINEAR dmabuf 软件物化到表面 image，按最终可见像素输出（含 CPU
> canvas 上的光标/UI）；`wlr-screencopy` 格式/命名不变。QEMU virtio-gpu VM 中
> 直扫客户端通过 screencopy 读取四色象限并逐点断言（`SCREENCOPY OK`），CPU 回退
> 路径同样通过。**未完成**：父链 `weston→A→B→GPU` 由父合成器直接显示的 GPU
> 内容仍不在 Lws 捕获中（无可移植父回读路径）；多输出捕获语义未实现（当前单
> 输出）；overview/隐藏时仍捕获 CPU 合成结果。P0-2 剩余项与 P1-2 仍未完成。
>
> **v0.9.0 — P1-1 完整线性 modifier/format 软件导入（部分完成）**：无 GPU 父
> 环境（DRM/headless/非 dmabuf 父）的软件反馈从 4 个 RGB 扩展到 **12 个 LINEAR
> 格式**：`ARGB8888/XRGB8888/ABGR8888/XBGR8888` + 打包 `YUYV/UYVY` + 双平面
> `NV12/NV21` + 三平面 `YUV420/YVU420/YUV422/YVU422`；按 BT.601 limited range
> 转换为 Lws CPU canvas，支持多 plane/独立 fd、行 stride、buffer transform。
> 不支持的 tiled/压缩/其他格式在 `create_immed` 阶段以 protocol error 拒绝，
> 软件导入失败时按 surface 限频输出可读日志并回退黑屏/CPU（不崩溃）。新增
> `tests/test-dmabuf-yuv`（反馈一致性：广告的 12 个格式都能以正确 plane 数创建；
> NV12/YUYV 四色象限截图断言；tiled modifier protocol error 后 Lws 存活）与
> `tests/dmabuf-yuv-smoke.sh`（纳入 CI）。**仍不完整**：P1-1 的 tiled/压缩格式
> “支持的 modifier 零拷贝”未实现（仅明确拒绝并记录）；P0-2 剩余项与 P1-2/P2
> 仍未完成；不宣称全部 P0/P1 完成。
>
> **v0.8.0 — P0-2 DRM 独立上屏与 direct scanout（部分完成）**：DRM/KMS 后端在
> 全屏单一顶层 dmabuf 时尝试 KMS direct scanout：`drmPrimeFDToHandle` →
> `drmModeAddFB2`（LINEAR，XRGB8888/ARGB8888 等单 plane 格式）→
> `drmModePageFlip` 直接上屏，page flip 完成驱动 `lws_gpu_frame_done` 与客户端
> buffer release；失败（如 memfd/非 KMS 可导入 dmabuf）时自动回退软件导入 +
> CPU 合成，不黑屏。显式同步点可在 direct scanout 上等待 acquire / signal
> release。QEMU virtio-gpu VM 已验证：virtio-gpu XRGB8888 dmabuf 直扫成功
> （`direct scanout:`），memfd dmabuf 回退 CPU 且 buffer 被 release，随后 DRM
> Lws 仍正常 atomic/page flip/退出。**仍未实现 P0-2 的 libinput/libseat、
> 多输出/热插拔、VT switch、硬件光标平面与多 connector 枚举**（见限制），
> P1/P2 尚未开始；不宣称“P0 全部完成”。
>
> **v0.7.0 — P0-1 显式同步**：新增 `wp_linux_drm_syncobj_v1`（v1）：
> `import_timeline`、`get_surface`、acquire/release timeline point；支持
> dmabuf 上的 wait/signal、timeline/surface 销毁与 inert 语义、完整 protocol
> error 校验；无 GPU 父合成器时在 CPU/软件导入路径上桥接（有界等待，避免
> fence 死锁），父合成器支持时转发同步点到父 GPU 表面，否则在父 buffer
> release 上桥接。显式同步仅在 DRM 设备支持 `DRM_CAP_SYNCOBJ_TIMELINE`（或
> 父合成器提供该协议）时广告，与 wlroots 一致；Adreno/msm 渲染节点不支持时
> 自动退回隐式同步。QEMU virtio-gpu VM 中新增 `tests/drm-syncobj-smoke.sh`
> （含 A→B 父链转发与 8 类 protocol error），并纳入 CI 的 DRM VM job。
>
> **v0.6.0**：`zwp_linux_dmabuf_v1` **v4** + `zwp_linux_dmabuf_feedback_v1`
> 完整 feedback；dmabuf 顶层/子表面、多 plane/多 fd、父链
> `weston → Lws A → Lws B → vkmark` 与 headless 软件父容器。

![最近任务界面](docs/screenshot.png)

桌面协议兼容实测（v0.5.0 headless，见 [`docs/VERIFICATION.md`](docs/VERIFICATION.md)）：
`weston-dnd` 经 Lws 拖放（MOVE，落点无内容→出现花朵）；`grim` 通过
`wlr-screencopy` 截取 `weston-simple-shm`：

| 拖放（wl_data_device_manager） | 截屏（wlr-screencopy / grim） |
|---|---|
| ![拖放](docs/screenshot-dnd.png) | ![截屏](docs/screenshot-screencopy.png) |

**v0.6.0 dmabuf v4 feedback 与 Lws 作为嵌套合成器父容器**：

- `weston → Lws A → Lws B → vkmark`：A 把 B 的 dmabuf 子表面继续转发给
  weston，父链仍由 Adreno 829 渲染；A 的 `Ctrl+End` 概览会隐藏 GPU 子表面
  （`Enter` 后恢复，客户端保持运行）：

| 父链中的 GPU 画面（vkmark） | Lws A 概览（GPU 隐藏） |
|---|---|
| ![父链 GPU](docs/screenshot-chain-visible.png) | ![父链概览](docs/screenshot-chain-overview.png) |

- `--no-output` / DRM 等无 GPU 父合成器时，Lws 暴露 linear RGB dmabuf v4
  feedback，把 dmabuf 软件导入 CPU canvas；此时 Lws 仍可作父容器（A headless →
  B nested → vkmark 或测试客户端）：

| headless 软件导入 vkmark（v4 feedback） | headless A → nested B（dmabuf 测试图） |
|---|---|
| ![软件 dmabuf](docs/screenshot-soft-dmabuf.png) | ![软件父链](docs/screenshot-soft-chain.png) |

| 真实图标与首字母回退 | 滚动与选中 |
|---|---|
| ![图标](docs/screenshot-icons.png) | ![滚动](docs/screenshot-scroll.png) |

协议实测（Lws headless 截图）：`wl_subcompositor`（父表面 + 递归子表面 + 位置）与
`wp_viewporter`（子表面裁剪/缩放到 200×160）：

| wl_subcompositor（weston-subsurfaces） | wp_viewporter（weston-scaler） |
|---|---|
| ![子表面](docs/screenshot-subsurfaces.png) | ![viewporter](docs/screenshot-scaler.png) |

嵌套 GPU/dmabuf 直通（父 weston 合成器截图；`weston-simple-dmabuf-egl` 通过
`lws-0` 提交 dmabuf，Lws 转发给父合成器显示；按 `Ctrl+End` 后 GPU 子表面隐藏、
显示 Lws 的 CPU 概览）：

| GPU 客户端可见 | Lws 最近任务（概览） |
|---|---|
| ![GPU 可见](docs/screenshot-gpu.png) | ![GPU 概览](docs/screenshot-gpu-overview.png) |

真实 Adreno 829 + Mesa 27 turnip 通过 Lws 运行 `vkmark`（`Adreno (TM) 829`，
约 1 万 FPS），以及按 `Ctrl+End` 后的 Lws 概览（任务 `vkmark 2017.08`）：

| vkmark / Adreno 通过 Lws | 概览（GPU 子表面隐藏） |
|---|---|
| ![vkmark Adreno](docs/screenshot-vkmark-adreno.png) | ![vkmark 概览](docs/screenshot-vkmark-overview.png) |

## 特性

- **纯 C**：只有 C 源码（`src/*.c`、`src/*.h`），没有 C++/Java/Kotlin/JNI/dex/
  APK，也没有 `app_process` 助手或 payload 解包。
- **标准显示后端**：
  - **DRM/KMS + libdrm**：枚举 connector/encoder/CRTC，选择模式；优先 atomic
    commit（清理遗留 plane 状态后设置 CRTC/connector/primary plane，失败回退
    legacy `drmModeSetCrtc`）；dumb buffer + XRGB8888；page flip + 事件循环，
    帧在翻转未完成时合并到 staging，避免撕裂；退出时清 FB/dumb buffer、drop
    master。没有 root 检查，没有 SurfaceFlinger/libgui。
  - **嵌套 Wayland**：`wl_display_connect()` 连接父合成器；绑定
    `wl_compositor`/`wl_shm`/`xdg_wm_base`/`wl_seat`；创建固定尺寸
    `xdg_toplevel`（title `Lws`，app_id `lws`）；`wl_shm` ARGB8888 双缓冲，带
    buffer release 与合并；父合成器的键盘、指针、滚轮、触摸事件转发到 Lws
    的 seat。父连接与 Lws 自己的 Wayland server 共用一个 `wl_event_loop`，
    不阻塞子合成器。
  - **完整 dmabuf（嵌套直通 + 软件回退 + 父容器）**：
    - 父合成器提供 `zwp_linux_dmabuf_v1`（v3 或 v4）与 `wl_subcompositor` 时，
      Lws 以 **v4** 绑定父合成器：父为 v4 时转发其 default/surface feedback、
      main/target device、tranches、format table 与 flags；父只有 v3 时收集
      format/modifier（过滤 `DRM_FORMAT_MOD_INVALID`），合成自身 v4 feedback
      （main device 取父反馈或本机 render node）。Lws 对自己客户端暴露
      `zwp_linux_dmabuf_v1` v4 + `zwp_linux_dmabuf_feedback_v1` 全套事件。
    - 客户端 dmabuf 可以是顶层或递归子表面（含多 plane / 每 plane 独立 fd）；Lws
      在父合成器里按表面树为每个可见 dmabuf 创建/定位/裁剪缩放的 GPU 子表面，
      零拷贝显示；父帧回调驱动对应表面的 frame callback，父 buffer release 转发
      为客户端 release；概览/切换/最小化时隐藏全部 GPU 子表面。父链
      `weston → Lws A → Lws B → vkmark` 可继续使用 Adreno/turnip 硬件渲染。
    - 无 GPU 父合成器（DRM、headless、父不支持 dmabuf）时，Lws 仍暴露 v4 +
      feedback，但只广告 `DRM_FORMAT_MOD_LINEAR` 的 32 位 RGB 格式，并把 dmabuf
      通过 `mmap` 软件导入 CPU canvas；因此 Lws 在任何后端都能作为嵌套合成器的
      父容器；线性 YUV（NV12/YUYV/平面 4:2:0/4:2:2）可由 CPU 软件导入，
      tiled/压缩/YUV 4:4:4 等仍需真实 GPU 父合成器。
  - **Headless**：无显示、无 root、无 DRM；完整 Wayland server + 控制 socket +
    PNG 截图/录制。
- **扩展协议**（除核心 `wl_compositor`/`wl_shm`/`wl_seat`/`wl_output`/
  `xdg_wm_base`/`xdg_toplevel_icon_v1`/`zxdg_decoration_manager_v1` 外）：
  - `wl_subcompositor`（递归子表面、位置、z 序、同步/异步；shm 内容参与 CPU 合成）；
  - `zwp_linux_dmabuf_v1` **v4** + `zwp_linux_dmabuf_feedback_v1`（default 与
    per-surface feedback；format table、main/target device、tranches、flags；
    仅广告有效显式 modifier；嵌套 GPU 直通与无 GPU 时的 linear RGB 软件导入）；
  - `wp_linux_drm_syncobj_v1` v1（显式同步：import_timeline、get_surface、
    acquire/release point；软件/CPU 路径有界等待并 signal release；嵌套父支持
    时转发同步点，否则在父 buffer release 上桥接；DRM 设备不支持 timeline
    syncobj 时不广告）；
  - `wp_viewporter`（`set_source` 裁剪、`set_destination` 缩放，子表面/父表面均支持）；
  - `wp_presentation`（clock id + presented/discarded feedback）；
  - `wp_fractional_scale_manager_v1`（preferred_scale 120）；
  - `wp_cursor_shape_manager_v1`、`wp_single_pixel_buffer_manager_v1`、
    `wp_content_type_manager_v1`、`wp_tearing_control_manager_v1`；
  - `zxdg_output_manager_v1` v3、`xdg_activation_v1`；
  - `wl_data_device_manager` v3（剪贴板、不含 primary selection 的基础拖放：
    enter/motion/drop/finish、copy/move/ask 动作协商）与
    `zwp_primary_selection_device_manager_v1`；
  - `zwp_pointer_constraints_v1`（lock/confine、oneshot/persistent、
    locked/confined/unlocked/unconfined）与 `zwp_relative_pointer_manager_v1`；
  - `zwp_keyboard_shortcuts_inhibit_manager_v1`（inhibitor 激活时 `Ctrl+End` 交给
    聚焦客户端，不再打开最近任务）与 `zwp_idle_inhibit_manager_v1`；
  - `zwlr_screencopy_manager_v1` v3（`grim` 等；按需合成 CPU canvas，支持
    region/copy_with_damage；不包含父合成器直接显示的 GPU 子表面）。
  可用 `wayland-info` 查看完整列表（当前 **25 个 interface**，另在 DRM 设备
  支持 `DRM_CAP_SYNCOBJ_TIMELINE` 或父合成器提供时增加
  `wp_linux_drm_syncobj_v1`，共 26 个；含 `zwp_linux_dmabuf_v1` v4 + feedback）。
- **全屏、无装饰窗口模型**：每个 `xdg_toplevel` 铺满整个 output；无标题栏、
  无桌面任务栏；新窗口最小化旧窗口。
- **最近任务**：`Ctrl+End` 立即进入，无动画；4 列网格、圆形图标、标题、右上角
  `×`；`strftime` 时间/日期；`xdg_toplevel_icon_v1` 图标；无图标按首字母回退
  （中文取拼音首字母，A–Z 配色表）。
- **键盘/鼠标/触摸**：方向键选择、`Enter` 进入、`Esc` 返回；鼠标点击/触摸点击
  进入或关闭；滚轮/触摸滑动滚动。DRM 后端默认经 `/dev/input` + `EVIOCGRAB`
  接管输入；嵌套后端从父合成器接收输入；均可选 `--evdev`。
- **完整的包**：Linux ARM64 与 Android 10 ARM64 两个包，均为 `bin/lws` + `lib/`，
  **RUNPATH `$ORIGIN/../lib`**；除平台 C 运行时外所有依赖随包：`liblws.so`、
  `libdrm`、`libwayland-server.so`、`libwayland-client.so`、`libffi`。
- **不打包 Android 显示库**：没有 `libgui.so`/`libandroid.so`/`libutils.so`/
  `libbinder*`；也没有 SurfaceFlinger ABI 逆向代码。

## 包结构

```
lws/
├── bin/lws                    ELF aarch64；RUNPATH=$ORIGIN/../lib
└── lib/
    ├── liblws.so              合成器 + DRM/KMS + 嵌套 Wayland + UI；RUNPATH=$ORIGIN
    ├── libwayland-server.so   Wayland 1.23.1 server
    ├── libwayland-client.so   Wayland 1.23.1 client（嵌套后端用）
    ├── libdrm.so*             DRM/KMS 包装
    └── libffi.so*             libwayland 的 closure 依赖
```

依赖链：

```
bin/lws
 ├─ liblws.so
 │   ├─ libdrm.so*
 │   ├─ libwayland-server.so ── libffi.so*
 │   ├─ libwayland-client.so ── libffi.so*
 │   └─ libffi.so*
 ├─ libwayland-server.so
 ├─ libwayland-client.so
 ├─ libdrm.so*
 ├─ libffi.so*
 └─ 平台 C 运行时（Android: libc/libm/libdl；Linux: glibc/libm/libdl/libpthread）
```

- **Android 10 ARM64 包**：bionic 动态链。系统库只有 `libc.so`/`libm.so`/`libdl.so`；
  其余（包括 libdrm、Wayland client/server、libffi）都在 `lib/`。
- **Linux ARM64 包**：glibc 2.36+ 动态链（在 Debian bookworm 交叉构建，可运行于
  Debian 12/13、Ubuntu 22.04/24.04、Android 上的 Linux 容器/Chroot）。系统库只有
  glibc 的 `libc/libm/libdl/libpthread/ld-linux`；其余全部在 `lib/`。
- 不要把 `bin/lws` 单独拷走，它需要旁边的 `../lib`。

## 运行

### 嵌套到另一个 Wayland 合成器（无 root，推荐在桌面/容器里用）

在 labwc、KWin、weston 或任何支持 `xdg-shell` + `wl_shm` 的 Wayland 会话里：

```sh
# 解压 Linux ARM64 或 Android 10 ARM64 包
tar -xzf lws-v0.13.0-linux-arm64.tar.gz

# 方式一：环境变量（类似 WLR_BACKENDS=wayland）
LWS_BACKEND=wayland ./lws/bin/lws

# 方式二：命令行
./lws/bin/lws --backend=wayland --size 1080x570

# 父合成器不在默认 WAYLAND_DISPLAY 时：
./lws/bin/lws --backend=wayland --parent-display /run/user/1000/wayland-0
```

启动后 Lws 会打印自己的子 socket（嵌套模式默认 `lws-0`，避免和父合成器的
`wayland-0` 冲突）：

```
Lws 0.13.0 wayland 1080x570
Wayland socket: /run/user/1000/lws-0
```

让客户端连接 Lws（而不是父合成器）：

```sh
WAYLAND_DISPLAY=lws-0 foot
# 或者显式指定子 socket：
./lws/bin/lws --backend=wayland --socket wayland-1
WAYLAND_DISPLAY=wayland-1 foot
```

- 父连接取 `$WAYLAND_DISPLAY`；`--parent-display` / `LWS_PARENT_WAYLAND_DISPLAY`
  可覆盖（当子进程的 `WAYLAND_DISPLAY` 要指向 Lws 自己的 socket 时很有用，
  CI 的嵌套测试就是这样做的）。
- 嵌套窗口固定为 `--size`（默认 1080x570）：Lws 设置
  `xdg_toplevel.set_min_size/set_max_size`，按父合成器的 configure 得到最终尺寸；
  不支持运行中改变窗口大小（改变尺寸请重启并传 `--size`）。
- 鼠标/键盘/触摸由父合成器转发；Lws 内部 `Ctrl+End`、最近任务、输入法无关的
  快捷键与 DRM/headless 完全一致。嵌套模式默认**不**打开 `/dev/input`，只有显式
  `--evdev` 才会。
- **GPU 客户端加速与父容器**：父合成器（labwc/KWin/weston 等）支持
  `zwp_linux_dmabuf_v1`（v3 或 v4）与 `wl_subcompositor` 时，连接 `lws-0` 的
  Vulkan/EGL/GBM 客户端会使用硬件 GPU（例如 Termux 上的 Adreno/turnip），而不是
  llvmpipe。启动时会看到：
  ```
  lws: wayland: GPU dmabuf pass-through ready (v4 feedback: N valid format/modifier combinations, T tranches)
  lws: dmabuf: zwp_linux_dmabuf_v1 v4 + feedback exposed (...)
  ```
  Lws 自身也可作为嵌套合成器的父容器：例如 `weston → Lws A → Lws B → vkmark`，
  A 会继续把 B 的 dmabuf 子表面转发给 weston，并把父 feedback（或 v3 父合成的
  v4 feedback）传给 B。父只有 v3 时，A 会过滤 `DRM_FORMAT_MOD_INVALID` 并合成
  合法的 v4 feedback（main device 取本机 render node）。
  若父合成器不提供 dmabuf，或运行在 DRM/headless，Lws 暴露 v4 feedback 的
  linear 32 位 RGB 格式并 `mmap` 软件导入 CPU canvas；客户端（如 `weston-simple-dmabuf-egl`/
  `vkmark` 使用 LINEAR 分配时）仍可通过 dmabuf 工作，且 Lws 仍可做嵌套父容器。
  注意：`--screenshot`/`--record` 是 CPU canvas 截图：**软件导入**的 dmabuf 会被
  包含；由父合成器直接显示的 GPU dmabuf 不包含。概览/切换时 GPU 画面会隐藏，
  退出概览后恢复。
- 无需 root、无需 `/dev/dri`、无需停止任何系统服务；在 Android 10 上只要有可用的
  父 Wayland 合成器（例如 Linux 容器/Chroot 里的 labwc/KWin/weston），这个包就能
  直接运行。

### DRM/KMS（标准显示接管）

```sh
# 默认 /dev/dri/card0，自动选择连接器/首选模式
./lws/bin/lws

# 指定设备、连接器、模式
./lws/bin/lws --drm-device /dev/dri/card0 --drm-connector DSI-1 \
              --drm-mode 1272x2800
```

DRM 后端使用标准 KMS：

- 打开 `/dev/dri/cardN`，`drmSetMaster()`，选择 connected connector + mode；
- atomic modeset 优先（清理遗留 plane/CRTC 状态，设置 connector/CRTC/primary
  plane；不支持 atomic 的驱动回退 legacy `drmModeSetCrtc`）；
- dumb buffer + XRGB8888，CPU 软件合成；page flip 事件驱动呈现；
- 没有 root 检查：只要进程对 DRM 节点有读写权限（通常 `video` 组 / udev ACL /
  对应用户），并且 **DRM master 空闲**即可运行。

**Lws 不会停止 SurfaceFlinger 或 Android composer HAL，也不会要求 root。**
在 Android 设备上，显示栈由 Android 占有；如果要在 Linux 容器/Chroot 里像
KWin/labwc 那样用 DRM 接管面板，请在外部完成显示栈交接（例如 droid-drm-takeover
的“停止 framework + composer HAL、把 card 节点交给 Linux 侧”流程），再以普通
用户/`video` 组权限运行 Lws。Lws 只负责标准 DRM/KMS 提交。在普通 Linux 机器或
VM 上，只要 `/dev/dri/card*` 可访问且空闲即可直接运行。

`--size` 在 DRM 后端被忽略（尺寸由 KMS mode 决定）。`--drm-mode` 支持 `WxH` 或
`WxH@R`；不指定时使用 connector 的 preferred mode。

> 嵌套 GPU 直通（零拷贝）在**嵌套 Wayland** 后端、父合成器支持 dmabuf 时启用。
> DRM 后端默认 CPU 软件合成 + dumb buffer；全屏单一顶层 LINEAR dmabuf 会尝试
> **KMS direct scanout**（导入 dmabuf 为 KMS FB + page flip），失败自动回退 CPU
> 软件导入。DRM/headless 仍暴露 dmabuf v4 feedback 的 linear RGB 格式；tiled/
> 压缩/tiled/其他 YUV 格式的软件导入、多输出/热插拔/VT/硬件光标/libinput/
> libseat 尚未实现，见[限制](#限制)。

### Headless（离屏/截图/录屏/CI）

```sh
./lws/bin/lws --no-output --size 1080x570
./lws/bin/lws --no-output --screenshot /tmp/shot.png --exit-after 3
./lws/bin/lws --no-output --control /tmp/lws.ctl --exit-after 30
./lws/bin/lws --no-output --record /tmp/frames --record-fps 30
```

无头模式不打开显示、不需要 root，也不需要 `/dev/dri` 或 `/dev/input`（除非显式
`--evdev`）；完整提供 Wayland socket、控制 socket、PNG 截图和序列录制。

### 最近任务操作

| 输入 | 操作 |
|---|---|
| `Ctrl+End` | 进入最近任务；已在最近任务中则进入当前选中窗口 |
| `←` `→` `↑` `↓` | 在 4 列网格中移动选择 |
| `Enter` | 进入选中的窗口 |
| `Esc` | 退出最近任务，回到之前的窗口 |
| 鼠标左键单击格子 | 进入该窗口 |
| 鼠标左键单击格子右上角 `×` | 关闭该窗口（`xdg_toplevel.close`） |
| 鼠标滚轮 / 触摸上下滑动 | 滚动网格 |
| 触摸单击格子 / `×` | 进入窗口 / 关闭窗口 |

打开新窗口会退出最近任务并显示新窗口；关闭当前窗口后 MRU 下一个成为当前窗口。

### 图标回退

优先使用 `xdg_toplevel_icon_v1` 的 `wl_shm` 图标；没有时取标题首字母（ASCII 取
首字母数字，中文取拼音首字母，如 `原神` → `Y`），颜色按
[`docs/icon-colours.txt`](docs/icon-colours.txt) 的 A–Z 表。

## 命令行

```
bin/lws [options]

--backend NAME           drm（默认）| wayland | headless
--nested                 --backend=wayland 的别名
--no-output              --backend=headless 的别名
--parent-display NAME    嵌套模式的父 Wayland socket（默认 $WAYLAND_DISPLAY；
                         也可用 LWS_PARENT_WAYLAND_DISPLAY）
--size WxH               headless/嵌套窗口尺寸（默认 1080x570）；DRM 忽略
--width N --height N     分开指定尺寸
--drm-device PATH        DRM card 节点（默认 /dev/dri/card0）
--drm-connector NAME     连接器（精确或子串，如 DSI-1）
--drm-mode MODE          KMS 模式 WxH 或 WxH@R（默认 preferred）
--socket NAME            子 Wayland socket（默认 wayland-0；嵌套默认 lws-0）
--runtime-dir DIR        子 socket 目录（默认 $XDG_RUNTIME_DIR，否则 /tmp/lws-UID）
--control PATH           自动化控制 socket
--screenshot FILE        退出及 SIGUSR1 截图
--record DIR             运行中写 PNG 序列
--record-fps N           录制帧率（默认 30）
--evdev PATH             输入设备（可重复）；DRM 默认扫描 evdev，嵌套/headless
                         只在显式给出时使用
--grab / --no-grab       EVIOCGRAB；DRM 默认开，嵌套/headless 默认关
--no-cursor              不画软件指针
--exit-after SECONDS     运行指定秒数后退出
-v, --verbose            更多日志
-h, --help               帮助
-V, --version            版本
```

环境变量：

- `LWS_BACKEND=drm|wayland|headless`：等价于 `--backend`，方便像
  `WLR_BACKENDS=wayland` 一样嵌入。
- `LWS_PARENT_WAYLAND_DISPLAY=NAME`：嵌套模式的父 socket，等价于
  `--parent-display`。
- `WAYLAND_DISPLAY`、`XDG_RUNTIME_DIR`：标准 Wayland 语义；嵌套模式默认用它连接
  父合成器。

### 自动化控制 socket

`--control PATH` 绑定 AF_UNIX 流套接字（0600），每行一条命令：

```
status                          -> ok overview=0 active=0 selected=0 tasks=3 scroll=0
list                            -> ok 3 foot|hmcl|原神
key ctrl+end | left | right | up | down | enter | esc | a..z | 0..9 | ...
click X Y | move X Y | scroll N
pointerdown [X Y] | pointerup [X Y]   # 按住/释放左键，用于拖放测试
touch down X Y | touch move X Y | touch up
swipe X1 Y1 X2 Y2 [steps] [ms]
screenshot PATH | exit
```

## 为什么不再是 SurfaceFlinger 图层

v0.2.0 通过 `libgui.so` 的私有 ABI 在 SurfaceFlinger 里创建 root layer。那条路
依赖 Android 私有 ABI、需要 root，并且用反推的 `Transaction` 内存布局提升 z 序，
不是标准 Wayland 合成器做法。v0.3.0 已完全删除这套代码：

- 没有 `android_display.c`、`libgui.so`/`libandroid.so`/`libbinder*`、`dlopen`
  私有 Android 符号，也没有 `SurfaceControl`/`ANativeWindow`；
- 没有 root 检查、没有停 `surfaceflinger`/composer、没有 Android 权限降级；
- 显示输出是标准 **DRM/KMS**（libdrm）或 **嵌套 Wayland** 客户窗口；两者都是
  labwc/KWin 等标准合成器使用的后端类型。
- Android 10 ARM64 包与 Linux ARM64 包是同一份纯 C 代码、同一套后端，只是 C
  运行时不同。

## 构建

发布包在 GitHub Actions 中构建；本机可以用 `make host` 构建 host 版做开发和测试
（`make check` 跑 569 项套件）：

- **Android 10 ARM64**（`debian:trixie` + Android NDK r27c）：
  `make android` → `dist/lws-v0.13.0-android10-arm64.tar.gz`；
- **Linux ARM64**（`debian:bookworm` + `gcc-aarch64-linux-gnu`，glibc 2.36 基线）：
  `make linux` → `dist/lws-v0.13.0-linux-arm64.tar.gz`；
- **Host x86-64**（测试用）：`make host` → `output/host/lws/`；
- 两个包都走 `scripts/verify-package.sh`：AArch64 ELF、RUNPATH
  `$ORIGIN/../lib`、非系统 `NEEDED` 全部在 `lib/`、包内无 Java/Android 显示库。

第三方依赖全部 vendored 并交叉编译为共享库：

- `third_party/libdrm`（2.4.124，meson 构建；Android/host 用原生，Linux ARM64 交叉）；
- `third_party/wayland`（1.23.1 完整 client + server 子集；协议由 `wayland-scanner`
  生成）；
- `third_party/libffi`（3.4.7）；
- `third_party/stb`、`third_party/fonts`（字体）、`src/us.xkb`、
  `src/cjk_initial.h`。

### 测试

CI 测试 job 对同一份代码跑四遍完整套件（每次 **569 项检查**）：

1. **host headless**：`output/host/lws/bin/lws --no-output`；
2. **host nested**：在 `weston --backend=headless`（1080×570）里
   `--backend=wayland`；验证嵌套输出 + 父输入路径下的全部 UI/控制行为；
3. **Android 10 ARM64 包**：解压 release 包，`qemu-aarch64-static -L` + Android 10
   bionic sysroot（linker64/libc/libm/libdl）；验证真实包动态链与无头运行；
4. **Linux ARM64 包**：解压 release 包，`qemu-aarch64-static -L
   /usr/aarch64-linux-gnu`；验证 Linux 包动态链与无头运行。

同一测试 job 还运行 **协议冒烟测试**（`tests/protocol-smoke.sh`）：

- `wayland-info` 检查 **25 个 global**（含 dmabuf v4、剪贴板、primary、pointer
  constraints、relative pointer、快捷键/idle inhibit、screencopy）；
- `tests/test-protocols`：`wp_fractional_scale`、`wp_single_pixel_buffer`、
  `wp_content_type`、`wp_tearing_control`、`wp_cursor_shape`、
  `xdg_activation`、`wp_presentation`、`wl_subcompositor` + `wp_viewporter`
  （shm 子表面裁剪/缩放后精确落位），以及快捷键 inhibit 的端到端验证
  （inhibitor 激活时 `Ctrl+End` 到达客户端；释放后 `Ctrl+End` 打开 Lws 概览）；
- `weston-subsurfaces`、`weston-scaler`、`weston-presentation-shm`、
  `weston-simple-shm` 在 Lws 上运行并做像素断言。

同一 job 还运行 **桌面兼容冒烟测试**（`tests/compat-smoke.sh`）：

- `wl-copy` → `wl-paste` 剪贴板与 `--primary` 主选择区往返（含 UTF-8）；
- `foot` 通过 Lws 剪贴板复制/粘贴（无 “no clipboard available”）；
- `grim` 通过 `wlr-screencopy` 截屏并断言尺寸/颜色；
- `weston-constraints` 产生 confine/lock 与 relative_motion；
- `weston-dnd` 完成一次 MOVE 拖放（数据面 + 截图落点断言）；
- 全程断言 Lws 日志无 `error in client communication`/`invalid object`。

同一 job 还运行 **dmabuf v4 feedback / 父容器冒烟**（`tests/dmabuf-feedback-smoke.sh`）：

- headless（软件 dmabuf）：`test-dmabuf-feedback` 校验 default + per-surface
  feedback 全套事件、format table、tranches、flags、main device 与**无
  `DRM_FORMAT_MOD_INVALID`**；`test-dmabuf-sw` 用 LINEAR ARGB8888 dmabuf 画四色
  象限，截图逐点断言并验证 buffer release；
- headless Lws A 作为父容器：嵌套 Lws B 绑定 A 的 v4 feedback，转发 dmabuf，A
  软件导入后截图四色象限正确；
- 新增 **YUV/多平面软件导入** 冒烟（`tests/dmabuf-yuv-smoke.sh`）：headless
  Lws 默认 feedback 12 个 LINEAR 格式；`test-dmabuf-yuv` 校验每个广告格式都能按
  正确 plane 数创建，NV12 与 YUYV 全屏 buffer 的 BT.601 四色象限截图逐点断言；
  tiled modifier 的 `create_immed` protocol error 后 Lws 仍存活；
- 若宿主有 GL/dmabuf 父合成器（weston GL）：再跑一遍嵌套硬件 feedback
  （38 个有效 format/modifier，main device 为 render node），无 GPU 环境干净
  SKIP；
- 本地 GPU 另有 `scripts/gpu-chain-test.sh`：`weston → Lws A → Lws B → vkmark`
  硬件链路、A 概览隐藏/恢复（父截图 + 客户端存活断言）。

另有 **DRM/KMS VM 冒烟**（QEMU virtio-gpu）和本地可复现的 **GPU 嵌套直通测试**：

- DRM VM（`scripts/drm-vm-test.sh`）除 atomic modeset/page flip/截图外，还运行
  `tests/drm-syncobj-smoke.sh`：在支持 timeline syncobj 的 virtio-gpu card0 上
  验证 `wp_linux_drm_syncobj_v1`（basic acquire wait/release、重复 import、
  timeline 销毁后点仍有效、8 类 protocol error），并运行 headless A → nested
  Lws B → 同步客户端父链（父转发同步点）。无 syncobj 的宿主/设备自动 SKIP。

- `tests/drm-syncobj-smoke.sh`：`wp_linux_drm_syncobj_v1` 显式同步（QEMU
  virtio-gpu VM 内运行；Adreno/msm 渲染节点无 timeline syncobj 时 SKIP）；
- `scripts/gpu-nested-test.sh`：父 weston GL + `weston-simple-dmabuf-egl` + 父
  截图对比可见/概览（dmabuf 传统 `create` 路径）；
- `scripts/gpu-vkmark-test.sh`：通过 `LWS_WAYLAND_WRAPPER`（如 `../wayland`）
  运行真实 `vkmark`，断言选择 Adreno/turnip 而非 llvmpipe、无
  `invalid object`/WSI 错误、父截图有 GPU 画面（Mesa `create_immed` 路径）。
  容器内实测 Adreno 829 / 约 1 万 FPS，详见
  [`docs/VERIFICATION.md`](docs/VERIFICATION.md)。

结果与截图见 [`docs/VERIFICATION.md`](docs/VERIFICATION.md)；DRM/KMS、嵌套
Wayland、GPU/dmabuf 直通、协议和后端依赖链的设计见
[`docs/BACKENDS.md`](docs/BACKENDS.md)。

## 限制

- **软件合成与 DRM direct scanout**：DRM/headless 默认使用 CPU canvas +
  dumb buffer；shm 客户端与 Lws 自身 UI（最近任务、光标、时钟）是 CPU 合成。
  DRM 后端仅在**全屏单一顶层 LINEAR dmabuf**（无 CPU 内容、无子表面、无多窗口）
  时尝试 KMS direct scanout；导入/建 FB/page flip 任一失败都回退 CPU 软件导入。
  多窗口/遮挡/overview、嵌套父链 GPU 内容仍按各自路径；没有 EGL/GL 合成器、
  DRM 硬件光标平面（软件箭头位图）在 CPU 合成与 direct scanout 下均使用；只有
  cursor plane 不可用/`--no-cursor`/pointer lock/退出时才回退把软件光标画进
  canvas。没有 overlay/EGL 合成。`--screenshot`/
  控制截图/`wlr-screencopy` 会在捕获时把直扫 LINEAR dmabuf 物化进 CPU image
  （P2-1 部分完成），父合成器直接显示的 GPU 内容仍不包含。
- **dmabuf 范围与边界**：
  - 嵌套且有 dmabuf 父合成器：顶层与子表面 dmabuf 均直通；多 plane/多 fd 按
    plane 转发；反馈事件透传/合成 v4；父帧回调按 dmabuf 表面分发。
  - 无 GPU 父合成器（DRM/headless/父不支持）：暴露 v4 feedback 的 12 个
    LINEAR 格式（4 个 32 位 RGB + YUYV/UYVY + NV12/NV21 + 4 个平面 YUV420/422），
    以 `mmap` 软件导入（多 plane/独立 fd，BT.601 limited range → CPU canvas）；
    tiled/压缩与其他 YUV 格式不支持软件导入，会在 `create_immed` 阶段报错，
    软件导入失败时限频记录 `dmabuf: software import rejected ...` 并回退。
  - 旧客户端（如 `weston-simple-dmabuf-egl`，绑定 v3 并发送
    `DRM_FORMAT_MOD_INVALID`）仍兼容：隐式 modifier 会原样转发给父合成器或尝试
    软件映射；v4 feedback 本身只广告有效显式 modifier。
  - 若某个 dmabuf 子表面覆盖整个 output，Lws 可跳过被完全遮挡的 CPU underlay；
    嵌套 GPU 直通下若 CPU 内容位于**线性** dmabuf 之上，Lws 回退为把全部线性
    dmabuf 软件导入 CPU image 并按表面树合成（正确 z 序、非零拷贝）；tiled/
    压缩 dmabuf 不能读回，仍可能位于 CPU 内容之上（限制）。
  - 未实现（P0-2 剩余）：libinput/libseat（仍为直接 open DRM master + 现有
    `/dev/input` evdev/内置 keymap）、多 connector/多输出、热插拔、VT switch
    暂停/恢复、硬件光标平面、每输出旋转/缩放；direct scanout 仅单顶层 XRGB/
    ARGB 单 plane 线性 dmabuf（多 plane/YUV 回退 CPU 软件导入；tiled/压缩等
    软件不支持的格式会拒绝并记录日志）；`--screenshot`/控制截图/
    `wlr-screencopy`/`--record` 都会在捕获时合并直扫 LINEAR dmabuf；父合成器
    直接显示的 GPU 内容仍不包含。
  - 未实现（P1/P2）：P1-1 的 tiled/压缩 modifier 零拷贝与更完整 DRM
    format/modifier 能力表校验（当前对 LINEAR RGB/YUV 支持，tiled/压缩明确拒绝、
    记录日志；无驱动硬编码）；P1-2 仅支持线性 dmabuf 的 CPU 上层回退（tiled/
    压缩不能用软件 z 序，需 EGL/GBM 合成）；P2-1 的父链 GPU 直显
    捕获合并（DRM 直扫 LINEAR 的截图/screencopy/record 合并已实现，父合成器
    直接显示内容与多输出语义未实现）；`wp_linux_dmabuf_feedback_v1` 客户端
    自定义 tranche 重排（P2-2）
    判定收益不足、不实现（仅转发父反馈）。
  - 显式同步边界：`wp_linux_drm_syncobj_v1` 仅对 linux-dmabuf buffer 生效
    （shm 附加同步点返回 `unsupported_buffer`，符合协议）；DRM 设备无 timeline
    syncobj 支持时（容器内 Adreno/msm 渲染节点即如此）全局不广告，客户端使用
    隐式同步；无 GPU 父合成器的 CPU 导入会等待 acquire point（2 秒有界，超时
    记录日志后继续以免死锁）并在拷贝完成后 signal release；父合成器不支持
    syncobj 时在父 buffer release 上 signal release，支持时转发 timeline fd
    与点。QEMU virtio-gpu VM 已验证 direct 与 A→B 父链转发。
- **DRM 私有硬件差异**：Android 手机的 KMS 驱动（如 msm）对 dumb buffer / atomic
  / page flip 的支持因内核/厂商而异；Lws 使用标准 libdrm 接口，并在失败时打印
  具体步骤。真机接管前建议先用 `--no-output` 验证 Lws，再在 Linux VM 或已交接
  显示的设备上测试 DRM。
- **单输出、单可见窗口**：不支持多显示器、窗口移动/缩放/平铺、旋转（使用模组
  自然方向）；`xdg_popup` 为立即关闭的占位。
- **剪贴板/拖放边界**：`wl_data_device_manager` v3 支持剪贴板与基础 DnD
  （copy/move/ask 动作、enter/motion/drop/finish、失败/取消）；`start_drag` 的
  拖拽图标不渲染，DnD 仅限 Lws 表面之间（不跨父合成器/外部应用）。selection
  按协议在获得键盘焦点前/聚焦期间下发；`wl-clipboard` 的剪贴板工具通过临时
  popup 面获得焦点，因此可正常复制/粘贴。`zwp_primary_selection_device_manager_v1`
  为主选择区提供同样的数据源/offer 语义。
- **输入扩展边界**：pointer constraints 按 pointer focus 激活 lock/confine，
  lock 时隐藏软件光标并发送 relative motion；confine 不额外裁剪（全屏 output
  即边界）；`set_region`/`set_cursor_position_hint` 接受但忽略。快捷键 inhibit
  仅在聚集表面激活时拦截 Lws 的 `Ctrl+End`；`zwp_idle_inhibit_manager_v1` 接受
  inhibitor（Lws 本身没有自动 idle 计时器/屏幕关闭）。没有 pointer gestures、
  tablet-v2、virtual keyboard/pointer。
- **截屏边界**：`wlr-screencopy` 只捕获 Lws CPU canvas（UI/shm 客户端）；嵌套
  模式下父合成器直接显示的 GPU dmabuf 子表面不在截屏/录屏内，且不提供
  linux-dmabuf 输出或 y-invert 标志。
- **尚未实现的协议**：输入法（text-input/input-method）、layer-shell、Xwayland、
  output-management、foreign-toplevel（wlr/ext 及 taskbar 协议）、data-control
  （wlr/ext 剪贴板管理器协议；`wl-copy`/`wl-paste` 已通过 core data-device 工作）、
  idle-notify、gamma、session-lock、export-dmabuf、显式同步/dmabuf feedback。
  `wl_subcompositor` 的同步提交按立即生效处理（不缓存到父表面提交）；
  `wp_fractional_scale` 固定 120；`wp_cursor_shape` 接受请求但始终画 Lws 软件箭头。
  `wp_viewporter` 对象在 wl_surface 销毁后保留到客户端 destroy（符合协议
  `no_surface` 语义）。
- **嵌套窗口固定尺寸**：`--size` 固定 min/max，父合成器运行中改窗口大小不会
  调整 Lws canvas；重开即可。
- **输入**：使用标准 Linux evdev（不需要 libinput）和内置美式 XKB keymap；没有
  libinput 的手势/设备热插拔（运行中新增设备需重启）；嵌套模式由父合成器提供
  输入，父合成器的键盘布局/修饰键状态以按键事件为准（Lws 用 evdev keycode）。
- **Android 10 包**：不是 Android 应用，不会在 Android 桌面里创建窗口/图层；
  在原生 Android 上请用嵌套 Wayland 或 headless；要直接接管 Android 面板，使用
  Linux ARM64 包并在 Linux 容器/Chroot 中按 KWin/labwc 的 DRM 交接方式运行。
- **关闭 `×`**：先发 `xdg_toplevel.close`；500 ms 不响应则从任务列表强制移除。
- **DRM 退出**：不恢复 Android 原先的 CRTC/FB 状态（显示栈已由外部停止）；
  Linux 上退出后保留最后一帧/关闭 CRTC，由显示管理器或下次启动恢复。

## 许可与致谢

- 本项目：GPL-3.0-or-later，见 [`LICENSE`](LICENSE)。
- [Zygone](https://github.com/ravindu644/zygone)（GPL-3.0-or-later）：单文件/输入
  经验、`src/us.xkb`；v0.3.0 不再复用其 Android 屏幕层或 Java 助手。
- [Wayland](https://wayland.freedesktop.org/)（MIT）、
  [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)（MIT；
  v0.4.0 新增 vendored XML：`linux-dmabuf-v1`、`viewporter`、`presentation-time`、
  `fractional-scale-v1`、`cursor-shape-v1`、`single-pixel-buffer-v1`、
  `content-type-v1`、`tearing-control-v1`、`xdg-output-unstable-v1`、
  `xdg-activation-v1`；v0.5.0 新增：`primary-selection-unstable-v1`、
  `pointer-constraints-unstable-v1`、`relative-pointer-unstable-v1`、
  `keyboard-shortcuts-inhibit-unstable-v1`、`idle-inhibit-unstable-v1`、
  `wlr-screencopy-unstable-v1`，核心 `wl_data_device_manager` 来自
  `third_party/wayland/wayland.xml`）。
- [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots)（MIT）：`wlr-screencopy-unstable-v1.xml`（XML 内嵌版权与许可）。
- [libdrm](https://gitlab.freedesktop.org/mesa/drm)（MIT）。
- [libffi](https://github.com/libffi/libffi)（MIT）。
- [stb](https://github.com/nothings/stb)（public domain / MIT）。
- [Noto Sans SC](https://github.com/notofonts/noto-cjk)（SIL OFL 1.1）、
  [DejaVu fonts](https://dejavu-fonts.github.io/)。
- Unicode Unihan 数据（Unicode License）用于拼音首字母表。
- 与 Google/Android 开源项目无隶属关系；Android 是 Google LLC 的商标。
