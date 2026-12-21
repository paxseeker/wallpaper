#ifndef _VIDEO_H
#define _VIDEO_H

#include <stdint.h>

#define VIDEO_MAX_PLANES 4

enum VideoFrameKind {
  VIDEO_FRAME_DMABUF,
  VIDEO_FRAME_CPU_NV12,
  VIDEO_FRAME_CUDA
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
    struct {
      uintptr_t data[2];
      int linesize[2];
      void *cuda_context;
    } cuda;
  } u;

  void *owner;
};

struct Video;
struct GpuSelection;

struct Video *video_open(const char *path,
    const struct GpuSelection *selection);
int video_next_frame(struct Video *video, struct VideoFrame *frame);
int video_rewind(struct Video *video);
void video_frame_release(struct VideoFrame *frame);
void video_close(struct Video *video);
double video_aspect(const struct Video *video);

#endif
