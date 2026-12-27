# wallpaper

English | [简体中文](README.zh-CN.md)

A small Wayland video wallpaper renderer written in C. A long-running daemon
decodes video with FFmpeg/VA-API or CUDA and presents frames through EGL and
OpenGL ES on `wlr-layer-shell` background surfaces, using DMA-BUF zero-copy
import. A thin CLI client controls the daemon over a local Unix socket.

## Features

- VA-API and CUDA hardware decoding through FFmpeg, including multi-layer
  VA-API frames mapped to NV12, with CPU-transfer fallback when available.
- Zero-copy presentation: decoded DRM DMA-BUF planes are imported directly as
  EGL images and sampled through `GL_OES_EGL_image_external`.
- Native Wayland layer-shell surfaces placed in the background, anchored to all
  edges and excluded from keyboard input.
- Shared playback: outputs displaying the same video file with the same
  resolved decode selection share one decoder, playback clock, current frame,
  and GPU source textures. Each output still has its own layer surface and
  render target.
- Independent playbacks for different video files or different resolved decode
  selections.
- Atomic `set` and `clear` commands that leave existing assignments untouched on
  failure.
- Automatic daemon start on `set`; the daemon exits after the last wallpaper is
  cleared or its output disappears.
- Aspect-preserving cover scaling per output, so the video fills each display
  without distortion even at different resolutions or aspect ratios.
- Seamless looping, timestamp-based frame pacing, HiDPI scaling, and runtime
  resize handling.
- Clean shutdown on `SIGINT`/`SIGTERM`.
- Does not use `wl_shm` or copy decoded frames through a CPU buffer.
- Out of scope: audio, pause/seek, static images, persistence across restarts,
  content-based file deduplication, and cross-`EGLDisplay` texture sharing.

## Requirements

### Build

- Linux with a C compiler (GCC or Clang)
- Meson and Ninja
- `pkg-config` and `wayland-scanner`
- `wayland-client`, `wayland-egl`, EGL, OpenGL ES 2 (`glesv2`)
- `libdrm`
- FFmpeg development libraries: `libavformat`, `libavcodec`, `libavutil`,
  `libswscale`

### Runtime

- A Wayland compositor that supports the layer-shell protocol
  (`zwlr_layer_shell_unstable_v1`)
- A GPU and driver with working VA-API or CUDA decoding
- An EGL/GLES driver with DMA-BUF import
  (`EGL_EXT_image_dma_buf_import`) and both `GL_OES_EGL_image` and
  `GL_OES_EGL_image_external`

## Build

```bash
meson setup build
meson compile -C build
meson test -C build
```

To invoke `wallpaper` directly, install it with `meson install -C build` or add
the build directory to `PATH`.

### Nix

The repository includes a Nix flake:

```bash
# Run the packaged binary without installing
nix run . -- set /path/to/video.mp4
```

To install it into your user profile:

```bash
nix profile install .
wallpaper set /path/to/video.mp4
```

For a development shell:

```bash
nix develop
```

## Usage

```text
wallpaper set [--gpu auto|intel|amd|nvidia|software] [--all] <video> [output...]
wallpaper clear [--all] [output...]
wallpaper list
wallpaper daemon [--background]
wallpaper [--gpu auto|intel|amd|nvidia|software] <video> [output...]
```

The last form is the legacy shortcut for `set <video> [output...]`.

- `<video>`: path to a video file supported by FFmpeg and the selected decoder
  (for example H.264, HEVC, VP9, or AV1, depending on hardware and driver
  support).
- `[output...]`: optional Wayland output names. `set` without outputs uses the
  first output reported by the compositor. `set --all` assigns the video to
  every current output. `clear` requires output names or `--all`.
- `--gpu auto|intel|amd|nvidia|software`: choose the decode/render GPU
  preference. The same resolved selection is required for two outputs to share
  a playback.
- Options must come before `<video>`. Use `--` before a video path that starts
  with `-`.

Examples:

```bash
# Show the video on the first output (starts the daemon if needed)
wallpaper set ~/Videos/wallpaper.mp4

# Show the same video on two outputs with one shared decoder
wallpaper set ~/Videos/wallpaper.mp4 DP-1 HDMI-A-1

# Show it on every current output
wallpaper set --all ~/Videos/wallpaper.mp4

# Prefer a specific GPU
wallpaper set --gpu nvidia ~/Videos/wallpaper.mp4 DP-1

# Inspect assignments and shared playback membership
wallpaper list

# Remove the wallpaper from one output, or from all outputs
wallpaper clear DP-1
wallpaper clear --all

# Legacy invocation
wallpaper ~/Videos/wallpaper.mp4 DP-1
```

Example `list` output:

```text
DP-1: /home/user/Videos/wallpaper.mp4 playback=1 shared=2 decode=intel backend=vaapi device=/dev/dri/renderD128 transfer=dmabuf
eDP-1: none
```

Outputs attached to the same playback show the same `playback=...` ID and a
matching `shared=...` count.

Run the compositor's output-listing tool to find output names, for example
`wlr-randr`, `swaymsg -t get_outputs`, or `niri msg outputs`.

### Daemon Lifecycle and Runtime Files

`wallpaper set` connects to the current user's daemon and, if none is running
for this Wayland display, automatically spawns `wallpaper daemon --background`.
The client retries the connection for up to 5 seconds while the daemon starts.
`clear` and `list` never spawn a daemon: if none is running, `list` prints
`no active wallpapers` and `clear` exits successfully without changing
anything.

The daemon exits automatically after the last playback is cleared or removed
and no client request or transaction is still in flight. A new `set` starts a
fresh daemon.

Runtime files live in `$XDG_RUNTIME_DIR/wallpaper` (mode `0700`), keyed by a
hash of `WAYLAND_DISPLAY`:

- `daemon-<hash>.sock`: IPC socket (mode `0600`, peer UID checked; removed on
  clean daemon exit)
- `daemon-<hash>.log`: daemon diagnostics when started in the background
- `daemon-<hash>.lock`: single-instance lock

The log and lock files may remain after the daemon exits and are reused on the
next start.

`wallpaper daemon` runs in the foreground and logs to stderr. With
`--background`, it forks, calls `setsid()`, redirects standard input to
`/dev/null` and standard output/error to the log file, and returns control to
the terminal.

## How It Works

1. The CLI client parses the command and sends a framed request over the Unix
   socket. It contains no Wayland, EGL, or decoding code.
2. The daemon owns the Wayland connection, EGL/GLES renderer, video decoders,
   playback clocks, and output surfaces.
3. For `set`, the daemon resolves the target outputs and GPU selection, opens
   or reuses a playback, and atomically attaches output views. If the same
   video file (`st_dev`, `st_ino`) and resolved decode selection are already
   playing, the outputs join that playback instead of opening another decoder.
4. FFmpeg decodes frames once per playback and maps them to DRM
   PRIME/DMA-BUF descriptors, normalized to NV12 when necessary.
5. EGL imports the DMA-BUF planes as an `EGLImage`, bound to an external
   OpenGL ES texture, and the shared frame is drawn to each output's own render
   target with per-output cover-fit coordinates.
6. Playback follows frame timestamps and rewinds to the beginning at EOF for
   continuous looping. All outputs attached to a playback present the same
   clock and frame, which keeps them synchronized.
7. `clear` removes the selected output assignments and destroys any playback
   and output surface left without users.

## Project Layout

```text
include/            Public headers shared by the C modules
src/main.c          Entry point and CLI/daemon dispatch
src/cli.c           Command-line parsing and legacy invocation mapping
src/client.c        Framed IPC client, auto-spawn, and output formatting
src/daemon.c        Event loop, shared playbacks, set/clear transactions
src/ipc.c           IPC message codec and validation
src/server.c        Non-blocking Unix socket IPC server
src/runtime.c       Runtime paths, permissions, and single-instance lock
src/playback.c      Playback registry, keys, and frame clock scheduling
src/wayland.c       Wayland registry, output tracking, layer-shell setup
src/output.c        Output list management
src/output_surface.c Per-output layer surface and EGLSurface lifecycle
src/render_core.c   Shared EGL/GLES renderer and DMA-BUF frame import
src/video.c         FFmpeg/VA-API/CUDA decoding and frame mapping
src/gpu.c           GPU inventory and selection resolution
src/cuda_gl.c       CUDA/OpenGL interop helpers
src/yuv.c           Pixel format and colorspace helpers
src/cover.c         Cover-fit transform calculations
protocol/           Bundled Wayland protocol XML files
tests/              Unit tests for CLI, IPC, runtime, playback, render helpers
meson.build         Meson build definition
flake.nix           Nix package and development shell
```

## Troubleshooting

- **`layer surface was not configured`**: the compositor does not support
  `wlr-layer-shell` or refused the layer surface.
- **Missing EGL/GLES extension errors**: the active GPU/driver does not expose
  DMA-BUF import, `GL_OES_EGL_image`, or `GL_OES_EGL_image_external`. Check that
  the daemon is using the intended render device and EGL driver.
- **Decode or VA-API errors**: verify VA-API support with `vainfo` and make sure
  the installed FFmpeg build includes the required hardware decoder and driver.
- **`output ... not found`**: check the output name with your compositor's
  output tool. Some compositors do not expose output names; omit `[output...]`
  (or use `--all`) in that case.
- **Cannot connect to Wayland**: run the program inside a Wayland session with
  `WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR` set. The daemon must run in the same
  session and environment as the compositor.
- **`set` cannot reach the daemon or times out**: inspect
  `$XDG_RUNTIME_DIR/wallpaper/daemon-<hash>.log`. Make sure no stale process is
  holding the socket, or run `wallpaper daemon` in the foreground in the same
  Wayland session to see startup errors directly. `clear --all` stops an idle
  daemon cleanly.

## License

MIT. See [LICENSE](LICENSE).
