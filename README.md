# Lws

**一个独立的 Wayland 合成器，单可执行文件，面向 Android 10 ARM64。**

Lws 直接接管 Android 屏幕来显示 Wayland 客户端：连接上来的程序直接铺满整个
output，没有标题栏，桌面没有任务栏；打开新窗口时前一个窗口自动最小化；
`Ctrl+End` 立即进入“最近任务”网格。它不依赖 Android 端的 Zygone 守护进程、
Magisk 模块或配套 App，也不需要 Zygone 的任何可执行文件。和 [Zygone](https://github.com/ravindu644/zygone)
一样，Lws 的所有 Android 运行所需内容（屏幕层、Wayland 协议栈、字体）都打进
**一个**可执行文件里，像 KWin / labwc 一样自己就是一个完整的合成器。

仓库：<https://github.com/KDJCPM/Lws>  
作者：<https://github.com/KDJCPM>  
发布：[v0.1.0](https://github.com/KDJCPM/Lws/releases/tag/v0.1.0) · CI：[Actions](https://github.com/KDJCPM/Lws/actions)

![最近任务界面](docs/screenshot.png)

| 无图标窗口（首字母回退） | `xdg_toplevel_icon_v1` 真实图标 | 滚动与选中 |
|---|---|---|
| ![无图标](docs/screenshot.png) | ![真实图标](docs/screenshot-icons.png) | ![滚动](docs/screenshot-scroll.png) |

## 特性

- **单文件**：`lws` 是静态链接的 Android 10（API 29）ARM64 可执行文件。默认输出
  时它自己启动一个内嵌的 `app_process` 屏幕助手（`liblws.so` + `lws.jar` 打包在
  可执行文件中），不调用 Zygone，不需要 APK、Magisk/KernelSU 模块。
- **全屏、无装饰**：每个 `xdg_toplevel` 都按 output 尺寸配置为
  `activated | fullscreen`，由合成器铺满整个 output；不画标题栏、边框、任务栏。
  同时实现 `zxdg_decoration_manager_v1` 的 server-side 模式，让客户端也不画 CSD
  标题栏。
- **新窗口最小化旧窗口**：任意时刻只有一个窗口可见（最近激活的那个）；其他窗口
  处于最小化状态，不再收到 frame callback，不会在后台空转。
- **最近任务**：`Ctrl+End` 直接进入，无动画。界面按
  [`docs/recent-tasks.svg`](docs/recent-tasks.svg) 绘制：墨黑背景、顶部
  `strftime` 时间/日期、4 列网格、圆形图标、标题、每格右上角的关闭 `×`。
- **图标**：优先使用客户端通过 `xdg_toplevel_icon_v1` 提供的像素图标；没有图标
  时使用标题首字母。中文标题取拼音首字母（`原神` → `Y`、`紫薇` → `Z`、
  `冰箱` → `B`），首字母圆的颜色按 [`docs/icon-colours.txt`](docs/icon-colours.txt)
  的 A–Z 对照表。
- **键盘 / 鼠标 / 触摸**：
  - 最近任务中方向键在 4 列网格里移动选择，`Enter` 进入选中的窗口，
    `Esc` 返回当前窗口；
  - 鼠标左键单击格子进入窗口；单击格子右上角的 `×` 关闭窗口；
  - 触摸单击进入窗口或点 `×` 关闭；上下滑动（或鼠标滚轮）滚动网格；
  - `Ctrl+End` 在最近任务中再次按下会进入选中的窗口。
- **时间日期**：`strftime(3)` 生成 `%H:%M:%S` 和 `%Y-%m-%d`，最近任务显示时每秒
  刷新；本地时区。
- **无头模式**：`--no-output` 不打开任何显示、不需要 root，直接合成到内存，仍然
  提供完整 Wayland socket、输入注入、PNG 截图和 PNG 序列录制，适合离屏渲染、
  截屏、录屏和 CI 测试。真正的 ARM64 产物会在 CI 里用 `qemu-aarch64` 跑无头测试。
- **输入**：Android 端由 root 启动器打开 `/dev/input/event*`，把触摸屏、键盘、
  鼠标、触摸板 fd 传给屏幕进程；触摸屏默认 `EVIOCGRAB`，避免 Android 同时响应。
  也支持 `--evdev` 指定设备。
- **零本机构建**：仓库只通过 GitHub Actions 编译（Debian 13 容器 + Android
  SDK/NDK + musl 交叉工具链）。本地不需要安装 Android SDK，也不在本机编译。

## 运行

### 环境

- Android 10（API 29）ARM64 设备，**已 root**。较新的 Android 版本没有测试保证；
  代码只使用 Android 10 已有的接口。
- 一个能连到 `/data/local/lws/wayland-0` 的 Wayland 客户端（例如 `foot`、
  `weston-terminal`，或运行在 Droidspaces/chroot 里的桌面程序）。
- 默认输出不需要安装 APK、Magisk 模块或 Zygone；只要 `lws` 一个文件。Lws 会
  自己启动 Android 的 `/system/bin/app_process` 来创建全屏 `SurfaceControl` 层。

### 默认输出（Android 屏幕）

```sh
# 推送到手机并执行（需 root）
adb push lws /data/local/tmp/lws
adb shell "su -c 'chmod 755 /data/local/tmp/lws && /data/local/tmp/lws'"
```

启动后会打印：

```
Lws 0.1.0 ...
Wayland socket: /data/local/lws/wayland-0
```

然后客户端连接即可。容器或 chroot 里可以把 `/data/local/lws` bind mount 到
`/run/lws`，并设置：

```sh
export XDG_RUNTIME_DIR=/run/lws
export WAYLAND_DISPLAY=wayland-0
foot
```

如果客户端和 Lws 在同一个 Linux 环境里：

```sh
XDG_RUNTIME_DIR=/data/local/lws WAYLAND_DISPLAY=wayland-0 foot
```

选项：

```sh
lws --help
lws --size 1080x2400        # 覆盖自动读取的屏幕尺寸（调试用）
lws --no-grab               # 不抓取输入设备（默认抓取触摸屏与安全的键盘/鼠标）
lws --control /data/local/lws/ctl --screenshot /data/local/lws/shot.png
```

退出：`Ctrl+C` / `SIGTERM`；或 `--exit-after 秒数`；或 control socket 的 `exit`。
退出时释放输入抓取、关闭 Wayland socket 并让 SurfaceFlinger 丢弃图层。

> 屏幕方向目前使用面板自然方向（`wm size`），不跟随 Android 的旋转。详见“已知限制”。

### 无头模式（离屏 / 截屏 / 录屏）

```sh
# 只合成，不碰 Android；默认 1080x570，与设计稿一致
lws --no-output --size 1080x570

# 3 秒后退出并写一张 PNG
lws --no-output --screenshot /tmp/shot.png --exit-after 3

# 自动化控制 socket（推荐测试与批量渲染）
lws --no-output --control /tmp/lws.ctl --exit-after 30

# 录制 PNG 序列到目录（默认 30 fps）
lws --no-output --record /tmp/frames --record-fps 30
```

无头模式可以：

- 在普通 Linux（包括 x86-64 主机）上配合 qemu 运行 ARM64 产物做 CI 测试；
- 通过 control socket 注入按键、鼠标、触摸，抓取任意时刻的 PNG；
- 通过 `--record` 得到 `frame-000000.png`、`frame-000001.png` … 序列，再用
  ffmpeg 合成视频；
- 不打开 `/dev/input`（除非 `--evdev` 或可访问设备；无头默认不 grab）。

### 最近任务操作

| 输入 | 操作 |
|---|---|
| `Ctrl+End` | 进入最近任务；已在最近任务中则进入当前选中的窗口 |
| `←` `→` `↑` `↓` | 在 4 列网格中移动选择（到达边缘不循环） |
| `Enter` | 进入选中的窗口 |
| `Esc` | 退出最近任务，回到之前的窗口（不切换） |
| 鼠标左键单击格子 | 进入该窗口 |
| 鼠标左键单击格子右上角 `×` | 关闭该窗口（发 `xdg_toplevel.close`） |
| 鼠标滚轮 / 触摸上下滑动 | 滚动网格 |
| 触摸单击格子 / `×` | 进入窗口 / 关闭窗口 |

最近任务只显示已映射的 `xdg_toplevel`；任务按最近使用顺序（MRU）排列，当前窗口
在最前面。打开新窗口会退出最近任务并显示新窗口。关闭当前窗口后，最近使用的下一个
窗口自动成为当前窗口；全部关闭后是空白桌面。`Ctrl+End` 在空桌面也能进入空的最近
任务界面，方便截图和检查布局。

### 图标回退规则

1. 客户端通过 `xdg_toplevel_icon_v1.add_buffer` 提供方形 `wl_shm` 图标，Lws 复制
   像素；`set_icon` 在下一个 `wl_surface.commit` 生效，`set_icon(NULL)` 清空。
   多种尺寸时选择最接近目标显示尺寸（76 × `宽度/1080` 像素）的一档。
2. 没有可用图标时，取标题（没有标题则取 `app_id`，再没有则 `Untitled`）：
   - ASCII 字母/数字：取第一个字母数字并大写；
   - 汉字：取第一个字的拼音首字母（Unihan `kMandarin`/`kHanyuPinyin`，见
     `src/cjk_initial.h`，`原神` → `Y`）；
   - 其他字符：`?`（灰色圆）。
3. 首字母圆的颜色按 A–Z 对照表；`K`/`X` 等深色底使用浅色字 `#e0e0e0`，其余 `#222`。

## 命令行

```
lws [options]

--no-output              无头合成；不需要显示和 root
--size WxH               输出尺寸（无头默认 1080x570；Android 默认读 wm size）
--width N --height N     分开指定输出宽高
--socket NAME            Wayland socket 名（默认 wayland-0）
--runtime-dir DIR        socket 所在目录
                         （默认 $XDG_RUNTIME_DIR，否则 /data/local/lws，
                         普通 Linux 上否则 /tmp/lws-UID）
--control PATH           自动化控制 socket
--screenshot FILE        退出及收到 SIGUSR1 时写当前帧 PNG
--record DIR             运行时写 PNG 帧序列
--record-fps N           录制帧率（默认 30）
--evdev PATH             只用指定输入设备（可重复）
--grab / --no-grab       抓取触摸屏/键盘/鼠标；Android 输出默认抓取，无头默认不抓
--no-cursor              不画软件鼠标指针
--exit-after SECONDS     运行指定秒数后退出（0 为不退出）
-v, --verbose            更多日志
-h, --help               帮助
-V, --version            版本
```

### 自动化控制 socket

`--control PATH` 绑定一个 AF_UNIX 流套接字（模式 0600），每行一条命令，返回一行
`ok ...` 或 `err ...`：

```
status                          -> ok overview=0 active=0 selected=0 tasks=3 scroll=0
list                            -> ok 3 foot|hmcl|原神
key ctrl+end                    -> 按下并释放组合键
key left|right|up|down|enter|esc|a..z|0..9|tab|space|backspace|delete
click X Y                       -> 绝对坐标移动并左键单击
move X Y                        -> 绝对坐标移动指针
scroll N                        -> 滚轮 N 格（正数向下）
touch down X Y | touch move X Y | touch up
swipe X1 Y1 X2 Y2 [steps] [ms]  -> 触摸拖动
screenshot PATH                 -> 立即写当前帧 PNG
exit                            -> 退出合成器
```

`status` 的索引是 MRU 任务列表中的下标，没有时为 `-1`。这个接口用于测试、离线
批量渲染和远程自动化；普通使用不需要它。

## 构建

**不要在本机编译。** 所有构建由 GitHub Actions 完成：

- `.github/workflows/ci.yml` 在干净的 `debian:trixie` 容器里运行
  `scripts/setup-debian.sh`，安装 musl ARM64 交叉编译器、Android SDK/NDK
  （API 29 目标）和 JDK；
- `make android` 依次生成 `lws.jar`、`liblws.so`（NDK，API 29），再把它们
  `.incbin` 进静态 musl ARM64 可执行文件 `output/lws`；
- 构建产物上传为 `lws-android10-arm64` artifact；
- 测试 job 下载该 artifact，用 `qemu-aarch64-static` 直接运行真正的 ARM64 二进制，
  配合主机编译的 Wayland 测试客户端跑完整集成测试，并上传截图；
- 推送 `v*` tag（或手动 `workflow_dispatch` 指定 `tag_name`）会创建 GitHub
  Release，附上 `lws` 和 `SHA256SUMS`。

下载构建产物：

```sh
gh run download --repo KDJCPM/Lws --name lws-android10-arm64
sha256sum -c SHA256SUMS
```

或从 [Releases](https://github.com/KDJCPM/Lws/releases/latest) 页面下载 `lws`、
`SHA256SUMS` 与 `CHANGELOG.md`。当前 `v0.1.0` 的 `lws` SHA-256 为
`7b96d8a3432dc2599237a5c8ef91689be70c6e78027cd453fd15d33d69751b84`，可在
[`docs/VERIFICATION.md`](docs/VERIFICATION.md) 查看构建与测试记录。

### 本地只读检查（可选）

如果只是改代码而不编译，可以：

```sh
git diff --check
python3 tools/gen_cjk_initial.py /path/to/Unihan_Readings.txt src/cjk_initial.h
```

`make host` / `make check` 仅用于 CI 中的主机测试（x86-64），不会产出 Android
发布物；用户要求的 Android 10 ARM64 程序只由 `make android` 生成。CI 的测试
job 会先对主机构建跑一遍完整测试，再对下载到的 ARM64 产物用 qemu 跑同一套测试。

## 架构

```
Android 用户/容器                Lws 单文件 (root)                    Android 系统
foot / weston / 桌面  --->  /data/local/lws/wayland-0  --->  app_process + lws.Screen
                            (Wayland server, xdg-shell,       (SurfaceControl 全屏层,
                             最近任务, CPU 合成)                ANativeWindow RGBA_8888)
                                      ^                              |
                                      | input fds                    v
                               /dev/input/event*  <---  SurfaceFlinger 图层
```

- **`src/compositor.c`**：Wayland display、输出、MRU 窗口管理、重绘调度、
  退出/截图/录制定时器。
- **`src/surface.c` / `src/xdg.c`**：`wl_surface`、shm 缓冲复制、frame callback、
  `xdg-shell`、`xdg-toplevel-icon-v1`、`xdg-decoration`。
- **`src/seat.c`**：`wl_seat`、XKB keymap、键盘/指针/触摸转发与焦点、`Ctrl+End`。
- **`src/overview.c` / `src/render.c` / `src/text.c`**：最近任务布局与输入、CPU
  渲染、stb_truetype 字体与 PNG。
- **`src/main.c` / `src/input.c` / `src/probe.c`**：命令行、无头启动、evdev、
  控制 socket。
- **`src/launcher.c` / `src/android.c` / `src/payload.c` / `java/lws/Screen.java`**：
  Android 启动器、payload 解包、JNI、SurfaceFlinger 图层。
- **`third_party/wayland`**（MIT，Wayland 1.23.1 server 子集）、**`third_party/libffi`**
  （MIT）、**`third_party/stb`**（stb_truetype / stb_image_write，public domain/MIT）、
  **`third_party/fonts`**（Noto Sans SC OFL、DejaVu 字体许可）。
- `src/us.xkb` 取自 Zygone（GPL-3.0-or-later）的美式键位表；`src/cjk_initial.h` 由
  Unicode Unihan 数据生成。

Lws 不复用 Zygone 的 daemon/模块/APK 逻辑，只沿用了其单文件打包方式、Android 10
上的 SurfaceControl/输入经验与美式 XKB keymap。整个项目以 GPL-3.0-or-later 发布。

### 不实现 / 已知限制

- 单个 output、单个可见窗口；不支持窗口移动、缩放、平铺、多显示器。
- 不实现真正的 `xdg_popup`（菜单/提示框）与 `wl_subsurface`；不实现
  `linux-dmabuf`。`xdg_popup` 只创建一个立即 `popup_done` 的占位对象，避免客户端
  挂起，但菜单不会显示。客户端只能使用 `wl_shm` 软件缓冲（Wayland 协议要求客户端
  在 dmabuf 不可用时回退到 shm）。这适合终端、编辑器、轻度桌面应用；视频/游戏类
  GPU 客户端性能有限。
- 不实现剪贴板（`wl_data_device`）、输入法、layer-shell、Xwayland 集成。
- Android 输出使用面板自然方向，不跟随系统旋转；横屏使用建议用 `--size` 调整或
  在无头模式渲染。全屏应用的输入映射为 output 像素坐标。
- Android 输出需要 root：启动器要打开 `/dev/input`、创建 SurfaceFlinger 图层并以
  uid 1000/gid 1003 启动 `app_process`。
- 不主动关闭屏幕/调整亮度/音量，也不接管电源键；退出用 `Ctrl+C`、`--exit-after`、
  control socket 或终止进程。
- `app_process` 是 Android 系统自带组件（不是 Zygone 程序）；屏幕层通过它创建，
  这是 Android 10 上无需 APK 的原生全屏图层方案。
- 关闭 `×` 先发送标准 `xdg_toplevel.close`；若客户端 500 ms 内不响应，Lws 会强制
  把该窗口从任务列表移除，避免无法关闭的窗口卡在最近任务里。
- 输入热插拔：启动时扫描 `/dev/input/event*`；运行中新增设备需要重启 Lws。

## 测试

CI 的 `test` job 先对主机构建运行测试，再针对真正的 `output/lws`（ARM64，qemu）
运行同一套测试（当前 569 项检查全部通过，见 [验证记录](docs/VERIFICATION.md)）：

- 空任务最近任务截图（背景、网格线、边框、时钟/日期墨水、布局尺寸）；
- 3 个无图标窗口：MRU 顺序、字母回退颜色（F/H/Y）、标题、选中框、旧窗口最小化；
- 方向键选择 + `Enter` 切换窗口，桌面显示对应客户端颜色；
- `xdg_toplevel_icon_v1` 图案图标覆盖首字母圆；
- 点击 `×` 关闭窗口；
- 触摸滑动滚动网格、触摸点击进入窗口；
- `Ctrl+End` / `Esc` 切换、时钟每秒更新、退出截图。

本地没有 ARM64 设备时也可以用 qemu 跑：

```sh
# 仅当 CI 已构建/下载 output/lws 后；本机不编译 Android 产物
qemu-aarch64-static output/lws --no-output --size 1080x570
```

## 许可与致谢

- 本项目：GPL-3.0-or-later，见 [`LICENSE`](LICENSE)。
- [Zygone](https://github.com/ravindu644/zygone)（GPL-3.0-or-later）：单文件
  payload 打包思路、Android 10 SurfaceControl 图层与输入抓取经验、`src/us.xkb`。
- [Wayland](https://wayland.freedesktop.org/)（MIT）与
  [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)（MIT）。
- [libffi](https://github.com/libffi/libffi)（MIT）。
- [stb](https://github.com/nothings/stb)（public domain / MIT）。
- [Noto Sans SC](https://github.com/notofonts/noto-cjk)（SIL OFL 1.1）与
  [DejaVu fonts](https://dejavu-fonts.github.io/)。
- Unicode Unihan 数据（Unicode License）用于生成拼音首字母表。
