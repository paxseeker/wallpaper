# wallpaper

English | [简体中文](README.zh-CN.md)

A small Wayland video wallpaper renderer written in C. It decodes video with
FFmpeg/VA-API and presents frames through EGL and OpenGL ES on a
`wlr-layer-shell` background surface, using DMA-BUF zero-copy import.

## Features

- VA-API hardware decoding through FFmpeg, including multi-layer VA-API frames
  mapped to NV12.
- Zero-copy presentation: decoded DRM DMA-BUF planes are imported directly as
  EGL images and sampled through `GL_OES_EGL_image_external`.
- Native Wayland layer-shell surface placed in the background, anchored to all
  edges and excluded from keyboard input.
- Choose the target display by output name; without a name, the first available
  output is used.
- Aspect-preserving cover scaling so the video fills the output without
  distortion.
- Seamless looping, timestamp-based frame pacing, HiDPI scaling, and runtime
  resize handling.
- Clean shutdown on `SIGINT`/`SIGTERM`.
- Does not use `wl_shm` or copy decoded frames through a CPU buffer.

## Requirements

### Build

- Linux with a C compiler (GCC or Clang)
- Meson and Ninja
- `pkg-config` and `wayland-scanner`
- `wayland-client`, `wayland-egl`, EGL, OpenGL ES 2 (`glesv2`)
- `libdrm`
- FFmpeg development libraries: `libavformat`, `libavcodec`, `libavutil`

### Runtime

- A Wayland compositor that supports the layer-shell protocol
  (`zwlr_layer_shell_unstable_v1`)
- A GPU and driver with working VA-API decoding
- An EGL/GLES driver with DMA-BUF import
  (`EGL_EXT_image_dma_buf_import`) and both `GL_OES_EGL_image` and
  `GL_OES_EGL_image_external`

## Build

```bash
meson setup build
meson compile -C build
meson test -C build
```

The executable is produced at `build/wallpaper`.

### Nix

The repository includes a Nix flake:

```bash
nix build
./result/bin/wallpaper /path/to/video.mp4

# Or run directly
nix run . -- /path/to/video.mp4
```

For a development shell:

```bash
nix develop
```

## Usage

```bash
wallpaper <video> [output-name]
```

- `<video>`: path to a video file supported by FFmpeg and by the system's
  VA-API decoder (for example H.264, HEVC, VP9, or AV1, depending on hardware
  and driver support).
- `[output-name]`: optional Wayland output name. If omitted, the first output
  reported by the compositor is used.

Examples:

```bash
./build/wallpaper ~/Videos/wallpaper.mp4
./build/wallpaper ~/Videos/wallpaper.mp4 DP-1
```

Run the compositor's output-listing tool to find output names, for example
`wlr-randr`, `swaymsg -t get_outputs`, or `niri msg outputs`.

`wallpaper` runs in the foreground and logs diagnostics to stderr. Stop it with
`Ctrl+C` or send `SIGTERM`.

## How It Works

1. FFmpeg opens the video and creates a VA-API device context.
2. Decoded frames are mapped to DRM PRIME/DMA-BUF descriptors, normalized to
   NV12 when necessary.
3. EGL imports the DMA-BUF planes as an `EGLImage`, which is bound to an
   external OpenGL ES texture.
4. A GLES shader draws the texture with cover-fit coordinates onto the layer
   surface, and the buffer is presented with vsync.
5. Playback follows frame timestamps and rewinds to the beginning at EOF for
   continuous looping.

## Project Layout

```text
include/        Public headers shared by the C modules
src/main.c      CLI argument and output selection
src/wayland.c   Wayland registry, output tracking, layer-shell setup
src/output.c    Output list management
src/video.c     FFmpeg/VA-API decoding and DMA-BUF frame mapping
src/renderer.c  EGL/GLES DMA-BUF import and video rendering
src/cover.c     Cover-fit transform calculations
src/wallpaper.c Layer surface lifecycle and playback loop
protocol/       Bundled Wayland protocol XML files
tests/          Unit tests for cover calculations and output helpers
meson.build     Meson build definition
flake.nix       Nix package and development shell
```

## Troubleshooting

- **`layer surface was not configured`**: the compositor does not support
  `wlr-layer-shell` or refused the layer surface.
- **Missing EGL/GLES extension errors**: the active GPU/driver does not expose
  DMA-BUF import, `GL_OES_EGL_image`, or `GL_OES_EGL_image_external`. Check that
  the process is using the intended render device and EGL driver.
- **Decode or VA-API errors**: verify VA-API support with `vainfo` and make sure
  the installed FFmpeg build includes the required hardware decoder and driver.
- **`output ... not found`**: check the output name with your compositor's
  output tool. Some compositors do not expose output names; omit `[output-name]`
  in that case.
- **Cannot connect to Wayland**: run the program inside a Wayland session with
  `WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR` set.

## License

MIT. See [LICENSE](LICENSE).
