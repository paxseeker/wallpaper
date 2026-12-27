# Multi-GPU Video Decode Backend Design

Date: 2026-12-21
Status: Proposed

## Goal

Extend the Wayland layer-shell video wallpaper beyond VA-API on Intel/AMD iGPUs
so it supports multiple decode backends and explicit GPU selection:

- Keep the existing zero-copy VA-API -> DRM_PRIME -> EGL path for Intel/AMD
  when the decode GPU and the desktop render GPU are the same.
- Add NVIDIA CUDA/NVDEC decode and software decode.
- Support hybrid GPU operation: decode on a discrete GPU while the Wayland
  compositor renders on the integrated GPU, using a CPU NV12 transfer fallback.
- Support discrete GPU operation: the compositor/EGL renderer runs on the
  discrete GPU and decoding uses that GPU. The application follows the
  compositor's render GPU; it does not force an offscreen NVIDIA render while
  the compositor is on Intel.
- Add a runtime `--gpu` selector: `auto`, `intel`, `amd`, `nvidia`, `software`.

Out of scope for this version: audio, pause/seek/playlists, multi-output
playback, rotation metadata, 10-bit/HDR formats, CUDA-GL interop, explicit GBM
or `zwp_linux_dmabuf_v1` presentation, overlay direct scanout, and multiple
GPUs from the same vendor beyond the first matching render node.

## Assumptions and Constraints

- The compositor supports `wlr-layer-shell-unstable-v1`, `wp_viewporter`, and
  EGL Wayland presentation as before. The application must not use `wl_shm`.
- The renderer always runs on the compositor's EGL/GLES GPU. Only the decode
  GPU is selected by `--gpu`.
- FFmpeg CUDA hardware frames have no standard `AV_PIX_FMT_DRM_PRIME` export
  path. NVIDIA decode therefore uses CPU NV12 upload in this version, both for
  hybrid and discrete operation.
- VA-API frames can be exported as DRM_PRIME DMA-BUFs. Cross-GPU DMA-BUF import
  is not assumed to work, so different decode/render GPUs use CPU transfer.
- Intel and AMD share the VA-API backend; device selection distinguishes them
  by DRM render node/vendor. NVIDIA uses CUDA/NVDEC.
- The first version accepts 8-bit NV12 only. Unsupported pixel formats fail
  with a clear error instead of silently producing wrong output.
- CPU transfer overhead is accepted for hybrid and NVIDIA paths. The design
  avoids per-frame texture allocation and synchronization stalls, but does not
  promise zero-copy for those paths.

## Terminology

- **Render GPU**: the GPU used by the EGL/GLES context created on the Wayland
  display; normally the compositor's active GPU.
- **Decode GPU**: the GPU selected by `--gpu` for hardware decoding.
- **Hybrid mode**: decode GPU and render GPU are different (for example NVIDIA
  NVDEC decode with Intel EGL render).
- **Discrete mode**: the compositor and EGL renderer run on the discrete GPU;
  decode uses that same GPU.
- **DMABUF frame**: a decoded frame exposed as DRM_PRIME DMA-BUF planes and
  imported into EGL with `EGL_EXT_image_dma_buf_import`.
- **CPU NV12 frame**: NV12 pixel data in system memory, uploaded to GLES
  Y/UV textures.

## Architecture

### Modules

1. `include/gpu.h` / `src/gpu.c` - GPU kinds, CLI value parsing, device
   inventory, renderer/decode GPU selection, and transfer-mode decision.
2. `include/video.h` / `src/video.c` - FFmpeg demux/decode with VA-API, CUDA,
   and software backends; frame export as DMABUF or CPU NV12.
3. `include/renderer.h` / `src/renderer.c` - EGL/GLES renderer for DMA-BUF
   external textures and CPU NV12 Y/UV textures; render GPU detection.
4. `include/yuv.h` / `src/yuv.c` - YUV-to-RGB matrix and offset calculation.
5. `include/wallpaper.h` / `src/wallpaper.c` - startup order, GPU selection,
   video opening, layer surface, and frame-paced loop.
6. `src/main.c` - `--gpu` argument parsing and orchestration.
7. `meson.build` - new sources, `libswscale` dependency, new tests.
8. `tests/test_gpu.c`, `tests/test_yuv.c` - unit tests for selection and color
   conversion.

### Data Flow

1. Parse CLI options and initialize Wayland; select the target output.
2. Create the layer surface and wait for configure.
3. Create the renderer with a placeholder aspect ratio.
4. Query the renderer's GPU kind and optional DRM render node.
5. Build a device inventory and call `gpu_select` with the requested and render
   GPU kinds.
6. Open the video with the selected decode backend/device and transfer mode.
7. Set the video aspect ratio on the renderer.
8. Decode, draw, and present frames in the existing paced loop.

The Intel/AMD same-GPU path remains VA-API -> DRM_PRIME -> EGL external OES
with no CPU copy and no per-frame changes. Hybrid, CUDA, and software paths use
CPU NV12 -> GLES Y/UV textures.

## GPU Selection

### CLI

Usage:

```text
wallpaper [--gpu auto|intel|amd|nvidia|software] <video> [output-name]
```

- `--gpu value` and `--gpu=value` are accepted. `--` ends option parsing.
- The default is `auto`.
- Missing value, unknown option, invalid GPU name, or extra positional
  arguments print usage and exit non-zero.
- Existing `<video> [output-name]` positional behavior is unchanged.

### GPU Kinds

```c
enum GpuKind {
  GPU_AUTO,
  GPU_INTEL,
  GPU_AMD,
  GPU_NVIDIA,
  GPU_SOFTWARE,
  GPU_UNKNOWN
};

enum DecodeBackend {
  DECODE_VAAPI,
  DECODE_CUDA,
  DECODE_SOFTWARE
};

struct GpuDevice {
  enum GpuKind kind;
  char device[64]; /* VAAPI render node or CUDA device string */
};

struct GpuInventory {
  struct GpuDevice devices[16];
  int count;
};

struct GpuSelection {
  enum GpuKind decode_gpu;
  enum DecodeBackend backend;
  char device[64];      /* VAAPI render node or CUDA device string */
  int cpu_transfer;     /* 1 = CPU NV12 upload, 0 = DMA-BUF */
};
```

`GPU_AUTO` is only a request value. `gpu_select` resolves it to a concrete
decode GPU and backend:

```c
int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    struct GpuSelection *out);
```

### Device Inventory

`gpu.c` builds a hardware inventory without linking vendor SDKs:

- VA-API devices: scan `/dev/dri/renderD*`; read
  `/sys/class/drm/renderD*/device/vendor` and the driver symlink. Map vendor
  `0x8086` to Intel and `0x1002` to AMD. Store the render node path.
- NVIDIA: treat `/dev/nvidiactl` plus `/dev/nvidia0` as an available CUDA
  device and store device string `"0"`. Multiple NVIDIA devices are not
  distinguished in this version.
- Software is always available as a final fallback.

For unit tests, the selection function is pure over an injected inventory
rather than reading sysfs directly.

### Render GPU Detection

`renderer_gpu_info` runs after the EGL context is current:

1. If `EGL_EXT_device_query` is available, query the display's `EGL_DEVICE_EXT`.
   When `EGL_EXT_device_drm_render_node` is available, request
   `EGL_DRM_RENDER_NODE_FILE_EXT` and return that path as `render_node`. If only
   `EGL_DRM_DEVICE_FILE_EXT` is available, use it to determine the vendor but
   leave `render_node` empty. Read the DRM vendor from sysfs when a device path
   is obtained.
2. Otherwise inspect `GL_VENDOR` and `GL_RENDERER` strings for Intel, AMD/Radeon,
   or NVIDIA; leave `render_node` empty.
3. Unknown render GPU is allowed; selection then falls back to available
   hardware decoders.

### Selection Rules

`auto`:

1. If the render GPU is known and a matching decode device exists:
   - Intel/AMD render GPU -> matching VA-API render node.
   - NVIDIA render GPU -> CUDA device `"0"`.
2. Otherwise try other hardware in order: Intel VA-API, AMD VA-API, NVIDIA CUDA.
3. If no hardware decoder is available, select software decode.

Explicit values:

- `intel`: require an Intel VA-API render node; select the renderer's matching
  node when known, otherwise the first Intel render node.
- `amd`: require an AMD VA-API render node; same matching rule.
- `nvidia`: require an NVIDIA device; select CUDA device `"0"`.
- `software`: force software decode.

An explicit GPU that is unavailable is an error and prints available devices.
Only `auto` falls back. Selection never silently changes an explicit choice.

### Transfer Mode

`cpu_transfer` is set as follows:

- VA-API and the decode GPU equals the render GPU, and either the render node is
  unknown or it matches the selected VA-API render node: `cpu_transfer = 0`
  (DMABUF zero-copy).
- VA-API with a different/unknown-mismatched GPU: `cpu_transfer = 1`.
- CUDA or software: `cpu_transfer = 1`.

On the current Intel-primary desktop, `--gpu auto` selects Intel VA-API with
DMABUF transfer, matching existing performance. `--gpu nvidia` selects CUDA
with CPU transfer (hybrid). When the compositor runs on NVIDIA, `--gpu auto`
selects CUDA with CPU transfer (discrete render, non-zero-copy in this
version).

### Startup Logging

Print one startup line to stderr:

```text
wallpaper: gpu request=<value> decode=<gpu> backend=<vaapi|cuda|software> device=<device> render=<gpu> transfer=<dmabuf|cpu>
```

This makes the selected mode and transfer path visible when debugging
performance or GPU selection.

## Video Module

### Frame Type

Replace the single-format frame with an explicit kind:

```c
enum VideoFrameKind {
  VIDEO_FRAME_DMABUF,
  VIDEO_FRAME_CPU_NV12
};

enum VideoColorSpace {
  VIDEO_COLOR_SPACE_BT601,
  VIDEO_COLOR_SPACE_BT709
};

enum VideoColorRange {
  VIDEO_COLOR_RANGE_LIMITED,
  VIDEO_COLOR_RANGE_FULL
};

struct VideoFrame {
  enum VideoFrameKind kind;
  int width;
  int height;
  double pts;
  enum VideoColorSpace colorspace;
  enum VideoColorRange color_range;

  union {
    struct {
      uint32_t format; /* DRM fourcc, NV12 */
      int nb_planes;
      struct VideoPlane planes[VIDEO_MAX_PLANES];
    } dmabuf;
    struct {
      const uint8_t *data[2]; /* Y, interleaved UV */
      int linesize[2];
    } cpu;
  } u;

  void *owner;
};
```

The existing `VideoPlane` structure is retained for DMABUF frames. `owner`
continues to hide FFmpeg frame lifetimes.

Public API:

```c
struct Video *video_open(const char *path,
    const struct GpuSelection *selection);
int video_next_frame(struct Video *video, struct VideoFrame *frame);
int video_rewind(struct Video *video);
void video_frame_release(struct VideoFrame *frame);
void video_close(struct Video *video);
double video_aspect(const struct Video *video);
```

`selection` is the resolved `GpuSelection` from `gpu_select`; it supplies the
decode GPU, backend, device string, and `cpu_transfer` flag.

### Common Decode Behavior

- Demux and stream selection are unchanged.
- `video_next_frame` returns `0` with a frame, `1` at end of stream, or `-1` on
  error.
- Drain buffered frames after demux EOF until `AVERROR_EOF`; rewind seeks to
  the stream start and flushes decoder buffers.
- Record output `AVFrame` colorspace/range into the renderer-facing frame. If
  FFmpeg reports unspecified values, default to BT.709 limited for height >=
  720 and BT.601 limited otherwise.
- Only NV12 8-bit output is accepted. Any other format logs the FFmpeg pixel
  format name and fails.

### VA-API Backend

- Create the device with `av_hwdevice_ctx_create(..., AV_HWDEVICE_TYPE_VAAPI,
  selection->device, NULL, 0)`.
- Install a `get_format` callback selecting `AV_PIX_FMT_VAAPI` when offered.
- DMABUF mode (`cpu_transfer == 0`): map each hardware frame with
  `av_hwframe_map(..., AV_PIX_FMT_DRM_PRIME, AV_HWFRAME_MAP_READ)`, flatten all
  layers/planes, and normalize the iHD R8 + GR88 two-layer layout to NV12 as
  the current implementation does. Owner keeps both hardware and DRM frames.
- CPU mode (`cpu_transfer == 1`): transfer the hardware frame to a software
  frame with `av_hwframe_transfer_data`, require NV12, and expose its Y/UV
  pointers and linesizes. Owner keeps both hardware and software frames.
- The DMABUF path for Intel same-GPU rendering must remain behaviorally and
  performance-wise equivalent to the current implementation.

### CUDA Backend

- Create a CUDA device context with `AV_HWDEVICE_TYPE_CUDA` and the selected
  CUDA device string.
- Install a `get_format` callback selecting `AV_PIX_FMT_CUDA`.
- Decode with FFmpeg's CUDA/NVDEC hardware path.
- Transfer each hardware frame to a software NV12 frame with
  `av_hwframe_transfer_data`, expose CPU Y/UV pointers and linesizes, and keep
  both frames alive through the frame owner.
- Do not link against the CUDA driver API or implement CUDA-GL interop in this
  version.

### Software Backend

- Do not create a hardware device; let FFmpeg select its normal decoder.
- If the decoded frame is not already NV12, convert it to NV12 with
  `libswscale` using a cached `SwsContext` in the video object.
- Expose the converted frame as a CPU NV12 frame owned by the frame owner.

### Error Handling

Every FFmpeg call is checked and reported with `av_strerror` plus the operation
and backend context. Unsupported format, failed hardware device creation,
failed transfer, or failed DRM mapping produce a specific error and stop
playback. Partial demux/decoder/device/software-conversion state is cleaned up
on every failure path.

## Renderer Module

### Public API

```c
struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect);
int renderer_set_aspect(struct Renderer *renderer, double video_aspect);
int renderer_gpu_info(struct Renderer *renderer, enum GpuKind *kind,
    char *render_node, size_t render_node_size);
int renderer_resize(struct Renderer *renderer, int width, int height);
int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame);
int renderer_present(struct Renderer *renderer);
void renderer_destroy(struct Renderer *renderer);
```

`renderer_set_aspect` updates the cover-fit aspect after the video is opened.
`renderer_gpu_info` returns the detected render GPU and an optional render node
path. The renderer keeps the existing EGL Wayland display, GLES2 context, and
`wl_egl_window` setup.

Renderer creation requires GLES2 but does not require DMA-BUF import support:
the `EGL_EXT_image_dma_buf_import` and `GL_OES_EGL_image_external` capabilities
are validated when a DMA-BUF frame is drawn. This lets software and CPU NV12
paths work on EGL implementations without DMA-BUF import while preserving the
existing zero-copy path when available.

### DMA-BUF Path

The existing external OES path is preserved:

- Validate `VIDEO_FRAME_DMABUF`, NV12, two planes, positive dimensions.
- Create the EGLImage from DRM fourcc, plane fds/offsets/pitches/modifiers.
- Bind with `glEGLImageTargetTexture2DOES`.
- Use the existing cover-fit transform and vertical flip.
- Keep the texture/EGLImage alive until presentation, then release it.

No extra CPU copy or per-frame resource change is added for this path.

### CPU NV12 Path

The renderer adds a second GLES2 program:

- Y texture: `GL_LUMINANCE`, width x height.
- UV texture: `GL_LUMINANCE_ALPHA`, width/2 x height/2.
- Sample Y with `.r` and UV with `.ra`.
- Fragment shader computes RGB from a `mat3` YUV matrix and `vec3` offset
  supplied by `yuv_compute_matrix`.
- The vertex shader uses the same cover-fit UV transform and vertical flip as
  the DMA-BUF path, so orientation matches existing output.

Upload details:

- Reuse the Y and UV textures across frames; only recreate them when video
  dimensions change.
- Set `GL_UNPACK_ALIGNMENT` to 1.
- If `GL_EXT_unpack_subimage` is available, use `GL_UNPACK_ROW_LENGTH_EXT` to
  handle padded linesizes directly. For the Y texture the row length is
  `linesize[0]` bytes; for the interleaved UV texture it is `linesize[1] / 2`
  texels. Otherwise copy rows into a tightly packed staging buffer before
  upload.
- Use `glTexSubImage2D` for subsequent frames of the same size; avoid per-frame
  `glGenTextures`/`glDeleteTextures`.
- Do not call `glFinish` or other synchronous GPU waits. Texture uploads and
  draw calls are submitted normally before `eglSwapBuffers`.

The CPU textures are renderer-owned and persist across frames; they are
deleted on renderer destruction. The DMA-BUF current texture/EGLImage remains
released after each presentation as before.

### Color Conversion

`yuv.c` provides:

```c
void yuv_compute_matrix(enum VideoColorSpace colorspace,
    enum VideoColorRange range, float matrix[9], float offset[3]);
```

It supports BT.601 and BT.709 in limited and full range. The matrix and offset
map normalized Y/U/V samples to RGB. Unit tests verify known reference values
(limited-range black at Y=16/U=V=128, limited-range white at Y=235, full-range
black/white, and distinct BT.601 vs BT.709 results).

### Renderer GPU Detection

Detection uses EGL device query first, then GL strings as described in GPU
Selection. Detection failures return `GPU_UNKNOWN` without failing renderer
creation; selection can still use `--gpu` or `auto` fallback.

## Wallpaper Startup and Loop

Startup order changes to allow render-GPU-aware selection:

1. Initialize Wayland and find the target output as today.
2. Create `wl_surface` and layer surface, set background layer/anchors/exclusive
   zone/keyboard interactivity, commit, and wait for configure.
3. Create the renderer using the configured pixel size and a placeholder aspect
   of 1.0.
4. Query the render GPU with `renderer_gpu_info`.
5. Select the decode GPU/backend/transfer mode with `gpu_select`.
6. Open the video with the selection.
7. Call `renderer_set_aspect(video_aspect(video))`.
8. Decode the first frame and enter the existing paced loop.

If video opening fails after renderer creation, teardown destroys the renderer
and layer surface cleanly. Resize events continue to call `renderer_resize`.
The pacing loop, frame skipping, loop rewind, signal handling, and output
removal handling remain unchanged.

`wallpaper_run` accepts the requested `enum GpuKind` from the CLI and performs
the selection internally so the renderer GPU is available before video open.

## Meson Changes

- Add `src/gpu.c`, `src/yuv.c`, `include/gpu.h`, `include/yuv.h` to the
  executable.
- Add `libswscale` as a dependency for software NV12 conversion.
- Add `tests/test_gpu.c` and `tests/test_yuv.c` test executables and register
  them with Meson tests.
- Keep existing `cover` and `output` tests.

## Verification

Automated tests:

1. `meson setup --reconfigure build && meson compile -C build`.
2. `meson test -C build --print-errorlogs`; existing `cover` and `output`
   tests plus new `gpu` and `yuv` tests must pass.
3. `tests/test_gpu.c` covers:
   - `--gpu` value parsing and invalid values.
   - `auto` preferring the render GPU when a matching decoder exists.
   - `auto` falling back to other hardware and then software.
   - Explicit GPU unavailable errors.
   - DMABUF vs CPU transfer decisions for same-GPU VA-API, cross-GPU VA-API,
     CUDA, and software.
4. `tests/test_yuv.c` covers color matrices and limited/full range.

Manual verification on the current Intel + NVIDIA system:

1. `--gpu auto` and `--gpu intel` use Intel VA-API with `transfer=dmabuf`;
   confirm video, colors, orientation, cover-fit, looping, and CPU usage match
   the current implementation.
2. `--gpu nvidia` uses CUDA/NVDEC with `transfer=cpu`; confirm video plays via
   hybrid CPU upload and check startup log shows NVIDIA decode + Intel render.
3. `--gpu software` uses software decode with `transfer=cpu`.
4. Run with `WAYLAND_DEBUG=1` and confirm no `wl_shm` requests are used.
5. Confirm clean exit on SIGINT, layer close, and target output removal.

NVIDIA discrete rendering (compositor/EGL on NVIDIA) requires the desktop to be
running on the NVIDIA GPU and is not directly verifiable in the current
Intel-primary PRIME offload configuration. AMD hardware is unavailable; AMD
uses the shared VA-API backend and is covered by selection unit tests plus
Intel VA-API runtime testing.

Build verification:

```text
nix build --offline --no-link --print-out-paths "git+file://$PWD"
```

## Limitations

- NVIDIA decode always uses CPU NV12 upload in this version; CUDA-GL interop
  for GPU-side transfer is deferred.
- Hybrid and discrete NVIDIA paths are non-zero-copy; CPU/PCIe bandwidth grows
  with resolution and frame rate.
- No runtime fallback from a failing DMA-BUF import to CPU transfer within a
  running video; failures report the format/modifier/EGL error.
- Multiple GPUs from the same vendor select the first matching render node or
  device; there is no per-device index option.
- Only NV12 8-bit output is supported; 10-bit/HDR requires future conversion
  and color-pipeline work.
- Single output, single video, no audio, no pause/seek, no rotation metadata,
  and no multi-output synchronization.
