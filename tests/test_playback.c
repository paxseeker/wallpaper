#include "playback.h"

#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int release_count;
static int destroy_count;

static void test_release_frame(struct VideoFrame *frame)
{
  release_count++;
  memset(frame, 0, sizeof(*frame));
}

static void test_destroy_video(void *video)
{
  destroy_count++;
  free(video);
}

static void *make_video(void)
{
  void *video = malloc(1);
  assert(video != NULL);
  return video;
}

static struct PlaybackKey key_for(dev_t dev, ino_t ino, enum GpuKind gpu,
    enum DecodeBackend backend, const char *device, int cpu_transfer)
{
  struct PlaybackKey key = {0};

  key.video_dev = dev;
  key.video_ino = ino;
  key.decode_gpu = gpu;
  key.backend = backend;
  snprintf(key.device, sizeof(key.device), "%s", device);
  key.cpu_transfer = cpu_transfer;
  return key;
}

static void test_key_equality(void)
{
  struct PlaybackKey base = key_for(1, 2, GPU_INTEL, DECODE_VAAPI,
      "/dev/dri/renderD128", 0);
  struct PlaybackKey other;

  other = key_for(1, 2, GPU_INTEL, DECODE_VAAPI, "/dev/dri/renderD128", 0);
  assert(playback_key_equal(&base, &other) == 1);

  other.video_dev = 9;
  assert(playback_key_equal(&base, &other) == 0);

  other = base;
  other.video_ino = 9;
  assert(playback_key_equal(&base, &other) == 0);

  other = base;
  other.decode_gpu = GPU_AMD;
  assert(playback_key_equal(&base, &other) == 0);

  other = base;
  other.backend = DECODE_SOFTWARE;
  assert(playback_key_equal(&base, &other) == 0);

  other = base;
  snprintf(other.device, sizeof(other.device), "/dev/dri/renderD129");
  assert(playback_key_equal(&base, &other) == 0);

  other = base;
  other.cpu_transfer = 1;
  assert(playback_key_equal(&base, &other) == 0);
}

static void test_registry_and_attach(void)
{
  struct PlaybackRegistry reg;
  struct PlaybackOps ops = {
    .release_frame = test_release_frame,
    .destroy_video = test_destroy_video,
  };
  struct PlaybackKey key1 = key_for(1, 2, GPU_INTEL, DECODE_VAAPI,
      "/dev/dri/renderD128", 0);
  struct PlaybackKey key2 = key_for(3, 4, GPU_NVIDIA, DECODE_CUDA,
      "/dev/dri/renderD129", 0);
  struct Playback *pb1;
  struct Playback *pb2;
  struct PlaybackOutput *binding;
  uint32_t id1;
  uint32_t id2;

  release_count = 0;
  destroy_count = 0;
  playback_registry_init(&reg, &ops);
  assert(playback_registry_empty(&reg) == 1);

  pb1 = playback_create(&reg, &key1, "/tmp/a.mp4", make_video(), 16.0 / 9.0);
  assert(pb1 != NULL);
  id1 = pb1->id;
  assert(playback_find(&reg, &key1) == pb1);
  assert(playback_registry_empty(&reg) == 0);

  pb2 = playback_create(&reg, &key2, "/tmp/b.mp4", make_video(), 4.0 / 3.0);
  assert(pb2 != NULL);
  id2 = pb2->id;
  assert(id2 > id1);
  assert(playback_find(&reg, &key2) == pb2);
  assert(playback_output_count(pb1) == 0);

  assert(playback_attach_output(&reg, pb1, 100, (void *)1) == 0);
  binding = playback_output_find(&reg, 100);
  assert(binding != NULL);
  assert(binding->view == (void *)1);
  assert(binding->playback == pb1);
  assert(playback_output_count(pb1) == 1);

  assert(playback_attach_output(&reg, pb1, 100, (void *)9) == -1);
  assert(playback_attach_output(&reg, pb2, 100, (void *)9) == -1);
  assert(playback_attach_output(&reg, pb1, 101, (void *)2) == 0);
  assert(playback_output_count(pb1) == 2);
  assert(playback_output_find(&reg, 101)->view == (void *)2);

  assert(playback_detach_output(&reg, 100) == pb1);
  assert(playback_output_find(&reg, 100) == NULL);
  assert(playback_output_count(pb1) == 1);
  assert(playback_output_find(&reg, 101)->playback == pb1);

  assert(playback_attach_output(&reg, pb2, 100, (void *)3) == 0);
  binding = playback_output_find(&reg, 100);
  assert(binding->playback == pb2);
  assert(binding->view == (void *)3);
  assert(playback_output_count(pb2) == 1);
  assert(playback_output_count(pb1) == 1);

  assert(playback_detach_output(&reg, 100) == pb2);
  assert(playback_output_count(pb2) == 0);
  assert(playback_detach_output(&reg, 101) == pb1);
  assert(playback_output_count(pb1) == 0);
  assert(playback_detach_output(&reg, 101) == NULL);

  playback_destroy(&reg, pb1);
  playback_destroy(&reg, pb2);
  assert(destroy_count == 2);
  assert(playback_registry_empty(&reg) == 1);
  playback_registry_destroy(&reg);
}

static void test_clock(void)
{
  struct PlaybackRegistry reg;
  struct PlaybackOps ops = {
    .release_frame = test_release_frame,
    .destroy_video = test_destroy_video,
  };
  struct PlaybackKey key = key_for(1, 2, GPU_INTEL, DECODE_VAAPI,
      "/dev/dri/renderD128", 0);
  struct Playback *pb;
  struct VideoFrame f0 = {0};
  struct VideoFrame f1 = {0};
  struct VideoFrame f2 = {0};
  struct VideoFrame f3 = {0};

  release_count = 0;
  destroy_count = 0;
  playback_registry_init(&reg, &ops);
  pb = playback_create(&reg, &key, "/tmp/a.mp4", make_video(), 1.0);
  assert(pb != NULL);

  f0.kind = VIDEO_FRAME_CPU_NV12;
  f0.pts = 1.0;
  playback_set_initial_frame(pb, &f0, 10.0);
  assert(pb->has_current == 1);
  assert(pb->current.pts == 1.0);
  assert(fabs(pb->start_time - 9.0) < 1e-9);
  assert(pb->has_prev_pts == 1);
  assert(fabs(pb->prev_pts - 1.0) < 1e-9);
  assert(fabs(pb->frame_duration - 1.0 / 30.0) < 1e-9);
  assert(f0.pts == 0.0);
  assert(playback_frame_due(pb, 9.9) == 0);
  assert(playback_frame_due(pb, 10.0) == 1);
  assert(playback_frame_due(pb, 11.0) == 1);

  playback_current_presented(pb);
  assert(release_count == 1);
  assert(pb->has_current == 0);
  assert(pb->current.pts == 0.0);
  assert(pb->has_prev_pts == 1);
  assert(fabs(pb->prev_pts - 1.0) < 1e-9);

  f1.pts = 1.033;
  assert(playback_accept_next_frame(pb, &f1, 10.0) == 0);
  assert(pb->has_current == 1);
  assert(fabs(pb->current.pts - 1.033) < 1e-9);
  assert(fabs(pb->frame_duration - 0.033) < 1e-6);
  assert(f1.pts == 0.0);
  assert(release_count == 1);

  playback_current_presented(pb);
  assert(release_count == 2);
  assert(pb->has_current == 0);
  assert(fabs(pb->prev_pts - 1.033) < 1e-9);

  f2.pts = 1.066;
  assert(playback_accept_next_frame(pb, &f2, 20.0) == 1);
  assert(release_count == 3);
  assert(pb->has_current == 0);
  assert(pb->has_prev_pts == 1);
  assert(fabs(pb->prev_pts - 1.066) < 1e-9);
  assert(f2.pts == 0.0);

  f3.pts = 1.099;
  assert(playback_accept_next_frame(pb, &f3, 10.0) == 0);
  assert(pb->has_current == 1);
  assert(fabs(pb->current.pts - 1.099) < 1e-9);
  assert(fabs(pb->frame_duration - 0.033) < 1e-6);

  assert(playback_accept_next_frame(pb, NULL, 10.0) == -1);

  playback_rewind_clock(pb, 20.0);
  assert(pb->start_time == 20.0);
  assert(pb->has_prev_pts == 0);

  playback_destroy(&reg, pb);
  assert(release_count == 4);
  assert(destroy_count == 1);
  playback_registry_destroy(&reg);
}

static void test_file_identity(void)
{
  char dir[] = "/tmp/wallpaper-playback-XXXXXX";
  char file[512];
  char hard[512];
  char sym[512];
  char missing[512];
  int fd;
  struct GpuSelection selection = {
    .decode_gpu = GPU_INTEL,
    .backend = DECODE_VAAPI,
    .device = "/dev/dri/renderD128",
    .cpu_transfer = 0,
  };
  struct GpuSelection other = selection;
  struct PlaybackKey k1 = {0};
  struct PlaybackKey k2 = {0};
  struct PlaybackKey k3 = {0};
  struct PlaybackKey k4 = {0};

  assert(mkdtemp(dir) != NULL);
  snprintf(file, sizeof(file), "%s/video.mp4", dir);
  snprintf(hard, sizeof(hard), "%s/hard.mp4", dir);
  snprintf(sym, sizeof(sym), "%s/sym.mp4", dir);
  snprintf(missing, sizeof(missing), "%s/missing.mp4", dir);

  fd = open(file, O_CREAT | O_WRONLY, 0600);
  assert(fd >= 0);
  assert(write(fd, "x", 1) == 1);
  assert(close(fd) == 0);
  assert(link(file, hard) == 0);
  assert(symlink(file, sym) == 0);

  assert(playback_key_from_path(file, &selection, &k1) == 0);
  assert(playback_key_from_path(hard, &selection, &k2) == 0);
  assert(playback_key_from_path(sym, &selection, &k3) == 0);
  assert(playback_key_equal(&k1, &k2) == 1);
  assert(playback_key_equal(&k1, &k3) == 1);

  other.cpu_transfer = 1;
  assert(playback_key_from_path(sym, &other, &k4) == 0);
  assert(playback_key_equal(&k1, &k4) == 0);

  other = selection;
  other.decode_gpu = GPU_AMD;
  assert(playback_key_from_path(sym, &other, &k4) == 0);
  assert(playback_key_equal(&k1, &k4) == 0);

  assert(playback_key_from_path(missing, &selection, &k4) == -1);
  assert(playback_key_from_path(NULL, &selection, &k4) == -1);
  assert(playback_key_from_path(file, NULL, &k4) == -1);

  assert(unlink(sym) == 0);
  assert(unlink(hard) == 0);
  assert(unlink(file) == 0);
  assert(rmdir(dir) == 0);
}

static void test_registry_destroy(void)
{
  struct PlaybackRegistry reg;
  struct PlaybackOps ops = {
    .release_frame = test_release_frame,
    .destroy_video = test_destroy_video,
  };
  struct PlaybackKey key1 = key_for(1, 2, GPU_INTEL, DECODE_VAAPI, "d", 0);
  struct PlaybackKey key2 = key_for(1, 2, GPU_NVIDIA, DECODE_CUDA, "d", 0);
  struct Playback *pb1;
  struct Playback *pb2;
  struct VideoFrame frame = {0};

  release_count = 0;
  destroy_count = 0;
  playback_registry_init(&reg, &ops);
  pb1 = playback_create(&reg, &key1, "/tmp/a.mp4", make_video(), 1.0);
  pb2 = playback_create(&reg, &key2, "/tmp/b.mp4", make_video(), 1.0);
  assert(pb1 != NULL && pb2 != NULL);
  frame.kind = VIDEO_FRAME_DMABUF;
  frame.pts = 0.5;
  playback_set_initial_frame(pb1, &frame, 1.0);
  assert(playback_attach_output(&reg, pb1, 200, (void *)1) == 0);
  assert(playback_attach_output(&reg, pb2, 201, (void *)2) == 0);

  playback_registry_destroy(&reg);
  assert(release_count == 1);
  assert(destroy_count == 2);
  assert(playback_registry_empty(&reg) == 1);
  assert(playback_output_find(&reg, 200) == NULL);
  assert(playback_output_find(&reg, 201) == NULL);
}

int main(void)
{
  test_key_equality();
  test_registry_and_attach();
  test_clock();
  test_file_identity();
  test_registry_destroy();
  printf("playback tests passed\n");
  return 0;
}
