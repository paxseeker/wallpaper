# wallpaper

[English](README.md) | 简体中文

一个用 C 编写的轻量级 Wayland 视频壁纸渲染器。它通过 FFmpeg/VA-API 解码视频，
使用 EGL 和 OpenGL ES 在 `wlr-layer-shell` 背景层上渲染画面，并通过 DMA-BUF
零拷贝导入呈现视频帧。

## 特性

- 通过 FFmpeg 使用 VA-API 硬件解码，支持将多层 VA-API 帧映射为 NV12。
- 零拷贝显示：解码得到的 DRM DMA-BUF 平面直接导入为 EGLImage，通过
  `GL_OES_EGL_image_external` 采样。
- 原生 Wayland layer-shell 背景层，四边锚定并排除键盘交互。
- 支持按输出名称选择目标显示器；未指定时使用第一个可用输出。
- 保持宽高比的 cover 缩放，使视频铺满屏幕且不变形。
- 支持无缝循环播放、基于时间戳的帧调度、HiDPI 缩放和运行时尺寸调整。
- 响应 `SIGINT`/`SIGTERM` 并正常退出。
- 不使用 `wl_shm`，也不通过 CPU 缓冲区拷贝解码帧。

## 依赖

### 构建依赖

- Linux 系统及 C 编译器（GCC 或 Clang）
- Meson 和 Ninja
- `pkg-config` 和 `wayland-scanner`
- `wayland-client`、`wayland-egl`、EGL、OpenGL ES 2（`glesv2`）
- `libdrm`
- FFmpeg 开发库：`libavformat`、`libavcodec`、`libavutil`

### 运行依赖

- 支持 layer-shell 协议（`zwlr_layer_shell_unstable_v1`）的 Wayland 合成器
- 可正常工作的 VA-API 硬件解码 GPU 和驱动
- 支持 DMA-BUF 导入（`EGL_EXT_image_dma_buf_import`）以及
  `GL_OES_EGL_image`、`GL_OES_EGL_image_external` 的 EGL/GLES 驱动

## 构建

```bash
meson setup build
meson compile -C build
meson test -C build
```

生成的可执行文件位于 `build/wallpaper`。

### Nix

仓库包含 Nix flake：

```bash
nix build
./result/bin/wallpaper /path/to/video.mp4

# 或者直接运行
nix run . -- /path/to/video.mp4
```

进入开发环境：

```bash
nix develop
```

## 使用方法

```bash
wallpaper <video> [output-name]
```

- `<video>`：视频文件路径，需要受 FFmpeg 和系统的 VA-API 解码器支持（例如
  H.264、HEVC、VP9 或 AV1，具体取决于硬件和驱动支持）。
- `[output-name]`：可选的 Wayland 输出名称。省略时使用合成器报告的第一个输出。

示例：

```bash
./build/wallpaper ~/Videos/wallpaper.mp4
./build/wallpaper ~/Videos/wallpaper.mp4 DP-1
```

可以使用合成器自带的输出列表工具查询输出名称，例如 `wlr-randr`、
`swaymsg -t get_outputs` 或 `niri msg outputs`。

`wallpaper` 在前台运行并把诊断信息输出到 stderr。按 `Ctrl+C` 或发送
`SIGTERM` 即可停止。

## 工作原理

1. FFmpeg 打开视频并创建 VA-API 设备上下文。
2. 解码帧被映射为 DRM PRIME/DMA-BUF 描述符，必要时规范化为 NV12。
3. EGL 将 DMA-BUF 平面导入为 `EGLImage`，再绑定为外部 OpenGL ES 纹理。
4. GLES 着色器按 cover 适配坐标绘制纹理到 layer surface，并通过垂直同步提交缓冲区。
5. 播放按帧时间戳推进，到达文件末尾后自动回绕到开头，实现循环播放。

## 项目结构

```text
include/        各 C 模块共享的公共头文件
src/main.c      命令行参数与输出选择
src/wayland.c   Wayland registry、输出跟踪与 layer-shell 初始化
src/output.c    输出列表管理
src/video.c     FFmpeg/VA-API 解码与 DMA-BUF 帧映射
src/renderer.c  EGL/GLES DMA-BUF 导入与视频渲染
src/cover.c     cover 适配变换计算
src/wallpaper.c layer surface 生命周期与播放循环
protocol/       随仓库附带的 Wayland 协议 XML 文件
tests/          cover 计算与输出辅助函数的单元测试
meson.build     Meson 构建配置
flake.nix       Nix 打包与开发环境
```

## 故障排查

- **`layer surface was not configured`**：合成器不支持 `wlr-layer-shell`，或者拒绝了
  layer surface 配置。
- **缺少 EGL/GLES 扩展**：当前 GPU/驱动不支持 DMA-BUF 导入、
  `GL_OES_EGL_image` 或 `GL_OES_EGL_image_external`。请确认程序使用的是预期的
  渲染设备和 EGL 驱动。
- **解码或 VA-API 错误**：使用 `vainfo` 检查 VA-API 支持，并确认安装的 FFmpeg
  包含所需的硬件解码器和驱动支持。
- **`output ... not found`**：使用合成器的输出工具检查输出名称。部分合成器不提供
  输出名称，此时请省略 `[output-name]`。
- **无法连接 Wayland**：请在设置了 `WAYLAND_DISPLAY` 和 `XDG_RUNTIME_DIR` 的
  Wayland 会话中运行。

## 许可证

MIT，详见 [LICENSE](LICENSE)。
