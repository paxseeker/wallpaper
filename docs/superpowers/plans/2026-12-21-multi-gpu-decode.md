# Multi-GPU Decode Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add runtime `--gpu auto|intel|amd|nvidia|software` selection, NVIDIA CUDA/NVDEC and software decode backends, CPU NV12 rendering, and hybrid/discrete GPU support while preserving the existing Intel/AMD VA-API zero-copy path.

**Architecture:** Add pure `gpu` selection and `yuv` conversion modules, extend `VideoFrame` with DMABUF and CPU NV12 payloads, add VA-API/CUDA/software backends in `video.c`, and add a GLES Y/UV path plus render-GPU detection in `renderer.c`. Startup creates the renderer first so `--gpu auto` can prefer the compositor GPU, then selects the decode GPU and opens the video.

**Tech Stack:** C, FFmpeg (`libavformat`, `libavcodec`, `libavutil`, `libswscale`), EGL/GLES2, Wayland, libdrm, Meson, Nix.

---

## File Structure

- Create: `include/yuv.h`, `src/yuv.c`, `tests/test_yuv.c`
- Create: `include/gpu.h`, `src/gpu.c`, `tests/test_gpu.c`
- Modify: `include/video.h`, `src/video.c`
- Modify: `include/renderer.h`, `src/renderer.c`
- Modify: `include/wallpaper.h`, `src/wallpaper.c`
- Modify: `src/main.c`
- Modify: `meson.build`
- Reference spec: `docs/superpowers/specs/2026-12-21-multi-gpu-decode-design.md`

---

### Task 1: YUV conversion module

**Files:**
- Modify: `include/video.h`
- Create: `include/yuv.h`
- Create: `src/yuv.c`
- Create: `tests/test_yuv.c`
- Modify: `meson.build`

- [ ] **Step 1: Add color enums to `include/video.h`**

Add before `struct Video`:

```c
enum VideoColorSpace {
  VIDEO_COLOR_SPACE_BT601,
  VIDEO_COLOR_SPACE_BT709
};

enum VideoColorRange {
  VIDEO_COLOR_RANGE_LIMITED,
  VIDEO_COLOR_RANGE_FULL
};
```

- [ ] **Step 2: Write the failing test `tests/test_yuv.c`**

```c
#include "yuv.h"
#include <stdio.h>

static int near_value(float a, float b)
{
  float d = a - b;
  if (d < 0.0f)
    d = -d;
  return d < 0.002f;
}

static void apply(const float matrix[9], const float offset[3],
    float y, float u, float v, float rgb[3])
{
  float in[3] = { y, u, v };
  int r;

  for (r = 0; r < 3; r++) {
    rgb[r] = offset[r] + matrix[r * 3] * in[0] +
        matrix[r * 3 + 1] * in[1] + matrix[r * 3 + 2] * in[2];
  }
}

int main(void)
{
  float m[9];
  float o[3];
  float rgb[3];

  yuv_compute_matrix(VIDEO_COLOR_SPACE_BT709, VIDEO_COLOR_RANGE_LIMITED,
      m, o);
  apply(m, o, 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 0.0f) || !near_value(rgb[1], 0.0f) ||
      !near_value(rgb[2], 0.0f)) {
    fprintf(stderr, "limited black failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  apply(m, o, 235.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 1.0f) || !near_value(rgb[1], 1.0f) ||
      !near_value(rgb[2], 1.0f)) {
    fprintf(stderr, "limited white failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  yuv_compute_matrix(VIDEO_COLOR_SPACE_BT601, VIDEO_COLOR_RANGE_FULL, m, o);
  apply(m, o, 0.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 0.0f) || !near_value(rgb[1], 0.0f) ||
      !near_value(rgb[2], 0.0f)) {
    fprintf(stderr, "full black failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }
  apply(m, o, 1.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 1.0f) || !near_value(rgb[1], 1.0f) ||
      !near_value(rgb[2], 1.0f)) {
    fprintf(stderr, "full white failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  {
    float m601[9];
    float m709[9];
    float o601[3];
    float o709[3];

    yuv_compute_matrix(VIDEO_COLOR_SPACE_BT601, VIDEO_COLOR_RANGE_LIMITED,
        m601, o601);
    yuv_compute_matrix(VIDEO_COLOR_SPACE_BT709, VIDEO_COLOR_RANGE_LIMITED,
        m709, o709);
    if (near_value(m601[2], m709[2]) || near_value(m601[7], m709[7])) {
      fprintf(stderr, "BT.601 and BT.709 matrices should differ\n");
      return 1;
    }
  }

  printf("yuv tests passed\n");
  return 0;
}
```

- [ ] **Step 3: Run the test to verify it fails**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build test_yuv'
```

Expected: compile fails because `yuv.h`/`yuv_compute_matrix` does not exist.

- [ ] **Step 4: Create `include/yuv.h`**

```c
#ifndef _YUV_H
#define _YUV_H

#include "video.h"

void yuv_compute_matrix(enum VideoColorSpace colorspace,
    enum VideoColorRange range, float matrix[9], float offset[3]);

#endif
```

- [ ] **Step 5: Create `src/yuv.c`**

```c
#include "yuv.h"

void yuv_compute_matrix(enum VideoColorSpace colorspace,
    enum VideoColorRange range, float matrix[9], float offset[3])
{
  static const float bt601[9] = {
    1.0f, 0.0f, 1.402f,
    1.0f, -0.344136f, -0.714136f,
    1.0f, 1.772f, 0.0f
  };
  static const float bt709[9] = {
    1.0f, 0.0f, 1.5748f,
    1.0f, -0.1873f, -0.4681f,
    1.0f, 1.8556f, 0.0f
  };
  const float *m = colorspace == VIDEO_COLOR_SPACE_BT601 ? bt601 : bt709;
  float y_scale = range == VIDEO_COLOR_RANGE_LIMITED ? 255.0f / 219.0f : 1.0f;
  float uv_scale = range == VIDEO_COLOR_RANGE_LIMITED ? 255.0f / 224.0f : 1.0f;
  float y_offset = range == VIDEO_COLOR_RANGE_LIMITED ? -16.0f / 219.0f : 0.0f;
  float uv_offset = range == VIDEO_COLOR_RANGE_LIMITED
      ? -128.0f / 224.0f : -128.0f / 255.0f;
  int r;

  for (r = 0; r < 3; r++) {
    matrix[r * 3] = m[r * 3] * y_scale;
    matrix[r * 3 + 1] = m[r * 3 + 1] * uv_scale;
    matrix[r * 3 + 2] = m[r * 3 + 2] * uv_scale;
    offset[r] = m[r * 3] * y_offset +
        m[r * 3 + 1] * uv_offset +
        m[r * 3 + 2] * uv_offset;
  }
}
```

- [ ] **Step 6: Add the `test_yuv` target to `meson.build`**

Add after `output_test`:

```meson
yuv_test = executable(
  'test_yuv',
  ['tests/test_yuv.c', 'src/yuv.c'],
  include_directories: include_directories('./include'),
)
test('yuv', yuv_test)
```

- [ ] **Step 7: Run the test to verify it passes**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build test_yuv && meson test -C build yuv --print-errorlogs'
```

Expected: `yuv tests passed`, 1/1 test passed.

- [ ] **Step 8: Commit**

```bash
git add include/video.h include/yuv.h src/yuv.c tests/test_yuv.c meson.build
git commit -m "feat: add YUV color conversion"
```

---

### Task 2: GPU selection module

**Files:**
- Create: `include/gpu.h`
- Create: `src/gpu.c`
- Create: `tests/test_gpu.c`
- Modify: `meson.build`

- [ ] **Step 1: Write the failing test `tests/test_gpu.c`**

```c
#include "gpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void add_device(struct GpuInventory *inv, enum GpuKind kind,
    const char *device)
{
  assert(inv->count < 16);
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
      &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.backend == DECODE_VAAPI);
  assert(strcmp(sel.device, "/dev/dri/renderD128") == 0);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_AUTO, GPU_NVIDIA, "", &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.cpu_transfer == 1);

  {
    struct GpuInventory empty = {0};
    assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &empty, &sel) == 0);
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
      &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_AMD);
  assert(strcmp(sel.device, "/dev/dri/renderD129") == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_NVIDIA, GPU_INTEL, "", &inv, &sel) == -1);
  assert(gpu_select(GPU_INTEL, GPU_AMD, "", &inv, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_SOFTWARE, GPU_INTEL, "", &inv, &sel) == 0);
  assert(sel.backend == DECODE_SOFTWARE);
}

static void test_render_node_mismatch(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD129",
      &inv, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD128",
      &inv, &sel) == 0);
  assert(sel.cpu_transfer == 0);
}

int main(void)
{
  test_parse();
  test_auto();
  test_explicit();
  test_render_node_mismatch();
  printf("gpu tests passed\n");
  return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build test_gpu'
```

Expected: compile fails because `gpu.h`/`gpu_select` does not exist.

- [ ] **Step 3: Create `include/gpu.h`**

```c
#ifndef _GPU_H
#define _GPU_H

#include <stddef.h>

#define GPU_MAX_DEVICES 16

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
  char device[64];
};

struct GpuInventory {
  struct GpuDevice devices[GPU_MAX_DEVICES];
  int count;
};

struct GpuSelection {
  enum GpuKind decode_gpu;
  enum DecodeBackend backend;
  char device[64];
  int cpu_transfer;
};

const char *gpu_kind_name(enum GpuKind kind);
const char *decode_backend_name(enum DecodeBackend backend);
int gpu_kind_parse(const char *value, enum GpuKind *out);
enum GpuKind gpu_kind_from_device_path(const char *path);
int gpu_inventory_scan(struct GpuInventory *inventory);
int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    struct GpuSelection *out);
void gpu_inventory_print(const struct GpuInventory *inventory);

#endif
```

- [ ] **Step 4: Create `src/gpu.c`**

```c
#include "gpu.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *gpu_kind_name(enum GpuKind kind)
{
  switch (kind) {
    case GPU_AUTO: return "auto";
    case GPU_INTEL: return "intel";
    case GPU_AMD: return "amd";
    case GPU_NVIDIA: return "nvidia";
    case GPU_SOFTWARE: return "software";
    default: return "unknown";
  }
}

const char *decode_backend_name(enum DecodeBackend backend)
{
  switch (backend) {
    case DECODE_VAAPI: return "vaapi";
    case DECODE_CUDA: return "cuda";
    case DECODE_SOFTWARE: return "software";
    default: return "unknown";
  }
}

int gpu_kind_parse(const char *value, enum GpuKind *out)
{
  if (!value || !out)
    return -1;

  if (strcmp(value, "auto") == 0)
    *out = GPU_AUTO;
  else if (strcmp(value, "intel") == 0)
    *out = GPU_INTEL;
  else if (strcmp(value, "amd") == 0)
    *out = GPU_AMD;
  else if (strcmp(value, "nvidia") == 0)
    *out = GPU_NVIDIA;
  else if (strcmp(value, "software") == 0)
    *out = GPU_SOFTWARE;
  else
    return -1;

  return 0;
}

static enum GpuKind kind_from_vendor(unsigned int vendor)
{
  switch (vendor) {
    case 0x8086: return GPU_INTEL;
    case 0x1002: return GPU_AMD;
    case 0x10de: return GPU_NVIDIA;
    default: return GPU_UNKNOWN;
  }
}

enum GpuKind gpu_kind_from_device_path(const char *path)
{
  char name[64];
  char sysfs[160];
  FILE *file;
  unsigned int vendor = 0;
  const char *base;

  if (!path)
    return GPU_UNKNOWN;

  base = strrchr(path, '/');
  base = base ? base + 1 : path;
  snprintf(name, sizeof(name), "%s", base);
  snprintf(sysfs, sizeof(sysfs), "/sys/class/drm/%s/device/vendor", name);

  file = fopen(sysfs, "r");
  if (!file)
    return GPU_UNKNOWN;
  if (fscanf(file, "%x", &vendor) != 1)
    vendor = 0;
  fclose(file);

  return kind_from_vendor(vendor);
}

static void inventory_add(struct GpuInventory *inventory, enum GpuKind kind,
    const char *device)
{
  if (!inventory || inventory->count >= GPU_MAX_DEVICES)
    return;
  inventory->devices[inventory->count].kind = kind;
  snprintf(inventory->devices[inventory->count].device,
      sizeof(inventory->devices[inventory->count].device), "%s", device);
  inventory->count++;
}

int gpu_inventory_scan(struct GpuInventory *inventory)
{
  DIR *dir;
  struct dirent *entry;

  if (!inventory)
    return -1;
  memset(inventory, 0, sizeof(*inventory));

  dir = opendir("/sys/class/drm");
  if (dir) {
    while ((entry = readdir(dir)) != NULL) {
      char devpath[64];
      enum GpuKind kind;

      if (strncmp(entry->d_name, "renderD", 7) != 0)
        continue;

      snprintf(devpath, sizeof(devpath), "/dev/dri/%s", entry->d_name);
      if (access(devpath, F_OK) != 0)
        continue;

      kind = gpu_kind_from_device_path(devpath);
      if (kind == GPU_INTEL || kind == GPU_AMD)
        inventory_add(inventory, kind, devpath);
    }
    closedir(dir);
  }

  if (access("/dev/nvidiactl", F_OK) == 0 &&
      access("/dev/nvidia0", F_OK) == 0)
    inventory_add(inventory, GPU_NVIDIA, "0");

  return 0;
}

static const struct GpuDevice *find_device(const struct GpuInventory *inventory,
    enum GpuKind kind, const char *preferred)
{
  const struct GpuDevice *first = NULL;
  int i;

  for (i = 0; i < inventory->count; i++) {
    const struct GpuDevice *dev = &inventory->devices[i];

    if (dev->kind != kind)
      continue;
    if (preferred && preferred[0] && strcmp(dev->device, preferred) == 0)
      return dev;
    if (!first)
      first = dev;
  }
  return first;
}

static int choose(struct GpuSelection *out, enum GpuKind decode_gpu,
    const struct GpuDevice *device, int cpu_transfer)
{
  memset(out, 0, sizeof(*out));
  out->decode_gpu = decode_gpu;
  if (decode_gpu == GPU_NVIDIA)
    out->backend = DECODE_CUDA;
  else if (decode_gpu == GPU_SOFTWARE)
    out->backend = DECODE_SOFTWARE;
  else
    out->backend = DECODE_VAAPI;
  if (device)
    snprintf(out->device, sizeof(out->device), "%s", device->device);
  out->cpu_transfer = cpu_transfer;
  return 0;
}

static int choose_vaapi(struct GpuSelection *out, enum GpuKind kind,
    const struct GpuDevice *device, enum GpuKind render_gpu,
    const char *render_node)
{
  int cpu_transfer = 1;

  if (render_gpu == kind &&
      (!render_node || !render_node[0] ||
       strcmp(render_node, device->device) == 0))
    cpu_transfer = 0;

  return choose(out, kind, device, cpu_transfer);
}

int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    struct GpuSelection *out)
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
      return choose(out, GPU_NVIDIA, device, 1);
    return choose_vaapi(out, requested, device, render_gpu, render_node);
  }

  if (render_gpu == GPU_INTEL || render_gpu == GPU_AMD) {
    device = find_device(inventory, render_gpu, render_node);
    if (device)
      return choose_vaapi(out, render_gpu, device, render_gpu, render_node);
  } else if (render_gpu == GPU_NVIDIA) {
    device = find_device(inventory, GPU_NVIDIA, NULL);
    if (device)
      return choose(out, GPU_NVIDIA, device, 1);
  }

  for (i = 0; i < sizeof(fallback_order) / sizeof(fallback_order[0]); i++) {
    device = find_device(inventory, fallback_order[i], NULL);
    if (!device)
      continue;
    if (fallback_order[i] == GPU_NVIDIA)
      return choose(out, GPU_NVIDIA, device, 1);
    return choose_vaapi(out, fallback_order[i], device, render_gpu,
        render_node);
  }

  return choose(out, GPU_SOFTWARE, NULL, 1);
}

void gpu_inventory_print(const struct GpuInventory *inventory)
{
  int i;

  if (!inventory)
    return;
  if (inventory->count == 0) {
    fprintf(stderr, "  no hardware decode devices found\n");
    return;
  }
  for (i = 0; i < inventory->count; i++) {
    fprintf(stderr, "  available: %s (%s)\n",
        gpu_kind_name(inventory->devices[i].kind),
        inventory->devices[i].device);
  }
}
```

- [ ] **Step 5: Add `test_gpu` target to `meson.build`**

Add after `yuv_test`:

```meson
gpu_test = executable(
  'test_gpu',
  ['tests/test_gpu.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('gpu', gpu_test)
```

- [ ] **Step 6: Run the test to verify it passes**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build test_gpu && meson test -C build gpu --print-errorlogs'
```

Expected: `gpu tests passed`, 1/1 test passed.

- [ ] **Step 7: Commit**

```bash
git add include/gpu.h src/gpu.c tests/test_gpu.c meson.build
git commit -m "feat: add GPU selection module"
```

---

### Task 3: Multi-backend video module

**Files:**
- Modify: `include/video.h`
- Modify: `src/video.c`
- Modify: `meson.build`

- [ ] **Step 1: Replace `include/video.h` with the multi-frame API**

```c
#ifndef _VIDEO_H
#define _VIDEO_H

#include "gpu.h"
#include <stdint.h>

#define VIDEO_MAX_PLANES 4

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

struct VideoPlane {
  int fd;
  uint32_t offset;
  uint32_t pitch;
  uint64_t modifier;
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
      uint32_t format;
      int nb_planes;
      struct VideoPlane planes[VIDEO_MAX_PLANES];
    } dmabuf;
    struct {
      const uint8_t *data[2];
      int linesize[2];
    } cpu;
  } u;

  void *owner;
};

struct Video;

struct Video *video_open(const char *path,
    const struct GpuSelection *selection);
int video_next_frame(struct Video *video, struct VideoFrame *frame);
int video_rewind(struct Video *video);
void video_frame_release(struct VideoFrame *frame);
void video_close(struct Video *video);
double video_aspect(const struct Video *video);

#endif
```

- [ ] **Step 2: Replace `src/video.c` with the backend implementation**

```c
#include "video.h"

#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libswscale/swscale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct VideoFrameOwner {
  AVFrame *hw;
  AVFrame *frame;
};

struct Video {
  AVFormatContext *fmt;
  AVCodecContext *codec;
  AVBufferRef *hw_device_ctx;
  AVPacket *pkt;
  enum DecodeBackend backend;
  int cpu_transfer;
  struct SwsContext *sws;

  int stream_index;
  double time_base;
  int64_t start_ts;
  double start_time;
  double aspect;
  double default_duration;

  double last_pts;
  int have_last_pts;

  int pkt_pending;
  int demux_eof;
  int drain_sent;
};

static void log_av(const char *operation, int error)
{
  char buf[AV_ERROR_MAX_STRING_SIZE];

  av_strerror(error, buf, sizeof(buf));
  fprintf(stderr, "video: %s failed: %s\n", operation, buf);
}

static enum AVPixelFormat select_hw_format(AVCodecContext *ctx,
    const enum AVPixelFormat *formats)
{
  struct Video *video = ctx->opaque;
  enum AVPixelFormat wanted = video->backend == DECODE_VAAPI
      ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_CUDA;
  const enum AVPixelFormat *p;

  for (p = formats; *p != AV_PIX_FMT_NONE; p++) {
    if (*p == wanted)
      return *p;
  }

  fprintf(stderr, "video: decoder does not offer %s pixel format\n",
      av_get_pix_fmt_name(wanted));
  return formats[0];
}

static enum VideoColorSpace frame_colorspace(const AVFrame *frame, int height)
{
  switch (frame->colorspace) {
    case AVCOL_SPC_BT709:
      return VIDEO_COLOR_SPACE_BT709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      return VIDEO_COLOR_SPACE_BT601;
    default:
      return height >= 720 ? VIDEO_COLOR_SPACE_BT709
                           : VIDEO_COLOR_SPACE_BT601;
  }
}

static enum VideoColorRange frame_color_range(const AVFrame *frame)
{
  return frame->color_range == AVCOL_RANGE_JPEG
      ? VIDEO_COLOR_RANGE_FULL : VIDEO_COLOR_RANGE_LIMITED;
}

struct Video *video_open(const char *path,
    const struct GpuSelection *selection)
{
  struct Video *video;
  const AVCodec *decoder = NULL;
  AVStream *stream;
  int ret;

  if (!path || !selection) {
    fprintf(stderr, "video: invalid arguments\n");
    return NULL;
  }

  video = calloc(1, sizeof(*video));
  if (!video) {
    fprintf(stderr, "video: out of memory\n");
    return NULL;
  }
  video->backend = selection->backend;
  video->cpu_transfer = selection->cpu_transfer;

  ret = avformat_open_input(&video->fmt, path, NULL, NULL);
  if (ret < 0) {
    log_av("avformat_open_input", ret);
    goto fail;
  }

  ret = avformat_find_stream_info(video->fmt, NULL);
  if (ret < 0) {
    log_av("avformat_find_stream_info", ret);
    goto fail;
  }

  video->stream_index = av_find_best_stream(video->fmt, AVMEDIA_TYPE_VIDEO,
      -1, -1, &decoder, 0);
  if (video->stream_index < 0) {
    log_av("av_find_best_stream", video->stream_index);
    goto fail;
  }
  if (!decoder) {
    fprintf(stderr, "video: no decoder found for video stream\n");
    goto fail;
  }

  stream = video->fmt->streams[video->stream_index];
  video->time_base = av_q2d(stream->time_base);
  video->start_ts = stream->start_time != AV_NOPTS_VALUE
      ? stream->start_time : 0;
  video->start_time = video->start_ts * video->time_base;

  if (video->backend == DECODE_VAAPI) {
    const char *device = selection->device[0] ? selection->device : NULL;

    ret = av_hwdevice_ctx_create(&video->hw_device_ctx,
        AV_HWDEVICE_TYPE_VAAPI, device, NULL, 0);
    if (ret < 0) {
      log_av("av_hwdevice_ctx_create(VAAPI)", ret);
      goto fail;
    }
  } else if (video->backend == DECODE_CUDA) {
    const char *device = selection->device[0] ? selection->device : NULL;

    ret = av_hwdevice_ctx_create(&video->hw_device_ctx,
        AV_HWDEVICE_TYPE_CUDA, device, NULL, 0);
    if (ret < 0) {
      log_av("av_hwdevice_ctx_create(CUDA)", ret);
      goto fail;
    }
  }

  video->codec = avcodec_alloc_context3(decoder);
  if (!video->codec) {
    fprintf(stderr, "video: failed to allocate codec context\n");
    goto fail;
  }

  ret = avcodec_parameters_to_context(video->codec, stream->codecpar);
  if (ret < 0) {
    log_av("avcodec_parameters_to_context", ret);
    goto fail;
  }

  video->codec->opaque = video;
  if (video->hw_device_ctx) {
    video->codec->hw_device_ctx = av_buffer_ref(video->hw_device_ctx);
    if (!video->codec->hw_device_ctx) {
      fprintf(stderr, "video: failed to reference hw device context\n");
      goto fail;
    }
    video->codec->get_format = select_hw_format;
  }
  video->codec->pkt_timebase = stream->time_base;

  ret = avcodec_open2(video->codec, decoder, NULL);
  if (ret < 0) {
    log_av("avcodec_open2", ret);
    goto fail;
  }

  video->pkt = av_packet_alloc();
  if (!video->pkt) {
    fprintf(stderr, "video: failed to allocate packet\n");
    goto fail;
  }

  video->default_duration = 1.0 / 30.0;
  if (video->codec->framerate.num > 0 && video->codec->framerate.den > 0) {
    double fps = av_q2d(video->codec->framerate);

    if (fps > 0.0)
      video->default_duration = 1.0 / fps;
  }

  {
    int sar_num = video->codec->sample_aspect_ratio.num;
    int sar_den = video->codec->sample_aspect_ratio.den;
    double width = video->codec->width > 0 ? video->codec->width : 1.0;
    double height = video->codec->height > 0 ? video->codec->height : 1.0;

    if (sar_num <= 0 || sar_den <= 0) {
      sar_num = 1;
      sar_den = 1;
    }
    video->aspect = (width * sar_num) / (height * sar_den);
  }

  return video;

fail:
  video_close(video);
  return NULL;
}

static double compute_pts(struct Video *video, const AVFrame *frame)
{
  double pts;

  if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
    pts = frame->best_effort_timestamp * video->time_base - video->start_time;
  } else if (video->have_last_pts) {
    pts = video->last_pts + video->default_duration;
  } else {
    pts = 0.0;
  }

  if (pts < 0.0)
    pts = 0.0;

  video->last_pts = pts;
  video->have_last_pts = 1;
  return pts;
}

static int map_dmabuf_frame(struct Video *video, AVFrame *hw,
    struct VideoFrame *out)
{
  AVFrame *drm;
  AVDRMFrameDescriptor *desc;
  AVDRMLayerDescriptor *layer;
  struct VideoFrameOwner *owner;
  uint32_t format;
  int plane_count;
  int plane_index;
  int ret;
  int i;
  int j;

  drm = av_frame_alloc();
  if (!drm) {
    fprintf(stderr, "video: failed to allocate DRM frame\n");
    return -1;
  }

  drm->format = AV_PIX_FMT_DRM_PRIME;
  ret = av_hwframe_map(drm, hw, AV_HWFRAME_MAP_READ);
  if (ret < 0) {
    log_av("av_hwframe_map", ret);
    av_frame_free(&drm);
    return -1;
  }

  desc = (AVDRMFrameDescriptor *)drm->data[0];
  if (!desc || desc->nb_layers < 1 || desc->nb_objects < 1) {
    fprintf(stderr, "video: invalid DRM frame descriptor\n");
    av_frame_free(&drm);
    return -1;
  }

  plane_count = 0;
  for (i = 0; i < desc->nb_layers; i++) {
    layer = &desc->layers[i];
    if (layer->nb_planes < 1 ||
        plane_count + layer->nb_planes > VIDEO_MAX_PLANES) {
      fprintf(stderr, "video: invalid DRM plane count %d\n",
          layer->nb_planes);
      av_frame_free(&drm);
      return -1;
    }
    plane_count += layer->nb_planes;
  }

  format = desc->layers[0].format;
  if (desc->nb_layers == 2 &&
      desc->layers[0].format == DRM_FORMAT_R8 &&
      desc->layers[1].format == DRM_FORMAT_GR88)
    format = DRM_FORMAT_NV12;

  if (format != DRM_FORMAT_NV12 || plane_count != 2) {
    fprintf(stderr,
        "video: unsupported DRM format=0x%08x planes=%d (expected NV12)\n",
        format, plane_count);
    av_frame_free(&drm);
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    av_frame_free(&drm);
    return -1;
  }
  owner->hw = hw;
  owner->frame = drm;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_DMABUF;
  out->width = hw->width;
  out->height = hw->height;
  out->pts = compute_pts(video, hw);
  out->colorspace = frame_colorspace(hw, hw->height);
  out->color_range = frame_color_range(hw);
  out->u.dmabuf.format = format;
  out->u.dmabuf.nb_planes = plane_count;
  out->owner = owner;

  plane_index = 0;
  for (i = 0; i < desc->nb_layers; i++) {
    layer = &desc->layers[i];
    for (j = 0; j < layer->nb_planes; j++) {
      AVDRMPlaneDescriptor *plane = &layer->planes[j];
      AVDRMObjectDescriptor *object;

      if (plane->object_index < 0 ||
          plane->object_index >= desc->nb_objects) {
        fprintf(stderr, "video: invalid DRM object index %d\n",
            plane->object_index);
        free(owner);
        av_frame_free(&drm);
        memset(out, 0, sizeof(*out));
        return -1;
      }

      object = &desc->objects[plane->object_index];
      out->u.dmabuf.planes[plane_index].fd = object->fd;
      out->u.dmabuf.planes[plane_index].offset = (uint32_t)plane->offset;
      out->u.dmabuf.planes[plane_index].pitch = (uint32_t)plane->pitch;
      out->u.dmabuf.planes[plane_index].modifier = object->format_modifier;
      plane_index++;
    }
  }

  return 0;
}

static int map_cpu_frame(struct Video *video, AVFrame *decoded,
    struct VideoFrame *out)
{
  AVFrame *cpu = NULL;
  struct VideoFrameOwner *owner;
  int ret;

  if (video->backend == DECODE_VAAPI || video->backend == DECODE_CUDA) {
    if (decoded->format != (video->backend == DECODE_VAAPI
            ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_CUDA)) {
      fprintf(stderr, "video: unexpected decoded pixel format %s\n",
          av_get_pix_fmt_name(decoded->format));
      return -1;
    }

    cpu = av_frame_alloc();
    if (!cpu) {
      fprintf(stderr, "video: out of memory\n");
      return -1;
    }
    ret = av_hwframe_transfer_data(cpu, decoded, 0);
    if (ret < 0) {
      log_av("av_hwframe_transfer_data", ret);
      av_frame_free(&cpu);
      return -1;
    }
    av_frame_copy_props(cpu, decoded);
  } else if (decoded->format == AV_PIX_FMT_NV12) {
    cpu = decoded;
  } else {
    cpu = av_frame_alloc();
    if (!cpu) {
      fprintf(stderr, "video: out of memory\n");
      return -1;
    }
    cpu->format = AV_PIX_FMT_NV12;
    cpu->width = decoded->width;
    cpu->height = decoded->height;
    ret = av_frame_get_buffer(cpu, 32);
    if (ret < 0) {
      log_av("av_frame_get_buffer", ret);
      av_frame_free(&cpu);
      return -1;
    }
    video->sws = sws_getCachedContext(video->sws,
        decoded->width, decoded->height, decoded->format,
        decoded->width, decoded->height, AV_PIX_FMT_NV12,
        SWS_BILINEAR, NULL, NULL, NULL);
    if (!video->sws) {
      fprintf(stderr, "video: sws_getCachedContext failed\n");
      av_frame_free(&cpu);
      return -1;
    }
    sws_scale(video->sws, (const uint8_t * const *)decoded->data,
        decoded->linesize, 0, decoded->height, cpu->data, cpu->linesize);
    av_frame_copy_props(cpu, decoded);
  }

  if (cpu->format != AV_PIX_FMT_NV12 || !cpu->data[0] || !cpu->data[1]) {
    fprintf(stderr, "video: CPU transfer did not produce NV12 (got %s)\n",
        av_get_pix_fmt_name(cpu->format));
    if (cpu != decoded)
      av_frame_free(&cpu);
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    if (cpu != decoded)
      av_frame_free(&cpu);
    return -1;
  }
  owner->hw = (video->backend == DECODE_VAAPI || video->backend == DECODE_CUDA)
      ? decoded : NULL;
  owner->frame = cpu;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_CPU_NV12;
  out->width = decoded->width;
  out->height = decoded->height;
  out->pts = compute_pts(video, decoded);
  out->colorspace = frame_colorspace(decoded, decoded->height);
  out->color_range = frame_color_range(decoded);
  out->u.cpu.data[0] = cpu->data[0];
  out->u.cpu.data[1] = cpu->data[1];
  out->u.cpu.linesize[0] = cpu->linesize[0];
  out->u.cpu.linesize[1] = cpu->linesize[1];
  out->owner = owner;
  return 0;
}

int video_next_frame(struct Video *video, struct VideoFrame *frame)
{
  AVFrame *decoded;
  int ret;

  if (!video || !frame) {
    fprintf(stderr, "video: invalid argument\n");
    return -1;
  }

  decoded = av_frame_alloc();
  if (!decoded) {
    fprintf(stderr, "video: out of memory\n");
    return -1;
  }

  for (;;) {
    ret = avcodec_receive_frame(video->codec, decoded);
    if (ret == 0) {
      int map_ret;

      if (video->backend == DECODE_VAAPI && !video->cpu_transfer)
        map_ret = map_dmabuf_frame(video, decoded, frame);
      else
        map_ret = map_cpu_frame(video, decoded, frame);

      if (map_ret != 0) {
        av_frame_free(&decoded);
        return -1;
      }
      return 0;
    }

    if (ret == AVERROR_EOF) {
      av_frame_free(&decoded);
      return 1;
    }

    if (ret != AVERROR(EAGAIN)) {
      log_av("avcodec_receive_frame", ret);
      av_frame_free(&decoded);
      return -1;
    }

    if (video->pkt_pending) {
      ret = avcodec_send_packet(video->codec, video->pkt);
      if (ret == 0) {
        video->pkt_pending = 0;
        av_packet_unref(video->pkt);
        continue;
      }
      if (ret == AVERROR(EAGAIN)) {
        fprintf(stderr, "video: decoder stalled sending packet\n");
        av_frame_free(&decoded);
        return -1;
      }
      log_av("avcodec_send_packet", ret);
      av_frame_free(&decoded);
      return -1;
    }

    if (video->demux_eof) {
      if (video->drain_sent) {
        av_frame_free(&decoded);
        return 1;
      }

      ret = avcodec_send_packet(video->codec, NULL);
      if (ret == 0 || ret == AVERROR_EOF) {
        video->drain_sent = 1;
        continue;
      }
      if (ret == AVERROR(EAGAIN)) {
        fprintf(stderr, "video: decoder stalled during flush\n");
        av_frame_free(&decoded);
        return -1;
      }
      log_av("avcodec_send_packet(NULL)", ret);
      av_frame_free(&decoded);
      return -1;
    }

    for (;;) {
      av_packet_unref(video->pkt);
      ret = av_read_frame(video->fmt, video->pkt);
      if (ret == AVERROR_EOF) {
        video->demux_eof = 1;
        break;
      }
      if (ret < 0) {
        log_av("av_read_frame", ret);
        av_frame_free(&decoded);
        return -1;
      }
      if (video->pkt->stream_index == video->stream_index) {
        video->pkt_pending = 1;
        break;
      }
      av_packet_unref(video->pkt);
    }
  }
}

int video_rewind(struct Video *video)
{
  int ret;

  if (!video) {
    fprintf(stderr, "video: invalid argument\n");
    return -1;
  }

  ret = av_seek_frame(video->fmt, video->stream_index, video->start_ts,
      AVSEEK_FLAG_BACKWARD);
  if (ret < 0) {
    log_av("av_seek_frame", ret);
    return -1;
  }

  avcodec_flush_buffers(video->codec);
  av_packet_unref(video->pkt);

  video->pkt_pending = 0;
  video->demux_eof = 0;
  video->drain_sent = 0;
  video->last_pts = 0.0;
  video->have_last_pts = 0;

  return 0;
}

void video_frame_release(struct VideoFrame *frame)
{
  struct VideoFrameOwner *owner;

  if (!frame)
    return;

  owner = frame->owner;
  if (owner) {
    av_frame_free(&owner->frame);
    av_frame_free(&owner->hw);
    free(owner);
  }
  memset(frame, 0, sizeof(*frame));
}

void video_close(struct Video *video)
{
  if (!video)
    return;

  if (video->sws)
    sws_freeContext(video->sws);
  av_packet_free(&video->pkt);
  avcodec_free_context(&video->codec);
  av_buffer_unref(&video->hw_device_ctx);
  avformat_close_input(&video->fmt);
  free(video);
}

double video_aspect(const struct Video *video)
{
  if (!video || video->aspect <= 0.0)
    return 1.0;
  return video->aspect;
}
```

- [ ] **Step 3: Add `libswscale` dependency in `meson.build`**

Add near the other FFmpeg dependencies:

```meson
dep_swscale = dependency('libswscale')
```

Add `dep_swscale` to the executable dependency list.

- [ ] **Step 4: Build after renderer/wallpaper are updated in Task 4**

Do not run the full build yet; `renderer.c` and `wallpaper.c` still use the old `VideoFrame` fields and `video_open` signature.

- [ ] **Step 5: Defer commit until Task 4 builds successfully**

Do not commit yet; the build is intentionally incomplete until the renderer,
wallpaper, and CLI are updated in Task 4. Task 4's final commit includes these
files.

---

### Task 4: Renderer CPU path, GPU detection, startup and CLI

**Files:**
- Modify: `include/renderer.h`
- Modify: `src/renderer.c`
- Modify: `include/wallpaper.h`
- Modify: `src/wallpaper.c`
- Modify: `src/main.c`
- Modify: `meson.build`

- [ ] **Step 1: Update `include/renderer.h`**

```c
#ifndef _RENDERER_H
#define _RENDERER_H

#include "gpu.h"
#include "video.h"
#include <stddef.h>
#include <wayland-client.h>

struct Renderer;

struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect);
int renderer_set_aspect(struct Renderer *renderer, double video_aspect);
int renderer_gpu_info(struct Renderer *renderer, enum GpuKind *kind,
    char *render_node, size_t render_node_size);
int renderer_resize(struct Renderer *renderer, int width, int height);
int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame);
int renderer_present(struct Renderer *renderer);
void renderer_destroy(struct Renderer *renderer);

#endif
```

- [ ] **Step 2: Update `src/renderer.c` in focused changes**

Add includes:

```c
#include "gpu.h"
#include "yuv.h"
#include <stdint.h>
```

Add fallback EGL extension constants after the includes:

```c
#ifndef EGL_DEVICE_EXT
#define EGL_DEVICE_EXT 0x322C
#endif
#ifndef EGL_NO_DEVICE_EXT
#define EGL_NO_DEVICE_EXT ((EGLDeviceEXT)0)
#endif
#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif
#ifndef GL_UNPACK_ROW_LENGTH_EXT
#define GL_UNPACK_ROW_LENGTH_EXT 0x0CF2
#endif
```

Add typedefs for EGL device query:

```c
typedef EGLBoolean (*QueryDisplayAttribEXTProc)(EGLDisplay display,
    EGLint attribute, EGLAttrib *value);
typedef const char *(*QueryDeviceStringEXTProc)(EGLDeviceEXT device,
    EGLint name);
```

Extend `struct Renderer` with:

```c
  GLuint cpu_program;
  GLint cpu_u_y_tex;
  GLint cpu_u_uv_tex;
  GLint cpu_u_uv_scale;
  GLint cpu_u_uv_offset;
  GLint cpu_u_yuv_matrix;
  GLint cpu_u_yuv_offset;

  int has_dma_import;
  int has_gl_external;
  int has_unpack_subimage;
  int has_import_modifiers;

  GLuint y_texture;
  GLuint uv_texture;
  int cpu_width;
  int cpu_height;
  unsigned char *staging;
  size_t staging_size;

  enum GpuKind gpu_kind;
  char render_node[64];
```

Remove the old `int has_import_modifiers;` duplicate if present; keep one.

Add CPU shader sources in `renderer_create`:

```c
  static const char *cpu_fragment_shader =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform sampler2D u_y_tex;\n"
      "uniform sampler2D u_uv_tex;\n"
      "uniform mat3 u_yuv_matrix;\n"
      "uniform vec3 u_yuv_offset;\n"
      "void main() {\n"
      "  float y = texture2D(u_y_tex, v_uv).r;\n"
      "  vec2 uv = texture2D(u_uv_tex, v_uv).ra;\n"
      "  vec3 rgb = u_yuv_matrix * vec3(y, uv.x, uv.y) + u_yuv_offset;\n"
      "  gl_FragColor = vec4(rgb, 1.0);\n"
      "}\n";
```

In `renderer_create` after `egl_extensions` and `gl_extensions` are queried, replace the hard failure on DMA-BUF import with capability flags:

```c
  renderer->has_dma_import = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import");
  renderer->has_import_modifiers = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import_modifiers");
  renderer->has_gl_external = has_extension(gl_extensions,
      "GL_OES_EGL_image") &&
      has_extension(gl_extensions, "GL_OES_EGL_image_external");
  renderer->has_unpack_subimage = has_extension(gl_extensions,
      "GL_EXT_unpack_subimage");
```

Resolve DMA functions without failing:

```c
  renderer->create_image = (CreateImageKHRProc)
      eglGetProcAddress("eglCreateImageKHR");
  renderer->destroy_image = (DestroyImageKHRProc)
      eglGetProcAddress("eglDestroyImageKHR");
  renderer->image_target = (ImageTargetTextureProc)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");
```

Remove the old requirement checks for `EGL_EXT_image_dma_buf_import` and `GL_OES_EGL_image*`. Keep `eglBindAPI`, config, window surface, context, and `eglMakeCurrent` as before.

Compile the DMA program only when external texture support exists:

```c
  if (renderer->has_gl_external) {
    renderer->program = create_program(vertex_shader, fragment_shader);
    if (!renderer->program)
      goto fail;
    renderer->u_tex = glGetUniformLocation(renderer->program, "u_tex");
    renderer->u_uv_scale = glGetUniformLocation(renderer->program,
        "u_uv_scale");
    renderer->u_uv_offset = glGetUniformLocation(renderer->program,
        "u_uv_offset");
    if (renderer->u_tex < 0 || renderer->u_uv_scale < 0 ||
        renderer->u_uv_offset < 0) {
      fprintf(stderr, "renderer: failed to find DMA shader uniforms\n");
      goto fail;
    }
  }
```

Compile the CPU program unconditionally:

```c
  renderer->cpu_program = create_program(vertex_shader,
      cpu_fragment_shader);
  if (!renderer->cpu_program)
    goto fail;
  renderer->cpu_u_y_tex = glGetUniformLocation(renderer->cpu_program,
      "u_y_tex");
  renderer->cpu_u_uv_tex = glGetUniformLocation(renderer->cpu_program,
      "u_uv_tex");
  renderer->cpu_u_uv_scale = glGetUniformLocation(renderer->cpu_program,
      "u_uv_scale");
  renderer->cpu_u_uv_offset = glGetUniformLocation(renderer->cpu_program,
      "u_uv_offset");
  renderer->cpu_u_yuv_matrix = glGetUniformLocation(renderer->cpu_program,
      "u_yuv_matrix");
  renderer->cpu_u_yuv_offset = glGetUniformLocation(renderer->cpu_program,
      "u_yuv_offset");
  if (renderer->cpu_u_y_tex < 0 || renderer->cpu_u_uv_tex < 0 ||
      renderer->cpu_u_uv_scale < 0 || renderer->cpu_u_uv_offset < 0 ||
      renderer->cpu_u_yuv_matrix < 0 || renderer->cpu_u_yuv_offset < 0) {
    fprintf(stderr, "renderer: failed to find CPU shader uniforms\n");
    goto fail;
  }
```

Call GPU detection after `eglMakeCurrent` and before returning:

```c
  renderer_detect_gpu(renderer);
```

Add the detection helper before `renderer_create`:

```c
static void renderer_detect_gpu(struct Renderer *renderer)
{
  const char *egl_extensions = eglQueryString(renderer->display,
      EGL_EXTENSIONS);
  const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
  const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
  enum GpuKind kind = GPU_UNKNOWN;

  renderer->gpu_kind = GPU_UNKNOWN;
  renderer->render_node[0] = '\0';

  if (egl_extensions &&
      has_extension(egl_extensions, "EGL_EXT_device_query")) {
    QueryDisplayAttribEXTProc query_display =
        (QueryDisplayAttribEXTProc)eglGetProcAddress(
            "eglQueryDisplayAttribEXT");
    QueryDeviceStringEXTProc query_device =
        (QueryDeviceStringEXTProc)eglGetProcAddress(
            "eglQueryDeviceStringEXT");

    if (query_display && query_device) {
      EGLAttrib attrib = 0;
      EGLDeviceEXT device = EGL_NO_DEVICE_EXT;

      if (query_display(renderer->display, EGL_DEVICE_EXT, &attrib)) {
        device = (EGLDeviceEXT)(uintptr_t)attrib;
        if (egl_extensions &&
            has_extension(egl_extensions,
                "EGL_EXT_device_drm_render_node")) {
          const char *node = query_device(device,
              EGL_DRM_RENDER_NODE_FILE_EXT);
          if (node && node[0]) {
            snprintf(renderer->render_node, sizeof(renderer->render_node),
                "%s", node);
            kind = gpu_kind_from_device_path(renderer->render_node);
          }
        }
        if (kind == GPU_UNKNOWN) {
          const char *node = query_device(device, EGL_DRM_DEVICE_FILE_EXT);
          if (node && node[0])
            kind = gpu_kind_from_device_path(node);
        }
      }
    }
  }

  if (kind == GPU_UNKNOWN) {
    if ((gl_vendor && strstr(gl_vendor, "NVIDIA")) ||
        (gl_renderer && strstr(gl_renderer, "NVIDIA")))
      kind = GPU_NVIDIA;
    else if ((gl_vendor && strstr(gl_vendor, "Intel")) ||
        (gl_renderer && strstr(gl_renderer, "Intel")))
      kind = GPU_INTEL;
    else if ((gl_vendor && (strstr(gl_vendor, "AMD") ||
            strstr(gl_vendor, "ATI"))) ||
        (gl_renderer && (strstr(gl_renderer, "AMD") ||
            strstr(gl_renderer, "Radeon"))))
      kind = GPU_AMD;
  }

  renderer->gpu_kind = kind;
}
```

Add public functions after `renderer_resize`:

```c
int renderer_set_aspect(struct Renderer *renderer, double video_aspect)
{
  if (!renderer || video_aspect <= 0.0) {
    fprintf(stderr, "renderer: invalid aspect\n");
    return -1;
  }
  renderer->video_aspect = video_aspect;
  return 0;
}

int renderer_gpu_info(struct Renderer *renderer, enum GpuKind *kind,
    char *render_node, size_t render_node_size)
{
  if (!renderer || !kind) {
    fprintf(stderr, "renderer: invalid GPU info arguments\n");
    return -1;
  }
  *kind = renderer->gpu_kind;
  if (render_node && render_node_size > 0) {
    snprintf(render_node, render_node_size, "%s", renderer->render_node);
  }
  return 0;
}
```

Rename the existing `renderer_draw` body to `draw_dmabuf` and update field names:

```c
static int draw_dmabuf(struct Renderer *renderer, const struct VideoFrame *frame)
{
  EGLint attrs[64];
  int n = 0;
  int i;
  EGLImageKHR image;
  GLuint texture = 0;
  GLenum gl_error;
  struct CoverTransform transform;
  double surface_aspect;
  /* existing attr arrays unchanged */
```

Replace validation with:

```c
  if (!renderer || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }
  if (!renderer->has_dma_import || !renderer->has_gl_external ||
      !renderer->create_image || !renderer->destroy_image ||
      !renderer->image_target || !renderer->program) {
    fprintf(stderr,
        "renderer: DMA-BUF rendering is not supported by this EGL/GLES context\n");
    return -1;
  }
  if (frame->kind != VIDEO_FRAME_DMABUF ||
      frame->u.dmabuf.format != DRM_FORMAT_NV12 ||
      frame->u.dmabuf.nb_planes != 2 ||
      frame->width <= 0 || frame->height <= 0) {
    fprintf(stderr,
        "renderer: unsupported frame format=0x%08x planes=%d size=%dx%d "
        "(expected NV12 with 2 planes)\n",
        frame->u.dmabuf.format, frame->u.dmabuf.nb_planes,
        frame->width, frame->height);
    return -1;
  }
```

Use `frame->u.dmabuf.format`, `frame->u.dmabuf.planes[i]` in the rest of the
function. In the EGL error log use `frame->u.dmabuf.planes[0].modifier`.

Add CPU helpers before the new public `renderer_draw`:

```c
static int ensure_cpu_textures(struct Renderer *renderer, int width, int height)
{
  if (renderer->y_texture && renderer->uv_texture &&
      renderer->cpu_width == width && renderer->cpu_height == height)
    return 0;

  if (renderer->y_texture) {
    glDeleteTextures(1, &renderer->y_texture);
    renderer->y_texture = 0;
  }
  if (renderer->uv_texture) {
    glDeleteTextures(1, &renderer->uv_texture);
    renderer->uv_texture = 0;
  }

  glGenTextures(1, &renderer->y_texture);
  glGenTextures(1, &renderer->uv_texture);
  if (!renderer->y_texture || !renderer->uv_texture) {
    fprintf(stderr, "renderer: failed to create CPU textures\n");
    return -1;
  }

  glBindTexture(GL_TEXTURE_2D, renderer->y_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
      GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);

  glBindTexture(GL_TEXTURE_2D, renderer->uv_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, width / 2, height / 2,
      0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);

  glBindTexture(GL_TEXTURE_2D, 0);
  renderer->cpu_width = width;
  renderer->cpu_height = height;
  return 0;
}

static unsigned char *ensure_staging(struct Renderer *renderer, size_t size)
{
  if (renderer->staging_size >= size)
    return renderer->staging;
  free(renderer->staging);
  renderer->staging = malloc(size);
  renderer->staging_size = renderer->staging ? size : 0;
  return renderer->staging;
}

static void copy_rows(unsigned char *dst, size_t dst_pitch,
    const unsigned char *src, size_t src_pitch, size_t row_bytes, int rows)
{
  int y;

  for (y = 0; y < rows; y++)
    memcpy(dst + (size_t)y * dst_pitch, src + (size_t)y * src_pitch, row_bytes);
}

static int upload_cpu_plane(struct Renderer *renderer, GLuint texture,
    int width, int height, GLenum format, const uint8_t *data, int linesize,
    int row_bytes)
{
  glBindTexture(GL_TEXTURE_2D, texture);

  if (renderer->has_unpack_subimage) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, linesize / row_bytes);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
  } else if (linesize == width * row_bytes) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, data);
  } else {
    size_t packed_pitch = (size_t)width * row_bytes;
    unsigned char *staging = ensure_staging(renderer,
        packed_pitch * (size_t)height);
    if (!staging) {
      fprintf(stderr, "renderer: out of memory for staging buffer\n");
      return -1;
    }
    copy_rows(staging, packed_pitch, data, (size_t)linesize,
        packed_pitch, height);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, staging);
  }
  return 0;
}

static int draw_cpu(struct Renderer *renderer, const struct VideoFrame *frame)
{
  struct CoverTransform transform;
  float matrix[9];
  float offset[3];
  double surface_aspect;
  GLenum gl_error;

  if (!renderer || !frame || frame->kind != VIDEO_FRAME_CPU_NV12 ||
      frame->width <= 0 || frame->height <= 0 ||
      !frame->u.cpu.data[0] || !frame->u.cpu.data[1] ||
      frame->u.cpu.linesize[0] <= 0 || frame->u.cpu.linesize[1] <= 0) {
    fprintf(stderr, "renderer: invalid CPU NV12 frame\n");
    return -1;
  }

  if (ensure_cpu_textures(renderer, frame->width, frame->height) != 0)
    return -1;

  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  if (upload_cpu_plane(renderer, renderer->y_texture,
          frame->width, frame->height, GL_LUMINANCE,
          frame->u.cpu.data[0], frame->u.cpu.linesize[0], 1) != 0)
    return -1;
  if (upload_cpu_plane(renderer, renderer->uv_texture,
          frame->width / 2, frame->height / 2, GL_LUMINANCE_ALPHA,
          frame->u.cpu.data[1], frame->u.cpu.linesize[1], 2) != 0)
    return -1;

  surface_aspect = (double)renderer->width / (double)renderer->height;
  cover_compute(renderer->video_aspect, surface_aspect, &transform);
  yuv_compute_matrix(frame->colorspace, frame->color_range, matrix, offset);

  glViewport(0, 0, renderer->width, renderer->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(renderer->cpu_program);
  glUniform2f(renderer->cpu_u_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(renderer->cpu_u_uv_offset, transform.offset_x, transform.offset_y);
  glUniformMatrix3fv(renderer->cpu_u_yuv_matrix, 1, GL_TRUE, matrix);
  glUniform3fv(renderer->cpu_u_yuv_offset, 1, offset);
  glUniform1i(renderer->cpu_u_y_tex, 0);
  glUniform1i(renderer->cpu_u_uv_tex, 1);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, renderer->y_texture);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, renderer->uv_texture);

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
    fprintf(stderr, "renderer: CPU GL draw failed: 0x%x\n", gl_error);
    return -1;
  }
  return 0;
}

int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame)
{
  if (!renderer || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }
  if (frame->kind == VIDEO_FRAME_DMABUF)
    return draw_dmabuf(renderer, frame);
  if (frame->kind == VIDEO_FRAME_CPU_NV12)
    return draw_cpu(renderer, frame);
  fprintf(stderr, "renderer: unknown frame kind %d\n", frame->kind);
  return -1;
}
```

Update `renderer_destroy` to delete CPU resources:

```c
  if (renderer->y_texture)
    glDeleteTextures(1, &renderer->y_texture);
  if (renderer->uv_texture)
    glDeleteTextures(1, &renderer->uv_texture);
  free(renderer->staging);
  if (renderer->cpu_program)
    glDeleteProgram(renderer->cpu_program);
```

Keep existing `renderer->program` deletion.

- [ ] **Step 3: Update `include/wallpaper.h`**

```c
#ifndef _WALLPAPER_H
#define _WALLPAPER_H

#include "gpu.h"
#include "wayland.h"

int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path, enum GpuKind gpu_request);

#endif
```

- [ ] **Step 4: Update `src/wallpaper.c` startup**

Add includes:

```c
#include "gpu.h"
```

Change `wallpaper_run` signature and startup section:

```c
int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path, enum GpuKind gpu_request)
{
  struct Wallpaper wp;
  struct GpuInventory inventory;
  struct GpuSelection selection;
  enum GpuKind render_gpu = GPU_UNKNOWN;
  char render_node[64] = "";
  int rc = -1;
  int first_status;
```

Remove the old `double aspect;` and old early `video_open` block. After renderer creation:

```c
  wp.renderer = renderer_create(wl->display, wp.surface,
      wp.pixel_width, wp.pixel_height, 1.0);
  if (!wp.renderer) {
    fprintf(stderr, "wallpaper: failed to create EGL renderer\n");
    goto out;
  }

  if (renderer_gpu_info(wp.renderer, &render_gpu, render_node,
          sizeof(render_node)) != 0) {
    fprintf(stderr, "wallpaper: failed to query render GPU\n");
    goto out;
  }
  if (gpu_inventory_scan(&inventory) != 0) {
    fprintf(stderr, "wallpaper: failed to scan GPU devices\n");
    goto out;
  }
  if (gpu_select(gpu_request, render_gpu, render_node, &inventory,
          &selection) != 0) {
    fprintf(stderr, "wallpaper: requested GPU '%s' is unavailable\n",
        gpu_kind_name(gpu_request));
    gpu_inventory_print(&inventory);
    goto out;
  }
  fprintf(stderr,
      "wallpaper: gpu request=%s decode=%s backend=%s device=%s "
      "render=%s transfer=%s\n",
      gpu_kind_name(gpu_request), gpu_kind_name(selection.decode_gpu),
      decode_backend_name(selection.backend), selection.device,
      gpu_kind_name(render_gpu),
      selection.cpu_transfer ? "cpu" : "dmabuf");

  wp.video = video_open(video_path, &selection);
  if (!wp.video) {
    fprintf(stderr, "wallpaper: failed to open video '%s'\n", video_path);
    goto out;
  }
  if (renderer_set_aspect(wp.renderer, video_aspect(wp.video)) != 0) {
    fprintf(stderr, "wallpaper: failed to set video aspect\n");
    goto out;
  }
```

Remove the old `wp.video = video_open(video_path);` and `aspect = video_aspect(wp.video);` block before surface creation. Keep surface/layer setup, configure wait, and first-frame logic after this block.

- [ ] **Step 5: Update `src/main.c` CLI**

Replace `main.c` with:

```c
#include "gpu.h"
#include "wallpaper.h"
#include "wayland.h"
#include <stdio.h>
#include <string.h>

struct CliOptions {
  enum GpuKind gpu;
  const char *video;
  const char *output;
};

static void usage(const char *argv0)
{
  fprintf(stderr,
      "usage: %s [--gpu auto|intel|amd|nvidia|software] <video> [output-name]\n",
      argv0);
}

static int parse_args(int argc, char **argv, struct CliOptions *opts)
{
  int i = 1;
  int positional = 0;

  memset(opts, 0, sizeof(*opts));
  opts->gpu = GPU_AUTO;

  while (i < argc) {
    const char *value = NULL;

    if (strcmp(argv[i], "--") == 0) {
      i++;
      break;
    }
    if (strcmp(argv[i], "--gpu") == 0) {
      if (++i >= argc) {
        fprintf(stderr, "wallpaper: --gpu requires a value\n");
        return -1;
      }
      value = argv[i];
    } else if (strncmp(argv[i], "--gpu=", 6) == 0) {
      value = argv[i] + 6;
    } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
      fprintf(stderr, "wallpaper: unknown option '%s'\n", argv[i]);
      return -1;
    } else {
      break;
    }

    if (gpu_kind_parse(value, &opts->gpu) != 0) {
      fprintf(stderr, "wallpaper: invalid GPU '%s'\n", value);
      return -1;
    }
    i++;
  }

  while (i < argc) {
    if (positional == 0)
      opts->video = argv[i];
    else if (positional == 1)
      opts->output = argv[i];
    else {
      fprintf(stderr, "wallpaper: too many arguments\n");
      return -1;
    }
    positional++;
    i++;
  }

  if (positional < 1 || positional > 2) {
    fprintf(stderr, "wallpaper: video argument is required\n");
    return -1;
  }
  return 0;
}

static struct Output *find_output(struct Wayland *wl, const char *name)
{
  struct Output *out;

  wl_list_for_each(out, &wl->output_vertor.output_list, link) {
    if (out->name && strcmp(out->name, name) == 0)
      return out;
  }
  return NULL;
}

int main(int argc, char **argv)
{
  struct Wayland wl;
  struct Output *target = NULL;
  struct CliOptions opts;
  int rc;

  if (parse_args(argc, argv, &opts) != 0) {
    usage(argv[0]);
    return 1;
  }

  if (wayland_init(&wl) != 0) {
    fprintf(stderr, "wallpaper: failed to initialize Wayland\n");
    return 1;
  }

  if (opts.output) {
    target = find_output(&wl, opts.output);
    if (!target) {
      int named_outputs = 0;
      struct Output *out;

      fprintf(stderr, "wallpaper: output '%s' not found\n", opts.output);
      wl_list_for_each(out, &wl.output_vertor.output_list, link) {
        if (out->name) {
          named_outputs = 1;
          fprintf(stderr, "  available output: %s\n", out->name);
        }
      }
      if (!named_outputs)
        fprintf(stderr, "wallpaper: compositor did not provide output names\n");
      wayland_destroy(&wl);
      return 1;
    }
  } else {
    struct Output *first;

    if (wl_list_empty(&wl.output_vertor.output_list)) {
      fprintf(stderr, "wallpaper: no outputs found\n");
      wayland_destroy(&wl);
      return 1;
    }
    first = wl_container_of(wl.output_vertor.output_list.next, first, link);
    target = first;
  }

  rc = wallpaper_run(&wl, target, opts.video, opts.gpu);
  wayland_destroy(&wl);
  return rc == 0 ? 0 : 1;
}
```

- [ ] **Step 6: Update `meson.build` sources**

Add `src/gpu.c` and `src/yuv.c` to the executable sources, and add `dep_swscale` to its dependencies. Ensure `test_gpu` and `test_yuv` targets exist from Tasks 1 and 2.

- [ ] **Step 7: Build and run all tests**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: all tests (`cover`, `output`, `yuv`, `gpu`) pass, no compile errors.

- [ ] **Step 8: Commit**

```bash
git add include/renderer.h src/renderer.c include/wallpaper.h src/wallpaper.c src/main.c meson.build include/video.h src/video.c
git commit -m "feat: support multi-GPU video backends"
```

---

### Task 5: Verification and cleanup

**Files:**
- No new files required.

- [ ] **Step 1: Verify Nix build**

Run:

```bash
nix build --offline --no-link --print-out-paths "git+file://$PWD"
```

Expected: build succeeds and prints a store path.

- [ ] **Step 2: Verify CLI errors**

Run:

```bash
build/wallpaper --gpu bogus
build/wallpaper --gpu intel
build/wallpaper --gpu
```

Expected: usage/invalid GPU errors, non-zero exit.

- [ ] **Step 3: Runtime smoke test on Intel desktop**

Use a known video path (the previous test video path is on an external drive that may be unmounted; mount it first or use any local H.264 NV12 video):

```bash
WAYLAND_DISPLAY=wayland-1 build/wallpaper --gpu intel /path/to/video.mp4 eDP-1
```

Expected startup log includes `decode=intel backend=vaapi ... render=intel transfer=dmabuf`; video plays with correct colors and orientation, loops, and exits cleanly on Ctrl-C. Check CPU usage is similar to the previous VA-API implementation.

- [ ] **Step 4: Hybrid and software smoke tests**

Run:

```bash
build/wallpaper --gpu nvidia /path/to/video.mp4 eDP-1
build/wallpaper --gpu software /path/to/video.mp4 eDP-1
```

Expected: NVIDIA log shows `decode=nvidia backend=cuda ... render=intel transfer=cpu`; software shows `decode=software backend=software ... transfer=cpu`; both play correctly.

- [ ] **Step 5: Verify no `wl_shm`**

Run with `WAYLAND_DEBUG=1` briefly and confirm no `wl_shm` bind/pool requests.

- [ ] **Step 6: Commit any final fixes and report results**

Do not claim success unless the commands above actually pass. Report Intel zero-copy, NVIDIA hybrid CPU, software, and any untested paths (NVIDIA discrete desktop, AMD hardware).
