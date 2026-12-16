# VA-API + DMA-BUF + EGL Video Wallpaper Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Play a looping video on one Wayland output with VA-API hardware decode, NV12 DMA-BUF imported into EGL, and GPU rendering through an EGL Wayland layer-shell surface without `wl_shm`.

**Architecture:** Decode/demux is isolated in `video.c`, DMA-BUF import and GLES2 rendering in `renderer.c`, layer-shell/event-loop/pacing in `wallpaper.c`, and pure cover-fit math in `cover.c`. `main.c` parses `wallpaper <video> [output-name]` and wires the modules together.

**Tech Stack:** C, Meson/Ninja, Wayland client + wlr-layer-shell, FFmpeg (libavformat/libavcodec/libavutil + VA-API), EGL/GLES2, DMA-BUF, libdrm, Nix shell.

---

### Task 1: Test harness and cover-fit math

**Files:**
- Modify: `shell.nix`
- Create: `include/cover.h`
- Create: `src/cover.c`
- Create: `tests/test_cover.c`
- Modify: `meson.build`

- [ ] **Step 1: Update Nix shell dependencies**

Replace `shell.nix` with:

```nix
{ pkgs ? import <nixpkgs> {}}:

pkgs.mkShell{
  buildInputs = with pkgs; [
    gcc
    pkg-config
    meson
    ninja
    wayland
    wayland-scanner
    wayland-protocols
    ffmpeg
    libdrm
    libGL
  ];
}
```

- [ ] **Step 2: Create cover header, failing test, and identity stub**

Create `include/cover.h`:

```c
#ifndef _COVER_H
#define _COVER_H

struct CoverTransform {
  float scale_x;
  float scale_y;
  float offset_x;
  float offset_y;
};

void cover_compute(double video_aspect, double surface_aspect,
    struct CoverTransform *out);

#endif
```

Create `src/cover.c` (initial stub; crop cases must fail the test):

```c
#include "cover.h"

void cover_compute(double video_aspect, double surface_aspect,
    struct CoverTransform *out)
{
  (void)video_aspect;
  (void)surface_aspect;
  if (!out) return;
  out->scale_x = 1.0f;
  out->scale_y = 1.0f;
  out->offset_x = 0.0f;
  out->offset_y = 0.0f;
}
```

Create `tests/test_cover.c`:

```c
#include "cover.h"
#include <assert.h>
#include <stdio.h>

static int near_value(float a, float b)
{
  float d = a - b;
  if (d < 0.0f) d = -d;
  return d < 0.0001f;
}

int main(void)
{
  struct CoverTransform t;

  cover_compute(16.0 / 9.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.0f));

  cover_compute(16.0 / 9.0, 4.0 / 3.0, &t);
  assert(near_value(t.scale_x, 0.75f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.125f));
  assert(near_value(t.offset_y, 0.0f));

  cover_compute(4.0 / 3.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 0.75f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.125f));

  cover_compute(0.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.0f));

  printf("cover tests passed\n");
  return 0;
}
```

- [ ] **Step 3: Add the test to Meson**

Append to `meson.build`:

```meson
cover_test = executable(
  'test_cover',
  ['tests/test_cover.c', 'src/cover.c'],
  include_directories: include_directories('./include'),
)
test('cover', cover_test)
```

- [ ] **Step 4: Run test and verify failure**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: `test_cover` fails on the `16:9 on 4:3` assertion because the stub returns identity.

- [ ] **Step 5: Implement cover transform**

Replace `src/cover.c` with:

```c
#include "cover.h"

void cover_compute(double video_aspect, double surface_aspect,
    struct CoverTransform *out)
{
  if (!out) return;

  out->scale_x = 1.0f;
  out->scale_y = 1.0f;
  out->offset_x = 0.0f;
  out->offset_y = 0.0f;

  if (video_aspect <= 0.0 || surface_aspect <= 0.0)
    return;

  if (video_aspect > surface_aspect) {
    float sx = (float)(surface_aspect / video_aspect);
    out->scale_x = sx;
    out->offset_x = (1.0f - sx) * 0.5f;
  } else if (video_aspect < surface_aspect) {
    float sy = (float)(video_aspect / surface_aspect);
    out->scale_y = sy;
    out->offset_y = (1.0f - sy) * 0.5f;
  }
}
```

- [ ] **Step 6: Run tests and verify pass**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: `cover` test passes, `cover tests passed`.

- [ ] **Step 7: Commit**

```bash
git add shell.nix include/cover.h src/cover.c tests/test_cover.c meson.build
git commit -m "feat: add cover-fit UV transform with tests"
```

---

### Task 2: Output scale tracking and regression test

**Files:**
- Create: `tests/test_output.c`
- Modify: `meson.build`
- Modify: `include/output.h`
- Modify: `src/output.c`
- Modify: `src/wayland.c`

- [ ] **Step 1: Write output test**

Create `tests/test_output.c`:

```c
#include "output.h"
#include <assert.h>
#include <stdint.h>

int main(void)
{
  struct OutputVertor v;
  assert(output_vertor_init(&v) == 0);

  struct wl_output *fake = (struct wl_output *)(uintptr_t)1;
  assert(output_add(&v, fake) == 0);
  assert(v.count == 1);

  struct Output *out;
  out = wl_container_of(v.output_list.next, out, link);
  assert(out->output == fake);
  assert(out->name == NULL);
  assert(out->width == 0);
  assert(out->height == 0);
  assert(out->global_name == 0);
  assert(out->scale == 0);

  assert(output_remove(&v, fake) == 0);
  assert(v.count == 0);
  assert(output_remove(&v, fake) == -1);

  assert(output_add(&v, fake) == 0);
  output_vertor_destory(&v);
  assert(v.count == 0);

  return 0;
}
```

- [ ] **Step 2: Add output test to Meson and verify compile failure**

Append to `meson.build`:

```meson
output_test = executable(
  'test_output',
  ['tests/test_output.c', 'src/output.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('output', output_test)
```

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build'
```

Expected: compile fails with `struct Output has no member named scale`.

- [ ] **Step 3: Add scale field and initialize output fields**

In `include/output.h`, add `int scale;` to `struct Output`:

```c
struct Output {
  struct wl_list link;
  char *name;
  int width;
  int height;
  uint32_t global_name;
  struct wl_output *output;
  int scale;
};
```

In `src/output.c` `output_add`, set the fields after allocation:

```c
  out->output = output;
  out->name = NULL;
  out->width = 0;
  out->height = 0;
  out->global_name = 0;
  out->scale = 0;
```

- [ ] **Step 4: Store output scale in Wayland listener**

In `src/wayland.c`, replace `output_scale` with:

```c
static void output_scale(void *data, struct wl_output *wl_output, int32_t factor)
{
    struct Output *out = data;

    out->scale = factor;

    (void)wl_output;
}
```

- [ ] **Step 5: Run full test suite**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: `cover` and `output` tests pass.

- [ ] **Step 6: Commit**

```bash
git add tests/test_output.c meson.build include/output.h src/output.c src/wayland.c
git commit -m "feat: track output scale and test output list"
```

---

### Task 3: FFmpeg VA-API video decode module

**Files:**
- Create: `include/video.h`
- Create: `src/video.c`
- Modify: `meson.build`

- [ ] **Step 1: Create video header**

Create `include/video.h`:

```c
#ifndef _VIDEO_H
#define _VIDEO_H

#include <stdint.h>

#define VIDEO_MAX_PLANES 4

struct VideoPlane {
  int fd;
  uint32_t offset;
  uint32_t pitch;
  uint64_t modifier;
};

struct VideoFrame {
  uint32_t format;
  int width;
  int height;
  int nb_planes;
  struct VideoPlane planes[VIDEO_MAX_PLANES];
  double pts;
  void *owner;
};

struct Video;

struct Video *video_open(const char *path);
int video_next_frame(struct Video *video, struct VideoFrame *frame);
int video_rewind(struct Video *video);
void video_frame_release(struct VideoFrame *frame);
void video_close(struct Video *video);
double video_aspect(const struct Video *video);

#endif
```

- [ ] **Step 2: Implement video module**

Create `src/video.c`:

```c
#include "video.h"

#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct VideoFrameOwner {
  AVFrame *hw;
  AVFrame *drm;
};

struct Video {
  AVFormatContext *fmt;
  AVCodecContext *codec;
  AVBufferRef *hw_device_ctx;
  AVPacket *pkt;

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

static enum AVPixelFormat select_vaapi_format(AVCodecContext *ctx,
    const enum AVPixelFormat *formats)
{
  const enum AVPixelFormat *p;

  for (p = formats; *p != AV_PIX_FMT_NONE; p++) {
    if (*p == AV_PIX_FMT_VAAPI)
      return *p;
  }

  fprintf(stderr, "video: decoder does not offer VAAPI pixel format\n");
  (void)ctx;
  return formats[0];
}

struct Video *video_open(const char *path)
{
  struct Video *video;
  const AVCodec *decoder = NULL;
  AVStream *stream;
  int ret;

  if (!path) {
    fprintf(stderr, "video: path is NULL\n");
    return NULL;
  }

  video = calloc(1, sizeof(*video));
  if (!video) {
    fprintf(stderr, "video: out of memory\n");
    return NULL;
  }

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

  ret = av_hwdevice_ctx_create(&video->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI,
      NULL, NULL, 0);
  if (ret < 0) {
    log_av("av_hwdevice_ctx_create", ret);
    goto fail;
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

  video->codec->hw_device_ctx = av_buffer_ref(video->hw_device_ctx);
  if (!video->codec->hw_device_ctx) {
    fprintf(stderr, "video: failed to reference hw device context\n");
    goto fail;
  }
  video->codec->get_format = select_vaapi_format;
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

static int map_frame(struct Video *video, AVFrame *hw, struct VideoFrame *out)
{
  AVFrame *drm;
  AVDRMFrameDescriptor *desc;
  AVDRMLayerDescriptor *layer;
  struct VideoFrameOwner *owner;
  int ret;
  int i;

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

  layer = &desc->layers[0];
  if (layer->nb_planes < 1 || layer->nb_planes > VIDEO_MAX_PLANES) {
    fprintf(stderr, "video: invalid DRM plane count %d\n", layer->nb_planes);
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
  owner->drm = drm;

  memset(out, 0, sizeof(*out));
  out->format = layer->format;
  out->width = hw->width;
  out->height = hw->height;
  out->nb_planes = layer->nb_planes;
  out->pts = compute_pts(video, hw);
  out->owner = owner;

  for (i = 0; i < layer->nb_planes; i++) {
    AVDRMPlaneDescriptor *plane = &layer->planes[i];
    AVDRMObjectDescriptor *object;

    if (plane->object_index < 0 || plane->object_index >= desc->nb_objects) {
      fprintf(stderr, "video: invalid DRM object index %d\n",
          plane->object_index);
      free(owner);
      av_frame_free(&drm);
      memset(out, 0, sizeof(*out));
      return -1;
    }

    object = &desc->objects[plane->object_index];
    out->planes[i].fd = object->fd;
    out->planes[i].offset = (uint32_t)plane->offset;
    out->planes[i].pitch = (uint32_t)plane->pitch;
    out->planes[i].modifier = object->format_modifier;
  }

  return 0;
}

int video_next_frame(struct Video *video, struct VideoFrame *frame)
{
  AVFrame *hw;
  int ret;

  if (!video || !frame) {
    fprintf(stderr, "video: invalid argument\n");
    return -1;
  }

  hw = av_frame_alloc();
  if (!hw) {
    fprintf(stderr, "video: out of memory\n");
    return -1;
  }

  for (;;) {
    ret = avcodec_receive_frame(video->codec, hw);
    if (ret == 0) {
      int map_ret = map_frame(video, hw, frame);
      if (map_ret != 0) {
        av_frame_free(&hw);
        return -1;
      }
      return 0;
    }

    if (ret == AVERROR_EOF) {
      av_frame_free(&hw);
      return 1;
    }

    if (ret != AVERROR(EAGAIN)) {
      log_av("avcodec_receive_frame", ret);
      av_frame_free(&hw);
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
        av_frame_free(&hw);
        return -1;
      }
      log_av("avcodec_send_packet", ret);
      av_frame_free(&hw);
      return -1;
    }

    if (video->demux_eof) {
      if (video->drain_sent) {
        av_frame_free(&hw);
        return 1;
      }

      ret = avcodec_send_packet(video->codec, NULL);
      if (ret == 0 || ret == AVERROR_EOF) {
        video->drain_sent = 1;
        continue;
      }
      if (ret == AVERROR(EAGAIN)) {
        fprintf(stderr, "video: decoder stalled during flush\n");
        av_frame_free(&hw);
        return -1;
      }
      log_av("avcodec_send_packet(NULL)", ret);
      av_frame_free(&hw);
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
        av_frame_free(&hw);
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
    av_frame_free(&owner->drm);
    av_frame_free(&owner->hw);
    free(owner);
  }
  memset(frame, 0, sizeof(*frame));
}

void video_close(struct Video *video)
{
  if (!video)
    return;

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

- [ ] **Step 3: Add FFmpeg/EGL/DRM dependencies and video source to Meson**

In `meson.build`, after `dep_wayland = dependency('wayland-client')`, add:

```meson
dep_avformat = dependency('libavformat')
dep_avcodec = dependency('libavcodec')
dep_avutil = dependency('libavutil')
dep_egl = dependency('egl')
dep_glesv2 = dependency('glesv2')
dep_wayland_egl = dependency('wayland-egl')
dep_libdrm = dependency('libdrm')
```

Change the `sources` list to include `src/video.c`:

```meson
sources = files('src/main.c',
  'src/wayland.c',
  'src/output.c',
  'src/video.c')
```

Change the executable dependencies line to:

```meson
  dependencies: [dep_wayland, dep_avformat, dep_avcodec, dep_avutil,
    dep_egl, dep_glesv2, dep_wayland_egl, dep_libdrm],
```

- [ ] **Step 4: Build and run tests**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: build succeeds and existing tests pass.

- [ ] **Step 5: Commit**

```bash
git add include/video.h src/video.c meson.build
git commit -m "feat: add VA-API video decode module"
```

---

### Task 4: EGL/GLES DMA-BUF renderer

**Files:**
- Create: `include/renderer.h`
- Create: `src/renderer.c`
- Modify: `meson.build`

- [ ] **Step 1: Create renderer header**

Create `include/renderer.h`:

```c
#ifndef _RENDERER_H
#define _RENDERER_H

#include "video.h"
#include <wayland-client.h>

struct Renderer;

struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect);
int renderer_resize(struct Renderer *renderer, int width, int height);
int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame);
int renderer_present(struct Renderer *renderer);
void renderer_destroy(struct Renderer *renderer);

#endif
```

- [ ] **Step 2: Implement renderer**

Create `src/renderer.c`:

```c
#include "renderer.h"
#include "cover.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-egl.h>

typedef EGLImageKHR (*CreateImageKHRProc)(EGLDisplay display, EGLContext ctx,
    EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list);
typedef EGLboolean (*DestroyImageKHRProc)(EGLDisplay display, EGLImageKHR image);
typedef void (*ImageTargetTextureProc)(GLenum target, void *image);

struct Renderer {
  struct wl_display *wl_display;
  struct wl_egl_window *egl_window;
  EGLDisplay display;
  EGLContext context;
  EGLSurface window_surface;
  EGLConfig config;

  GLuint program;
  GLuint vbo;
  GLint u_tex;
  GLint u_uv_scale;
  GLint u_uv_offset;

  CreateImageKHRProc create_image;
  DestroyImageKHRProc destroy_image;
  ImageTargetTextureProc image_target;

  int has_import_modifiers;
  int width;
  int height;
  double video_aspect;

  GLuint current_texture;
  EGLImageKHR current_image;
};

static int has_extension(const char *extensions, const char *name)
{
  size_t len = strlen(name);
  const char *p = extensions;

  if (!extensions || !name || len == 0)
    return 0;

  while ((p = strstr(p, name)) != NULL) {
    if ((p == extensions || p[-1] == ' ') &&
        (p[len] == ' ' || p[len] == '\0'))
      return 1;
    p += len;
  }
  return 0;
}

static GLuint compile_shader(GLenum type, const char *source)
{
  GLuint shader;
  GLint compiled = 0;

  shader = glCreateShader(type);
  if (!shader) {
    fprintf(stderr, "renderer: glCreateShader failed\n");
    return 0;
  }

  glShaderSource(shader, 1, &source, NULL);
  glCompileShader(shader);
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (!compiled) {
    char log[1024];
    GLsizei length = 0;
    glGetShaderInfoLog(shader, sizeof(log), &length, log);
    log[length < (GLsizei)sizeof(log) ? length : (GLsizei)sizeof(log) - 1] = '\0';
    fprintf(stderr, "renderer: shader compile failed: %s\n", log);
    glDeleteShader(shader);
    return 0;
  }

  return shader;
}

static GLuint create_program(const char *vertex_source,
    const char *fragment_source)
{
  GLuint vs;
  GLuint fs;
  GLuint program;
  GLint linked = 0;

  vs = compile_shader(GL_VERTEX_SHADER, vertex_source);
  if (!vs)
    return 0;

  fs = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
  if (!fs) {
    glDeleteShader(vs);
    return 0;
  }

  program = glCreateProgram();
  if (!program) {
    glDeleteShader(vs);
    glDeleteShader(fs);
    fprintf(stderr, "renderer: glCreateProgram failed\n");
    return 0;
  }

  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glBindAttribLocation(program, 0, "a_pos");
  glLinkProgram(program);
  glDeleteShader(vs);
  glDeleteShader(fs);

  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    char log[1024];
    GLsizei length = 0;
    glGetProgramInfoLog(program, sizeof(log), &length, log);
    log[length < (GLsizei)sizeof(log) ? length : (GLsizei)sizeof(log) - 1] = '\0';
    fprintf(stderr, "renderer: program link failed: %s\n", log);
    glDeleteProgram(program);
    return 0;
  }

  return program;
}

static void renderer_clear_current(struct Renderer *renderer)
{
  if (renderer->current_texture) {
    glDeleteTextures(1, &renderer->current_texture);
    renderer->current_texture = 0;
  }
  if (renderer->current_image != EGL_NO_IMAGE_KHR &&
      renderer->destroy_image && renderer->display != EGL_NO_DISPLAY) {
    renderer->destroy_image(renderer->display, renderer->current_image);
  }
  renderer->current_image = EGL_NO_IMAGE_KHR;
}

struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect)
{
  static const char *vertex_shader =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "uniform vec2 u_uv_scale;\n"
      "uniform vec2 u_uv_offset;\n"
      "void main() {\n"
      "  vec2 uv = a_pos * 0.5 + 0.5;\n"
      "  v_uv = uv * u_uv_scale + u_uv_offset;\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
  static const char *fragment_shader =
      "#extension GL_OES_EGL_image_external : require\n"
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform samplerExternalOES u_tex;\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(u_tex, v_uv);\n"
      "}\n";
  static const GLfloat vertices[] = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
  };

  struct Renderer *renderer;
  EGLint major = 0;
  EGLint minor = 0;
  EGLint config_count = 0;
  EGLConfig config = NULL;
  const char *egl_extensions;
  const char *gl_extensions;

  if (!display || !surface || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid arguments\n");
    return NULL;
  }

  renderer = calloc(1, sizeof(*renderer));
  if (!renderer) {
    fprintf(stderr, "renderer: out of memory\n");
    return NULL;
  }

  renderer->wl_display = display;
  renderer->display = EGL_NO_DISPLAY;
  renderer->context = EGL_NO_CONTEXT;
  renderer->window_surface = EGL_NO_SURFACE;
  renderer->current_image = EGL_NO_IMAGE_KHR;
  renderer->width = width;
  renderer->height = height;
  renderer->video_aspect = video_aspect > 0.0 ? video_aspect : 1.0;

  renderer->egl_window = wl_egl_window_create(surface, width, height);
  if (!renderer->egl_window) {
    fprintf(stderr, "renderer: wl_egl_window_create failed\n");
    goto fail;
  }

  renderer->display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR,
      display, NULL);
  if (renderer->display == EGL_NO_DISPLAY) {
    fprintf(stderr, "renderer: eglGetPlatformDisplay failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  if (!eglInitialize(renderer->display, &major, &minor)) {
    fprintf(stderr, "renderer: eglInitialize failed: 0x%x\n", eglGetError());
    goto fail;
  }

  egl_extensions = eglQueryString(renderer->display, EGL_EXTENSIONS);
  if (!egl_extensions)
    egl_extensions = "";

  if (!has_extension(egl_extensions, "EGL_EXT_image_dma_buf_import")) {
    fprintf(stderr,
        "renderer: EGL_EXT_image_dma_buf_import is required\n");
    goto fail;
  }
  renderer->has_import_modifiers = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import_modifiers");

  renderer->create_image = (CreateImageKHRProc)
      eglGetProcAddress("eglCreateImageKHR");
  renderer->destroy_image = (DestroyImageKHRProc)
      eglGetProcAddress("eglDestroyImageKHR");
  renderer->image_target = (ImageTargetTextureProc)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");

  if (!renderer->create_image || !renderer->destroy_image ||
      !renderer->image_target) {
    fprintf(stderr,
        "renderer: failed to resolve EGL/GLES DMA-BUF import functions\n");
    goto fail;
  }

  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    fprintf(stderr, "renderer: eglBindAPI failed: 0x%x\n", eglGetError());
    goto fail;
  }

  {
    EGLint config_attribs[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_NONE
    };

    if (!eglChooseConfig(renderer->display, config_attribs, &config, 1,
            &config_count) || config_count < 1) {
      fprintf(stderr, "renderer: eglChooseConfig failed: 0x%x\n",
          eglGetError());
      goto fail;
    }
  }
  renderer->config = config;

  renderer->window_surface = eglCreateWindowSurface(renderer->display,
      config, (EGLNativeWindowType)renderer->egl_window, NULL);
  if (renderer->window_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: eglCreateWindowSurface failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  {
    EGLint context_attribs[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
    };

    renderer->context = eglCreateContext(renderer->display, config,
        EGL_NO_CONTEXT, context_attribs);
  }
  if (renderer->context == EGL_NO_CONTEXT) {
    fprintf(stderr, "renderer: eglCreateContext failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  if (!eglMakeCurrent(renderer->display, renderer->window_surface,
          renderer->window_surface, renderer->context)) {
    fprintf(stderr, "renderer: eglMakeCurrent failed: 0x%x\n", eglGetError());
    goto fail;
  }

  eglSwapInterval(renderer->display, 1);

  gl_extensions = (const char *)glGetString(GL_EXTENSIONS);
  if (!gl_extensions)
    gl_extensions = "";

  if (!has_extension(gl_extensions, "GL_OES_EGL_image") ||
      !has_extension(gl_extensions, "GL_OES_EGL_image_external")) {
    fprintf(stderr,
        "renderer: GL_OES_EGL_image and GL_OES_EGL_image_external are required\n");
    goto fail;
  }

  renderer->program = create_program(vertex_shader, fragment_shader);
  if (!renderer->program)
    goto fail;

  renderer->u_tex = glGetUniformLocation(renderer->program, "u_tex");
  renderer->u_uv_scale = glGetUniformLocation(renderer->program, "u_uv_scale");
  renderer->u_uv_offset = glGetUniformLocation(renderer->program, "u_uv_offset");
  if (renderer->u_tex < 0 || renderer->u_uv_scale < 0 ||
      renderer->u_uv_offset < 0) {
    fprintf(stderr, "renderer: failed to find shader uniforms\n");
    goto fail;
  }

  glGenBuffers(1, &renderer->vbo);
  if (!renderer->vbo) {
    fprintf(stderr, "renderer: failed to create vertex buffer\n");
    goto fail;
  }
  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  return renderer;

fail:
  renderer_destroy(renderer);
  return NULL;
}

int renderer_resize(struct Renderer *renderer, int width, int height)
{
  if (!renderer || !renderer->egl_window || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid resize arguments\n");
    return -1;
  }

  if (width == renderer->width && height == renderer->height)
    return 0;

  wl_egl_window_resize(renderer->egl_window, width, height, 0, 0);
  renderer->width = width;
  renderer->height = height;
  return 0;
}

int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame)
{
  EGLint attrs[64];
  int n = 0;
  int i;
  EGLImageKHR image;
  GLuint texture = 0;
  GLenum gl_error;
  struct CoverTransform transform;
  double surface_aspect;

  static const EGLint fd_attr[2] = {
    EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT
  };
  static const EGLint offset_attr[2] = {
    EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT
  };
  static const EGLint pitch_attr[2] = {
    EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT
  };
  static const EGLint modifier_lo_attr[2] = {
    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT
  };
  static const EGLint modifier_hi_attr[2] = {
    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT
  };

  if (!renderer || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }

  if (frame->format != DRM_FORMAT_NV12 || frame->nb_planes != 2 ||
      frame->width <= 0 || frame->height <= 0) {
    fprintf(stderr,
        "renderer: unsupported frame format=0x%08x planes=%d size=%dx%d "
        "(expected NV12 with 2 planes)\n",
        frame->format, frame->nb_planes, frame->width, frame->height);
    return -1;
  }

  renderer_clear_current(renderer);

  attrs[n++] = EGL_WIDTH;
  attrs[n++] = frame->width;
  attrs[n++] = EGL_HEIGHT;
  attrs[n++] = frame->height;
  attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
  attrs[n++] = (EGLint)frame->format;

  for (i = 0; i < 2; i++) {
    const struct VideoPlane *plane = &frame->planes[i];

    if (plane->fd < 0) {
      fprintf(stderr, "renderer: invalid DMA-BUF fd for plane %d\n", i);
      return -1;
    }

    attrs[n++] = fd_attr[i];
    attrs[n++] = plane->fd;
    attrs[n++] = offset_attr[i];
    attrs[n++] = (EGLint)plane->offset;
    attrs[n++] = pitch_attr[i];
    attrs[n++] = (EGLint)plane->pitch;

    if (renderer->has_import_modifiers) {
      attrs[n++] = modifier_lo_attr[i];
      attrs[n++] = (EGLint)(uint32_t)(plane->modifier & 0xffffffffu);
      attrs[n++] = modifier_hi_attr[i];
      attrs[n++] = (EGLint)(uint32_t)(plane->modifier >> 32);
    } else if (plane->modifier != 0) {
      fprintf(stderr,
          "renderer: modifier 0x%llx requires "
          "EGL_EXT_image_dma_buf_import_modifiers\n",
          (unsigned long long)plane->modifier);
      return -1;
    }
  }
  attrs[n++] = EGL_NONE;

  image = renderer->create_image(renderer->display, EGL_NO_CONTEXT,
      EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
  if (image == EGL_NO_IMAGE_KHR) {
    fprintf(stderr,
        "renderer: eglCreateImageKHR failed: 0x%x format=0x%08x "
        "modifier=0x%llx\n",
        eglGetError(), frame->format,
        (unsigned long long)frame->planes[0].modifier);
    return -1;
  }

  glGenTextures(1, &texture);
  if (!texture) {
    fprintf(stderr, "renderer: glGenTextures failed\n");
    renderer->destroy_image(renderer->display, image);
    return -1;
  }

  glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  renderer->image_target(GL_TEXTURE_EXTERNAL_OES, image);
  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: glEGLImageTargetTexture2DOES failed: 0x%x\n",
        gl_error);
    glDeleteTextures(1, &texture);
    renderer->destroy_image(renderer->display, image);
    return -1;
  }

  renderer->current_texture = texture;
  renderer->current_image = image;

  surface_aspect = (double)renderer->width / (double)renderer->height;
  cover_compute(renderer->video_aspect, surface_aspect, &transform);

  glViewport(0, 0, renderer->width, renderer->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(renderer->program);
  glUniform2f(renderer->u_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(renderer->u_uv_offset, transform.offset_x, transform.offset_y);
  glUniform1i(renderer->u_tex, 0);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, renderer->current_texture);

  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  glUseProgram(0);

  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: GL draw failed: 0x%x\n", gl_error);
    renderer_clear_current(renderer);
    return -1;
  }

  return 0;
}

int renderer_present(struct Renderer *renderer)
{
  if (!renderer || renderer->window_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: invalid present state\n");
    return -1;
  }

  if (!eglSwapBuffers(renderer->display, renderer->window_surface)) {
    fprintf(stderr, "renderer: eglSwapBuffers failed: 0x%x\n", eglGetError());
    renderer_clear_current(renderer);
    return -1;
  }

  if (wl_display_flush(renderer->wl_display) < 0 && errno != EAGAIN) {
    fprintf(stderr, "renderer: wl_display_flush failed: %s\n",
        strerror(errno));
    renderer_clear_current(renderer);
    return -1;
  }

  renderer_clear_current(renderer);
  return 0;
}

void renderer_destroy(struct Renderer *renderer)
{
  if (!renderer)
    return;

  if (renderer->display != EGL_NO_DISPLAY && renderer->context != EGL_NO_CONTEXT
      && renderer->window_surface != EGL_NO_SURFACE) {
    renderer_clear_current(renderer);
  }

  if (renderer->vbo)
    glDeleteBuffers(1, &renderer->vbo);
  if (renderer->program)
    glDeleteProgram(renderer->program);

  if (renderer->display != EGL_NO_DISPLAY) {
    eglMakeCurrent(renderer->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
        EGL_NO_CONTEXT);
    if (renderer->window_surface != EGL_NO_SURFACE)
      eglDestroySurface(renderer->display, renderer->window_surface);
    if (renderer->context != EGL_NO_CONTEXT)
      eglDestroyContext(renderer->display, renderer->context);
  }

  if (renderer->egl_window)
    wl_egl_window_destroy(renderer->egl_window);

  if (renderer->display != EGL_NO_DISPLAY)
    eglTerminate(renderer->display);

  free(renderer);
}
```

- [ ] **Step 3: Add cover and renderer sources to Meson**

In `meson.build`, add `src/cover.c` and `src/renderer.c` to `sources`:

```meson
sources = files('src/main.c',
  'src/wayland.c',
  'src/output.c',
  'src/video.c',
  'src/renderer.c',
  'src/cover.c')
```

- [ ] **Step 4: Build and run tests**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: build succeeds, `cover` and `output` tests pass.

- [ ] **Step 5: Commit**

```bash
git add include/renderer.h src/renderer.c meson.build
git commit -m "feat: add EGL DMA-BUF renderer"
```

---

### Task 5: Layer-shell wallpaper surface and paced event loop

**Files:**
- Create: `include/wallpaper.h`
- Create: `src/wallpaper.c`
- Modify: `meson.build`

- [ ] **Step 1: Create wallpaper header**

Create `include/wallpaper.h`:

```c
#ifndef _WALLPAPER_H
#define _WALLPAPER_H

#include "wayland.h"

int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path);

#endif
```

- [ ] **Step 2: Implement wallpaper module**

Create `src/wallpaper.c`:

```c
#include "wallpaper.h"
#include "renderer.h"
#include "video.h"

#include "wlr-layer-shell-unstable-v1-client.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct Wallpaper {
  struct Wayland *wl;
  struct Video *video;
  struct Renderer *renderer;
  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;

  uint32_t target_global;
  int scale;
  int width;
  int height;
  int pixel_width;
  int pixel_height;
  int configured;
  int closed;

  double start_time;
  double prev_pts;
  int has_prev_pts;
  double frame_duration;

  struct VideoFrame current;
  int has_current;
};

static volatile sig_atomic_t stop_requested = 0;

static void handle_signal(int sig)
{
  (void)sig;
  stop_requested = 1;
}

static double now_seconds(void)
{
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0.0;
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static struct Output *find_output_by_global(struct Wayland *wl,
    uint32_t global_name)
{
  struct Output *out;

  wl_list_for_each(out, &wl->output_vertor.output_list, link) {
    if (out->global_name == global_name)
      return out;
  }
  return NULL;
}

static void layer_surface_configure(void *data,
    struct zwlr_layer_surface_v1 *layer_surface,
    uint32_t serial, uint32_t width, uint32_t height)
{
  struct Wallpaper *wp = data;
  struct Output *out;
  int scale;
  int logical_width;
  int logical_height;

  zwlr_layer_surface_v1_ack_configure(layer_surface, serial);

  out = find_output_by_global(wp->wl, wp->target_global);
  if (!out) {
    wp->closed = 1;
    return;
  }

  scale = out->scale > 0 ? out->scale : 1;
  logical_width = width > 0
      ? (int)width
      : (out->width > 0 ? out->width / scale : 1);
  logical_height = height > 0
      ? (int)height
      : (out->height > 0 ? out->height / scale : 1);

  if (logical_width < 1)
    logical_width = 1;
  if (logical_height < 1)
    logical_height = 1;

  wp->scale = scale;
  wp->width = logical_width;
  wp->height = logical_height;
  wp->pixel_width = logical_width * scale;
  wp->pixel_height = logical_height * scale;

  wl_surface_set_buffer_scale(wp->surface, scale);

  if (wp->renderer) {
    if (renderer_resize(wp->renderer, wp->pixel_width, wp->pixel_height) != 0) {
      fprintf(stderr, "wallpaper: failed to resize renderer\n");
      wp->closed = 1;
      return;
    }
  }

  wp->configured = 1;
}

static void layer_surface_closed(void *data,
    struct zwlr_layer_surface_v1 *layer_surface)
{
  struct Wallpaper *wp = data;

  wp->closed = 1;
  (void)layer_surface;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
  .configure = layer_surface_configure,
  .closed = layer_surface_closed,
};

static void wallpaper_teardown(struct Wallpaper *wp)
{
  if (wp->has_current) {
    video_frame_release(&wp->current);
    wp->has_current = 0;
  }
  if (wp->renderer) {
    renderer_destroy(wp->renderer);
    wp->renderer = NULL;
  }
  if (wp->layer_surface) {
    zwlr_layer_surface_v1_destroy(wp->layer_surface);
    wp->layer_surface = NULL;
  }
  if (wp->surface) {
    wl_surface_destroy(wp->surface);
    wp->surface = NULL;
  }
  if (wp->video) {
    video_close(wp->video);
    wp->video = NULL;
  }
}

static int wallpaper_advance(struct Wallpaper *wp)
{
  for (;;) {
    double now = now_seconds();
    int ret = video_next_frame(wp->video, &wp->current);

    if (ret == 1) {
      if (video_rewind(wp->video) != 0)
        return -1;
      wp->start_time = now;
      wp->has_prev_pts = 0;
      continue;
    }

    if (ret < 0) {
      fprintf(stderr, "wallpaper: failed to decode next video frame\n");
      return -1;
    }

    wp->has_current = 1;

    if (wp->has_prev_pts) {
      double delta = wp->current.pts - wp->prev_pts;
      if (delta > 0.001 && delta < 1.0)
        wp->frame_duration = delta;
    }

    if (wp->start_time + wp->current.pts + wp->frame_duration < now) {
      wp->prev_pts = wp->current.pts;
      wp->has_prev_pts = 1;
      video_frame_release(&wp->current);
      wp->has_current = 0;
      continue;
    }

    return 0;
  }
}

int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path)
{
  struct Wallpaper wp;
  double aspect;
  int rc = -1;
  int first_status;

  if (!wl || !output || !video_path) {
    fprintf(stderr, "wallpaper: invalid arguments\n");
    return -1;
  }

  memset(&wp, 0, sizeof(wp));
  wp.wl = wl;
  wp.target_global = output->global_name;
  wp.scale = output->scale > 0 ? output->scale : 1;
  wp.frame_duration = 1.0 / 30.0;

  stop_requested = 0;
  if (signal(SIGINT, handle_signal) == SIG_ERR ||
      signal(SIGTERM, handle_signal) == SIG_ERR) {
    fprintf(stderr, "wallpaper: failed to install signal handlers\n");
    return -1;
  }

  wp.video = video_open(video_path);
  if (!wp.video) {
    fprintf(stderr, "wallpaper: failed to open video '%s'\n", video_path);
    goto out;
  }
  aspect = video_aspect(wp.video);

  wp.surface = wl_compositor_create_surface(wl->compositor);
  if (!wp.surface) {
    fprintf(stderr, "wallpaper: failed to create wl_surface\n");
    goto out;
  }

  wp.layer_surface = zwlr_layer_shell_v1_get_layer_surface(wl->layer_shell,
      wp.surface, output->output, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
      "wallpaper");
  if (!wp.layer_surface) {
    fprintf(stderr, "wallpaper: failed to create layer surface\n");
    goto out;
  }

  zwlr_layer_surface_v1_add_listener(wp.layer_surface,
      &layer_surface_listener, &wp);
  zwlr_layer_surface_v1_set_size(wp.layer_surface, 0, 0);
  zwlr_layer_surface_v1_set_anchor(wp.layer_surface,
      ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(wp.layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(wp.layer_surface,
      ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  wl_surface_commit(wp.surface);

  while (!wp.configured && !wp.closed && !stop_requested) {
    if (wl_display_dispatch(wl->display) < 0) {
      fprintf(stderr, "wallpaper: failed waiting for configure: %s\n",
          strerror(errno));
      goto out;
    }
  }

  if (!wp.configured) {
    if (wp.closed || stop_requested) {
      rc = 0;
      goto out;
    }
    fprintf(stderr, "wallpaper: layer surface was not configured\n");
    goto out;
  }

  wp.renderer = renderer_create(wl->display, wp.surface,
      wp.pixel_width, wp.pixel_height, aspect);
  if (!wp.renderer) {
    fprintf(stderr, "wallpaper: failed to create EGL renderer\n");
    goto out;
  }

  first_status = video_next_frame(wp.video, &wp.current);
  if (first_status != 0) {
    if (first_status == 1)
      fprintf(stderr, "wallpaper: video has no decodable frames\n");
    else
      fprintf(stderr, "wallpaper: failed to decode first video frame\n");
    goto out;
  }
  wp.has_current = 1;
  wp.start_time = now_seconds() - wp.current.pts;
  wp.prev_pts = wp.current.pts;
  wp.has_prev_pts = 1;

  while (!wp.closed && !stop_requested) {
    double now;
    double deadline;
    int wait_ms;
    struct pollfd pfd;
    int poll_ret;

    if (!find_output_by_global(wl, wp.target_global)) {
      fprintf(stderr, "wallpaper: target output was removed\n");
      break;
    }

    now = now_seconds();
    deadline = wp.start_time + wp.current.pts;

    if (now >= deadline) {
      if (renderer_draw(wp.renderer, &wp.current) != 0 ||
          renderer_present(wp.renderer) != 0) {
        fprintf(stderr, "wallpaper: failed to render video frame\n");
        goto out;
      }

      {
        double presented_pts = wp.current.pts;
        video_frame_release(&wp.current);
        wp.has_current = 0;
        wp.prev_pts = presented_pts;
        wp.has_prev_pts = 1;
      }

      if (wallpaper_advance(&wp) != 0) {
        fprintf(stderr, "wallpaper: failed to advance video\n");
        goto out;
      }
      continue;
    }

    if (wl_display_dispatch_pending(wl->display) < 0) {
      fprintf(stderr, "wallpaper: wl_display_dispatch_pending failed\n");
      goto out;
    }
    if (wl_display_flush(wl->display) < 0 && errno != EAGAIN) {
      fprintf(stderr, "wallpaper: wl_display_flush failed: %s\n",
          strerror(errno));
      goto out;
    }

    wait_ms = (int)((deadline - now) * 1000.0) + 1;
    if (wait_ms < 0)
      wait_ms = 0;
    if (wait_ms > 1000)
      wait_ms = 1000;

    pfd.fd = wl_display_get_fd(wl->display);
    pfd.events = POLLIN;
    pfd.revents = 0;

    poll_ret = poll(&pfd, 1, wait_ms);
    if (poll_ret < 0) {
      if (errno == EINTR)
        continue;
      fprintf(stderr, "wallpaper: poll failed: %s\n", strerror(errno));
      goto out;
    }

    if (poll_ret > 0) {
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fprintf(stderr, "wallpaper: Wayland display connection error\n");
        goto out;
      }
      if (pfd.revents & POLLIN) {
        if (wl_display_dispatch(wl->display) < 0) {
          fprintf(stderr, "wallpaper: failed to dispatch Wayland events: %s\n",
              strerror(errno));
          goto out;
        }
      }
    }
  }

  rc = 0;

out:
  wallpaper_teardown(&wp);
  return rc;
}
```

- [ ] **Step 3: Add wallpaper source to Meson**

In `meson.build`, add `src/wallpaper.c` to `sources`:

```meson
sources = files('src/main.c',
  'src/wayland.c',
  'src/output.c',
  'src/video.c',
  'src/renderer.c',
  'src/cover.c',
  'src/wallpaper.c')
```

- [ ] **Step 4: Build and run tests**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: build succeeds, `cover` and `output` tests pass.

- [ ] **Step 5: Commit**

```bash
git add include/wallpaper.h src/wallpaper.c meson.build
git commit -m "feat: add layer-shell video wallpaper loop"
```

---

### Task 6: CLI wiring and final verification

**Files:**
- Modify: `src/main.c`

- [ ] **Step 1: Replace main with CLI and orchestration**

Replace `src/main.c` with:

```c
#include "wayland.h"
#include "wallpaper.h"
#include <stdio.h>
#include <string.h>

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
  int rc;

  if (argc < 2 || argc > 3) {
    fprintf(stderr, "usage: %s <video> [output-name]\n", argv[0]);
    return 1;
  }

  if (wayland_init(&wl) != 0) {
    fprintf(stderr, "wallpaper: failed to initialize Wayland\n");
    return 1;
  }

  if (argc == 3) {
    target = find_output(&wl, argv[2]);
    if (!target) {
      int named_outputs = 0;
      struct Output *out;

      fprintf(stderr, "wallpaper: output '%s' not found\n", argv[2]);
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

  rc = wallpaper_run(&wl, target, argv[1]);
  wayland_destroy(&wl);
  return rc == 0 ? 0 : 1;
}
```

- [ ] **Step 2: Build and run tests**

Run:

```bash
nix-shell --run 'meson setup --reconfigure build && meson compile -C build && meson test -C build --print-errorlogs'
```

Expected: build succeeds, `cover` and `output` tests pass.

- [ ] **Step 3: Runtime verification on Intel/AMD Wayland session**

Run:

```bash
WAYLAND_DEBUG=1 ./build/wallpaper /path/to/video.mp4
```

Expected:
- Fullscreen background layer plays the video in a loop.
- No `wl_shm` requests appear in Wayland debug output.
- `wallpaper /path/to/video.mp4 <output-name>` selects the named output.
- `Ctrl+C` exits cleanly with no crash.
- If video appears vertically flipped, change the vertex shader in `src/renderer.c` from `v_uv = uv * u_uv_scale + u_uv_offset;` to `v_uv = vec2(uv.x, 1.0 - uv.y) * u_uv_scale + u_uv_offset;` and re-run verification.

- [ ] **Step 4: Commit**

```bash
git add src/main.c
git commit -m "feat: wire video wallpaper CLI and event loop"
```

---

### Plan self-review notes

- Cover math, output test, video decode, EGL import, layer surface, pacing, CLI, and error logging each map to a task.
- APIs used across files match: `VideoFrame` fields, `renderer_create(..., video_aspect)`, `wallpaper_run(wl, output, path)`, and `cover_compute(video_aspect, surface_aspect, &transform)`.
- Runtime hardware playback is manual because this environment has no Wayland compositor/GPU session; automated checks cover pure math, output list, and full build.
