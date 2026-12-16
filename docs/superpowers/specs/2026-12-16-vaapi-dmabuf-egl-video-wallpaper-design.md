# VA-API + DMA-BUF + EGL Video Wallpaper Design

Date: 2026-12-16
Status: Approved

## Goal

Extend the existing Wayland layer-shell wallpaper program so it can play a video
file in a loop on a single selected output with GPU acceleration:

- Decode with FFmpeg using VA-API hardware acceleration (Intel/AMD).
- Pass decoded NV12 frames as DMA-BUF through EGL without CPU pixel copies.
- Render with OpenGL ES to a Wayland layer-shell surface using the EGL Wayland
  platform. Mesa submits the rendered buffers to the compositor through its
  DMA-BUF path. The application must not use `wl_shm`.
- Command line: `wallpaper <video> [output-name]`. Without `output-name`, pick
  the first discovered output.

Out of scope for the first version: audio, pause/seek/playlists, multi-output
playback, output rotation or video rotation metadata, explicit GBM +
`zwp_linux_dmabuf_v1` presentation, hardware overlay direct scanout.

## Assumptions

- Target runtime is Intel or AMD GPU with working VA-API and Mesa EGL/GLES2.
- Decoded VA-API frames map to `AV_PIX_FMT_DRM_PRIME` with NV12 DMA-BUF planes.
- The compositor is a wlroots-style Wayland compositor supporting
  `wlr-layer-shell-unstable-v1`, `wp_viewporter`, and the EGL Wayland platform.
- Presentation uses `wl_egl_window` + `eglSwapBuffers`; Mesa owns the output
  buffer allocation and compositor submission through DMA-BUF.

## Architecture

### Modules

1. `include/video.h` / `src/video.c` — FFmpeg demux + VA-API decode.
2. `include/renderer.h` / `src/renderer.c` — EGL/GLES renderer and DMA-BUF
   import.
3. `include/wallpaper.h` / `src/wallpaper.c` — layer surface setup and
   frame-paced event loop.
4. `src/main.c` — argument parsing and orchestration.
5. `include/wayland.h` / `src/wayland.c` — add output scale tracking.
6. `meson.build` — add new sources and dependencies.

### Video module

Owns an FFmpeg demuxer/decoder configured as follows:

- `avformat_open_input` + `avformat_find_stream_info`.
- Select the first video stream; ignore audio/subtitle streams.
- Create VA-API device with `av_hwdevice_ctx_create(AV_HWDEVICE_TYPE_VAAPI)`
  and set it as `codec_ctx->hw_device_ctx`.
- Install a `get_format` callback selecting `AV_PIX_FMT_VAAPI` when offered.
- Decode via `avcodec_send_packet` / `avcodec_receive_frame`.
- Map each decoded VA-API frame to a DRM PRIME frame with
  `av_hwframe_map(..., AV_HWFRAME_MAP_READ)` using `AV_PIX_FMT_DRM_PRIME`.

Define a renderer-facing frame type decoupled from FFmpeg-specific access:

```c
#define VIDEO_MAX_PLANES 4

struct VideoPlane {
  int fd;
  uint32_t offset;
  uint32_t pitch;
  uint64_t modifier;
};

struct VideoFrame {
  uint32_t format;      /* DRM fourcc, expected NV12 */
  int width;
  int height;
  int nb_planes;
  struct VideoPlane planes[VIDEO_MAX_PLANES];
  double pts;           /* seconds from stream start */
  void *owner;          /* hides AVFrame reference */
};
```

Public API:

```c
struct Video *video_open(const char *path);
int video_next_frame(struct Video *video, struct VideoFrame *frame);
int video_rewind(struct Video *video);
void video_frame_release(struct VideoFrame *frame);
void video_close(struct Video *video);
double video_aspect(const struct Video *video);
```

Behavior:

- `video_next_frame` returns `0` with a mapped frame, `1` at end of stream, or
  `-1` on error.
- If frames are buffered in decoder/parser, keep draining after demux EOF
  until `AVERROR_EOF`; only then report end of stream.
- `video_rewind` seeks to the start with `av_seek_frame(..., AVSEEK_FLAG_BACKWARD)`
  and calls `avcodec_flush_buffers`.
- Frame `owner` keeps the mapped AVFrame alive until
  `video_frame_release`; the DRM PRIME file descriptors remain owned by that
  frame.
- Video display aspect is derived from coded width/height and sample aspect
  ratio.

Failure behavior: every FFmpeg call is checked and reported with `av_strerror`
plus stage context. Unsupported or non-NV12 output formats produce a clear
error showing fourcc and plane count. Initialization failures clean up partial
demuxer/codec/device state.

### Renderer module

EGL initialization:

- `eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl_display, NULL)`; fallback
  to `eglGetPlatformDisplayEXT` if required.
- Choose a GLES2 window config (`EGL_OPENGL_ES2_BIT`, RGBA8, `EGL_WINDOW_BIT`).
- Create GLES2 context and window surface via `wl_egl_window`.
- Load `glEGLImageTargetTexture2DOES` through `eglGetProcAddress`.
- Query EGL/GL extension strings and require:
  - `EGL_EXT_image_dma_buf_import`
  - `EGL_EXT_image_dma_buf_import_modifiers` when frame modifiers are non-zero
  - `GL_OES_EGL_image_external` (or equivalent external texture support)
- Compile a fullscreen-quad GLSL ES 100 program using
  `#extension GL_OES_EGL_image_external : require` and
  `samplerExternalOES`.

Public API:

```c
struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect);
int renderer_resize(struct Renderer *renderer, int width, int height);
int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame);
int renderer_present(struct Renderer *renderer);
void renderer_destroy(struct Renderer *renderer);
```

Frame flow per draw:

1. Build EGL attribute list from DRM fourcc, width, height, and each plane's
   fd/offset/pitch; include plane modifiers when supported.
2. `eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL,
   attrs)`.
3. Bind as `GL_TEXTURE_EXTERNAL_OES` using
   `glEGLImageTargetTexture2DOES`.
4. Compute cover-fit UV transform from video aspect vs surface aspect so the
   image fills the surface while preserving aspect ratio (center crop).
5. Draw fullscreen quad; keep the imported texture/EGLImage alive until
   presentation.
6. `renderer_present` calls `eglSwapBuffers`, flushes the Wayland display, and
   then deletes the current texture and EGLImage; GL drivers defer resource
   destruction until GPU work completes. The caller releases `VideoFrame`
   after presentation returns.

Error behavior: extension or config failure reports the missing capability;
per-frame EGLImage creation failure reports fourcc, modifier, plane
parameters, and EGL error. Renderer initialization failures tear down
partially created window surface/context/display state.

### Wallpaper layer surface and loop

Layer surface setup:

- Create `wl_surface` and `zwlr_layer_surface_v1` associated with the selected
  `wl_output`.
- Set layer to `ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND`.
- Anchor top/bottom/left/right, set size 0,0, set exclusive zone to -1, set
  keyboard interactivity to none.
- Commit and wait for the first `configure` event before creating the EGL
  window.
- Listener handles:
  - `configure`: store configured logical width/height, resize EGL window to
    `width * scale` by `height * scale`, set `wl_surface_set_buffer_scale` to
    output scale.
  - `closed`: request graceful loop exit.

Frame pacing loop:

- Single-threaded loop using `poll` on the Wayland display fd plus a timeout
  until the next frame presentation deadline.
- Maintain a monotonic start clock; deadline = start + frame PTS.
- If early, wait with `poll` so Wayland events continue to be dispatched.
- If late beyond one frame duration, skip decoding/scheduling until the next
  frame whose PTS is in the future, avoiding runaway catch-up.
- After `renderer_draw`, `renderer_present` performs the EGL swap and flushes
  the Wayland display.
- At end of stream, `video_rewind`, reset start clock to the new first frame
  PTS, and continue looping.
- Exit on layer surface `closed`, target output removal, display error,
  `SIGINT`, or `SIGTERM`.

### Wayland output tracking

Add `int scale` to `struct Output` and set it in `output_scale`. Preserve
existing output add/remove/list destruction behavior. If the selected output is
removed by `global_remove`, exit gracefully with a message.

### CLI and selection

Usage: `wallpaper <video> [output-name]`.

- Missing video argument prints usage and exits non-zero.
- Without output name, select first entry in output list; no outputs is an
  error.
- With output name, match `Output.name`; if missing, print available output
  names and exit non-zero.
- If a matching output has no name (compositor older than wl_output v4), report
  that output names are unavailable.

## Meson dependencies

Add dependencies for `libavformat`, `libavcodec`, `libavutil`, `egl`,
`glesv2`, `wayland-egl`, and `libdrm` (for `drm_fourcc.h`). Add new source
files to the existing executable target. Keep `wayland-client` and generated
protocol sources. No new Wayland protocol XML is required because EGL Wayland
platform handles output buffer presentation.

Update `shell.nix` build inputs with `ffmpeg`, `libdrm`, and `libGL` so the
FFmpeg, EGL/GLES, and DRM development headers are available.

## Error Handling and Resource Cleanup

- Centralized cleanup paths in init functions to avoid partial leaks.
- Every failure logs module, operation, and error string to stderr.
- Per-frame resources (texture, EGLImage, mapped frame) released each frame.
- On exit: destroy EGL window surface/context/display, layer surface, video
  decoder/demuxer, then existing Wayland teardown.
- Signal handlers set a `volatile sig_atomic_t` stop flag only.

## Verification

1. Build with `meson setup build` / `meson compile -C build`; no warnings under
   existing `-Wall -Wextra` if enabled.
2. Syntax/type check changed C files against Wayland/FFmpeg/EGL/GLES/libdrm
   headers.
3. On Intel/AMD Wayland session:
   - Run with a known NV12-capable H.264/HEVC video.
   - Confirm fullscreen background layer on selected output, loop playback,
     cover-fit scaling, and clean exit on SIGINT.
   - Run with `WAYLAND_DEBUG=1` and verify no `wl_shm` requests are used.
4. Validate error paths: missing file, non-VAAPI-capable codec, bad output
   name, no outputs, layer closed.

## Limitations

- Single output, single video, no audio.
- Requires Intel/AMD VA-API and EGL NV12 external-texture import support; no
  VPP BGRA fallback in this version.
- Integer output scale only; no fractional scaling special handling beyond
  `wl_surface_set_buffer_scale`.
