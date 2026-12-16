#include "wayland.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
  struct Wayland* wl = (struct Wayland*)malloc(sizeof(struct Wayland));

  if (wayland_init(wl) != 0) {
    fprintf(stderr, "wayland init error");
    return -1;
  }

  while (wl_display_dispatch(wl->display) != -1) {
    printf("...\n");
  }

  return 0;
}
