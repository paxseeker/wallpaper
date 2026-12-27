#include "playback.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void playback_registry_init(struct PlaybackRegistry *reg,
    const struct PlaybackOps *ops)
{
  if (!reg)
    return;
  memset(reg, 0, sizeof(*reg));
  wl_list_init(&reg->playbacks);
  wl_list_init(&reg->outputs);
  reg->next_id = 1;
  if (ops)
    reg->ops = *ops;
}

static void release_playback_frame(struct PlaybackRegistry *reg,
    struct VideoFrame *frame)
{
  if (reg->ops.release_frame)
    reg->ops.release_frame(frame);
  memset(frame, 0, sizeof(*frame));
}

static void destroy_playback_video(struct PlaybackRegistry *reg, void *video)
{
  if (video && reg->ops.destroy_video)
    reg->ops.destroy_video(video);
}

void playback_destroy(struct PlaybackRegistry *reg,
    struct Playback *playback)
{
  struct PlaybackOutput *binding;
  struct PlaybackOutput *tmp_binding;

  if (!reg || !playback)
    return;

  wl_list_for_each_safe(binding, tmp_binding, &playback->outputs,
      playback_link) {
    wl_list_remove(&binding->playback_link);
    wl_list_remove(&binding->link);
    free(binding);
  }

  if (playback->has_current) {
    release_playback_frame(reg, &playback->current);
    playback->has_current = 0;
    playback->frame_prepared = 0;
  }

  destroy_playback_video(reg, playback->video);
  playback->video = NULL;
  free(playback->video_path);
  playback->video_path = NULL;
  wl_list_remove(&playback->link);
  free(playback);
}

void playback_registry_destroy(struct PlaybackRegistry *reg)
{
  struct Playback *playback;
  struct Playback *tmp_playback;
  struct PlaybackOutput *binding;
  struct PlaybackOutput *tmp_binding;

  if (!reg)
    return;

  wl_list_for_each_safe(playback, tmp_playback, &reg->playbacks, link)
    playback_destroy(reg, playback);

  wl_list_for_each_safe(binding, tmp_binding, &reg->outputs, link) {
    wl_list_remove(&binding->link);
    wl_list_remove(&binding->playback_link);
    free(binding);
  }
}

int playback_key_from_path(const char *path,
    const struct GpuSelection *selection, struct PlaybackKey *out)
{
  struct stat st;

  if (!path || !selection || !out)
    return -1;
  if (stat(path, &st) != 0)
    return -1;
  memset(out, 0, sizeof(*out));
  out->video_dev = st.st_dev;
  out->video_ino = st.st_ino;
  out->decode_gpu = selection->decode_gpu;
  out->backend = selection->backend;
  snprintf(out->device, sizeof(out->device), "%s", selection->device);
  out->cpu_transfer = selection->cpu_transfer ? 1 : 0;
  return 0;
}

int playback_key_equal(const struct PlaybackKey *a,
    const struct PlaybackKey *b)
{
  if (!a || !b)
    return 0;
  return a->video_dev == b->video_dev &&
      a->video_ino == b->video_ino &&
      a->decode_gpu == b->decode_gpu &&
      a->backend == b->backend &&
      strcmp(a->device, b->device) == 0 &&
      (a->cpu_transfer != 0) == (b->cpu_transfer != 0);
}

struct Playback *playback_find(struct PlaybackRegistry *reg,
    const struct PlaybackKey *key)
{
  struct Playback *playback;

  if (!reg || !key)
    return NULL;
  wl_list_for_each(playback, &reg->playbacks, link) {
    if (playback_key_equal(&playback->key, key))
      return playback;
  }
  return NULL;
}

struct Playback *playback_create(struct PlaybackRegistry *reg,
    const struct PlaybackKey *key, const char *video_path, void *video,
    double aspect)
{
  struct Playback *playback;

  if (!reg || !key || !video_path)
    return NULL;
  playback = calloc(1, sizeof(*playback));
  if (!playback)
    return NULL;
  playback->video_path = strdup(video_path);
  if (!playback->video_path) {
    free(playback);
    return NULL;
  }
  playback->registry = reg;
  playback->key = *key;
  playback->video = video;
  playback->video_aspect = aspect;
  playback->frame_duration = 1.0 / 30.0;
  playback->id = reg->next_id++;
  if (reg->next_id == 0)
    reg->next_id = 1;
  wl_list_init(&playback->outputs);
  wl_list_insert(reg->playbacks.prev, &playback->link);
  return playback;
}

int playback_registry_empty(const struct PlaybackRegistry *reg)
{
  if (!reg)
    return 1;
  return wl_list_empty(&reg->playbacks) ? 1 : 0;
}

struct PlaybackOutput *playback_output_find(struct PlaybackRegistry *reg,
    uint32_t output_id)
{
  struct PlaybackOutput *binding;

  if (!reg)
    return NULL;
  wl_list_for_each(binding, &reg->outputs, link) {
    if (binding->output_id == output_id)
      return binding;
  }
  return NULL;
}

int playback_attach_output(struct PlaybackRegistry *reg,
    struct Playback *playback, uint32_t output_id, void *view)
{
  struct PlaybackOutput *binding;

  if (!reg || !playback)
    return -1;
  if (playback_output_find(reg, output_id))
    return -1;
  binding = calloc(1, sizeof(*binding));
  if (!binding)
    return -1;
  binding->playback = playback;
  binding->output_id = output_id;
  binding->view = view;
  wl_list_insert(reg->outputs.prev, &binding->link);
  wl_list_insert(playback->outputs.prev, &binding->playback_link);
  return 0;
}

struct Playback *playback_detach_output(struct PlaybackRegistry *reg,
    uint32_t output_id)
{
  struct PlaybackOutput *binding;
  struct Playback *playback;

  if (!reg)
    return NULL;
  binding = playback_output_find(reg, output_id);
  if (!binding)
    return NULL;
  playback = binding->playback;
  wl_list_remove(&binding->playback_link);
  wl_list_remove(&binding->link);
  free(binding);
  return playback;
}

int playback_output_count(const struct Playback *playback)
{
  struct PlaybackOutput *binding;
  int count = 0;

  if (!playback)
    return 0;
  wl_list_for_each(binding, &playback->outputs, playback_link)
    count++;
  return count;
}

void playback_set_initial_frame(struct Playback *playback,
    struct VideoFrame *frame, double now)
{
  if (!playback || !frame)
    return;
  playback->current = *frame;
  memset(frame, 0, sizeof(*frame));
  playback->has_current = 1;
  playback->frame_prepared = 0;
  playback->start_time = now - playback->current.pts;
  playback->prev_pts = playback->current.pts;
  playback->has_prev_pts = 1;
  playback->frame_duration = 1.0 / 30.0;
}

int playback_frame_due(const struct Playback *playback, double now)
{
  if (!playback || !playback->has_current)
    return 0;
  return now >= playback->start_time + playback->current.pts;
}

static void release_frame_for(struct Playback *playback,
    struct VideoFrame *frame)
{
  if (playback && playback->registry &&
      playback->registry->ops.release_frame)
    playback->registry->ops.release_frame(frame);
  memset(frame, 0, sizeof(*frame));
}

void playback_current_presented(struct Playback *playback)
{
  if (!playback)
    return;
  playback->prev_pts = playback->current.pts;
  playback->has_prev_pts = 1;
  if (playback->has_current)
    release_frame_for(playback, &playback->current);
  memset(&playback->current, 0, sizeof(playback->current));
  playback->has_current = 0;
  playback->frame_prepared = 0;
}

int playback_accept_next_frame(struct Playback *playback,
    struct VideoFrame *frame, double now)
{
  double pts;

  if (!playback || !frame)
    return -1;
  if (playback->has_current)
    return -1;
  pts = frame->pts;
  if (playback->has_prev_pts) {
    double delta = pts - playback->prev_pts;
    if (delta > 0.001 && delta < 1.0)
      playback->frame_duration = delta;
  }
  if (playback->start_time + pts + playback->frame_duration < now) {
    playback->prev_pts = pts;
    playback->has_prev_pts = 1;
    release_frame_for(playback, frame);
    return 1;
  }
  playback->current = *frame;
  memset(frame, 0, sizeof(*frame));
  playback->has_current = 1;
  playback->frame_prepared = 0;
  return 0;
}

void playback_rewind_clock(struct Playback *playback, double now)
{
  if (!playback)
    return;
  playback->start_time = now;
  playback->prev_pts = 0.0;
  playback->has_prev_pts = 0;
}
