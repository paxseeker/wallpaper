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
  out->global_name = 0;
  out->scale = 0;
  
  wl_list_insert(&output_vertor->output_list, &out->link);
  output_vertor->count++;

  return 0;
}

int output_remove(struct OutputVertor *output_vertor, struct wl_output *output) {
  if (output_vertor == NULL) {
    fprintf(stderr, "output_vertor is NULL\n");
    return -1;
  }

  if (output == NULL) {
    fprintf(stderr, "output is NULL\n");
    return -1;
  }

  struct Output *out, *tmp;
  wl_list_for_each_safe(out, tmp, &output_vertor->output_list, link) {
    if (out->output == output) {
      wl_list_remove(&out->link);
      free(out->name);
      free(out);
      output_vertor->count--;
      return 0;
    }
  }

  fprintf(stderr, "output not found\n");
  return -1;
}

void output_vertor_destory(struct OutputVertor *output_vertor) {
  if (output_vertor == NULL) {
    return;
  }

  struct Output *out, *tmp;
  wl_list_for_each_safe(out, tmp, &output_vertor->output_list, link) {
    wl_list_remove(&out->link);
    free(out->name);
    free(out);
  }

  output_vertor->count = 0;
}
