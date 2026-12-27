#include "wallpaper.h"
#include "gpu.h"
#include "output_surface.h"
#include "render_core.h"
#include "video.h"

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
  struct RenderCore *core;
  struct OutputSurface *surface;

  uint32_t target_global;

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

static void wallpaper_teardown(struct Wallpaper *wp)
{
  if (wp->has_current) {
    video_frame_release(&wp->current);
    wp->has_current = 0;
  }
  if (wp->core) {
    render_core_destroy(wp->core);
    wp->core = NULL;
  }
  if (wp->surface) {
    output_surface_destroy(wp->surface);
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
  wp.frame_duration = 1.0 / 30.0;

  stop_requested = 0;
  if (signal(SIGINT, handle_signal) == SIG_ERR ||
      signal(SIGTERM, handle_signal) == SIG_ERR) {
    fprintf(stderr, "wallpaper: failed to install signal handlers\n");
    return -1;
  }

  wp.surface = output_surface_create(wl, output);
  if (!wp.surface) {
    fprintf(stderr, "wallpaper: failed to create output surface\n");
    goto out;
  }

  while (!output_surface_is_configured(wp.surface) &&
      !output_surface_is_closed(wp.surface) && !stop_requested) {
    if (wl_display_dispatch(wl->display) < 0) {
      fprintf(stderr, "wallpaper: failed waiting for configure: %s\n",
          strerror(errno));
      goto out;
    }
  }

  if (!output_surface_is_configured(wp.surface)) {
    if (output_surface_is_closed(wp.surface) || stop_requested) {
      rc = 0;
      goto out;
    }
    fprintf(stderr, "wallpaper: layer surface was not configured\n");
    goto out;
  }

  wp.core = render_core_create(wl->display, wp.surface);
  if (!wp.core) {
    fprintf(stderr, "wallpaper: failed to create EGL renderer\n");
    goto out;
  }

  if (render_core_gpu_info(wp.core, &render_gpu, render_node,
          sizeof(render_node)) != 0) {
    fprintf(stderr, "wallpaper: failed to query render GPU\n");
    goto out;
  }
  cuda_interop = render_core_cuda_interop_available(wp.core);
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
  output_surface_set_aspect(wp.surface, video_aspect(wp.video));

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

  while (!output_surface_is_closed(wp.surface) && !stop_requested) {
    double now;
    double deadline;
    int wait_ms;
    struct pollfd pfd;
    int poll_ret;

    if (!find_output_by_global(wl, wp.target_global)) {
      fprintf(stderr, "wallpaper: target output was removed\n");
      break;
    }
    if (render_core_resize_output(wp.core, wp.surface,
        output_surface_pixel_width(wp.surface),
        output_surface_pixel_height(wp.surface)) != 0) {
      fprintf(stderr, "wallpaper: failed to resize renderer\n");
      goto out;
    }

    now = now_seconds();
    deadline = wp.start_time + wp.current.pts;

    if (now >= deadline) {
      if (render_core_prepare_frame(wp.core, &wp.current) != 0 ||
          render_core_draw(wp.core, wp.surface, &wp.current) != 0 ||
          render_core_present(wp.core, wp.surface) != 0) {
        fprintf(stderr, "wallpaper: failed to render video frame\n");
        render_core_clear_frame(wp.core);
        goto out;
      }
      render_core_clear_frame(wp.core);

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
