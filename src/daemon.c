#include "daemon.h"

#include "gpu.h"
#include "ipc.h"
#include "output.h"
#include "output_surface.h"
#include "playback.h"
#include "render_core.h"
#include "runtime.h"
#include "server.h"
#include "video.h"
#include "wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct PendingSet;

struct OutputView {
  struct wl_list link;
  uint32_t output_id;
  struct OutputSurface *surface;
  int assigned;
};

struct Daemon {
  struct Wayland wl;
  struct RenderCore *core;
  struct GpuInventory inventory;
  int inventory_scanned;
  enum GpuKind render_gpu;
  char render_node[64];
  int render_gpu_known;
  struct PlaybackRegistry playbacks;
  struct IpcServer *server;
  struct wl_list views;
  int stop;
  int had_playback;
  struct PendingSet *pending;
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

static void destroy_playback_video(void *video)
{
  video_close(video);
}

static struct Output *daemon_find_output_by_global(struct Daemon *d,
    uint32_t id)
{
  struct Output *out;

  if (!d)
    return NULL;
  wl_list_for_each(out, &d->wl.output_vertor.output_list, link) {
    if (out->global_name == id)
      return out;
  }
  return NULL;
}

static struct Output *daemon_find_output_by_name(struct Daemon *d,
    const char *name)
{
  struct Output *out;

  if (!d || !name)
    return NULL;
  wl_list_for_each(out, &d->wl.output_vertor.output_list, link) {
    if (out->name && strcmp(out->name, name) == 0)
      return out;
  }
  return NULL;
}

static struct OutputView *daemon_find_view(struct Daemon *d, uint32_t id)
{
  struct OutputView *view;

  if (!d)
    return NULL;
  wl_list_for_each(view, &d->views, link) {
    if (view->output_id == id)
      return view;
  }
  return NULL;
}

static void daemon_destroy_view(struct Daemon *d, struct OutputView *view)
{
  if (!d || !view)
    return;
  if (d->core && view->surface)
    render_core_detach_output(d->core, view->surface);
  if (view->surface)
    output_surface_destroy(view->surface);
  wl_list_remove(&view->link);
  free(view);
}

static void daemon_destroy_playback(struct Daemon *d,
    struct Playback *playback)
{
  if (!d || !playback)
    return;
  if (d->core && playback->frame_prepared) {
    render_core_clear_frame(d->core);
    playback->frame_prepared = 0;
  }
  playback_destroy(&d->playbacks, playback);
}

static int daemon_prepare_playback_frame(struct Daemon *d,
    struct Playback *playback)
{
  struct Playback *other;

  if (!d || !d->core || !playback)
    return -1;
  if (playback->frame_prepared)
    return 0;
  wl_list_for_each(other, &d->playbacks.playbacks, link) {
    if (other != playback)
      other->frame_prepared = 0;
  }
  if (render_core_prepare_frame(d->core, &playback->current) != 0)
    return -1;
  playback->frame_prepared = 1;
  return 0;
}

static void daemon_fill_list_response(struct Daemon *d,
    struct IpcResponse *resp)
{
  struct Output *out;
  struct IpcOutputInfo *list;
  uint32_t count = 0;
  uint32_t i = 0;
  uint32_t j;

  if (!d || !resp)
    return;
  resp->list = NULL;
  resp->list_count = 0;
  wl_list_for_each(out, &d->wl.output_vertor.output_list, link)
    count++;
  if (count == 0)
    return;
  list = calloc(count, sizeof(*list));
  if (!list)
    return;

  wl_list_for_each(out, &d->wl.output_vertor.output_list, link) {
    struct IpcOutputInfo *info = &list[i];
    struct PlaybackOutput *binding = playback_output_find(&d->playbacks,
        out->global_name);

    info->name = strdup(out->name ? out->name : "");
    if (!info->name)
      goto fail;
    if (binding && binding->playback) {
      struct Playback *pb = binding->playback;
      const char *transfer;
      char desc[256];
      int n;

      transfer = pb->key.cpu_transfer ? "cpu"
          : (pb->key.backend == DECODE_VAAPI ? "dmabuf" : "cuda-gl");
      n = snprintf(desc, sizeof(desc),
          "decode=%s backend=%s device=%s transfer=%s",
          gpu_kind_name(pb->key.decode_gpu),
          decode_backend_name(pb->key.backend), pb->key.device, transfer);
      if (n < 0)
        desc[0] = '\0';
      info->assigned = 1;
      info->video_path = strdup(pb->video_path ? pb->video_path : "");
      info->playback_id = pb->id;
      info->shared_count = (uint32_t)playback_output_count(pb);
      info->decode_desc = strdup(desc);
      if (!info->video_path || !info->decode_desc)
        goto fail;
    } else {
      info->assigned = 0;
      info->video_path = strdup("");
      info->playback_id = 0;
      info->shared_count = 0;
      info->decode_desc = strdup("");
      if (!info->video_path || !info->decode_desc)
        goto fail;
    }
    i++;
  }
  resp->list = list;
  resp->list_count = count;
  return;

fail:
  for (j = 0; j <= i && j < count; j++) {
    free(list[j].name);
    free(list[j].video_path);
    free(list[j].decode_desc);
  }
  free(list);
}

static void daemon_advance_playback(struct Daemon *d,
    struct Playback *playback, double now)
{
  int consecutive_eof = 0;

  if (!d || !playback)
    return;
  for (;;) {
    struct VideoFrame frame;
    int ret;

    if (playback_output_count(playback) == 0) {
      daemon_destroy_playback(d, playback);
      return;
    }

    memset(&frame, 0, sizeof(frame));
    ret = video_next_frame(playback->video, &frame);
    if (ret < 0) {
      fprintf(stderr, "wallpaper daemon: failed to decode next video frame "
          "for playback %u\n", playback->id);
      daemon_destroy_playback(d, playback);
      return;
    }
    if (ret == 1) {
      if (consecutive_eof) {
        fprintf(stderr, "wallpaper daemon: video has no decodable frames "
            "for playback %u\n", playback->id);
        daemon_destroy_playback(d, playback);
        return;
      }
      consecutive_eof = 1;
      if (video_rewind(playback->video) != 0) {
        fprintf(stderr, "wallpaper daemon: failed to rewind video for "
            "playback %u\n", playback->id);
        daemon_destroy_playback(d, playback);
        return;
      }
      playback_rewind_clock(playback, now_seconds());
      continue;
    }
    consecutive_eof = 0;
    ret = playback_accept_next_frame(playback, &frame, now);
    if (ret < 0) {
      video_frame_release(&frame);
      fprintf(stderr, "wallpaper daemon: failed to accept video frame for "
          "playback %u\n", playback->id);
      daemon_destroy_playback(d, playback);
      return;
    }
    if (ret == 1)
      continue;
    return;
  }
}

static void daemon_playback_tick(struct Daemon *d, double now)
{
  struct Playback *playback;
  struct Playback *playback_tmp;

  if (!d)
    return;
  wl_list_for_each_safe(playback, playback_tmp, &d->playbacks.playbacks,
      link) {
    struct PlaybackOutput *binding;
    struct PlaybackOutput *binding_tmp;

    if (!playback->has_current)
      continue;
    if (playback_output_count(playback) == 0) {
      daemon_destroy_playback(d, playback);
      continue;
    }
    if (!playback_frame_due(playback, now))
      continue;
    if (!d->core)
      continue;
    if (daemon_prepare_playback_frame(d, playback) != 0) {
      fprintf(stderr, "wallpaper daemon: failed to prepare frame for "
          "playback %u\n", playback->id);
      render_core_clear_frame(d->core);
      continue;
    }

    wl_list_for_each_safe(binding, binding_tmp, &playback->outputs,
        playback_link) {
      struct OutputView *view = binding->view;

      if (!view || !view->surface) {
        playback_detach_output(&d->playbacks, binding->output_id);
        if (playback_output_count(playback) == 0)
          break;
        continue;
      }
      if (render_core_draw(d->core, view->surface, &playback->current) != 0 ||
          render_core_present(d->core, view->surface) != 0) {
        fprintf(stderr, "wallpaper daemon: output %u failed to render "
            "playback %u\n", view->output_id, playback->id);
        playback_detach_output(&d->playbacks, view->output_id);
        daemon_destroy_view(d, view);
        if (playback_output_count(playback) == 0)
          break;
      }
    }

    if (playback_output_count(playback) == 0) {
      daemon_destroy_playback(d, playback);
      continue;
    }
    render_core_clear_frame(d->core);
    playback_current_presented(playback);
    daemon_advance_playback(d, playback, now);
  }
}

static void daemon_cleanup_lost_outputs(struct Daemon *d)
{
  struct OutputView *view;
  struct OutputView *tmp;

  if (!d)
    return;
  wl_list_for_each_safe(view, tmp, &d->views, link) {
    struct Playback *old;

    if (daemon_find_output_by_global(d, view->output_id))
      continue;
    old = playback_detach_output(&d->playbacks, view->output_id);
    if (old && playback_output_count(old) == 0)
      daemon_destroy_playback(d, old);
    daemon_destroy_view(d, view);
  }
}

static int daemon_handle_request(void *data, uint64_t client_id,
    const struct IpcRequest *request, struct IpcResponse *response)
{
  struct Daemon *d = data;

  (void)client_id;
  if (!d || !request || !response)
    return -1;
  response->opcode = request->opcode;
  switch (request->opcode) {
  case IPC_OP_LIST:
    response->status = IPC_STATUS_OK;
    response->message = strdup("listed outputs");
    if (!response->message)
      return -1;
    daemon_fill_list_response(d, response);
    return 0;
  case IPC_OP_SET:
  case IPC_OP_CLEAR:
    response->status = IPC_STATUS_ERROR;
    response->message = strdup("set/clear handled in next task");
    return response->message ? 0 : -1;
  default:
    response->status = IPC_STATUS_INVALID;
    response->message = strdup("invalid opcode");
    return response->message ? 0 : -1;
  }
}

static int daemon_next_timeout_ms(struct Daemon *d, double now,
    double *next_deadline)
{
  struct Playback *playback;
  double best = 0.0;
  int have_deadline = 0;
  int wait_ms;
  double diff;

  if (d) {
    wl_list_for_each(playback, &d->playbacks.playbacks, link) {
      double deadline;

      if (!playback->has_current)
        continue;
      deadline = playback->start_time + playback->current.pts;
      if (!have_deadline || deadline < best) {
        best = deadline;
        have_deadline = 1;
      }
    }
  }
  if (!have_deadline) {
    if (next_deadline)
      *next_deadline = 0.0;
    return 1000;
  }
  if (next_deadline)
    *next_deadline = best;
  diff = best - now;
  if (diff <= 0.0)
    return 0;
  wait_ms = (int)(diff * 1000.0) + 1;
  if (wait_ms > 1000)
    wait_ms = 1000;
  if (wait_ms < 0)
    wait_ms = 0;
  return wait_ms;
}

static int daemon_redirect_background(const char *log_path)
{
  int log_fd;
  int null_fd;

  if (setsid() < 0) {
    fprintf(stderr, "wallpaper daemon: setsid failed: %s\n",
        strerror(errno));
    return -1;
  }
  log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (log_fd < 0) {
    fprintf(stderr, "wallpaper daemon: failed to open log '%s': %s\n",
        log_path, strerror(errno));
    return -1;
  }
  null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (null_fd < 0) {
    fprintf(stderr, "wallpaper daemon: failed to open /dev/null: %s\n",
        strerror(errno));
    close(log_fd);
    return -1;
  }
  if (dup2(null_fd, STDIN_FILENO) < 0 ||
      dup2(log_fd, STDOUT_FILENO) < 0 ||
      dup2(log_fd, STDERR_FILENO) < 0) {
    fprintf(stderr, "wallpaper daemon: failed to redirect stdio: %s\n",
        strerror(errno));
    if (null_fd > STDERR_FILENO)
      close(null_fd);
    if (log_fd > STDERR_FILENO)
      close(log_fd);
    return -1;
  }
  if (null_fd > STDERR_FILENO)
    close(null_fd);
  if (log_fd > STDERR_FILENO)
    close(log_fd);
  umask(0077);
  return 0;
}

static int daemon_flush_wayland(struct Daemon *d)
{
  if (!d || !d->wl.display)
    return -1;
  if (wl_display_dispatch_pending(d->wl.display) < 0) {
    fprintf(stderr, "wallpaper daemon: wl_display_dispatch_pending failed: "
        "%s\n", strerror(errno));
    return -1;
  }
  if (wl_display_flush(d->wl.display) < 0 && errno != EAGAIN) {
    fprintf(stderr, "wallpaper daemon: wl_display_flush failed: %s\n",
        strerror(errno));
    return -1;
  }
  return 0;
}

static void daemon_teardown(struct Daemon *d, int lock_fd)
{
  struct Playback *playback;
  struct Playback *playback_tmp;
  struct OutputView *view;
  struct OutputView *view_tmp;

  if (!d)
    return;
  wl_list_for_each_safe(playback, playback_tmp, &d->playbacks.playbacks,
      link) {
    if (d->core && playback->frame_prepared) {
      render_core_clear_frame(d->core);
      playback->frame_prepared = 0;
    }
    playback_destroy(&d->playbacks, playback);
  }
  playback_registry_destroy(&d->playbacks);
  wl_list_for_each_safe(view, view_tmp, &d->views, link) {
    if (d->core && view->surface)
      render_core_detach_output(d->core, view->surface);
    if (view->surface)
      output_surface_destroy(view->surface);
    wl_list_remove(&view->link);
    free(view);
  }
  if (d->core) {
    render_core_destroy(d->core);
    d->core = NULL;
  }
  if (d->server) {
    server_destroy(d->server);
    d->server = NULL;
  }
  wayland_destroy(&d->wl);
  runtime_lock_release(lock_fd);
}

int daemon_run(int background)
{
  struct Daemon d;
  struct PlaybackOps ops;
  char socket_path[4096];
  char log_path[4096];
  struct sigaction sa;
  int lock_fd = -1;
  int rc = 1;

  stop_requested = 0;
  memset(&d, 0, sizeof(d));
  wl_list_init(&d.views);
  ops.release_frame = video_frame_release;
  ops.destroy_video = destroy_playback_video;
  playback_registry_init(&d.playbacks, &ops);

  if (runtime_dir_ensure() != 0 ||
      runtime_paths(socket_path, sizeof(socket_path), log_path,
          sizeof(log_path)) != 0) {
    fprintf(stderr, "wallpaper daemon: failed to determine runtime paths\n");
    return 1;
  }
  if (background && daemon_redirect_background(log_path) != 0)
    return 1;

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_signal;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGINT, &sa, NULL) != 0 ||
      sigaction(SIGTERM, &sa, NULL) != 0) {
    fprintf(stderr, "wallpaper daemon: failed to install signal handlers\n");
    return 1;
  }

  lock_fd = runtime_lock_acquire();
  if (lock_fd < 0) {
    if (errno == EWOULDBLOCK || errno == EAGAIN)
      return 0;
    fprintf(stderr, "wallpaper daemon: failed to acquire runtime lock: %s\n",
        strerror(errno));
    return 1;
  }

  if (wayland_init(&d.wl) != 0) {
    fprintf(stderr, "wallpaper daemon: failed to initialize Wayland\n");
    goto out;
  }

  d.server = server_create(socket_path, daemon_handle_request, &d);
  if (!d.server) {
    fprintf(stderr, "wallpaper daemon: failed to create IPC server\n");
    goto out;
  }

  while (!stop_requested && !d.stop) {
    struct pollfd pfds[2 + IPC_MAX_CLIENTS];
    int client_fds[IPC_MAX_CLIENTS];
    short client_events[IPC_MAX_CLIENTS];
    int client_count;
    int fd_count;
    double next_deadline = 0.0;
    int timeout_ms;
    int i;
    int poll_ret;

    if (d.had_playback && playback_registry_empty(&d.playbacks) &&
        d.pending == NULL && server_client_count(d.server) == 0)
      break;

    if (daemon_flush_wayland(&d) != 0) {
      d.stop = 1;
      break;
    }

    timeout_ms = daemon_next_timeout_ms(&d, now_seconds(), &next_deadline);
    (void)next_deadline;

    pfds[0].fd = wl_display_get_fd(d.wl.display);
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    pfds[1].fd = server_listen_fd(d.server);
    pfds[1].events = POLLIN;
    pfds[1].revents = 0;

    client_count = server_client_count(d.server);
    if (client_count > (int)IPC_MAX_CLIENTS)
      client_count = (int)IPC_MAX_CLIENTS;
    for (i = 0; i < client_count; i++) {
      client_fds[i] = server_client_fd(d.server, i);
      client_events[i] = server_client_events(d.server, i);
      pfds[2 + i].fd = client_fds[i];
      pfds[2 + i].events = client_events[i];
      pfds[2 + i].revents = 0;
    }
    fd_count = 2 + client_count;

    poll_ret = poll(pfds, (nfds_t)fd_count, timeout_ms);
    if (poll_ret < 0) {
      if (errno == EINTR)
        continue;
      fprintf(stderr, "wallpaper daemon: poll failed: %s\n",
          strerror(errno));
      d.stop = 1;
      break;
    }

    if (poll_ret > 0) {
      if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fprintf(stderr, "wallpaper daemon: Wayland display connection "
            "error\n");
        d.stop = 1;
      } else if (pfds[0].revents & POLLIN) {
        if (wl_display_dispatch(d.wl.display) < 0) {
          fprintf(stderr, "wallpaper daemon: failed to dispatch Wayland "
              "events: %s\n", strerror(errno));
          d.stop = 1;
        }
      }
      if (!d.stop && (pfds[1].revents & POLLIN)) {
        if (server_accept(d.server) != 0)
          fprintf(stderr, "wallpaper daemon: failed to accept IPC client\n");
      }
      for (i = 0; i < client_count; i++) {
        short revents = pfds[2 + i].revents;

        if (revents == 0)
          continue;
        if (revents & (client_events[i] | POLLERR | POLLHUP | POLLNVAL))
          server_client_ready(d.server, client_fds[i], revents);
      }
    }
    if (stop_requested || d.stop)
      break;

    daemon_cleanup_lost_outputs(&d);
    {
      struct OutputView *view;

      wl_list_for_each(view, &d.views, link) {
        if (!d.core || !view->surface)
          continue;
        if (!output_surface_is_configured(view->surface))
          continue;
        if (output_surface_pixel_width(view->surface) <= 0 ||
            output_surface_pixel_height(view->surface) <= 0)
          continue;
        if (render_core_resize_output(d.core, view->surface,
            output_surface_pixel_width(view->surface),
            output_surface_pixel_height(view->surface)) != 0) {
          fprintf(stderr, "wallpaper daemon: failed to resize output %u\n",
              view->output_id);
        }
      }
    }

    daemon_playback_tick(&d, now_seconds());
    {
      struct Playback *playback;

      wl_list_for_each(playback, &d.playbacks.playbacks, link) {
        if (playback_output_count(playback) > 0)
          d.had_playback = 1;
      }
    }
    if (daemon_flush_wayland(&d) != 0) {
      d.stop = 1;
      break;
    }
  }

  rc = 0;

out:
  daemon_teardown(&d, lock_fd);
  lock_fd = -1;
  return rc;
}
