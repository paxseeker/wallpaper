# CUDA-GL Interop Design

## Goal

Optimize the same-GPU NVIDIA path (`decode=nvidia`, `render=nvidia`) so decoded
CUDA NV12 frames are copied directly into GL textures without the CPU transfer
in `av_hwframe_transfer_data` and `glTexSubImage2D`.

The existing hybrid path (NVIDIA decode + Intel render) and software path keep
their CPU NV12 rendering fallback. `nvidia-vaapi-driver` is not required.

## Approach

Use a dedicated `cuda_gl` module that dynamically loads the NVIDIA CUDA driver
API (`libcuda.so.1`) and manages registered GL textures. This avoids adding a
CUDA Toolkit build dependency and keeps CUDA driver details out of
`renderer.c`.

Alternatives considered:

1. Inline CUDA calls in `renderer.c` - fewer files, but mixes driver API and GL
   rendering.
2. Dedicated `cuda_gl` module with dlopen - selected.
3. Link CUDA Toolkit directly - requires CUDA headers and build dependencies not
   present in the current environment.

## Components

### `include/cuda_gl.h`, `src/cuda_gl.c`

- Load `libcuda.so.1`, trying standard loader lookup first and then
  `/run/opengl-driver/lib/libcuda.so.1` for NixOS.
- Resolve `cuCtxPushCurrent`, `cuCtxPopCurrent`,
  `cuGraphicsGLRegisterImage`, `cuGraphicsUnregisterResource`,
  `cuGraphicsMapResources`, `cuGraphicsUnmapResources`,
  `cuGraphicsSubResourceGetMappedArray`, and `cuMemcpy2D_v2`.
- Expose a resource object for a registered GL texture and a
  `cuda_gl_copy_texture()` operation that maps the resource, gets its CUDA
  array, performs a 2D device-to-array copy, and unmaps it.
- Use `GL_LUMINANCE` for Y and `GL_LUMINANCE_ALPHA` for UV, matching the existing
  CPU NV12 textures and shader.

### Video frame API

Add `VIDEO_FRAME_CUDA` to `enum VideoFrameKind` and a `u.cuda` union member
holding:

- Y/UV CUDA device pointers as integer values
- Y/UV linesizes
- the FFmpeg CUDA context (`void *cuda_context`)

`video.c` maps a decoded `AV_PIX_FMT_CUDA` frame to `VIDEO_FRAME_CUDA` when
`DECODE_CUDA` is used with `cpu_transfer == 0`. The existing CPU NV12 mapping
remains the fallback and continues to own the decoded frame for release.

### GPU selection

Add a `cuda_interop` availability argument to `gpu_select()`:

- When selected decode and render GPUs are both NVIDIA and CUDA-GL interop is
  available, select `DECODE_CUDA` with `cpu_transfer = 0`.
- When render GPU is not NVIDIA, or interop is unavailable, keep
  `cpu_transfer = 1` and use the CPU NV12 path.

### Renderer

- At creation, attempt to load `cuda_gl` and expose
  `renderer_cuda_interop_available()`.
- For `VIDEO_FRAME_CUDA` frames:
  - push the frame's CUDA context
  - create/register Y and UV GL textures once per size/context
  - copy Y and UV CUDA planes into the registered textures
  - pop the CUDA context
  - draw using the existing CPU YUV shader and tuned YUV matrix uniforms
- On resize, unregister and recreate CUDA textures.
- On destroy, unregister resources under the stored CUDA context and delete
  textures.
- Extract shared YUV-texture draw logic so CPU and CUDA paths use the same
  shader path.

### Startup/logging

`wallpaper.c` queries `renderer_cuda_interop_available()` before
`gpu_select()`. The transfer log reports `cuda-gl` for CUDA zero-copy,
`dmabuf` for VA-API zero-copy, and `cpu` for CPU fallback.

## Error Handling

- If libcuda cannot be loaded or required symbols are missing, report
  `cuda-gl` unavailable and let `gpu_select()` choose CPU fallback.
- If CUDA texture registration or copy fails at runtime, fail the draw with a
  clear error rather than silently mixing paths.
- A CUDA context mismatch while resources exist is rejected; the process uses
  one CUDA context for a video.

## Testing

- Update `gpu` unit tests for the new `cuda_interop` argument:
  - same-NVIDIA with interop -> `cpu_transfer = 0`
  - same-NVIDIA without interop -> `cpu_transfer = 1`
  - hybrid and software remain CPU transfer
- Build and run all Meson tests.
- Run in the current NVIDIA discrete desktop:
  - verify log reports `backend=cuda ... transfer=cuda-gl`
  - measure CPU and RSS over a sustained playback interval
  - verify looping, rewind, clean signal exit, and no `wl_shm`
  - confirm `av_hwframe_transfer_data` / `glTexSubImage2D` are not used on the
    CUDA-GL path
- Keep Intel/AMD VA-API and hybrid CPU fallback paths unchanged.
