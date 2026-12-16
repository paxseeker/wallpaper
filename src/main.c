#include "wayland.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
  struct Wayland* wl = (struct Wayland*)malloc(sizeof(struct Wayland));

  if (wayland_init(wl) != 0) {
    fprintf(stderr, "wayland init error\n");
    return -1;
  }

  printf("output count: %d\n", wl->output_vertor.count);

  struct Output *out;
  wl_list_for_each(out, &wl->output_vertor.output_list, link) {
    printf("output: name=%s, width=%d, height=%d\n",
      out->name ? out->name : "(unnamed)", out->width, out->height);
  }

  while (wl_display_dispatch(wl->display) != -1) {
    printf("...\n");
  }

  return 0;
}
