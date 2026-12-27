#include "gpu.h"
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

static void print_usage(const char *program)
{
  fprintf(stderr,
      "usage: %s [--gpu auto|intel|amd|nvidia|software] <video> "
      "[output-name]\n", program);
}

static int parse_args(int argc, char **argv, enum GpuKind *gpu,
    const char **video_path, const char **output_name)
{
  int i = 1;

  *gpu = GPU_AUTO;
  *video_path = NULL;
  *output_name = NULL;

  while (i < argc) {
    if (strcmp(argv[i], "--gpu") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "wallpaper: --gpu requires a value\n");
        print_usage(argv[0]);
        return -1;
      }
      if (gpu_kind_parse(argv[i + 1], gpu) != 0) {
        fprintf(stderr, "wallpaper: invalid GPU '%s'\n", argv[i + 1]);
        print_usage(argv[0]);
        return -1;
      }
      i += 2;
      continue;
    }
    if (strncmp(argv[i], "--gpu=", 6) == 0) {
      if (gpu_kind_parse(argv[i] + 6, gpu) != 0) {
        fprintf(stderr, "wallpaper: invalid GPU '%s'\n", argv[i] + 6);
        print_usage(argv[0]);
        return -1;
      }
      i++;
      continue;
    }
    if (strcmp(argv[i], "--") == 0) {
      i++;
      break;
    }
    if (argv[i][0] == '-' && argv[i][1] != '\0') {
      fprintf(stderr, "wallpaper: unknown option '%s'\n", argv[i]);
      print_usage(argv[0]);
      return -1;
    }
    break;
  }

  if (i >= argc) {
    print_usage(argv[0]);
    return -1;
  }
  *video_path = argv[i++];
  if (i < argc)
    *output_name = argv[i++];
  if (i < argc) {
    print_usage(argv[0]);
    return -1;
  }
  return 0;
}

int main(int argc, char **argv)
{
  struct Wayland wl;
  struct Output *target = NULL;
  enum GpuKind requested_gpu;
  const char *video_path;
  const char *output_name;
  int rc;

  if (parse_args(argc, argv, &requested_gpu, &video_path,
          &output_name) != 0)
    return 1;

  if (wayland_init(&wl) != 0) {
    fprintf(stderr, "wallpaper: failed to initialize Wayland\n");
    return 1;
  }

  if (output_name) {
    target = find_output(&wl, output_name);
    if (!target) {
      int named_outputs = 0;
      struct Output *out;

      fprintf(stderr, "wallpaper: output '%s' not found\n", output_name);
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

  rc = wallpaper_run(&wl, target, video_path, requested_gpu);
  wayland_destroy(&wl);
  return rc == 0 ? 0 : 1;
}
