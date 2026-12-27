# Lws

**一个纯 C 的标准 Wayland 合成器：DRM/KMS、嵌套 Wayland、Headless。**

Lws 用标准的 Linux 图形栈接管显示，不再创建 Android SurfaceFlinger 图层，
也不使用 `libgui`、Java、dex、JNI 或 `app_process`：

- **DRM/KMS**（默认）：通过 `libdrm` 直接做 atomic modeset / page flip，dumb buffer
  软件合成，自己拥有 connector/CRTC——和 labwc/KWin 的 DRM 后端是同一类标准做法。
- **嵌套 Wayland**（`--backend=wayland` 或 `LWS_BACKEND=wayland`）：像 labwc 的
  `WLR_BACKENDS=wayland` 一样，把 Lws 作为 `xdg_toplevel` 嵌进另一个 Wayland
  合成器（labwc/KWin/weston），并转发父合成器的键盘、鼠标、触摸输入。
- **Headless**（`--no-output`）：只合成到内存，适合离屏、截图、录屏和 CI。

Lws **不要求 root**，不会停止 SurfaceFlinger/composer，也不依赖 Android 私有
显示 ABI。任何需要特权或系统状态的事情（例如在 Android 设备上把面板从 Android
交出来）都由外部环境完成；Lws 本身只用标准设备权限运行，像普通 Linux 合成器
一样。

仓库：<https://github.com/KDJCPM/Lws>  
作者：<https://github.com/KDJCPM>  
发布：[v0.3.0](https://github.com/KDJCPM/Lws/releases/tag/v0.3.0) · CI：[Actions](https://github.com/KDJCPM/Lws/actions)

![最近任务界面](docs/screenshot.png)

| 真实图标与首字母回退 | 滚动与选中 |
|---|---|
| ![图标](docs/screenshot-icons.png) | ![滚动](docs/screenshot-scroll.png) |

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
  - **Headless**：无显示、无 root、无 DRM；完整 Wayland server + 控制 socket +
    PNG 截图/录制。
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
tar -xzf lws-v0.3.0-linux-arm64.tar.gz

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
Lws 0.3.0 wayland 1080x570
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

**不要在本机编译 Lws。** 所有构建在 GitHub Actions 中完成：

- **Android 10 ARM64**（`debian:trixie` + Android NDK r27c）：
  `make android` → `dist/lws-v0.3.0-android10-arm64.tar.gz`；
- **Linux ARM64**（`debian:bookworm` + `gcc-aarch64-linux-gnu`，glibc 2.36 基线）：
  `make linux` → `dist/lws-v0.3.0-linux-arm64.tar.gz`；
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

结果、截图与尚未在 CI 验证的 DRM 真机部分见
[`docs/VERIFICATION.md`](docs/VERIFICATION.md)；后端细节见
[`docs/ANDROID10-ABI.md`](docs/ANDROID10-ABI.md) 已删除，DRM/嵌套设计见
[`docs/BACKENDS.md`](docs/BACKENDS.md)。

## 限制

- **软件合成**：DRM 后端使用 CPU canvas + dumb buffer，不依赖 GPU/EGL/GBM；
  高分辨率高刷新率和大面积动画会很吃 CPU。没有硬件光标平面/overlay。
- **DRM 私有硬件差异**：Android 手机的 KMS 驱动（如 msm）对 dumb buffer / atomic
  / page flip 的支持因内核/厂商而异；Lws 使用标准 libdrm 接口，并在失败时打印
  具体步骤。真机接管前建议先用 `--no-output` 验证 Lws，再在 Linux VM 或已交接
  显示的设备上测试 DRM。
- **单输出、单可见窗口**：不支持多显示器、窗口移动/缩放/平铺、旋转（使用模组
  自然方向）；`xdg_popup` 为立即关闭的占位；`wl_subsurface`、`linux-dmabuf`、
  剪贴板、输入法、layer-shell、Xwayland 均未实现；客户端只能 `wl_shm`。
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
  [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)（MIT）。
- [libdrm](https://gitlab.freedesktop.org/mesa/drm)（MIT）。
- [libffi](https://github.com/libffi/libffi)（MIT）。
- [stb](https://github.com/nothings/stb)（public domain / MIT）。
- [Noto Sans SC](https://github.com/notofonts/noto-cjk)（SIL OFL 1.1）、
  [DejaVu fonts](https://dejavu-fonts.github.io/)。
- Unicode Unihan 数据（Unicode License）用于拼音首字母表。
- 与 Google/Android 开源项目无隶属关系；Android 是 Google LLC 的商标。
