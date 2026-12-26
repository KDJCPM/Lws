# 验证记录

本页记录 Lws 的构建与测试证据。所有编译都在 GitHub Actions 中完成，没有在本机
编译。构建机是干净的 `debian:trixie` 容器，安装 Android SDK（platform 36、
build-tools 36.0.0、NDK 27.2.12479018）、JDK 21、musl ARM64 交叉工具链和
`libwayland-bin`。

## 构建

- 工作流：[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)
- 构建目标：`make android`，只产出 Android 10（API 29）ARM64 的单个静态可执行
  文件 `output/lws`；Android 屏幕助手 `lws.jar` 与 `liblws.so` 被 `.incbin` 进
  该文件，不在产物之外留下任何运行依赖。
- 构建完成后工作流检查 `file output/lws` 为 `ELF 64-bit LSB ... ARM aarch64,
  statically linked`，计算 `SHA256SUMS`，并上传 artifact
  `lws-android10-arm64`。
- 当前发布：[v0.1.1](https://github.com/KDJCPM/Lws/releases/tag/v0.1.1)，由 tag
  构建运行
  [run 51960577237](https://github.com/KDJCPM/Lws/actions/runs/51960577237)
  （提交 `caa991dfc384`）产出；同一运行里的 host 与 qemu 测试均通过，release job
  发布了 `lws`、`SHA256SUMS` 与 `CHANGELOG.md`。
- 发布产物约 20 MB（`lws` 单个文件），其 SHA-256 为
  `464d7aa210e691fb4470f7e225580abfcc791d0e7f48406fbd289fe3e454e05b`，
  与 Release 附带的 `SHA256SUMS` 一致（下载后校验为 `lws: OK`）。可下载后执行：

  ```sh
  sha256sum -c SHA256SUMS
  file lws
  ```

## 自动化测试

测试 job 下载构建 job 的 artifact，然后用两种方式运行同一套
[`tests/suite.py`](../tests/suite.py)：

1. **host**：`make host` 构建 x86-64 主机版 `lws`，原生运行。
2. **qemu**：直接用 `qemu-aarch64-static` 运行发布用的 ARM64 静态二进制
   `output/lws`，Wayland 客户端是主机编译的 `test-window`。这验证的是真正要交付
   的文件，而不是另一份构建。

测试通过控制 socket 注入键盘、鼠标和触摸事件，并用 Pillow 对截图逐像素断言。
当前结果：host 与 qemu 两次运行均为 **569 项检查全部通过**
（`ALL TESTS PASSED (569 checks)`；tag 运行同样通过）。覆盖内容：

| 编号 | 内容 |
|---|---|
| T1 | 无窗口时 `Ctrl+End` 进入最近任务：1080×570 布局、背景、边框、网格线、时钟/日期墨迹、空单元格无 `×`。 |
| T2 | 从旧到新打开 `原神`/`hmcl`/`foot`：MRU 顺序、首字母回退（F/H/Y 及配色）、新窗口最小化旧窗口、方向键选择与边界、`Enter` 切换、`Esc` 不切换、`Ctrl+End` 切到选中窗口。 |
| T3 | `xdg_toplevel_icon_v1` 的纯色/图案 128×128 图标覆盖首字母圆；无图标窗口仍用首字母 (`N`)；退出截图保持图标。 |
| T4 | 点击 `×` 关闭非当前窗口；关闭当前窗口后选择与活动窗口落到下一个；忽略 `xdg_toplevel.close` 的窗口在约 0.53 s 后被 500 ms 兜底移除，客户端仍存活。 |
| T5 | 1080×300 下 6 个窗口：触摸上滑滚动、滚动钳制、方向键自动滚动（上/下）、`Esc` 回到当前窗口、触摸点击进入指定窗口、鼠标滚轮滚动。 |
| T6 | 最近任务中的时钟区域每秒变化（`strftime` 本地时间），其余布局保持稳定。 |
| T7 | 控制 socket `exit` 后进程退出码为 0，`--screenshot` 在退出时写出可读 PNG。 |

测试截图（`tests/out/`，由 CI 上传为 `lws-test-screenshots`）中的代表帧已复制到
本文档目录：

- [`screenshot.png`](screenshot.png)：三个无图标窗口的最近任务（对应设计稿顺序）。
- [`screenshot-icons.png`](screenshot-icons.png)：`xdg_toplevel_icon_v1` 图案/纯色
  图标与首字母回退。
- [`screenshot-scroll.png`](screenshot-scroll.png)：1080×300 下选中第二行并自动滚动。

另外在本地用下载到的发布产物（`qemu-aarch64-static`，只运行不编译）做了手工检查：
`--help`、`--version`、`--no-output` 启动、控制 socket 的
`status/list/key/screenshot/exit`、`SIGUSR1` 截图、`--record` PNG 序列
（`frame-000000.png` 起）、非 root 且未设置 `XDG_RUNTIME_DIR` 时回退到
`/tmp/lws-UID`，以及非 Android 环境下默认输出的错误提示，均符合预期。

## 未能在本环境验证的部分

- **真实 Android 10 ARM64 设备上的默认输出路径**：当前环境没有 Android 设备或
  模拟器，无法实际运行 `SurfaceControl` 全屏层、`app_process` 助手、`wm size`、
  `/dev/input` 抓取、`EVIOCGRAB` 与唤醒锁。这些代码参考了上游 Zygone 在
  Android 10+ 上验证过的做法（`SurfaceControl.Builder`、`setLayerStack(0)`、
  `Surface(SurfaceControl)`、`ANativeWindow_lock`、uid 1000/gid 1003 的
  `app_process`、根进程打开输入设备后传 fd），并做了静态审查；首次上真机仍应
  先跑一次 `lws --no-output`（不依赖 Android 输出）与一次普通 `lws` 观察日志。
- **旋转**：Android 输出使用面板自然方向，不跟随系统旋转（见 README 限制）。
- **GPU 客户端 / 弹出菜单**：只支持 `wl_shm` 与全屏 toplevel；`xdg_popup` 为
  立即关闭的占位实现，未做真实弹出层。
