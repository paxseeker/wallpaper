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
