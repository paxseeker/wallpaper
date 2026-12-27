#ifndef WALLPAPER_RENDER_CORE_H
#define WALLPAPER_RENDER_CORE_H

#include "gpu.h"
#include "video.h"

#include <stddef.h>
#include <wayland-client.h>

struct OutputSurface;
struct RenderCore;

struct RenderCore *render_core_create(struct wl_display *display,
    struct OutputSurface *first_surface);
void render_core_destroy(struct RenderCore *core);
int render_core_attach_output(struct RenderCore *core,
    struct OutputSurface *surface);
int render_core_is_last_output(struct RenderCore *core,
    struct OutputSurface *surface);
int render_core_resize_output(struct RenderCore *core,
    struct OutputSurface *surface, int width, int height);
void render_core_detach_output(struct RenderCore *core,
    struct OutputSurface *surface);
int render_core_gpu_info(struct RenderCore *core, enum GpuKind *kind,
    char *render_node, size_t render_node_size);
int render_core_cuda_interop_available(struct RenderCore *core);
int render_core_prepare_frame(struct RenderCore *core,
    const struct VideoFrame *frame);
void render_core_clear_frame(struct RenderCore *core);
int render_core_draw(struct RenderCore *core, struct OutputSurface *surface,
    const struct VideoFrame *frame);
int render_core_present(struct RenderCore *core,
    struct OutputSurface *surface);

#endif
