#ifndef _VIDEO_H
#define _VIDEO_H

#include <stdint.h>

#define VIDEO_MAX_PLANES 4

enum VideoColorSpace {
  VIDEO_COLOR_SPACE_BT601,
  VIDEO_COLOR_SPACE_BT709
};

enum VideoColorRange {
  VIDEO_COLOR_RANGE_LIMITED,
  VIDEO_COLOR_RANGE_FULL
};

enum VideoBackend {
  VIDEO_BACKEND_VAAPI,
  VIDEO_BACKEND_CUDA,
  VIDEO_BACKEND_SOFTWARE
};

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
