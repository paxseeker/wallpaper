#include "output_surface.h"
#include "output.h"
#include "wayland.h"

#include "wlr-layer-shell-unstable-v1-client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

struct OutputSurface {
  struct Wayland *wl;
  uint32_t target_global;
  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;
  int scale;
  int logical_width;
  int logical_height;
  int pixel_width;
  int pixel_height;
  int configured;
  int closed;
  double video_aspect;
};

static struct Output *find_output_by_global(struct Wayland *wl,
    uint32_t global_name)
{
  struct Output *out;

  wl_list_for_each(out, &wl->output_vertor.output_list, link) {
    if (out->global_name == global_name)
      return out;
  }
  return NULL;
}

static void layer_surface_configure(void *data,
    struct zwlr_layer_surface_v1 *layer_surface,
    uint32_t serial, uint32_t width, uint32_t height)
{
  struct OutputSurface *surface = data;
  struct Output *out;
  int scale;
  int logical_width;
  int logical_height;

  zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
  out = find_output_by_global(surface->wl, surface->target_global);
  if (!out) {
    surface->closed = 1;
    return;
  }

  scale = out->scale > 0 ? out->scale : 1;
  logical_width = width > 0
      ? (int)width
      : (out->width > 0 ? out->width / scale : 1);
  logical_height = height > 0
      ? (int)height
      : (out->height > 0 ? out->height / scale : 1);
  if (logical_width < 1)
    logical_width = 1;
  if (logical_height < 1)
    logical_height = 1;

  surface->scale = scale;
  surface->logical_width = logical_width;
  surface->logical_height = logical_height;
  surface->pixel_width = logical_width * scale;
  surface->pixel_height = logical_height * scale;
  wl_surface_set_buffer_scale(surface->surface, scale);
  surface->configured = 1;
}

static void layer_surface_closed(void *data,
    struct zwlr_layer_surface_v1 *layer_surface)
{
  struct OutputSurface *surface = data;

  surface->closed = 1;
  (void)layer_surface;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
  .configure = layer_surface_configure,
  .closed = layer_surface_closed,
};

struct OutputSurface *output_surface_create(struct Wayland *wl,
    struct Output *output)
{
  struct OutputSurface *surface;

  if (!wl || !wl->display || !wl->compositor || !wl->layer_shell ||
      !output || !output->output) {
    fprintf(stderr, "output_surface: invalid arguments\n");
    return NULL;
  }
  surface = calloc(1, sizeof(*surface));
  if (!surface) {
    fprintf(stderr, "output_surface: out of memory\n");
    return NULL;
  }
  surface->wl = wl;
  surface->target_global = output->global_name;
  surface->scale = output->scale > 0 ? output->scale : 1;
  surface->video_aspect = 1.0;

  surface->surface = wl_compositor_create_surface(wl->compositor);
  if (!surface->surface) {
    fprintf(stderr, "wallpaper: failed to create wl_surface\n");
    output_surface_destroy(surface);
    return NULL;
  }
  surface->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      wl->layer_shell, surface->surface, output->output,
      ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "wallpaper");
  if (!surface->layer_surface) {
    fprintf(stderr, "wallpaper: failed to create layer surface\n");
    output_surface_destroy(surface);
    return NULL;
  }
  zwlr_layer_surface_v1_add_listener(surface->layer_surface,
      &layer_surface_listener, surface);
  zwlr_layer_surface_v1_set_size(surface->layer_surface, 0, 0);
  zwlr_layer_surface_v1_set_anchor(surface->layer_surface,
      ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(surface->layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(surface->layer_surface,
      ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  wl_surface_commit(surface->surface);
  return surface;
}

void output_surface_destroy(struct OutputSurface *surface)
{
  if (!surface)
    return;
  if (surface->layer_surface) {
    zwlr_layer_surface_v1_destroy(surface->layer_surface);
    surface->layer_surface = NULL;
  }
  if (surface->surface) {
    wl_surface_destroy(surface->surface);
    surface->surface = NULL;
  }
  free(surface);
}

int output_surface_is_configured(const struct OutputSurface *surface)
{
  return surface && surface->configured;
}

int output_surface_is_closed(const struct OutputSurface *surface)
{
  return surface && surface->closed;
}

int output_surface_pixel_width(const struct OutputSurface *surface)
{
  return surface ? surface->pixel_width : 0;
}

int output_surface_pixel_height(const struct OutputSurface *surface)
{
  return surface ? surface->pixel_height : 0;
}

uint32_t output_surface_global_name(const struct OutputSurface *surface)
{
  return surface ? surface->target_global : 0;
}

void output_surface_set_aspect(struct OutputSurface *surface, double aspect)
{
  if (surface && aspect > 0.0)
    surface->video_aspect = aspect;
}

double output_surface_aspect(const struct OutputSurface *surface)
{
  if (!surface || surface->video_aspect <= 0.0)
    return 1.0;
  return surface->video_aspect;
}

struct wl_surface *output_surface_wl_surface(
    const struct OutputSurface *surface)
{
  return surface ? surface->surface : NULL;
}
