#include "daemon.h"

#include "config.h"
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
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct PendingTarget {
  uint32_t output_id;
  int created_view;
};

struct PendingSet {
  uint64_t client_id;
  char *gpu;
  char *video_path;
  uint32_t flags;
  double deadline;
  struct PendingTarget targets[IPC_MAX_OUTPUTS];
  uint32_t target_count;
  int internal;
};

struct DeferredRequest {
  uint64_t client_id;
  struct IpcRequest request;
};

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
  struct Config config;
  size_t restore_index;
  size_t restore_total;
  int restoring;
  struct DeferredRequest *deferred;
};

static int daemon_restore_active(struct Daemon *d)
{
  return d && d->restoring;
}

static void daemon_restore_advance(struct Daemon *d)
{
  if (!d)
    return;
  d->restore_index++;
  if (d->restore_index >= d->restore_total)
    d->restoring = 0;
}

static void daemon_free_deferred(struct Daemon *d)
{
  if (!d || !d->deferred)
    return;
  ipc_request_free(&d->deferred->request);
  free(d->deferred);
  d->deferred = NULL;
}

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

static void daemon_reset_render_core_state(struct Daemon *d)
{
  d->render_gpu_known = 0;
  d->render_gpu = GPU_UNKNOWN;
  d->render_node[0] = '\0';
}

static void daemon_destroy_view(struct Daemon *d, struct OutputView *view)
{
  if (!d || !view)
    return;
  if (d->core && view->surface) {
    if (render_core_is_last_output(d->core, view->surface)) {
      render_core_destroy(d->core);
      d->core = NULL;
      daemon_reset_render_core_state(d);
    } else {
      render_core_detach_output(d->core, view->surface);
    }
  }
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

static void daemon_response_error(struct IpcResponse *resp, int32_t status,
    const char *fmt, ...)
{
  char buf[1024];
  va_list ap;

  if (!resp)
    return;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt ? fmt : "error", ap);
  va_end(ap);
  free(resp->message);
  resp->status = status;
  resp->message = strdup(buf);
}

static void daemon_free_pending(struct PendingSet *pending)
{
  if (!pending)
    return;
  free(pending->gpu);
  free(pending->video_path);
  free(pending);
}

static void daemon_fail_pending(struct Daemon *d, const char *message)
{
  struct PendingSet *pending;
  struct IpcResponse resp;

  if (!d || !d->pending)
    return;
  pending = d->pending;
  if (pending->internal) {
    struct Output *out = pending->target_count > 0
        ? daemon_find_output_by_global(d, pending->targets[0].output_id)
        : NULL;
    uint32_t id = pending->target_count > 0
        ? pending->targets[0].output_id : 0;

    fprintf(stderr, "wallpaper daemon: failed to restore '%s' on output "
        "'%s' (%u): %s\n", pending->video_path ? pending->video_path : "",
        out && out->name ? out->name : "?", id,
        message ? message : "set failed");
    daemon_restore_advance(d);
    daemon_free_pending(pending);
    d->pending = NULL;
    return;
  }
  memset(&resp, 0, sizeof(resp));
  resp.opcode = IPC_OP_SET;
  daemon_response_error(&resp, IPC_STATUS_ERROR, "%s",
      message ? message : "set failed");
  if (d->server)
    server_respond(d->server, pending->client_id, &resp);
  ipc_response_free(&resp);
  daemon_free_pending(pending);
  d->pending = NULL;
}

static int daemon_resolve_targets(struct Daemon *d,
    const struct IpcRequest *req, uint32_t *ids, uint32_t *count_out,
    struct IpcResponse *error_resp)
{
  uint32_t count = 0;
  uint32_t i;

  if (count_out)
    *count_out = 0;
  if (!d || !req || !ids || !count_out)
    return -1;
  if (error_resp)
    error_resp->opcode = req->opcode;
  if (req->opcode != IPC_OP_SET && req->opcode != IPC_OP_CLEAR) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "invalid request opcode");
    return -1;
  }
  if (req->flags & ~IPC_FLAG_ALL_OUTPUTS) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "invalid request flags");
    return -1;
  }
  if ((req->flags & IPC_FLAG_ALL_OUTPUTS) && req->output_count > 0) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "cannot combine --all with output names");
    return -1;
  }

  if (req->flags & IPC_FLAG_ALL_OUTPUTS) {
    struct Output *out;

    wl_list_for_each(out, &d->wl.output_vertor.output_list, link) {
      if (count >= IPC_MAX_OUTPUTS) {
        daemon_response_error(error_resp, IPC_STATUS_ERROR,
            "too many outputs");
        return -1;
      }
      ids[count++] = out->global_name;
    }
    if (count == 0 && req->opcode == IPC_OP_SET) {
      daemon_response_error(error_resp, IPC_STATUS_ERROR,
          "no outputs found");
      return -1;
    }
    *count_out = count;
    return 0;
  }

  if (req->opcode == IPC_OP_SET && req->output_count == 0) {
    struct Output *first;

    if (wl_list_empty(&d->wl.output_vertor.output_list)) {
      daemon_response_error(error_resp, IPC_STATUS_ERROR,
          "no outputs found");
      return -1;
    }
    first = wl_container_of(d->wl.output_vertor.output_list.next, first,
        link);
    ids[0] = first->global_name;
    *count_out = 1;
    return 0;
  }

  if (req->output_count == 0) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "no target outputs");
    return -1;
  }
  if (req->output_count > IPC_MAX_OUTPUTS) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "too many outputs");
    return -1;
  }
  for (i = 0; i < req->output_count; i++) {
    const char *name = req->outputs ? req->outputs[i] : NULL;
    struct Output *out;
    uint32_t j;
    int duplicate = 0;

    if (!name) {
      daemon_response_error(error_resp, IPC_STATUS_INVALID,
          "invalid output name");
      return -1;
    }
    out = daemon_find_output_by_name(d, name);
    if (!out) {
      daemon_response_error(error_resp, IPC_STATUS_NOT_FOUND,
          "output '%s' not found", name);
      return -1;
    }
    for (j = 0; j < count; j++) {
      if (ids[j] == out->global_name) {
        duplicate = 1;
        break;
      }
    }
    if (duplicate)
      continue;
    if (count >= IPC_MAX_OUTPUTS) {
      daemon_response_error(error_resp, IPC_STATUS_ERROR,
          "too many outputs");
      return -1;
    }
    ids[count++] = out->global_name;
  }
  if (count == 0) {
    daemon_response_error(error_resp, IPC_STATUS_INVALID,
        "no target outputs");
    return -1;
  }
  *count_out = count;
  return 0;
}

static struct OutputView *daemon_ensure_view(struct Daemon *d,
    struct Output *output, int *created_out)
{
  struct OutputView *view;
  struct OutputSurface *surface;

  if (created_out)
    *created_out = 0;
  if (!d || !output)
    return NULL;
  view = daemon_find_view(d, output->global_name);
  if (view)
    return view;

  surface = output_surface_create(&d->wl, output);
  if (!surface)
    return NULL;
  view = calloc(1, sizeof(*view));
  if (!view) {
    output_surface_destroy(surface);
    return NULL;
  }
  view->output_id = output->global_name;
  view->surface = surface;
  wl_list_insert(d->views.prev, &view->link);
  if (created_out)
    *created_out = 1;
  return view;
}

static void daemon_rollback_created_views(struct Daemon *d,
    struct PendingSet *pending)
{
  uint32_t i;

  if (!d || !pending)
    return;
  for (i = 0; i < pending->target_count; i++) {
    struct OutputView *view;

    if (!pending->targets[i].created_view)
      continue;
    view = daemon_find_view(d, pending->targets[i].output_id);
    if (view)
      daemon_destroy_view(d, view);
  }
}

static void daemon_rollback_transaction(struct Daemon *d,
    struct PendingSet *pending, int created_core, struct Playback *new_pb,
    const int *attached_new)
{
  uint32_t i;

  if (!d || !pending)
    return;
  if (created_core && d->core) {
    render_core_destroy(d->core);
    d->core = NULL;
    daemon_reset_render_core_state(d);
  } else if (d->core && attached_new) {
    for (i = 0; i < pending->target_count; i++) {
      struct OutputView *view;

      if (!attached_new[i])
        continue;
      view = daemon_find_view(d, pending->targets[i].output_id);
      if (view && view->surface)
        render_core_detach_output(d->core, view->surface);
    }
  }
  daemon_rollback_created_views(d, pending);
  if (new_pb)
    playback_destroy(&d->playbacks, new_pb);
}

static int daemon_build_set_response(struct Daemon *d,
    struct PendingSet *pending, struct Playback *pb,
    struct IpcResponse *resp)
{
  char msg[64];
  uint32_t i;

  memset(resp, 0, sizeof(*resp));
  resp->opcode = IPC_OP_SET;
  resp->status = IPC_STATUS_OK;
  snprintf(msg, sizeof(msg), "assigned %u output(s)", pending->target_count);
  resp->message = strdup(msg);
  if (!resp->message)
    return -1;
  if (pending->target_count > 0) {
    resp->assigned = calloc(pending->target_count, sizeof(*resp->assigned));
    if (!resp->assigned) {
      ipc_response_free(resp);
      return -1;
    }
    for (i = 0; i < pending->target_count; i++) {
      struct Output *out = daemon_find_output_by_global(d,
          pending->targets[i].output_id);
      const char *name = out && out->name ? out->name : "";

      resp->assigned[i].output = strdup(name);
      if (!resp->assigned[i].output) {
        ipc_response_free(resp);
        return -1;
      }
      resp->assigned[i].playback_id = pb->id;
      resp->assigned_count = i + 1;
    }
  }
  return 0;
}

static void daemon_record_config_set(struct Daemon *d,
    struct PendingSet *pending, enum GpuKind requested_gpu)
{
  uint32_t i;
  int updated = 0;

  if (!d || !pending)
    return;
  for (i = 0; i < pending->target_count; i++) {
    uint32_t id = pending->targets[i].output_id;
    struct Output *out = daemon_find_output_by_global(d, id);

    if (!out || !out->name)
      continue;
    if (!playback_output_find(&d->playbacks, id))
      continue;
    if (config_set_entry(&d->config, out->name, pending->video_path,
            requested_gpu) != 0) {
      fprintf(stderr, "wallpaper daemon: failed to update config for "
          "output '%s'\n", out->name);
      continue;
    }
    updated = 1;
  }
  if (updated && config_save(&d->config) != 0)
    fprintf(stderr, "wallpaper daemon: failed to save config\n");
}

static void daemon_record_config_clear(struct Daemon *d,
    const struct IpcRequest *req, const uint32_t *ids, uint32_t count)
{
  uint32_t i;

  if (!d || !req || !ids)
    return;
  if (req->flags & IPC_FLAG_ALL_OUTPUTS) {
    config_remove_all(&d->config);
  } else {
    for (i = 0; i < count; i++) {
      struct Output *out = daemon_find_output_by_global(d, ids[i]);

      if (out && out->name)
        config_remove_output(&d->config, out->name);
    }
  }
  if (config_save(&d->config) != 0)
    fprintf(stderr, "wallpaper daemon: failed to save config\n");
}

static void daemon_complete_pending(struct Daemon *d)
{
  struct PendingSet *pending;
  struct IpcResponse success;
  struct GpuSelection selection;
  struct PlaybackKey key;
  struct Playback *pb = NULL;
  struct Playback *new_pb = NULL;
  struct OutputView *first_view;
  enum GpuKind requested_gpu;
  char errbuf[1024];
  int created_core = 0;
  int attached_new[IPC_MAX_OUTPUTS];
  uint32_t i;

  if (!d || !d->pending)
    return;
  pending = d->pending;
  memset(&success, 0, sizeof(success));
  memset(attached_new, 0, sizeof(attached_new));
  errbuf[0] = '\0';

  if (pending->target_count == 0) {
    snprintf(errbuf, sizeof(errbuf), "no target outputs");
    goto rollback;
  }
  first_view = daemon_find_view(d, pending->targets[0].output_id);
  if (!first_view || !first_view->surface ||
      output_surface_is_closed(first_view->surface) ||
      !output_surface_is_configured(first_view->surface)) {
    snprintf(errbuf, sizeof(errbuf), "target output is not ready");
    goto rollback;
  }

  if (!d->core) {
    d->core = render_core_create(d->wl.display, first_view->surface);
    if (!d->core) {
      snprintf(errbuf, sizeof(errbuf), "failed to create EGL renderer");
      goto rollback;
    }
    created_core = 1;
    daemon_reset_render_core_state(d);
  }
  if (!d->inventory_scanned) {
    if (gpu_inventory_scan(&d->inventory) != 0) {
      snprintf(errbuf, sizeof(errbuf), "failed to scan GPU devices");
      goto rollback;
    }
    d->inventory_scanned = 1;
  }
  if (!d->render_gpu_known) {
    if (render_core_gpu_info(d->core, &d->render_gpu, d->render_node,
            sizeof(d->render_node)) != 0) {
      snprintf(errbuf, sizeof(errbuf), "failed to query render GPU");
      goto rollback;
    }
    d->render_gpu_known = 1;
  }

  for (i = 0; i < pending->target_count; i++) {
    struct OutputView *view;

    if (created_core && i == 0)
      continue;
    if (!created_core && !pending->targets[i].created_view)
      continue;
    view = daemon_find_view(d, pending->targets[i].output_id);
    if (!view || !view->surface) {
      snprintf(errbuf, sizeof(errbuf), "target output view missing");
      goto rollback;
    }
    if (render_core_attach_output(d->core, view->surface) != 0) {
      snprintf(errbuf, sizeof(errbuf), "failed to attach output surface");
      goto rollback;
    }
    attached_new[i] = 1;
  }

  if (gpu_kind_parse(pending->gpu, &requested_gpu) != 0) {
    snprintf(errbuf, sizeof(errbuf), "invalid GPU selection");
    goto rollback;
  }
  if (gpu_select(requested_gpu, d->render_gpu, d->render_node,
          &d->inventory, render_core_cuda_interop_available(d->core),
          &selection) != 0) {
    snprintf(errbuf, sizeof(errbuf), "requested GPU '%s' is unavailable",
        pending->gpu ? pending->gpu : "");
    goto rollback;
  }
  if (playback_key_from_path(pending->video_path, &selection, &key) != 0) {
    snprintf(errbuf, sizeof(errbuf), "failed to stat video '%s'",
        pending->video_path ? pending->video_path : "");
    goto rollback;
  }

  pb = playback_find(&d->playbacks, &key);
  if (!pb) {
    struct Video *video;
    struct VideoFrame first;
    double aspect;
    int ret;

    video = video_open(pending->video_path, &selection);
    if (!video) {
      snprintf(errbuf, sizeof(errbuf), "failed to open video '%s'",
          pending->video_path ? pending->video_path : "");
      goto rollback;
    }
    memset(&first, 0, sizeof(first));
    ret = video_next_frame(video, &first);
    if (ret != 0) {
      if (ret == 1)
        snprintf(errbuf, sizeof(errbuf), "video has no decodable frames");
      else
        snprintf(errbuf, sizeof(errbuf), "failed to decode first video frame");
      video_frame_release(&first);
      video_close(video);
      goto rollback;
    }
    aspect = video_aspect(video);
    pb = playback_create(&d->playbacks, &key, pending->video_path, video,
        aspect);
    if (!pb) {
      video_frame_release(&first);
      video_close(video);
      snprintf(errbuf, sizeof(errbuf), "out of memory creating playback");
      goto rollback;
    }
    new_pb = pb;
    /* Do not charge video open/decode time to the playback clock. */
    playback_set_initial_frame(pb, &first, now_seconds());
    fprintf(stderr, "wallpaper daemon: created playback %u video=%s "
        "decode=%s backend=%s device=%s transfer=%s\n",
        pb->id, pb->video_path, gpu_kind_name(pb->key.decode_gpu),
        decode_backend_name(pb->key.backend), pb->key.device,
        pb->key.cpu_transfer ? "cpu"
            : (pb->key.backend == DECODE_VAAPI ? "dmabuf" : "cuda-gl"));
  }

  if (daemon_build_set_response(d, pending, pb, &success) != 0) {
    snprintf(errbuf, sizeof(errbuf), "out of memory building response");
    goto rollback;
  }

  /* Commit: no fallible preparation remains after this point. */
  for (i = 0; i < pending->target_count; i++) {
    uint32_t id = pending->targets[i].output_id;
    struct Output *out = daemon_find_output_by_global(d, id);
    struct OutputView *view = daemon_find_view(d, id);
    struct PlaybackOutput *old_binding = playback_output_find(&d->playbacks,
        id);
    struct Playback *old_pb = old_binding ? old_binding->playback : NULL;
    int attached_here = 0;

    if (!out || !view || !view->surface) {
      fprintf(stderr, "wallpaper daemon: target output %u disappeared\n", id);
      continue;
    }
    if (old_pb && old_pb != pb) {
      playback_detach_output(&d->playbacks, id);
      if (playback_output_count(old_pb) == 0)
        daemon_destroy_playback(d, old_pb);
      old_pb = NULL;
    }
    if (old_pb != pb) {
      if (playback_attach_output(&d->playbacks, pb, id, view) != 0) {
        fprintf(stderr, "wallpaper daemon: failed to attach output %u "
            "to playback %u\n", id, pb->id);
        if (pending->targets[i].created_view)
          daemon_destroy_view(d, view);
        continue;
      }
      attached_here = 1;
    }
    view->assigned = 1;
    output_surface_set_aspect(view->surface, pb->video_aspect);
    if (attached_here && new_pb == NULL && pb->has_current) {
      if (daemon_prepare_playback_frame(d, pb) != 0) {
        fprintf(stderr, "wallpaper daemon: failed to prepare current frame "
            "for playback %u\n", pb->id);
        continue;
      }
      if (render_core_draw(d->core, view->surface, &pb->current) != 0 ||
          render_core_present(d->core, view->surface) != 0) {
        fprintf(stderr, "wallpaper daemon: failed to display current frame "
            "on output %u\n", id);
        playback_detach_output(&d->playbacks, id);
        view->assigned = 0;
        if (pending->targets[i].created_view)
          daemon_destroy_view(d, view);
      }
    }
  }

  if (playback_output_count(pb) == 0) {
    daemon_destroy_playback(d, pb);
    if (new_pb == pb)
      new_pb = NULL;
    pb = NULL;
  }
  if (!playback_registry_empty(&d->playbacks))
    d->had_playback = 1;
  if (pending->internal) {
    struct Output *out = pending->target_count > 0
        ? daemon_find_output_by_global(d, pending->targets[0].output_id)
        : NULL;
    uint32_t id = pending->target_count > 0
        ? pending->targets[0].output_id : 0;

    if (pb && playback_output_find(&d->playbacks, id)) {
      fprintf(stderr, "wallpaper daemon: restored output '%s' video=%s\n",
          out && out->name ? out->name : "?", pending->video_path);
    } else {
      fprintf(stderr, "wallpaper daemon: failed to restore '%s' on output "
          "'%s' (%u): target output unavailable\n",
          pending->video_path ? pending->video_path : "",
          out && out->name ? out->name : "?", id);
    }
    daemon_restore_advance(d);
  } else {
    daemon_record_config_set(d, pending, requested_gpu);
    if (d->server)
      server_respond(d->server, pending->client_id, &success);
  }
  ipc_response_free(&success);
  daemon_free_pending(pending);
  d->pending = NULL;
  return;

rollback:
  daemon_rollback_transaction(d, pending, created_core, new_pb, attached_new);
  ipc_response_free(&success);
  daemon_fail_pending(d, errbuf[0] ? errbuf : "set failed");
}

static void daemon_pending_step(struct Daemon *d, double now)
{
  struct PendingSet *pending;
  uint32_t i;
  int all_ready = 1;

  if (!d || !d->pending)
    return;
  pending = d->pending;
  if (now >= pending->deadline) {
    daemon_rollback_created_views(d, pending);
    daemon_fail_pending(d, "timed out waiting for output configure");
    return;
  }
  for (i = 0; i < pending->target_count; i++) {
    uint32_t id = pending->targets[i].output_id;
    struct Output *out = daemon_find_output_by_global(d, id);
    struct OutputView *view = daemon_find_view(d, id);

    if (!out || !view || !view->surface) {
      daemon_rollback_created_views(d, pending);
      daemon_fail_pending(d, "target output was removed");
      return;
    }
    if (output_surface_is_closed(view->surface)) {
      daemon_rollback_created_views(d, pending);
      daemon_fail_pending(d, "output surface was closed");
      return;
    }
    if (!output_surface_is_configured(view->surface))
      all_ready = 0;
  }
  if (!all_ready)
    return;
  daemon_complete_pending(d);
}

static int daemon_start_set(struct Daemon *d, uint64_t client_id,
    const struct IpcRequest *req, struct IpcResponse *response, int internal)
{
  enum GpuKind requested_gpu;
  struct stat st;
  uint32_t ids[IPC_MAX_OUTPUTS];
  uint32_t count = 0;
  uint32_t i;
  struct PendingSet *pending;

  if (!d || !req || !response)
    return -1;
  response->opcode = IPC_OP_SET;
  if (d->pending) {
    daemon_response_error(response, IPC_STATUS_BUSY,
        "another wallpaper change is in progress");
    return 0;
  }
  if (!req->gpu || gpu_kind_parse(req->gpu, &requested_gpu) != 0) {
    daemon_response_error(response, IPC_STATUS_INVALID,
        "invalid GPU selection");
    return 0;
  }
  if (!req->video_path || !req->video_path[0]) {
    daemon_response_error(response, IPC_STATUS_INVALID,
        "video path is required");
    return 0;
  }
  if (stat(req->video_path, &st) != 0) {
    daemon_response_error(response, IPC_STATUS_ERROR,
        "failed to open video '%s'", req->video_path);
    return 0;
  }
  if (daemon_resolve_targets(d, req, ids, &count, response) != 0)
    return 0;
  if (count == 0) {
    daemon_response_error(response, IPC_STATUS_ERROR, "no target outputs");
    return 0;
  }

  pending = calloc(1, sizeof(*pending));
  if (!pending) {
    daemon_response_error(response, IPC_STATUS_ERROR, "out of memory");
    return 0;
  }
  pending->client_id = client_id;
  pending->flags = req->flags;
  pending->deadline = now_seconds() + 5.0;
  pending->target_count = count;
  pending->internal = internal;
  pending->gpu = strdup(req->gpu);
  pending->video_path = strdup(req->video_path);
  if (!pending->gpu || !pending->video_path) {
    daemon_free_pending(pending);
    daemon_response_error(response, IPC_STATUS_ERROR, "out of memory");
    return 0;
  }

  for (i = 0; i < count; i++) {
    struct Output *out;
    struct OutputView *view;
    int created = 0;

    pending->targets[i].output_id = ids[i];
    pending->targets[i].created_view = 0;
    out = daemon_find_output_by_global(d, ids[i]);
    if (!out) {
      daemon_rollback_created_views(d, pending);
      daemon_free_pending(pending);
      daemon_response_error(response, IPC_STATUS_NOT_FOUND,
          "target output not found");
      return 0;
    }
    view = daemon_ensure_view(d, out, &created);
    if (!view) {
      daemon_rollback_created_views(d, pending);
      daemon_free_pending(pending);
      daemon_response_error(response, IPC_STATUS_ERROR,
          "failed to create output surface for '%s'",
          out->name ? out->name : "");
      return 0;
    }
    pending->targets[i].created_view = created;
    if (output_surface_is_closed(view->surface)) {
      daemon_rollback_created_views(d, pending);
      daemon_free_pending(pending);
      daemon_response_error(response, IPC_STATUS_ERROR,
          "output surface for '%s' is closed",
          out->name ? out->name : "");
      return 0;
    }
  }
  d->pending = pending;
  return 1;
}

static int daemon_handle_set(struct Daemon *d, uint64_t client_id,
    const struct IpcRequest *req, struct IpcResponse *response)
{
  return daemon_start_set(d, client_id, req, response, 0);
}

static void daemon_restore_step(struct Daemon *d)
{
  while (d && !d->pending && daemon_restore_active(d)) {
    struct ConfigEntry *entry = &d->config.entries[d->restore_index];
    struct IpcRequest req;
    struct IpcResponse resp;
    int rc;

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.opcode = IPC_OP_SET;
    req.gpu = (char *)gpu_kind_name(entry->gpu);
    req.video_path = entry->video_path;
    req.outputs = &entry->output;
    req.output_count = 1;

    rc = daemon_start_set(d, 0, &req, &resp, 1);
    if (rc == 1) {
      ipc_response_free(&resp);
      return;
    }
    fprintf(stderr, "wallpaper daemon: failed to restore '%s' on output "
        "'%s': %s\n", entry->video_path ? entry->video_path : "",
        entry->output ? entry->output : "",
        resp.message && resp.message[0] ? resp.message : "set failed");
    ipc_response_free(&resp);
    daemon_restore_advance(d);
  }
}

static int daemon_handle_clear(struct Daemon *d,
    const struct IpcRequest *req, struct IpcResponse *response)
{
  uint32_t ids[IPC_MAX_OUTPUTS];
  uint32_t count = 0;
  uint32_t i;
  char msg[64];
  char *success_msg;

  if (!d || !req || !response)
    return -1;
  response->opcode = IPC_OP_CLEAR;
  if (d->pending) {
    daemon_response_error(response, IPC_STATUS_BUSY,
        "another wallpaper change is in progress");
    return 0;
  }
  if (daemon_resolve_targets(d, req, ids, &count, response) != 0)
    return 0;
  snprintf(msg, sizeof(msg), "cleared %u output(s)", count);
  success_msg = strdup(msg);
  if (!success_msg) {
    daemon_response_error(response, IPC_STATUS_ERROR, "out of memory");
    return 0;
  }
  for (i = 0; i < count; i++) {
    uint32_t id = ids[i];
    struct OutputView *view = daemon_find_view(d, id);
    struct Playback *old = playback_detach_output(&d->playbacks, id);

    if (old && playback_output_count(old) == 0)
      daemon_destroy_playback(d, old);
    if (view) {
      view->assigned = 0;
      daemon_destroy_view(d, view);
    }
  }
  daemon_record_config_clear(d, req, ids, count);
  response->status = IPC_STATUS_OK;
  free(response->message);
  response->message = success_msg;
  return 0;
}

static int daemon_dispatch_request(struct Daemon *d, uint64_t client_id,
    const struct IpcRequest *request, struct IpcResponse *response)
{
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
    return daemon_handle_set(d, client_id, request, response);
  case IPC_OP_CLEAR:
    return daemon_handle_clear(d, request, response);
  default:
    response->status = IPC_STATUS_INVALID;
    response->message = strdup("invalid opcode");
    return response->message ? 0 : -1;
  }
}

static int daemon_copy_request(const struct IpcRequest *src,
    struct IpcRequest *dst)
{
  uint8_t *buf = NULL;
  size_t len = 0;
  int rc;

  if (!src || !dst)
    return -1;
  if (ipc_encode_request(src, &buf, &len) != 0)
    return -1;
  memset(dst, 0, sizeof(*dst));
  rc = ipc_decode_request(buf, len, dst);
  free(buf);
  return rc == 0 ? 0 : -1;
}

static int daemon_handle_request(void *data, uint64_t client_id,
    const struct IpcRequest *request, struct IpcResponse *response)
{
  struct Daemon *d = data;

  if (!d || !request || !response)
    return -1;
  if ((request->opcode == IPC_OP_SET ||
      request->opcode == IPC_OP_CLEAR) &&
      (daemon_restore_active(d) || d->deferred != NULL)) {
    struct DeferredRequest *deferred;

    if (d->deferred != NULL ||
        (d->pending != NULL && !d->pending->internal)) {
      response->opcode = request->opcode;
      daemon_response_error(response, IPC_STATUS_BUSY,
          "another wallpaper change is in progress");
      return 0;
    }
    deferred = calloc(1, sizeof(*deferred));
    if (!deferred ||
        daemon_copy_request(request, &deferred->request) != 0) {
      free(deferred);
      response->opcode = request->opcode;
      daemon_response_error(response, IPC_STATUS_ERROR, "out of memory");
      return 0;
    }
    deferred->client_id = client_id;
    d->deferred = deferred;
    return 1;
  }
  return daemon_dispatch_request(d, client_id, request, response);
}

static void daemon_deferred_step(struct Daemon *d)
{
  struct DeferredRequest *deferred;
  struct IpcResponse response;
  int rc;

  if (!d || !d->deferred || d->pending || daemon_restore_active(d))
    return;
  deferred = d->deferred;
  d->deferred = NULL;
  memset(&response, 0, sizeof(response));
  response.opcode = deferred->request.opcode;
  rc = daemon_dispatch_request(d, deferred->client_id, &deferred->request,
      &response);
  if (rc == 0) {
    if (d->server)
      server_respond(d->server, deferred->client_id, &response);
    ipc_response_free(&response);
  } else if (rc < 0) {
    if (d->server) {
      free(response.message);
      response.message = strdup("request failed");
      response.status = IPC_STATUS_ERROR;
      server_respond(d->server, deferred->client_id, &response);
    }
    ipc_response_free(&response);
  } else {
    ipc_response_free(&response);
  }
  ipc_request_free(&deferred->request);
  free(deferred);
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
    if (d->pending) {
      double deadline = d->pending->deadline;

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
  pid_t pid;

  pid = fork();
  if (pid < 0) {
    fprintf(stderr, "wallpaper daemon: fork failed: %s\n",
        strerror(errno));
    return -1;
  }
  if (pid > 0)
    return 1;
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
  if (d->pending) {
    daemon_free_pending(d->pending);
    d->pending = NULL;
  }
  daemon_free_deferred(d);
  config_free(&d->config);
  wl_list_for_each_safe(playback, playback_tmp, &d->playbacks.playbacks,
      link) {
    if (d->core && playback->frame_prepared) {
      render_core_clear_frame(d->core);
      playback->frame_prepared = 0;
    }
    playback_destroy(&d->playbacks, playback);
  }
  playback_registry_destroy(&d->playbacks);
  wl_list_for_each_safe(view, view_tmp, &d->views, link)
    daemon_destroy_view(d, view);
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

  (void)prctl(PR_SET_NAME, "wallpaper", 0, 0, 0);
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
  if (background) {
    int redirected = daemon_redirect_background(log_path);

    if (redirected < 0)
      return 1;
    if (redirected > 0)
      return 0;
  }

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
  if (config_load(&d.config) != 0) {
    fprintf(stderr, "wallpaper daemon: failed to load config\n");
    memset(&d.config, 0, sizeof(d.config));
  } else if (d.config.count > 0) {
    d.restore_total = d.config.count;
    d.restoring = 1;
    fprintf(stderr, "wallpaper daemon: loaded %zu config assignment(s)\n",
        d.config.count);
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
        d.pending == NULL && d.deferred == NULL &&
        !daemon_restore_active(&d) &&
        server_client_count(d.server) == 0)
      break;

    daemon_restore_step(&d);
    daemon_deferred_step(&d);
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
    daemon_pending_step(&d, now_seconds());
    {
      struct OutputView *view;

      wl_list_for_each(view, &d.views, link) {
        if (!d.core || !view->surface)
          continue;
        if (!playback_output_find(&d.playbacks, view->output_id))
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
