#include "output.h"
#include "wayland.h"
#include <stdio.h>
#include <stdlib.h>
#include <wayland-util.h>

int output_vertor_init(struct OutputVertor *output_vertor) {
  if (output_vertor == NULL) {
    fprintf(stderr, "output_vertor is NULL\n");
    return -1;
  }

  wl_list_init(&output_vertor->output_list);
  output_vertor->count = 0;
  return 0;
}

int output_add(struct OutputVertor *output_vertor, struct wl_output *output) {
  if (output_vertor == NULL) {
    fprintf(stderr, "output_vertor is NULL\n");
    return -1;
  }

  if (output == NULL) {
    fprintf(stderr, "output is NULL\n");
    return -1;
  }

  struct Output* out = (struct Output*)malloc(sizeof(struct Output));
  
  if (out == NULL) {
    fprintf(stderr, "malloc failed, cannot create struct output\n");
    return -1;
  }

  out->output = output;
  out->name = NULL;
  out->width = 0;
  out->height = 0;
  
  wl_list_insert(&output_vertor->output_list, &out->link);

  return 0;
}
