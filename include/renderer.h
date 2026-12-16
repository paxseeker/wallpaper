#ifndef _RENDERER_H
#define _RENDERER_H

#include "video.h"
#include <wayland-client.h>

struct Renderer;

struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect);
int renderer_resize(struct Renderer *renderer, int width, int height);
int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame);
int renderer_present(struct Renderer *renderer);
void renderer_destroy(struct Renderer *renderer);

#endif
