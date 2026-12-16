#ifndef _OUTPUT_H
#define _OUTPUT_H

#include "wayland.h"
#include <wayland-util.h>

struct Output {
  struct wl_list link;
  char *name;
  int width;
  int height;
  struct wl_output *output;
};

struct OutputVertor {
  struct wl_list output_list;
  int count;
};

int output_vertor_init(struct OutputVertor* output_vertor);
int output_add(struct OutputVertor* output_vertor, struct wl_output* output);
int output_remove(struct OutputVertor* output_vertor, struct wl_output* output);
void output_vertor_destory(struct OutputVertor* output_vertor);

#endif
