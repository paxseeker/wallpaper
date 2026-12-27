#ifndef WALLPAPER_PLAYBACK_H
#define WALLPAPER_PLAYBACK_H

#include <stdint.h>
#include <sys/types.h>
#include <wayland-util.h>

#include "gpu.h"
#include "video.h"

struct PlaybackKey {
  dev_t video_dev;
  ino_t video_ino;
  enum GpuKind decode_gpu;
  enum DecodeBackend backend;
  char device[64];
  int cpu_transfer;
};

struct PlaybackOps {
  void (*release_frame)(struct VideoFrame *frame);
  void (*destroy_video)(void *video);
};

struct Playback {
  struct wl_list link;
  struct PlaybackRegistry *registry;
  uint32_t id;
  struct PlaybackKey key;
  char *video_path;
  void *video;
  double video_aspect;
  struct VideoFrame current;
  int has_current;
  int frame_prepared;
  double start_time;
  double prev_pts;
  int has_prev_pts;
  double frame_duration;
  struct wl_list outputs;
};

struct PlaybackOutput {
  struct wl_list link;
  struct wl_list playback_link;
  struct Playback *playback;
  uint32_t output_id;
  void *view;
};

struct PlaybackRegistry {
  struct wl_list playbacks;
  struct wl_list outputs;
  uint32_t next_id;
  struct PlaybackOps ops;
};

void playback_registry_init(struct PlaybackRegistry *reg,
    const struct PlaybackOps *ops);
void playback_registry_destroy(struct PlaybackRegistry *reg);

int playback_key_from_path(const char *path,
    const struct GpuSelection *selection, struct PlaybackKey *out);
int playback_key_equal(const struct PlaybackKey *a,
    const struct PlaybackKey *b);

struct Playback *playback_find(struct PlaybackRegistry *reg,
    const struct PlaybackKey *key);
struct Playback *playback_create(struct PlaybackRegistry *reg,
    const struct PlaybackKey *key, const char *video_path, void *video,
    double aspect);
void playback_destroy(struct PlaybackRegistry *reg,
    struct Playback *playback);
int playback_registry_empty(const struct PlaybackRegistry *reg);

struct PlaybackOutput *playback_output_find(struct PlaybackRegistry *reg,
    uint32_t output_id);
int playback_attach_output(struct PlaybackRegistry *reg,
    struct Playback *playback, uint32_t output_id, void *view);
struct Playback *playback_detach_output(struct PlaybackRegistry *reg,
    uint32_t output_id);
int playback_output_count(const struct Playback *playback);

void playback_set_initial_frame(struct Playback *playback,
    struct VideoFrame *frame, double now);
int playback_frame_due(const struct Playback *playback, double now);
void playback_current_presented(struct Playback *playback);
int playback_accept_next_frame(struct Playback *playback,
    struct VideoFrame *frame, double now);
void playback_rewind_clock(struct Playback *playback, double now);

#endif
