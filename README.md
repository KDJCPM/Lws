# Lws

**一个纯 C 的独立 Wayland 合成器，面向 Android 10 ARM64。**

Lws 直接接管 Android 屏幕来显示 Wayland 客户端：连接上来的程序直接铺满整个
output，没有标题栏，桌面没有任务栏；打开新窗口时前一个窗口自动最小化；
`Ctrl+End` 立即进入“最近任务”网格。它不依赖 Android 端的 Zygone 守护进程、
Magisk 模块或配套 App，也不需要 Java、dex、JNI 或 `app_process`。

和 [Zygone](https://github.com/ravindu644/zygone) 一样，Lws 的 Android 屏幕
路径是自带的；不同之处是 Lws 用**纯 C** 直接调用 SurfaceFlinger 的
`SurfaceComposerClient`（通过 `dlopen("libgui.so")`）创建全屏图层，自己合成
Wayland 画面。除 Android 系统库外的依赖全部编译成动态库，随包放在
`lib/` 下，可执行文件通过 **RUNPATH `$ORIGIN/../lib`** 找到它们。

仓库：<https://github.com/KDJCPM/Lws>  
作者：<https://github.com/KDJCPM>  
发布：[v0.2.0](https://github.com/KDJCPM/Lws/releases/tag/v0.2.0) · CI：[Actions](https://github.com/KDJCPM/Lws/actions)

![最近任务界面](docs/screenshot.png)

| 无图标窗口（首字母回退） | `xdg_toplevel_icon_v1` 真实图标 | 滚动与选中 |
|---|---|---|
| ![无图标](docs/screenshot.png) | ![真实图标](docs/screenshot-icons.png) | ![滚动](docs/screenshot-scroll.png) |

## 特性

- **纯 C**：整个项目只有 C 源码（`src/*.c`、`src/*.h`）；没有 Java、Kotlin、
  C++、JNI、dex、APK 或 `app_process` 助手。
- **Android 10 ARM64 单包**：Android 10（API 29）ARM64 的 `bin/lws` +
  `lib/`；由 NDK 交叉编译，动态链接 bionic。除 Android 系统库外，所有依赖
  （`liblws.so`、`libwayland-server.so`、`libffi.so`）都在包里，并通过
  `$ORIGIN/../lib` 解析。
- **直接 SurfaceFlinger 图层**：以 root 运行，用 `dlopen("libgui.so")` 解析
  Android 10 的 `SurfaceComposerClient` 私有 ABI，调用
  `createSurfaceChecked` 创建 RGBA_8888 全屏 root layer；因为 Android 10 的
  WindowManager 给壁纸/应用窗口的 z 序是 11000/21000，新图层默认 z=0 会被压在
  下面，Lws 还会按 Android 10 的 `Transaction` 内存布局（vtable + 内联默认构造
  的成员布局）调用 `setLayer(INT_MAX-1)`/`show`/`apply(false)` 把它提到最上层。
  然后取 `SurfaceControl::getSurface()`，把其中的 `ANativeWindow` 交给
  `ANativeWindow_lock`/`unlockAndPost` 呈现。不需要 WindowManager、Activity、
  Java 或 Zygone 的屏幕进程。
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
- **无头模式**：`--no-output` 不打开任何显示、不需要 root，甚至不需要 Android
  系统库（除了 bionic 本身）；仍然提供完整 Wayland socket、输入注入、PNG 截图
  和 PNG 序列录制，适合离屏渲染、截屏、录屏和 CI 测试。
- **输入**：同一进程直接打开 `/dev/input/event*`，读取触摸屏、键盘、鼠标、
  触摸板；Android 输出默认 `EVIOCGRAB` 触摸屏和安全的键盘/鼠标，避免 Android
  同时响应。也支持 `--evdev` 指定设备。
- **零本机构建**：仓库只通过 GitHub Actions 编译（Debian 13 容器 + Android
  NDK r27c）。本机不需要 Android SDK，也不在本机编译。

## 包结构

```
lws/
├── bin/
│   └── lws                  # ELF 64-bit ARM aarch64，动态链接；RUNPATH=$ORIGIN/../lib
└── lib/
    ├── liblws.so            # 合成器、xdg-shell、最近任务、渲染、Android 显示（RUNPATH=$ORIGIN）
    ├── libwayland-server.so # Wayland 1.23.1 server 子集（RUNPATH=$ORIGIN）
    └── libffi.so            # libwayland-server 的 closure 依赖（Android 构建不版本化）
```

依赖链：

```
bin/lws
 ├─ liblws.so              ($ORIGIN/../lib)
 │   ├─ libwayland-server.so ($ORIGIN)
 │   │   └─ libffi.so        ($ORIGIN)
 │   └─ libffi.so
 ├─ libwayland-server.so
 ├─ libffi.so
 └─ Android 系统库：libc.so、libm.so、libdl.so（以及运行时 dlopen 的
    libandroid.so / libgui.so / libutils.so / libbinder_ndk.so）
```

- **不打包** Android 系统库（bionic、libandroid、libgui、libutils、
  libbinder_ndk 等）；这些由设备提供。
- **不依赖** Java、dex、`app_process`、Zygone daemon/模块/APK。
- 不要把 `bin/lws` 单独拷走；它需要旁边的 `../lib`。整个 `lws/` 目录（或压缩包解压
  后的目录）一起搬运。

## 运行

### Android 10 ARM64（默认输出）

环境：Android 10（API 29）ARM64 设备，**已 root**；Wayland 客户端（例如
`foot`、`weston-terminal` 或容器里的桌面程序）。

```sh
# 解压发布包
tar -xzf lws-v0.2.0-android10-arm64.tar.gz

# 把整个 lws/ 目录推到手机（必须保留 bin/ 与 lib/ 的相对位置）
adb push lws /data/local/tmp/lws
adb shell "su -c 'chmod -R 755 /data/local/tmp/lws/bin /data/local/tmp/lws/lib'"
adb shell "su -c '/data/local/tmp/lws/bin/lws'"
```

启动后会打印：

```
Lws 0.2.0 android 1080x2400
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

常用选项：

```sh
bin/lws --help
bin/lws --size 1080x2400        # 覆盖自动读取的屏幕尺寸
bin/lws --no-grab               # 不抓取输入设备（默认抓取触摸屏与安全的键盘/鼠标）
bin/lws --control /data/local/lws/ctl --screenshot /data/local/lws/shot.png
```

退出：`Ctrl+C` / `SIGTERM`；或 `--exit-after 秒数`；或 control socket 的 `exit`。
退出时释放输入抓取、关闭 Wayland socket，并让 SurfaceFlinger 丢弃图层（进程退出
时自动发生）。

> Android 输出直接使用 Android 10 的私有 `libgui` ABI；只在 AOSP/接近 AOSP 的
> Android 10 上验证过符号。厂商 ROM 改写 ABI 时可能失败，日志会指出缺失的符号。
> 屏幕方向目前使用面板自然方向（`wm size`），不跟随 Android 的旋转。

### 无头模式（离屏 / 截屏 / 录屏）

`--no-output` 完全跳过 Android 显示路径；不加载 `libgui`/`libandroid`，不需要 root。

```sh
# 只合成，不碰 Android；默认 1080x570，与设计稿一致
bin/lws --no-output --size 1080x570

# 3 秒后退出并写一张 PNG
bin/lws --no-output --screenshot /tmp/shot.png --exit-after 3

# 自动化控制 socket（推荐测试与批量渲染）
bin/lws --no-output --control /tmp/lws.ctl --exit-after 30

# 录制 PNG 序列到目录（默认 30 fps）
bin/lws --no-output --record /tmp/frames --record-fps 30
```

无头模式可以：

- 在普通 Linux 上配合 qemu 运行 ARM64 包做 CI 测试（见“测试”）；
- 通过 control socket 注入按键、鼠标、触摸，抓取任意时刻的 PNG；
- 通过 `--record` 得到 `frame-000000.png`、`frame-000001.png` … 序列，再用
  ffmpeg 合成视频；
- 不读取输入设备（除非 `--evdev`；无头默认不 grab）。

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
bin/lws [options]

--no-output              无头合成；不需要显示、root 或 Android 库
--size WxH               输出尺寸（无头默认 1080x570；Android 默认读 wm size）
--width N --height N     分开指定输出宽高
--socket NAME            Wayland socket 名（默认 wayland-0）
--runtime-dir DIR        socket 所在目录（默认 $XDG_RUNTIME_DIR；
                         Android 输出否则 /data/local/lws；无头模式否则 /tmp/lws-UID）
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
  `scripts/setup-debian.sh`，安装 Android NDK r27c、`wayland-scanner`，以及
  `sdkmanager` 所需的 JDK（只用于下载 NDK，不参与 Lws 构建）；
- `make android dist` 依次构建共享库 `libffi.so`、`libwayland-server.so`、
  `liblws.so` 和 `bin/lws`，打包成
  `dist/lws-v0.2.0-android10-arm64.tar.gz`；
- 构建 job 校验 `bin/lws` 是 AArch64 动态 ELF、RUNPATH 为 `$ORIGIN/../lib`、
  `NEEDED` 中的非 Android 系统库全部存在于 `lib/`，并且包内没有 jar/dex/apk；
- 测试 job 先构建 host 版本（同一套 C 代码 + 同一套 `bin/lib` 布局和 RUNPATH）
  并跑完整测试；再把下载到的 ARM64 包解压，用 `qemu-aarch64-static` 加一个从
  Android 10 系统镜像提取的最小 bionic sysroot 跑同一套测试；
- 推送 `v*` tag（或手动 `workflow_dispatch` 指定 `tag_name`）会创建 GitHub
  Release，附上 tar.gz、`SHA256SUMS` 和 `CHANGELOG.md`。

下载构建产物：

```sh
gh run download --repo KDJCPM/Lws --name lws-android10-arm64
tar -xzf lws-v0.2.0-android10-arm64.tar.gz
```

或从 [Releases](https://github.com/KDJCPM/Lws/releases/latest) 下载。

### 构建细节

- **libffi**：从 `third_party/libffi` 配置成共享库（Android 用 NDK
  `aarch64-linux-android29-clang`，host 用本机 `cc`），产物复制到
  `lib/libffi.so`（Android 的 libtool 配置不版本化共享库）。
- **libwayland-server**：`third_party/wayland` 的 1.23.1 server 子集，
  `-shared -Wl,-soname,libwayland-server.so -Wl,-rpath,'$ORIGIN'`，链接
  `libffi.so`。
- **liblws**：合成器、`xdg-shell`、输入、最近任务、渲染、Android 显示接口；
  `-Wl,-rpath,'$ORIGIN'`。
- **bin/lws**：CLI、输入探针、`entry`；链接 `liblws`、`libwayland-server`、
  `libffi`；`-Wl,-rpath,'$ORIGIN/../lib' -Wl,--enable-new-dtags`。Android 的
  bionic linker 只支持 DT_RUNPATH（不支持 DT_RPATH），所以显式使用
  `--enable-new-dtags`。
- **Android 系统库**：链接时只用 bionic 的 `libc`、`libm`、`libdl`；运行时
  `dlopen` 系统 `libandroid.so`（`ANativeWindow_*`）以及 `libgui.so`、
  `libutils.so`、`libbinder_ndk.so`（SurfaceFlinger 图层）。它们不进入包内。

`make host` / `make check` 用于 CI 的 host 测试，不会产出 Android 发布物；用户
要求的 Android 10 ARM64 包只由 `make android` 生成。

## 架构

```
纯 C 进程（root，Android 输出）
  CLI / 输入探针 (main.c, probe.c)
        │
        ▼
  liblws.so ── libwayland-server.so ── libffi.so
   ├─ Wayland 协议：wl_surface / wl_shm / xdg-shell / icon / decoration
   ├─ 窗口管理：MRU、全屏、最小化、关闭兜底
   ├─ 最近任务/渲染：CPU 合成、stb_truetype 字体、PNG
   └─ android_display.c
        ├─ dlopen("libgui.so") → SurfaceComposerClient::getDefault /
        │   createSurfaceChecked / SurfaceControl::getSurface
        ├─ Android 10 Transaction 布局 → setLayer(INT_MAX-1)/show/apply(false)
        ├─ dlopen("libandroid.so") → ANativeWindow_lock / unlockAndPost
        └─ 输出 RGBA_8888 到 SurfaceFlinger 顶层 root 图层
```

- **`src/compositor.c`**：Wayland display、输出、MRU 窗口管理、重绘调度、
  退出/截图/录制定时器。
- **`src/surface.c` / `src/xdg.c`**：`wl_surface`、shm 缓冲复制、frame callback、
  `xdg-shell`、`xdg-toplevel-icon-v1`、`xdg-decoration`。
- **`src/seat.c`**：`wl_seat`、XKB keymap、键盘/指针/触摸转发与焦点、`Ctrl+End`。
- **`src/overview.c` / `src/render.c` / `src/text.c`**：最近任务布局与输入、CPU
  渲染、stb_truetype 字体与 PNG。
- **`src/main.c` / `src/input.c` / `src/probe.c` / `src/util.c`**：命令行、无头
  启动、evdev、控制 socket、Android 显示打开/关闭。
- **`src/android_display.c`**：纯 C 的 `libgui` ABI 调用和 `ANativeWindow` 呈现。
- **`src/entry.c`**：`main` → `lws_main` 的薄入口。
- **`third_party/wayland`**（MIT，Wayland 1.23.1 server 子集）、**`third_party/libffi`**
  （MIT）、**`third_party/stb`**（stb_truetype / stb_image_write，public domain/MIT）、
  **`third_party/fonts`**（Noto Sans SC OFL、DejaVu 字体许可）。
- `src/us.xkb` 取自 Zygone（GPL-3.0-or-later）的美式键位表；`src/cjk_initial.h` 由
  Unicode Unihan 数据生成。

Lws 不复用 Zygone 的 daemon/模块/APK/Java 助手，只沿用了其输入经验与美式 XKB
keymap；Android 屏幕层现在是 Lws 自己的纯 C `libgui` ABI 实现。整个项目以
GPL-3.0-or-later 发布。

### 不实现 / 已知限制

- 单个 output、单个可见窗口；不支持窗口移动、缩放、平铺、多显示器。
- 不实现真正的 `xdg_popup`（菜单/提示框）与 `wl_subsurface`；不实现
  `linux-dmabuf`。`xdg_popup` 只创建一个立即 `popup_done` 的占位对象；客户端只能
  使用 `wl_shm` 软件缓冲。适合终端、编辑器、轻度桌面应用；视频/游戏类 GPU 客户端
  性能有限。
- 不实现剪贴板（`wl_data_device`）、输入法、layer-shell、Xwayland 集成。
- Android 输出依赖 Android 10 的私有 `libgui`/`SurfaceComposerClient` ABI（符号
  按 VNDK v29 核对）；只在 Android 10 上设计，不保证 Android 11+ 或厂商改写 ABI
  的 ROM。`libgui.so` 加载失败/符号缺失/SurfaceFlinger 拒绝时会打印具体原因。
- Android 输出需要 root：创建 SurfaceFlinger 根图层、打开 `/dev/input` 并抓取
  设备。root uid 0 在 Android 10 的权限检查中被视为 system/root，可访问
  SurfaceFlinger。图层创建后默认 z=0；Lws 用一套按 Android 10 VNDK v29 反推并
  核对的 `Transaction` 内存布局（其默认构造函数是内联的，libgui 不导出）调用
  `setLayer(INT_MAX-1)`、`show`、`apply(false)`，把它提到系统 UI 之上。若某个
  ROM 缺少 Transaction vtable/方法符号，Lws 会打印警告并保留 z=0（可能被 Android
  界面遮挡）；若 `apply` 返回错误则启动失败。详见
  [`docs/ANDROID10-ABI.md`](docs/ANDROID10-ABI.md)。
- Android 输出使用面板自然方向，不跟随系统旋转；横屏使用建议用 `--size` 调整或
  在无头模式渲染。
- 不主动关闭屏幕/调整亮度/音量，也不接管电源键；`/sys/power/wake_lock` 为
  best-effort（若可写则保持亮屏）；退出用 `Ctrl+C`、`--exit-after`、control
  socket 或终止进程。
- 关闭 `×` 先发送标准 `xdg_toplevel.close`；若客户端 500 ms 内不响应，Lws 会强制
  把该窗口从任务列表移除。
- 输入热插拔：启动时扫描 `/dev/input/event*`；运行中新增设备需要重启 Lws。
- 测试环境没有 Android 设备/SurfaceFlinger：默认输出的真机路径未在 CI 中实跑；
  CI 验证的是同一包在 Android 10 bionic 下的无头合成、`libgui` 符号与 ABI
  的静态核对，以及 `Transaction` 布局在 VNDK v29 `libgui.so` 反汇编中的核对。
  真机上首次运行请用 `-v` 查看已解析的符号与 `layer z-order: ... applied` 日志。

## 测试

CI 的 `test` job 对同一份纯 C 代码跑两遍完整测试：

1. **host**：`make host` 产出 `output/host/lws/bin/lws`（与 Android 包相同的
   `bin/` + `lib/` 布局、RUNPATH `$ORIGIN/../lib`），原生运行；
2. **qemu + Android 10 bionic sysroot**：把发布的 ARM64 包解压到
   `extracted/lws/`，用 `qemu-aarch64-static -L build/android10-sysroot` 运行
   `extracted/lws/bin/lws --no-output`。sysroot 由
   `scripts/fetch-android10-sysroot.sh` 从 Android 10 系统镜像提取
   `linker64`、`libc.so`、`libm.so`、`libdl.so`。

覆盖 T1 空最近任务布局、T2 MRU/首字母/最小化/方向键/Enter/Esc/Ctrl+End、
T3 真实图标与回退、T4 点击 `×` 与 500ms 兜底关闭、T5 触摸滑动/自动滚动/点击/
滚轮、T6 时钟每秒刷新、T7 退出截图。当前结果与截图见
[`docs/VERIFICATION.md`](docs/VERIFICATION.md)。

## 许可与致谢

- 本项目：GPL-3.0-or-later，见 [`LICENSE`](LICENSE)。
- [Zygone](https://github.com/ravindu644/zygone)（GPL-3.0-or-later）：单文件打包
  思路、Android 屏幕/输入经验、`src/us.xkb`。
- [Wayland](https://wayland.freedesktop.org/)（MIT）与
  [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)（MIT）。
- [libffi](https://github.com/libffi/libffi)（MIT）。
- [stb](https://github.com/nothings/stb)（public domain / MIT）。
- [Noto Sans SC](https://github.com/notofonts/noto-cjk)（SIL OFL 1.1）与
  [DejaVu fonts](https://dejavu-fonts.github.io/)。
- Unicode Unihan 数据（Unicode License）用于生成拼音首字母表。
- Android 的 `libgui`/`libandroid` 是 Android 系统组件；Lws 仅在运行时通过
  `dlopen`/`dlsym` 调用其 ABI，未包含 AOSP 源码。Android 是 Google LLC 的商标；
  本项目与 Google、Android 开源项目无隶属关系。
