# wallpaper

[English](README.md) | 简体中文

一个用 C 编写的轻量级 Wayland 视频壁纸渲染器。常驻后台守护进程通过
FFmpeg/VA-API 或 CUDA 解码视频，使用 EGL 和 OpenGL ES 在
`wlr-layer-shell` 背景层上渲染画面，并通过 DMA-BUF 零拷贝导入呈现视频帧。
一个轻量 CLI 客户端通过本地 Unix 套接字控制守护进程。

## 特性

- 通过 FFmpeg 使用 VA-API 和 CUDA 硬件解码，支持将多层 VA-API 帧映射为
  NV12，并在可用时回退到 CPU 传输。
- 零拷贝显示：解码得到的 DRM DMA-BUF 平面直接导入为 EGLImage，通过
  `GL_OES_EGL_image_external` 采样。
- 原生 Wayland layer-shell 背景层，四边锚定并排除键盘交互。
- 共享播放：显示相同视频文件且解析出的解码选择相同的输出，共享同一个解码器、
  播放时钟、当前帧和 GPU 源纹理；每个输出仍拥有独立的 layer surface 和
  渲染目标。
- 不同视频文件或不同解析解码选择使用相互独立的播放。
- 原子化的 `set` 和 `clear` 命令，失败时不会破坏已有分配。
- 可读的 XDG 配置文件：成功的 `set`/`clear` 会自动保存分配，守护进程启动时
  自动恢复。
- `set` 会自动启动守护进程；最后一个壁纸被清除或其输出消失后守护进程自动退出。
- 每个输出独立进行保持宽高比的 cover 缩放，即使分辨率和宽高比不同，视频也能
  铺满屏幕且不变形。
- 支持无缝循环播放、基于时间戳的帧调度、HiDPI 缩放和运行时尺寸调整。
- 响应 `SIGINT`/`SIGTERM` 并正常退出。
- 不使用 `wl_shm`，也不通过 CPU 缓冲区拷贝解码帧。
- 不在范围内：音频、暂停/跳转、静态图片、配置热重载、基于内容的文件去重，
  以及跨 `EGLDisplay` 的纹理共享。

## 依赖

### 构建依赖

- Linux 系统及 C 编译器（GCC 或 Clang）
- Meson 和 Ninja
- `pkg-config` 和 `wayland-scanner`
- `wayland-client`、`wayland-egl`、EGL、OpenGL ES 2（`glesv2`）
- `libdrm`
- FFmpeg 开发库：`libavformat`、`libavcodec`、`libavutil`、`libswscale`

### 运行依赖

- 支持 layer-shell 协议（`zwlr_layer_shell_unstable_v1`）的 Wayland 合成器
- 可正常工作的 VA-API 或 CUDA 解码 GPU 和驱动
- 支持 DMA-BUF 导入（`EGL_EXT_image_dma_buf_import`）以及
  `GL_OES_EGL_image`、`GL_OES_EGL_image_external` 的 EGL/GLES 驱动

## 构建

```bash
meson setup build
meson compile -C build
meson test -C build
```

如需直接运行 `wallpaper`，可执行 `meson install -C build` 安装，或将构建目录
加入 `PATH`。

### Nix

仓库包含 Nix flake：

```bash
# 不安装，直接运行 Nix 打包的二进制
nix run . -- set /path/to/video.mp4
```

安装到用户 profile：

```bash
nix profile install .
wallpaper set /path/to/video.mp4
```

进入开发环境：

```bash
nix develop
```

## 使用方法

```text
wallpaper set [--gpu auto|intel|amd|nvidia|software] [--all] <video> [output...]
wallpaper clear [--all] [output...]
wallpaper list
wallpaper daemon [--background]
wallpaper [--gpu auto|intel|amd|nvidia|software] <video> [output...]
```

最后一种形式是 `set <video> [output...]` 的旧版快捷调用方式。

- `<video>`：视频文件路径，需要受 FFmpeg 和所选解码器支持（例如 H.264、
  HEVC、VP9 或 AV1，具体取决于硬件和驱动支持）。
- `[output...]`：可选的 Wayland 输出名称。`set` 不带输出名称时使用合成器报告的
  第一个输出；`set --all` 将视频分配到当前所有输出。`clear` 必须指定输出名称或
  `--all`。
- `--gpu auto|intel|amd|nvidia|software`：选择解码/渲染 GPU 的偏好。多个输出只有
  在解析出的选择相同时才能共享播放。
- 选项必须放在 `<video>` 之前。如果视频路径以 `-` 开头，请先加 `--`。

示例：

```bash
# 在第一个输出上显示视频（守护进程未运行时自动启动）
wallpaper set ~/Videos/wallpaper.mp4

# 在两个输出上显示同一视频，共享一个解码器
wallpaper set ~/Videos/wallpaper.mp4 DP-1 HDMI-A-1

# 在当前所有输出上显示
wallpaper set --all ~/Videos/wallpaper.mp4

# 指定 GPU 偏好
wallpaper set --gpu nvidia ~/Videos/wallpaper.mp4 DP-1

# 查看分配情况以及共享播放成员
wallpaper list

# 从单个输出或所有输出清除壁纸
wallpaper clear DP-1
wallpaper clear --all

# 旧版调用方式
wallpaper ~/Videos/wallpaper.mp4 DP-1
```

`list` 输出示例：

```text
DP-1: /home/user/Videos/wallpaper.mp4 playback=1 shared=2 decode=intel backend=vaapi device=/dev/dri/renderD128 transfer=dmabuf
eDP-1: none
```

加入同一个播放的输出会显示相同的 `playback=...` ID 和对应的 `shared=...`
计数。

可以使用合成器自带的输出列表工具查询输出名称，例如 `wlr-randr`、
`swaymsg -t get_outputs` 或 `niri msg outputs`。

### 配置文件

分配会保存在可读的 XDG 配置文件中：

- 设置了 `XDG_CONFIG_HOME` 时使用 `$XDG_CONFIG_HOME/wallpaper/config`
- 否则使用 `$HOME/.config/wallpaper/config`

`wallpaper` 目录以权限 `0700` 创建，配置文件以权限 `0600` 写入。文件不存在
时视为空配置。

示例：

```ini
# wallpaper assignments
[DP-1]
video=/home/user/Videos/wallpaper.mp4
gpu=auto

[eDP-1]
video=/home/user/Videos/another.mp4
gpu=intel
```

每个 `[output]` 段记录一个输出分配。`video` 必填；`gpu` 可选，默认为 `auto`。
空行和 `#` 注释行会被忽略。值中可以包含空格和 `=`；键和值按第一个 `=` 分割。
同一个输出出现多个段时以最后一个为准。格式错误的条目或无效 GPU 值会被跳过并
输出警告。`gpu` 保存的是原始偏好（`auto`、`intel`、`amd`、`nvidia` 或
`software`），恢复时会重新解析。

成功执行 `set` 后，守护进程更新目标输出对应的配置；成功执行 `clear` 后删除被
清除输出的配置项；`clear --all` 清空配置文件。失败的命令不会修改配置。临时消失
的输出的配置会保留。配置写入失败时，守护进程记录警告，但保持当前已生效的分配。

守护进程启动时会按顺序恢复配置条目。如果某条的视频文件或输出不存在，或者解码
失败，会记录日志并跳过该条，不影响其他条目，同时保留在配置文件中供下次启动
重试。相同视频和 GPU 偏好的条目会共享同一个播放。配置文件只在守护进程启动时
加载：手动修改会在下次启动生效，不支持热重载。启动恢复期间收到并触发守护进程
启动的 `set` 请求会在恢复完成后处理。

### 守护进程生命周期与运行时文件

`wallpaper set` 会连接当前用户的守护进程；如果当前 Wayland 显示没有对应的
守护进程，则会自动启动 `wallpaper daemon --background`。客户端在守护进程启动
期间最多重试连接 5 秒。`clear` 和 `list` 绝不会启动守护进程：没有守护进程时，
`list` 输出 `no active wallpapers`，`clear` 直接成功退出且不做任何修改（包括
配置文件）。

当最后一个播放被清除或移除，且没有正在处理中的客户端请求或事务时，守护进程
会自动退出。之后的 `set` 会重新启动守护进程。

运行时文件位于 `$XDG_RUNTIME_DIR/wallpaper`（权限 `0700`），文件名由
`WAYLAND_DISPLAY` 的哈希值生成：

- `daemon-<hash>.sock`：IPC 套接字（权限 `0600`，并校验对端 UID；守护进程正常
  退出时删除）
- `daemon-<hash>.log`：后台启动时的守护进程诊断日志
- `daemon-<hash>.lock`：单实例锁

守护进程退出后日志和锁文件可能保留，下次启动会继续复用。

`wallpaper daemon` 在前台运行并将日志输出到 stderr。加上 `--background` 后会
fork、调用 `setsid()`，将标准输入重定向到 `/dev/null`，并将标准输出和标准错误
重定向到日志文件，然后立即返回终端。

## 工作原理

1. CLI 客户端解析命令，通过 Unix 套接字发送带长度前缀的请求。客户端不包含
   Wayland、EGL 或解码代码。
2. 守护进程拥有 Wayland 连接、EGL/GLES 渲染器、视频解码器、播放时钟和输出
   surface。
3. 执行 `set` 时，守护进程解析目标输出和 GPU 选择，打开或复用播放，并原子地
   附加输出视图。如果相同视频文件（`st_dev`、`st_ino`）和相同解析解码选择已经
   在播放，输出会加入该播放，而不会打开新的解码器。
4. FFmpeg 为每个播放解码一次帧，并映射为 DRM PRIME/DMA-BUF 描述符，必要时
   规范化为 NV12。
5. EGL 将 DMA-BUF 平面导入为 `EGLImage`，再绑定为外部 OpenGL ES 纹理；共享帧
   使用每个输出各自的 cover 适配坐标绘制到该输出自己的渲染目标。
6. 播放按帧时间戳推进，到达文件末尾后自动回绕到开头实现循环播放。同一个播放
   的所有输出共享时钟和帧，因此保持同步。
7. `clear` 移除选中的输出分配，并销毁不再被任何输出使用的播放和输出 surface。

## 项目结构

```text
include/            各 C 模块共享的公共头文件
src/main.c          入口点与 CLI/守护进程分发
src/cli.c           命令行解析与旧版调用映射
src/client.c        带帧 IPC 客户端、自动启动与输出格式化
src/daemon.c        事件循环、共享播放以及 set/clear 事务
src/ipc.c           IPC 消息编解码与校验
src/server.c        非阻塞 Unix 套接字 IPC 服务端
src/runtime.c       运行时路径、权限与单实例锁
src/config.c        持久化 XDG 配置解析、更新与原子保存
src/playback.c      播放注册表、键与帧时钟调度
src/wayland.c       Wayland registry、输出跟踪与 layer-shell 初始化
src/output.c        输出列表管理
src/output_surface.c 各输出 layer surface 与 EGLSurface 生命周期
src/render_core.c   共享 EGL/GLES 渲染器与 DMA-BUF 帧导入
src/video.c         FFmpeg/VA-API/CUDA 解码与帧映射
src/gpu.c           GPU 清单与选择解析
src/cuda_gl.c       CUDA/OpenGL 互操作辅助
src/yuv.c           像素格式与色彩空间辅助
src/cover.c         cover 适配变换计算
protocol/           随仓库附带的 Wayland 协议 XML 文件
tests/              CLI、IPC、运行时、播放及渲染辅助函数的单元测试
meson.build         Meson 构建配置
flake.nix           Nix 打包与开发环境
```

## 故障排查

- **`layer surface was not configured`**：合成器不支持 `wlr-layer-shell`，或者
  拒绝了 layer surface 配置。
- **缺少 EGL/GLES 扩展**：当前 GPU/驱动不支持 DMA-BUF 导入、
  `GL_OES_EGL_image` 或 `GL_OES_EGL_image_external`。请确认守护进程使用的是
  预期的渲染设备和 EGL 驱动。
- **解码或 VA-API 错误**：使用 `vainfo` 检查 VA-API 支持，并确认安装的 FFmpeg
  包含所需的硬件解码器和驱动支持。
- **`output ... not found`**：使用合成器的输出工具检查输出名称。部分合成器不
  提供输出名称，此时请省略 `[output...]`（或使用 `--all`）。
- **无法连接 Wayland**：请在设置了 `WAYLAND_DISPLAY` 和 `XDG_RUNTIME_DIR` 的
  Wayland 会话中运行。守护进程必须与合成器位于同一会话和环境中。
- **分配未恢复或出现配置警告**：检查
  `$XDG_CONFIG_HOME/wallpaper/config`（默认 `~/.config/wallpaper/config`）以及
  守护进程日志。格式错误的条目、缺失的视频或输出会被跳过并输出警告，同时保留
  在配置中等待下次守护进程启动重试。
- **`set` 无法连接守护进程或超时**：查看
  `$XDG_RUNTIME_DIR/wallpaper/daemon-<hash>.log`。确认没有残留进程占用套接字，
  或者在同一个 Wayland 会话中前台运行 `wallpaper daemon` 以直接查看启动错误。
  `clear --all` 可以干净地停止空闲守护进程。

## 许可证

MIT，详见 [LICENSE](LICENSE)。
