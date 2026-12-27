#include "wallpaper.h"
#include "gpu.h"
#include "renderer.h"
#include "video.h"

#include "wlr-layer-shell-unstable-v1-client.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct Wallpaper {
  struct Wayland *wl;
  struct Video *video;
  struct Renderer *renderer;
  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;

  uint32_t target_global;
  int scale;
  int width;
  int height;
  int pixel_width;
  int pixel_height;
  int configured;
  int closed;

  double start_time;
  double prev_pts;
  int has_prev_pts;
  double frame_duration;

  struct VideoFrame current;
  int has_current;
};

static volatile sig_atomic_t stop_requested = 0;

static void handle_signal(int sig)
{
  (void)sig;
  stop_requested = 1;
}

static double now_seconds(void)
{
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0.0;
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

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
  struct Wallpaper *wp = data;
  struct Output *out;
  int scale;
  int logical_width;
  int logical_height;

  zwlr_layer_surface_v1_ack_configure(layer_surface, serial);

  out = find_output_by_global(wp->wl, wp->target_global);
  if (!out) {
    wp->closed = 1;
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

  wp->scale = scale;
  wp->width = logical_width;
  wp->height = logical_height;
  wp->pixel_width = logical_width * scale;
  wp->pixel_height = logical_height * scale;

  wl_surface_set_buffer_scale(wp->surface, scale);

  if (wp->renderer) {
    if (renderer_resize(wp->renderer, wp->pixel_width, wp->pixel_height) != 0) {
      fprintf(stderr, "wallpaper: failed to resize renderer\n");
      wp->closed = 1;
      return;
    }
  }

  wp->configured = 1;
}

static void layer_surface_closed(void *data,
    struct zwlr_layer_surface_v1 *layer_surface)
{
  struct Wallpaper *wp = data;

  wp->closed = 1;
  (void)layer_surface;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
  .configure = layer_surface_configure,
  .closed = layer_surface_closed,
};

static void wallpaper_teardown(struct Wallpaper *wp)
{
  if (wp->has_current) {
    video_frame_release(&wp->current);
    wp->has_current = 0;
  }
  if (wp->renderer) {
    renderer_destroy(wp->renderer);
    wp->renderer = NULL;
  }
  if (wp->layer_surface) {
    zwlr_layer_surface_v1_destroy(wp->layer_surface);
    wp->layer_surface = NULL;
  }
  if (wp->surface) {
    wl_surface_destroy(wp->surface);
    wp->surface = NULL;
  }
  if (wp->video) {
    video_close(wp->video);
    wp->video = NULL;
  }
}

static int wallpaper_advance(struct Wallpaper *wp)
{
  for (;;) {
    double now = now_seconds();
    int ret = video_next_frame(wp->video, &wp->current);

    if (ret == 1) {
      if (video_rewind(wp->video) != 0)
        return -1;
      wp->start_time = now;
      wp->has_prev_pts = 0;
      continue;
    }

    if (ret < 0) {
      fprintf(stderr, "wallpaper: failed to decode next video frame\n");
      return -1;
    }

    wp->has_current = 1;

    if (wp->has_prev_pts) {
      double delta = wp->current.pts - wp->prev_pts;
      if (delta > 0.001 && delta < 1.0)
        wp->frame_duration = delta;
    }

    if (wp->start_time + wp->current.pts + wp->frame_duration < now) {
      wp->prev_pts = wp->current.pts;
      wp->has_prev_pts = 1;
      video_frame_release(&wp->current);
      wp->has_current = 0;
      continue;
    }

    return 0;
  }
}

int wallpaper_run(struct Wayland *wl, struct Output *output,
    const char *video_path, enum GpuKind gpu_request)
{
  struct Wallpaper wp;
  struct GpuInventory inventory;
  struct GpuSelection selection;
  enum GpuKind render_gpu = GPU_UNKNOWN;
  char render_node[64] = "";
  const char *transfer;
  int cuda_interop;
  int rc = -1;
  int first_status;

  if (!wl || !output || !video_path) {
    fprintf(stderr, "wallpaper: invalid arguments\n");
    return -1;
  }

  memset(&wp, 0, sizeof(wp));
  wp.wl = wl;
  wp.target_global = output->global_name;
  wp.scale = output->scale > 0 ? output->scale : 1;
  wp.frame_duration = 1.0 / 30.0;

  stop_requested = 0;
  if (signal(SIGINT, handle_signal) == SIG_ERR ||
      signal(SIGTERM, handle_signal) == SIG_ERR) {
    fprintf(stderr, "wallpaper: failed to install signal handlers\n");
    return -1;
  }

  wp.surface = wl_compositor_create_surface(wl->compositor);
  if (!wp.surface) {
    fprintf(stderr, "wallpaper: failed to create wl_surface\n");
    goto out;
  }

  wp.layer_surface = zwlr_layer_shell_v1_get_layer_surface(wl->layer_shell,
      wp.surface, output->output, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
      "wallpaper");
  if (!wp.layer_surface) {
    fprintf(stderr, "wallpaper: failed to create layer surface\n");
    goto out;
  }

  zwlr_layer_surface_v1_add_listener(wp.layer_surface,
      &layer_surface_listener, &wp);
  zwlr_layer_surface_v1_set_size(wp.layer_surface, 0, 0);
  zwlr_layer_surface_v1_set_anchor(wp.layer_surface,
      ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
      ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(wp.layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(wp.layer_surface,
      ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  wl_surface_commit(wp.surface);

  while (!wp.configured && !wp.closed && !stop_requested) {
    if (wl_display_dispatch(wl->display) < 0) {
      fprintf(stderr, "wallpaper: failed waiting for configure: %s\n",
          strerror(errno));
      goto out;
    }
  }

  if (!wp.configured) {
    if (wp.closed || stop_requested) {
      rc = 0;
      goto out;
    }
    fprintf(stderr, "wallpaper: layer surface was not configured\n");
    goto out;
  }

  wp.renderer = renderer_create(wl->display, wp.surface,
      wp.pixel_width, wp.pixel_height, 1.0);
  if (!wp.renderer) {
    fprintf(stderr, "wallpaper: failed to create EGL renderer\n");
    goto out;
  }

  if (renderer_gpu_info(wp.renderer, &render_gpu, render_node,
          sizeof(render_node)) != 0) {
    fprintf(stderr, "wallpaper: failed to query render GPU\n");
    goto out;
  }
  cuda_interop = renderer_cuda_interop_available(wp.renderer);
  if (gpu_inventory_scan(&inventory) != 0) {
    fprintf(stderr, "wallpaper: failed to scan GPU devices\n");
    goto out;
  }
  if (gpu_select(gpu_request, render_gpu, render_node, &inventory,
          cuda_interop, &selection) != 0) {
    fprintf(stderr, "wallpaper: requested GPU '%s' is unavailable\n",
        gpu_kind_name(gpu_request));
    gpu_inventory_print(&inventory);
    goto out;
  }

  if (selection.cpu_transfer)
    transfer = "cpu";
  else if (selection.backend == DECODE_VAAPI)
    transfer = "dmabuf";
  else
    transfer = "cuda-gl";

  fprintf(stderr,
      "wallpaper: gpu request=%s decode=%s backend=%s device=%s "
      "render=%s transfer=%s\n",
      gpu_kind_name(gpu_request), gpu_kind_name(selection.decode_gpu),
      decode_backend_name(selection.backend), selection.device,
      gpu_kind_name(render_gpu), transfer);

  wp.video = video_open(video_path, &selection);
  if (!wp.video) {
    fprintf(stderr, "wallpaper: failed to open video '%s'\n", video_path);
    goto out;
  }
  if (renderer_set_aspect(wp.renderer, video_aspect(wp.video)) != 0) {
    fprintf(stderr, "wallpaper: failed to set video aspect\n");
    goto out;
  }

  first_status = video_next_frame(wp.video, &wp.current);
  if (first_status != 0) {
    if (first_status == 1)
      fprintf(stderr, "wallpaper: video has no decodable frames\n");
    else
      fprintf(stderr, "wallpaper: failed to decode first video frame\n");
    goto out;
  }
  wp.has_current = 1;
  wp.start_time = now_seconds() - wp.current.pts;
  wp.prev_pts = wp.current.pts;
  wp.has_prev_pts = 1;

  while (!wp.closed && !stop_requested) {
    double now;
    double deadline;
    int wait_ms;
    struct pollfd pfd;
    int poll_ret;

    if (!find_output_by_global(wl, wp.target_global)) {
      fprintf(stderr, "wallpaper: target output was removed\n");
      break;
    }

    now = now_seconds();
    deadline = wp.start_time + wp.current.pts;

    if (now >= deadline) {
      if (renderer_draw(wp.renderer, &wp.current) != 0 ||
          renderer_present(wp.renderer) != 0) {
        fprintf(stderr, "wallpaper: failed to render video frame\n");
        goto out;
      }

      {
        double presented_pts = wp.current.pts;
        video_frame_release(&wp.current);
        wp.has_current = 0;
        wp.prev_pts = presented_pts;
        wp.has_prev_pts = 1;
      }

      if (wallpaper_advance(&wp) != 0) {
        fprintf(stderr, "wallpaper: failed to advance video\n");
        goto out;
      }
      continue;
    }

    if (wl_display_dispatch_pending(wl->display) < 0) {
      fprintf(stderr, "wallpaper: wl_display_dispatch_pending failed\n");
      goto out;
    }
    if (wl_display_flush(wl->display) < 0 && errno != EAGAIN) {
      fprintf(stderr, "wallpaper: wl_display_flush failed: %s\n",
          strerror(errno));
      goto out;
    }

    wait_ms = (int)((deadline - now) * 1000.0) + 1;
    if (wait_ms < 0)
      wait_ms = 0;
    if (wait_ms > 1000)
      wait_ms = 1000;

    pfd.fd = wl_display_get_fd(wl->display);
    pfd.events = POLLIN;
    pfd.revents = 0;

    poll_ret = poll(&pfd, 1, wait_ms);
    if (poll_ret < 0) {
      if (errno == EINTR)
        continue;
      fprintf(stderr, "wallpaper: poll failed: %s\n", strerror(errno));
      goto out;
    }

    if (poll_ret > 0) {
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fprintf(stderr, "wallpaper: Wayland display connection error\n");
        goto out;
      }
      if (pfd.revents & POLLIN) {
        if (wl_display_dispatch(wl->display) < 0) {
          fprintf(stderr, "wallpaper: failed to dispatch Wayland events: %s\n",
              strerror(errno));
          goto out;
        }
      }
    }
  }

  rc = 0;

out:
  wallpaper_teardown(&wp);
  return rc;
}
