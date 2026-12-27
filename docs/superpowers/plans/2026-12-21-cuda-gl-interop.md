# CUDA-GL Interop Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove the CPU NV12 transfer on the same-GPU NVIDIA CUDA decode/render path by copying CUDA planes directly into registered GL textures.

**Architecture:** Add a `cuda_gl` module that dynamically loads `libcuda.so.1`, registers existing Y/UV GL textures as CUDA graphics resources, and copies CUDA device planes into them with `cuMemcpy2D_v2`. Extend GPU selection with a `cuda_interop` flag, extend `VideoFrame` with a CUDA frame kind, and route the renderer's CUDA frames through the existing YUV shader.

**Tech Stack:** C11, FFmpeg libavutil CUDA hwcontext (types only), OpenGL ES 2/3, EGL, dynamic loading via `dlopen`, Meson/Ninja.

---

### Task 1: Add `cuda_interop` to GPU selection

**Files:**
- Modify: `include/gpu.h`
- Modify: `src/gpu.c`
- Modify: `src/wallpaper.c`
- Test: `tests/test_gpu.c`

- [ ] **Step 1: Write failing selection tests**

Update every `gpu_select` call in `tests/test_gpu.c` to pass `cuda_interop`, and add `test_cuda_interop()`.

```c
#include "gpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void add_device(struct GpuInventory *inv, enum GpuKind kind,
    const char *device)
{
  assert(inv->count < GPU_MAX_DEVICES);
  inv->devices[inv->count].kind = kind;
  snprintf(inv->devices[inv->count].device,
      sizeof(inv->devices[inv->count].device), "%s", device);
  inv->count++;
}

static void test_parse(void)
{
  enum GpuKind kind;

  assert(gpu_kind_parse("auto", &kind) == 0 && kind == GPU_AUTO);
  assert(gpu_kind_parse("intel", &kind) == 0 && kind == GPU_INTEL);
  assert(gpu_kind_parse("amd", &kind) == 0 && kind == GPU_AMD);
  assert(gpu_kind_parse("nvidia", &kind) == 0 && kind == GPU_NVIDIA);
  assert(gpu_kind_parse("software", &kind) == 0 && kind == GPU_SOFTWARE);
  assert(gpu_kind_parse("vulkan", &kind) == -1);
  assert(gpu_kind_parse(NULL, &kind) == -1);
}

static void test_auto(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  add_device(&inv, GPU_AMD, "/dev/dri/renderD129");
  add_device(&inv, GPU_NVIDIA, "0");

  assert(gpu_select(GPU_AUTO, GPU_INTEL, "/dev/dri/renderD128",
      &inv, 0, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.backend == DECODE_VAAPI);
  assert(strcmp(sel.device, "/dev/dri/renderD128") == 0);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_AUTO, GPU_NVIDIA, "", &inv, 0, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(strcmp(sel.device, "0") == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_AUTO, GPU_NVIDIA, "", &inv, 1, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(strcmp(sel.device, "0") == 0);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &inv, 0, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.cpu_transfer == 1);

  {
    struct GpuInventory empty = {0};
    assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &empty, 0, &sel) == 0);
    assert(sel.decode_gpu == GPU_SOFTWARE);
    assert(sel.backend == DECODE_SOFTWARE);
    assert(sel.cpu_transfer == 1);
  }
}

static void test_explicit(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  add_device(&inv, GPU_AMD, "/dev/dri/renderD129");

  assert(gpu_select(GPU_AMD, GPU_INTEL, "/dev/dri/renderD128",
      &inv, 0, &sel) == 0);
  assert(sel.decode_gpu == GPU_AMD);
  assert(strcmp(sel.device, "/dev/dri/renderD129") == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_NVIDIA, GPU_INTEL, "", &inv, 0, &sel) == -1);
  assert(gpu_select(GPU_INTEL, GPU_AMD, "", &inv, 0, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_SOFTWARE, GPU_INTEL, "", &inv, 0, &sel) == 0);
  assert(sel.backend == DECODE_SOFTWARE);
}

static void test_render_node_mismatch(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD129",
      &inv, 0, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD128",
      &inv, 0, &sel) == 0);
  assert(sel.cpu_transfer == 0);
}

static void test_cuda_interop(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  add_device(&inv, GPU_NVIDIA, "0");

  assert(gpu_select(GPU_AUTO, GPU_NVIDIA, "", &inv, 1, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(strcmp(sel.device, "0") == 0);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_NVIDIA, GPU_NVIDIA, "", &inv, 1, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_NVIDIA, GPU_NVIDIA, "", &inv, 0, &sel) == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_NVIDIA, GPU_INTEL, "/dev/dri/renderD128",
      &inv, 1, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_AUTO, GPU_INTEL, "/dev/dri/renderD128",
      &inv, 1, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.backend == DECODE_VAAPI);
  assert(sel.cpu_transfer == 0);
}

int main(void)
{
  test_parse();
  test_auto();
  test_explicit();
  test_render_node_mismatch();
  test_cuda_interop();
  printf("gpu tests passed\n");
  return 0;
}
```

- [ ] **Step 2: Run the GPU test to verify it fails**

Run: `ninja -C build test_gpu`
Expected: compilation fails because `gpu_select` takes five arguments, not six.

- [ ] **Step 3: Implement the new signature and selection logic**

In `include/gpu.h`, change the declaration to:

```c
int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    int cuda_interop, struct GpuSelection *out);
```

In `src/gpu.c`, update the definition and the NVIDIA branches:

```c
int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    int cuda_interop, struct GpuSelection *out)
{
  const struct GpuDevice *device;
  static const enum GpuKind fallback_order[] = {
    GPU_INTEL, GPU_AMD, GPU_NVIDIA
  };
  size_t i;

  if (!inventory || !out)
    return -1;

  if (requested == GPU_SOFTWARE)
    return choose(out, GPU_SOFTWARE, NULL, 1);

  if (requested != GPU_AUTO) {
    if (requested != GPU_INTEL && requested != GPU_AMD &&
        requested != GPU_NVIDIA)
      return -1;

    device = find_device(inventory, requested,
        render_gpu == requested ? render_node : NULL);
    if (!device)
      return -1;
    if (requested == GPU_NVIDIA)
      return choose(out, GPU_NVIDIA, device,
          render_gpu == GPU_NVIDIA && cuda_interop ? 0 : 1);
    return choose_vaapi(out, requested, device, render_gpu, render_node);
  }

  if (render_gpu == GPU_INTEL || render_gpu == GPU_AMD) {
    device = find_device(inventory, render_gpu, render_node);
    if (device)
      return choose_vaapi(out, render_gpu, device, render_gpu, render_node);
  } else if (render_gpu == GPU_NVIDIA) {
    device = find_device(inventory, GPU_NVIDIA, NULL);
    if (device)
      return choose(out, GPU_NVIDIA, device, cuda_interop ? 0 : 1);
  }

  for (i = 0; i < sizeof(fallback_order) / sizeof(fallback_order[0]); i++) {
    device = find_device(inventory, fallback_order[i], NULL);
    if (!device)
      continue;
    if (fallback_order[i] == GPU_NVIDIA)
      return choose(out, GPU_NVIDIA, device,
          render_gpu == GPU_NVIDIA && cuda_interop ? 0 : 1);
    return choose_vaapi(out, fallback_order[i], device, render_gpu,
        render_node);
  }

  return choose(out, GPU_SOFTWARE, NULL, 1);
}
```

In `src/wallpaper.c`, pass `0` for now; Task 4 wires renderer availability:

```c
  if (gpu_select(gpu_request, render_gpu, render_node, &inventory,
          0, &selection) != 0) {
```

- [ ] **Step 4: Build and run the GPU test**

Run: `ninja -C build test_gpu && ./build/test_gpu && meson test -C build --print-errorlogs`
Expected: `gpu tests passed`, then 4/4 tests passed.

- [ ] **Step 5: Commit**

```bash
git add include/gpu.h src/gpu.c src/wallpaper.c tests/test_gpu.c
git commit -m "feat: add CUDA interop flag to GPU selection"
```

---

### Task 2: Add CUDA frames to the video API

**Files:**
- Modify: `include/video.h`
- Modify: `src/video.c`

- [ ] **Step 1: Extend the frame representation**

In `include/video.h`, add `VIDEO_FRAME_CUDA` and the union member:

```c
enum VideoFrameKind {
  VIDEO_FRAME_DMABUF,
  VIDEO_FRAME_CPU_NV12,
  VIDEO_FRAME_CUDA
};
```

```c
    struct {
      uintptr_t data[2];
      int linesize[2];
      void *cuda_context;
    } cuda;
```

- [ ] **Step 2: Add CUDA frame mapping in `src/video.c`**

Add the CUDA hwcontext type declarations and include near the existing FFmpeg includes:

```c
#define CUDA_VERSION 12000
typedef struct CUctx_st *CUcontext;
typedef struct CUstream_st *CUstream;
#include <libavutil/hwcontext_cuda.h>
```

Insert this function after `map_dmabuf_frame` and before `map_cpu_frame`:

```c
static int map_cuda_frame(struct Video *video, AVFrame *hw,
    struct VideoFrame *out)
{
  AVHWDeviceContext *device;
  AVCUDADeviceContext *cuda;
  struct VideoFrameOwner *owner;

  if (!video->hw_device_ctx || !video->hw_device_ctx->data) {
    fprintf(stderr, "video: missing CUDA device context\n");
    return -1;
  }
  if (hw->format != AV_PIX_FMT_CUDA) {
    fprintf(stderr, "video: unexpected CUDA frame format %s\n",
        av_get_pix_fmt_name(hw->format));
    return -1;
  }
  if (hw->width <= 0 || hw->height <= 0 ||
      (hw->width % 2) != 0 || (hw->height % 2) != 0 ||
      !hw->data[0] || !hw->data[1] ||
      hw->linesize[0] <= 0 || hw->linesize[1] <= 0) {
    fprintf(stderr, "video: invalid CUDA NV12 frame %dx%d\n",
        hw->width, hw->height);
    return -1;
  }

  device = (AVHWDeviceContext *)video->hw_device_ctx->data;
  if (device->type != AV_HWDEVICE_TYPE_CUDA || !device->hwctx) {
    fprintf(stderr, "video: CUDA device context has unexpected type\n");
    return -1;
  }
  cuda = (AVCUDADeviceContext *)device->hwctx;
  if (!cuda->cuda_ctx) {
    fprintf(stderr, "video: CUDA device context has no CUDA context\n");
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    return -1;
  }
  owner->hw = hw;
  owner->frame = NULL;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_CUDA;
  out->width = hw->width;
  out->height = hw->height;
  out->pts = compute_pts(video, hw);
  out->colorspace = frame_colorspace(hw, hw->height);
  out->color_range = frame_color_range(hw);
  out->u.cuda.data[0] = (uintptr_t)hw->data[0];
  out->u.cuda.data[1] = (uintptr_t)hw->data[1];
  out->u.cuda.linesize[0] = hw->linesize[0];
  out->u.cuda.linesize[1] = hw->linesize[1];
  out->u.cuda.cuda_context = (void *)cuda->cuda_ctx;
  out->owner = owner;
  return 0;
}
```

In `video_next_frame`, replace the mapping branch with:

```c
      if (video->backend == DECODE_VAAPI && !video->cpu_transfer)
        map_ret = map_dmabuf_frame(video, decoded, frame);
      else if (video->backend == DECODE_CUDA && !video->cpu_transfer)
        map_ret = map_cuda_frame(video, decoded, frame);
      else
        map_ret = map_cpu_frame(video, decoded, frame);
```

- [ ] **Step 3: Build and run tests**

Run: `ninja -C build && meson test -C build --print-errorlogs`
Expected: build succeeds; 4/4 tests pass. The existing CPU path is unchanged because `cpu_transfer` is still `1` everywhere.

- [ ] **Step 4: Commit**

```bash
git add include/video.h src/video.c
git commit -m "feat: expose CUDA decoded frames without CPU transfer"
```

---

### Task 3: Add the `cuda_gl` dynamic driver module

**Files:**
- Create: `include/cuda_gl.h`
- Create: `src/cuda_gl.c`
- Modify: `meson.build`

- [ ] **Step 1: Create the header**

`include/cuda_gl.h`:

```c
#ifndef _CUDA_GL_H
#define _CUDA_GL_H

struct CudaGl;
struct CudaGlTexture;

struct CudaGl *cuda_gl_create(void);
void cuda_gl_destroy(struct CudaGl *cuda);
int cuda_gl_push_context(struct CudaGl *cuda, void *context);
void cuda_gl_pop_context(struct CudaGl *cuda);
struct CudaGlTexture *cuda_gl_texture_create(struct CudaGl *cuda,
    unsigned int texture);
void cuda_gl_texture_destroy(struct CudaGl *cuda,
    struct CudaGlTexture *texture);
int cuda_gl_copy_texture(struct CudaGl *cuda, struct CudaGlTexture *texture,
    const void *data, int pitch, int row_bytes, int height);

#endif
```

- [ ] **Step 2: Create the implementation**

`src/cuda_gl.c`:

```c
#include "cuda_gl.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int CUresult;
typedef struct CUctx_st *CUcontext;
typedef struct CUarray_st *CUarray;
typedef struct CUgraphicsResource_st *CUgraphicsResource;
typedef unsigned long long CUdeviceptr;
typedef int CUmemorytype;

#define CUDA_SUCCESS 0
#define CU_MEMORYTYPE_DEVICE 0x02
#define CU_MEMORYTYPE_ARRAY 0x03
#define CUDA_GL_TEXTURE_2D 0x0DE1

typedef struct {
  size_t srcXInBytes;
  size_t srcY;
  CUmemorytype srcMemoryType;
  const void *srcHost;
  CUdeviceptr srcDevice;
  CUarray srcArray;
  size_t srcPitch;
  size_t dstXInBytes;
  size_t dstY;
  CUmemorytype dstMemoryType;
  void *dstHost;
  CUdeviceptr dstDevice;
  CUarray dstArray;
  size_t dstPitch;
  size_t WidthInBytes;
  size_t Height;
} CUDA_MEMCPY2D;

struct CudaGlApi {
  CUresult (*ctx_push)(CUcontext);
  CUresult (*ctx_pop)(CUcontext *);
  CUresult (*gl_register_image)(CUgraphicsResource *, unsigned int,
      unsigned int, unsigned int);
  CUresult (*unregister_resource)(CUgraphicsResource);
  CUresult (*map_resources)(unsigned int, CUgraphicsResource *, void *);
  CUresult (*unmap_resources)(unsigned int, CUgraphicsResource *, void *);
  CUresult (*get_mapped_array)(CUarray *, CUgraphicsResource,
      unsigned int, unsigned int);
  CUresult (*memcpy2d)(const CUDA_MEMCPY2D *);
};

struct CudaGl {
  void *lib;
  struct CudaGlApi api;
};

struct CudaGlTexture {
  CUgraphicsResource resource;
};

static int load_api(struct CudaGl *cuda)
{
  static const char *paths[] = {
    "libcuda.so.1",
    "/run/opengl-driver/lib/libcuda.so.1",
    "/usr/lib/x86_64-linux-gnu/libcuda.so.1",
    "/usr/lib64/libcuda.so.1"
  };
  size_t i;

  for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    cuda->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
    if (cuda->lib)
      break;
  }
  if (!cuda->lib) {
    const char *error = dlerror();

    fprintf(stderr, "cuda_gl: failed to load libcuda: %s\n",
        error ? error : "unknown error");
    return -1;
  }

#define LOAD_SYMBOL(name, field) \
  do { \
    void *symbol = dlsym(cuda->lib, (name)); \
    if (!symbol) { \
      fprintf(stderr, "cuda_gl: missing CUDA symbol %s\n", (name)); \
      dlclose(cuda->lib); \
      cuda->lib = NULL; \
      return -1; \
    } \
    memcpy(&cuda->api.field, &symbol, sizeof(symbol)); \
  } while (0)

  LOAD_SYMBOL("cuCtxPushCurrent", ctx_push);
  LOAD_SYMBOL("cuCtxPopCurrent", ctx_pop);
  LOAD_SYMBOL("cuGraphicsGLRegisterImage", gl_register_image);
  LOAD_SYMBOL("cuGraphicsUnregisterResource", unregister_resource);
  LOAD_SYMBOL("cuGraphicsMapResources", map_resources);
  LOAD_SYMBOL("cuGraphicsUnmapResources", unmap_resources);
  LOAD_SYMBOL("cuGraphicsSubResourceGetMappedArray", get_mapped_array);
  LOAD_SYMBOL("cuMemcpy2D_v2", memcpy2d);

#undef LOAD_SYMBOL

  return 0;
}

struct CudaGl *cuda_gl_create(void)
{
  struct CudaGl *cuda = calloc(1, sizeof(*cuda));

  if (!cuda) {
    fprintf(stderr, "cuda_gl: out of memory\n");
    return NULL;
  }
  if (load_api(cuda) != 0) {
    free(cuda);
    return NULL;
  }
  return cuda;
}

void cuda_gl_destroy(struct CudaGl *cuda)
{
  if (!cuda)
    return;
  if (cuda->lib)
    dlclose(cuda->lib);
  free(cuda);
}

int cuda_gl_push_context(struct CudaGl *cuda, void *context)
{
  CUresult result;

  if (!cuda || !cuda->lib || !context)
    return -1;
  result = cuda->api.ctx_push((CUcontext)context);
  if (result != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuCtxPushCurrent failed: %d\n", result);
    return -1;
  }
  return 0;
}

void cuda_gl_pop_context(struct CudaGl *cuda)
{
  CUcontext popped = NULL;
  CUresult result;

  if (!cuda || !cuda->lib)
    return;
  result = cuda->api.ctx_pop(&popped);
  if (result != CUDA_SUCCESS)
    fprintf(stderr, "cuda_gl: cuCtxPopCurrent failed: %d\n", result);
}

struct CudaGlTexture *cuda_gl_texture_create(struct CudaGl *cuda,
    unsigned int texture)
{
  struct CudaGlTexture *result;
  CUresult status;

  if (!cuda || !cuda->lib || !texture)
    return NULL;

  result = calloc(1, sizeof(*result));
  if (!result) {
    fprintf(stderr, "cuda_gl: out of memory\n");
    return NULL;
  }
  status = cuda->api.gl_register_image(&result->resource, texture,
      CUDA_GL_TEXTURE_2D, 0);
  if (status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsGLRegisterImage failed: %d\n",
        status);
    free(result);
    return NULL;
  }
  return result;
}

void cuda_gl_texture_destroy(struct CudaGl *cuda,
    struct CudaGlTexture *texture)
{
  CUresult status;

  if (!cuda || !cuda->lib || !texture)
    return;
  if (texture->resource) {
    status = cuda->api.unregister_resource(texture->resource);
    if (status != CUDA_SUCCESS)
      fprintf(stderr, "cuda_gl: cuGraphicsUnregisterResource failed: %d\n",
          status);
  }
  free(texture);
}

int cuda_gl_copy_texture(struct CudaGl *cuda, struct CudaGlTexture *texture,
    const void *data, int pitch, int row_bytes, int height)
{
  CUgraphicsResource resource;
  CUarray array = NULL;
  CUDA_MEMCPY2D copy;
  CUresult status;
  CUresult unmap_status;

  if (!cuda || !cuda->lib || !texture || !texture->resource ||
      !data || pitch <= 0 || row_bytes <= 0 || height <= 0 ||
      pitch < row_bytes) {
    fprintf(stderr, "cuda_gl: invalid CUDA texture copy arguments\n");
    return -1;
  }

  resource = texture->resource;
  status = cuda->api.map_resources(1, &resource, NULL);
  if (status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsMapResources failed: %d\n", status);
    return -1;
  }

  status = cuda->api.get_mapped_array(&array, resource, 0, 0);
  if (status == CUDA_SUCCESS && !array) {
    fprintf(stderr, "cuda_gl: mapped array is NULL\n");
    status = -1;
  }
  if (status == CUDA_SUCCESS) {
    memset(&copy, 0, sizeof(copy));
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = (CUdeviceptr)(uintptr_t)data;
    copy.srcPitch = (size_t)pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
    copy.dstArray = array;
    copy.WidthInBytes = (size_t)row_bytes;
    copy.Height = (size_t)height;
    status = cuda->api.memcpy2d(&copy);
    if (status != CUDA_SUCCESS)
      fprintf(stderr, "cuda_gl: cuMemcpy2D_v2 failed: %d\n", status);
  } else if (status != -1) {
    fprintf(stderr,
        "cuda_gl: cuGraphicsSubResourceGetMappedArray failed: %d\n", status);
  }

  unmap_status = cuda->api.unmap_resources(1, &resource, NULL);
  if (unmap_status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsUnmapResources failed: %d\n",
        unmap_status);
    return -1;
  }
  return status == CUDA_SUCCESS ? 0 : -1;
}
```

- [ ] **Step 3: Add the module to the executable**

In `meson.build`, add `src/cuda_gl.c` to `sources`:

```meson
  'src/renderer.c',
  'src/cuda_gl.c',
  'src/cover.c',
```

- [ ] **Step 4: Build and run tests**

Run: `ninja -C build && meson test -C build --print-errorlogs`
Expected: build succeeds with no new warnings; 4/4 tests pass.

- [ ] **Step 5: Commit**

```bash
git add include/cuda_gl.h src/cuda_gl.c meson.build
git commit -m "feat: add dynamic CUDA-GL texture copy helper"
```

---

### Task 4: Wire CUDA-GL into the renderer and startup

**Files:**
- Modify: `include/renderer.h`
- Modify: `src/renderer.c`
- Modify: `src/wallpaper.c`

- [ ] **Step 1: Add the renderer availability API**

In `include/renderer.h`, add:

```c
int renderer_cuda_interop_available(struct Renderer *renderer);
```

- [ ] **Step 2: Add renderer state and initialization**

In `src/renderer.c`, add `#include "cuda_gl.h"` after `#include "cover.h"`.

Add these fields at the end of `struct Renderer`:

```c
  struct CudaGl *cuda;
  struct CudaGlTexture *cuda_y;
  struct CudaGlTexture *cuda_uv;
  GLuint cuda_y_texture;
  GLuint cuda_uv_texture;
  int cuda_y_width;
  int cuda_y_height;
  int cuda_uv_width;
  int cuda_uv_height;
  void *cuda_context;
```

In `renderer_create`, immediately after `renderer_detect_gpu(renderer);`, add:

```c
  if (renderer->gpu_kind == GPU_NVIDIA) {
    renderer->cuda = cuda_gl_create();
    if (!renderer->cuda)
      fprintf(stderr,
          "renderer: CUDA-GL interop unavailable; using CPU NV12 fallback\n");
  }
```

Add this function before `renderer_resize`:

```c
int renderer_cuda_interop_available(struct Renderer *renderer)
{
  return renderer && renderer->cuda && renderer->gpu_kind == GPU_NVIDIA;
}
```

- [ ] **Step 3: Add CUDA resource lifecycle and copy path**

Add this helper after `renderer_clear_current`:

```c
static void destroy_cuda_textures(struct Renderer *renderer)
{
  if (!renderer || !renderer->cuda)
    return;
  if (renderer->cuda_y)
    cuda_gl_texture_destroy(renderer->cuda, renderer->cuda_y);
  if (renderer->cuda_uv)
    cuda_gl_texture_destroy(renderer->cuda, renderer->cuda_uv);
  if (renderer->cuda_y_texture)
    glDeleteTextures(1, &renderer->cuda_y_texture);
  if (renderer->cuda_uv_texture)
    glDeleteTextures(1, &renderer->cuda_uv_texture);
  renderer->cuda_y = NULL;
  renderer->cuda_uv = NULL;
  renderer->cuda_y_texture = 0;
  renderer->cuda_uv_texture = 0;
  renderer->cuda_y_width = 0;
  renderer->cuda_y_height = 0;
  renderer->cuda_uv_width = 0;
  renderer->cuda_uv_height = 0;
  renderer->cuda_context = NULL;
}
```

Add this function after `ensure_cpu_textures`:

```c
static int ensure_cuda_textures(struct Renderer *renderer,
    const struct VideoFrame *frame)
{
  int width = frame->width;
  int height = frame->height;
  int uv_width = width / 2;
  int uv_height = height / 2;

  if (!renderer->cuda || !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: CUDA-GL not initialized for CUDA frame\n");
    return -1;
  }
  if (renderer->cuda_y &&
      renderer->cuda_context != frame->u.cuda.cuda_context) {
    fprintf(stderr,
        "renderer: CUDA context changed while CUDA textures are active\n");
    return -1;
  }
  if (renderer->cuda_y &&
      (renderer->cuda_y_width != width ||
       renderer->cuda_y_height != height ||
       renderer->cuda_uv_width != uv_width ||
       renderer->cuda_uv_height != uv_height))
    destroy_cuda_textures(renderer);

  if (renderer->cuda_y)
    return 0;

  renderer->cuda_context = frame->u.cuda.cuda_context;
  glGenTextures(1, &renderer->cuda_y_texture);
  glGenTextures(1, &renderer->cuda_uv_texture);
  if (!renderer->cuda_y_texture || !renderer->cuda_uv_texture) {
    fprintf(stderr, "renderer: failed to create CUDA GL textures\n");
    destroy_cuda_textures(renderer);
    return -1;
  }

  glBindTexture(GL_TEXTURE_2D, renderer->cuda_y_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
      GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);

  glBindTexture(GL_TEXTURE_2D, renderer->cuda_uv_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, uv_width, uv_height, 0,
      GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);

  renderer->cuda_y = cuda_gl_texture_create(renderer->cuda,
      renderer->cuda_y_texture);
  renderer->cuda_uv = cuda_gl_texture_create(renderer->cuda,
      renderer->cuda_uv_texture);
  if (!renderer->cuda_y || !renderer->cuda_uv) {
    fprintf(stderr, "renderer: failed to register CUDA GL textures\n");
    destroy_cuda_textures(renderer);
    return -1;
  }

  renderer->cuda_y_width = width;
  renderer->cuda_y_height = height;
  renderer->cuda_uv_width = uv_width;
  renderer->cuda_uv_height = uv_height;
  return 0;
}
```

Extract the YUV shader draw from `draw_cpu` into this function placed after `upload_cpu_plane`:

```c
static int draw_yuv_textures(struct Renderer *renderer,
    const struct VideoFrame *frame, GLuint y_texture, GLuint uv_texture)
{
  struct CoverTransform transform;
  float matrix[9];
  float offset[3];
  double surface_aspect;
  GLenum gl_error;

  surface_aspect = (double)renderer->width / (double)renderer->height;
  cover_compute(renderer->video_aspect, surface_aspect, &transform);
  yuv_compute_matrix(frame->colorspace, frame->color_range, matrix, offset);

  glViewport(0, 0, renderer->width, renderer->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(renderer->cpu_program);
  glUniform2f(renderer->u_cpu_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(renderer->u_cpu_uv_offset, transform.offset_x, transform.offset_y);
  glUniform1i(renderer->u_cpu_y, 0);
  glUniform1i(renderer->u_cpu_uv, 1);
  glUniformMatrix3fv(renderer->u_cpu_matrix, 1, GL_TRUE, matrix);
  glUniform3fv(renderer->u_cpu_offset, 1, offset);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, y_texture);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, uv_texture);

  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glUseProgram(0);

  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: GL YUV draw failed: 0x%x\n", gl_error);
    return -1;
  }
  return 0;
}
```

Replace the code in `draw_cpu` from `surface_aspect = ...` through `return 0;` with:

```c
  return draw_yuv_textures(renderer, frame, renderer->y_texture,
      renderer->uv_texture);
```

Also remove the now-unused local variables from `draw_cpu` (`transform`, `matrix`, `offset`, `surface_aspect`, `gl_error`) so the function starts with only the existing validation and upload calls.

Add `draw_cuda` after `draw_cpu`:

```c
static int draw_cuda(struct Renderer *renderer, const struct VideoFrame *frame)
{
  int rc;

  if (!renderer || !frame || frame->kind != VIDEO_FRAME_CUDA ||
      frame->width <= 0 || frame->height <= 0 ||
      (frame->width % 2) != 0 || (frame->height % 2) != 0 ||
      !frame->u.cuda.data[0] || !frame->u.cuda.data[1] ||
      frame->u.cuda.linesize[0] <= 0 || frame->u.cuda.linesize[1] <= 0 ||
      !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: invalid CUDA NV12 frame\n");
    return -1;
  }
  if (!renderer->cuda) {
    fprintf(stderr, "renderer: CUDA-GL interop is unavailable\n");
    return -1;
  }
  if (cuda_gl_push_context(renderer->cuda,
          frame->u.cuda.cuda_context) != 0) {
    fprintf(stderr, "renderer: failed to enter CUDA context\n");
    return -1;
  }

  rc = ensure_cuda_textures(renderer, frame);
  if (rc == 0) {
    rc = cuda_gl_copy_texture(renderer->cuda, renderer->cuda_y,
        (const void *)(uintptr_t)frame->u.cuda.data[0],
        frame->u.cuda.linesize[0], frame->width, frame->height);
    if (rc == 0)
      rc = cuda_gl_copy_texture(renderer->cuda, renderer->cuda_uv,
          (const void *)(uintptr_t)frame->u.cuda.data[1],
          frame->u.cuda.linesize[1], frame->width, frame->height / 2);
  }
  cuda_gl_pop_context(renderer->cuda);
  if (rc != 0) {
    fprintf(stderr, "renderer: CUDA-GL texture copy failed\n");
    return -1;
  }

  renderer_clear_current(renderer);
  return draw_yuv_textures(renderer, frame, renderer->cuda_y_texture,
      renderer->cuda_uv_texture);
}
```

In `renderer_draw`, add the CUDA branch:

```c
  if (frame->kind == VIDEO_FRAME_CPU_NV12)
    return draw_cpu(renderer, frame);
  if (frame->kind == VIDEO_FRAME_CUDA)
    return draw_cuda(renderer, frame);
```

In `renderer_destroy`, inside the GL context cleanup block, before deleting `y_texture`/`uv_texture`, add:

```c
    if (renderer->cuda_y || renderer->cuda_uv) {
      if (renderer->cuda && renderer->cuda_context &&
          cuda_gl_push_context(renderer->cuda,
              renderer->cuda_context) == 0) {
        destroy_cuda_textures(renderer);
        cuda_gl_pop_context(renderer->cuda);
      } else {
        fprintf(stderr,
            "renderer: failed to enter CUDA context for texture cleanup\n");
      }
    }
```

Before `free(renderer);` at the end of `renderer_destroy`, add:

```c
  if (renderer->cuda) {
    cuda_gl_destroy(renderer->cuda);
    renderer->cuda = NULL;
  }
```

- [ ] **Step 4: Query availability and enable the path at startup**

In `src/wallpaper.c`, add `int cuda_interop;` to the local variables in `wallpaper_run`.

After `renderer_gpu_info` succeeds and before `gpu_inventory_scan` or `gpu_select`, add:

```c
  cuda_interop = renderer_cuda_interop_available(wp.renderer);
```

Change the selection call to:

```c
  if (gpu_select(gpu_request, render_gpu, render_node, &inventory,
          cuda_interop, &selection) != 0) {
```

Add `const char *transfer;` to the local variables, then replace the startup log transfer expression with:

```c
  if (selection.cpu_transfer)
    transfer = "cpu";
  else if (selection.backend == DECODE_VAAPI)
    transfer = "dmabuf";
  else
    transfer = "cuda-gl";

  fprintf(stderr,
      "wallpaper: gpu request=%s decode=%s backend=%s device=%s "
      "render=%s transfer=%s\n",
      gpu_kind_name(gpu_request), gpu_kind_name(selection.decode_gpu),
      decode_backend_name(selection.backend), selection.device,
      gpu_kind_name(render_gpu), transfer);
```

- [ ] **Step 5: Build and run tests**

Run: `ninja -C build && meson test -C build --print-errorlogs`
Expected: build succeeds; 4/4 tests pass.

- [ ] **Step 6: Commit**

```bash
git add include/renderer.h src/renderer.c src/wallpaper.c
git commit -m "feat: render same-GPU NVIDIA CUDA frames through GL interop"
```

---

### Task 5: Verify runtime behavior and measure the optimization

**Files:** none.

- [ ] **Step 1: Create a local 1080p test clip**

Run:

```bash
ffmpeg -y -f lavfi -i testsrc2=size=1920x1080:rate=30 -t 30 \
  -c:v libx264 -pix_fmt yuv420p /tmp/cuda-gl-test.mp4
```

Expected: `/tmp/cuda-gl-test.mp4` is created.

- [ ] **Step 2: Run the full test suite and check the CUDA-GL startup log**

Run:

```bash
meson test -C build --print-errorlogs
timeout -s INT 8s ./build/wallpaper /tmp/cuda-gl-test.mp4 2>/tmp/cuda-gl.log
grep -E 'decode=nvidia backend=cuda device=0 render=nvidia transfer=cuda-gl' /tmp/cuda-gl.log
```

Expected: 4/4 tests pass; grep finds the startup line with `transfer=cuda-gl`; log has no `CUDA-GL ... failed` or `CUDA-GL interop unavailable` lines.

- [ ] **Step 3: Measure CPU and RSS during playback**

Run:

```bash
./build/wallpaper /tmp/cuda-gl-test.mp4 2>/tmp/cuda-gl.log &
pid=$!
sleep 5
top -b -n 2 -d 3 -p "$pid" | grep wallpaper | tail -1
ps -p "$pid" -o pid,pcpu,rss,etime,comm
kill -INT "$pid"
wait "$pid"
```

Expected: `%CPU` is well below the previous NVIDIA CPU-transfer measurement (~10% of one core), RSS is recorded (CUDA driver/context memory remains higher than software), and the process exits cleanly after `SIGINT` with no cleanup errors in `/tmp/cuda-gl.log`.

- [ ] **Step 4: Recheck the software fallback**

Run:

```bash
timeout -s INT 5s ./build/wallpaper --gpu software /tmp/cuda-gl-test.mp4 2>/tmp/cuda-gl-software.log
grep -E 'decode=software backend=software .* transfer=cpu' /tmp/cuda-gl-software.log
```

Expected: software path logs `transfer=cpu` and exits cleanly.

- [ ] **Step 5: Inspect final state**

Run: `git status --short && git log --oneline -5`

Expected: clean tree; the four implementation commits are visible. Do not treat a Nix build failure caused by missing bootstrap/`gnu-config` network fetches as a project regression.
