#ifndef _WALLPAPER_H
#define _WALLPAPER_H

#include "gpu.h"
#include "wayland.h"

int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path, enum GpuKind requested_gpu);

#endif
