#ifndef WALLPAPER_OUTPUT_SURFACE_H
#define WALLPAPER_OUTPUT_SURFACE_H

#include <stdint.h>

struct Output;
struct Wayland;
struct wl_surface;
struct OutputSurface;

struct OutputSurface *output_surface_create(struct Wayland *wl,
    struct Output *output);
void output_surface_destroy(struct OutputSurface *surface);
int output_surface_is_configured(const struct OutputSurface *surface);
int output_surface_is_closed(const struct OutputSurface *surface);
int output_surface_pixel_width(const struct OutputSurface *surface);
int output_surface_pixel_height(const struct OutputSurface *surface);
uint32_t output_surface_global_name(const struct OutputSurface *surface);
void output_surface_set_aspect(struct OutputSurface *surface, double aspect);
double output_surface_aspect(const struct OutputSurface *surface);
struct wl_surface *output_surface_wl_surface(
    const struct OutputSurface *surface);

#endif
