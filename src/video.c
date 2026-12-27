#include "video.h"
#include "gpu.h"

#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#define CUDA_VERSION 12000
typedef struct CUctx_st *CUcontext;
typedef struct CUstream_st *CUstream;
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct VideoFrameOwner {
  AVFrame *hw;
  AVFrame *frame;
};

struct Video {
  AVFormatContext *fmt;
  AVCodecContext *codec;
  AVBufferRef *hw_device_ctx;
  AVPacket *pkt;
  enum DecodeBackend backend;
  int cpu_transfer;
  struct SwsContext *sws;

  int stream_index;
  double time_base;
  int64_t start_ts;
  double start_time;
  double aspect;
  double default_duration;

  double last_pts;
  int have_last_pts;

  int pkt_pending;
  int demux_eof;
  int drain_sent;
};

static void log_av(const char *operation, int error)
{
  char buf[AV_ERROR_MAX_STRING_SIZE];

  av_strerror(error, buf, sizeof(buf));
  fprintf(stderr, "video: %s failed: %s\n", operation, buf);
}

static enum AVPixelFormat select_hw_format(AVCodecContext *ctx,
    const enum AVPixelFormat *formats)
{
  struct Video *video = ctx->opaque;
  enum AVPixelFormat wanted = video->backend == DECODE_VAAPI
      ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_CUDA;
  const enum AVPixelFormat *p;

  for (p = formats; *p != AV_PIX_FMT_NONE; p++) {
    if (*p == wanted)
      return *p;
  }

  fprintf(stderr, "video: decoder does not offer %s pixel format\n",
      av_get_pix_fmt_name(wanted));
  return formats[0];
}

static enum VideoColorSpace frame_colorspace(const AVFrame *frame, int height)
{
  switch (frame->colorspace) {
    case AVCOL_SPC_BT709:
      return VIDEO_COLOR_SPACE_BT709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      return VIDEO_COLOR_SPACE_BT601;
    default:
      return height >= 720 ? VIDEO_COLOR_SPACE_BT709
                           : VIDEO_COLOR_SPACE_BT601;
  }
}

static enum VideoColorRange frame_color_range(const AVFrame *frame)
{
  return frame->color_range == AVCOL_RANGE_JPEG
      ? VIDEO_COLOR_RANGE_FULL : VIDEO_COLOR_RANGE_LIMITED;
}

struct Video *video_open(const char *path,
    const struct GpuSelection *selection)
{
  struct Video *video;
  const AVCodec *decoder = NULL;
  AVStream *stream;
  int ret;

  if (!path || !selection) {
    fprintf(stderr, "video: invalid arguments\n");
    return NULL;
  }

  video = calloc(1, sizeof(*video));
  if (!video) {
    fprintf(stderr, "video: out of memory\n");
    return NULL;
  }
  video->backend = selection->backend;
  video->cpu_transfer = selection->cpu_transfer;

  ret = avformat_open_input(&video->fmt, path, NULL, NULL);
  if (ret < 0) {
    log_av("avformat_open_input", ret);
    goto fail;
  }

  ret = avformat_find_stream_info(video->fmt, NULL);
  if (ret < 0) {
    log_av("avformat_find_stream_info", ret);
    goto fail;
  }

  video->stream_index = av_find_best_stream(video->fmt, AVMEDIA_TYPE_VIDEO,
      -1, -1, &decoder, 0);
  if (video->stream_index < 0) {
    log_av("av_find_best_stream", video->stream_index);
    goto fail;
  }
  if (!decoder) {
    fprintf(stderr, "video: no decoder found for video stream\n");
    goto fail;
  }

  stream = video->fmt->streams[video->stream_index];
  video->time_base = av_q2d(stream->time_base);
  video->start_ts = stream->start_time != AV_NOPTS_VALUE
      ? stream->start_time : 0;
  video->start_time = video->start_ts * video->time_base;

  if (video->backend == DECODE_VAAPI) {
    const char *device = selection->device[0] ? selection->device : NULL;

    ret = av_hwdevice_ctx_create(&video->hw_device_ctx,
        AV_HWDEVICE_TYPE_VAAPI, device, NULL, 0);
    if (ret < 0) {
      log_av("av_hwdevice_ctx_create(VAAPI)", ret);
      goto fail;
    }
  } else if (video->backend == DECODE_CUDA) {
    const char *device = selection->device[0] ? selection->device : NULL;

    ret = av_hwdevice_ctx_create(&video->hw_device_ctx,
        AV_HWDEVICE_TYPE_CUDA, device, NULL, 0);
    if (ret < 0) {
      log_av("av_hwdevice_ctx_create(CUDA)", ret);
      goto fail;
    }
  }

  video->codec = avcodec_alloc_context3(decoder);
  if (!video->codec) {
    fprintf(stderr, "video: failed to allocate codec context\n");
    goto fail;
  }

  ret = avcodec_parameters_to_context(video->codec, stream->codecpar);
  if (ret < 0) {
    log_av("avcodec_parameters_to_context", ret);
    goto fail;
  }

  video->codec->opaque = video;
  if (video->hw_device_ctx) {
    video->codec->hw_device_ctx = av_buffer_ref(video->hw_device_ctx);
    if (!video->codec->hw_device_ctx) {
      fprintf(stderr, "video: failed to reference hw device context\n");
      goto fail;
    }
    video->codec->get_format = select_hw_format;
  }
  video->codec->pkt_timebase = stream->time_base;

  ret = avcodec_open2(video->codec, decoder, NULL);
  if (ret < 0) {
    log_av("avcodec_open2", ret);
    goto fail;
  }

  video->pkt = av_packet_alloc();
  if (!video->pkt) {
    fprintf(stderr, "video: failed to allocate packet\n");
    goto fail;
  }

  video->default_duration = 1.0 / 30.0;
  if (video->codec->framerate.num > 0 && video->codec->framerate.den > 0) {
    double fps = av_q2d(video->codec->framerate);

    if (fps > 0.0)
      video->default_duration = 1.0 / fps;
  }

  {
    int sar_num = video->codec->sample_aspect_ratio.num;
    int sar_den = video->codec->sample_aspect_ratio.den;
    double width = video->codec->width > 0 ? video->codec->width : 1.0;
    double height = video->codec->height > 0 ? video->codec->height : 1.0;

    if (sar_num <= 0 || sar_den <= 0) {
      sar_num = 1;
      sar_den = 1;
    }
    video->aspect = (width * sar_num) / (height * sar_den);
  }

  return video;

fail:
  video_close(video);
  return NULL;
}

static double compute_pts(struct Video *video, const AVFrame *frame)
{
  double pts;

  if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
    pts = frame->best_effort_timestamp * video->time_base - video->start_time;
  } else if (video->have_last_pts) {
    pts = video->last_pts + video->default_duration;
  } else {
    pts = 0.0;
  }

  if (pts < 0.0)
    pts = 0.0;

  video->last_pts = pts;
  video->have_last_pts = 1;
  return pts;
}

static int map_dmabuf_frame(struct Video *video, AVFrame *hw,
    struct VideoFrame *out)
{
  AVFrame *drm;
  AVDRMFrameDescriptor *desc;
  AVDRMLayerDescriptor *layer;
  struct VideoFrameOwner *owner;
  uint32_t format;
  int plane_count;
  int plane_index;
  int ret;
  int i;
  int j;

  drm = av_frame_alloc();
  if (!drm) {
    fprintf(stderr, "video: failed to allocate DRM frame\n");
    return -1;
  }

  drm->format = AV_PIX_FMT_DRM_PRIME;
  ret = av_hwframe_map(drm, hw, AV_HWFRAME_MAP_READ);
  if (ret < 0) {
    log_av("av_hwframe_map", ret);
    av_frame_free(&drm);
    return -1;
  }

  desc = (AVDRMFrameDescriptor *)drm->data[0];
  if (!desc || desc->nb_layers < 1 || desc->nb_objects < 1) {
    fprintf(stderr, "video: invalid DRM frame descriptor\n");
    av_frame_free(&drm);
    return -1;
  }

  plane_count = 0;
  for (i = 0; i < desc->nb_layers; i++) {
    layer = &desc->layers[i];
    if (layer->nb_planes < 1 ||
        plane_count + layer->nb_planes > VIDEO_MAX_PLANES) {
      fprintf(stderr, "video: invalid DRM plane count %d\n",
          layer->nb_planes);
      av_frame_free(&drm);
      return -1;
    }
    plane_count += layer->nb_planes;
  }

  format = desc->layers[0].format;
  if (desc->nb_layers == 2 &&
      desc->layers[0].format == DRM_FORMAT_R8 &&
      desc->layers[1].format == DRM_FORMAT_GR88)
    format = DRM_FORMAT_NV12;

  if (format != DRM_FORMAT_NV12 || plane_count != 2) {
    fprintf(stderr,
        "video: unsupported DRM format=0x%08x planes=%d (expected NV12)\n",
        format, plane_count);
    av_frame_free(&drm);
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    av_frame_free(&drm);
    return -1;
  }
  owner->hw = hw;
  owner->frame = drm;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_DMABUF;
  out->width = hw->width;
  out->height = hw->height;
  out->pts = compute_pts(video, hw);
  out->colorspace = frame_colorspace(hw, hw->height);
  out->color_range = frame_color_range(hw);
  out->u.dmabuf.format = format;
  out->u.dmabuf.nb_planes = plane_count;
  out->owner = owner;

  plane_index = 0;
  for (i = 0; i < desc->nb_layers; i++) {
    layer = &desc->layers[i];
    for (j = 0; j < layer->nb_planes; j++) {
      AVDRMPlaneDescriptor *plane = &layer->planes[j];
      AVDRMObjectDescriptor *object;

      if (plane->object_index < 0 ||
          plane->object_index >= desc->nb_objects) {
        fprintf(stderr, "video: invalid DRM object index %d\n",
            plane->object_index);
        free(owner);
        av_frame_free(&drm);
        memset(out, 0, sizeof(*out));
        return -1;
      }

      object = &desc->objects[plane->object_index];
      out->u.dmabuf.planes[plane_index].fd = object->fd;
      out->u.dmabuf.planes[plane_index].offset = (uint32_t)plane->offset;
      out->u.dmabuf.planes[plane_index].pitch = (uint32_t)plane->pitch;
      out->u.dmabuf.planes[plane_index].modifier = object->format_modifier;
      plane_index++;
    }
  }

  return 0;
}

static int map_cuda_frame(struct Video *video, AVFrame *hw,
    struct VideoFrame *out)
{
  AVHWDeviceContext *device;
  AVCUDADeviceContext *cuda;
  struct VideoFrameOwner *owner;

  if (!video->hw_device_ctx || !video->hw_device_ctx->data) {
    fprintf(stderr, "video: missing CUDA device context\n");
    return -1;
  }
  if (hw->format != AV_PIX_FMT_CUDA) {
    fprintf(stderr, "video: unexpected CUDA frame format %s\n",
        av_get_pix_fmt_name(hw->format));
    return -1;
  }
  if (hw->width <= 0 || hw->height <= 0 ||
      (hw->width % 2) != 0 || (hw->height % 2) != 0 ||
      !hw->data[0] || !hw->data[1] ||
      hw->linesize[0] <= 0 || hw->linesize[1] <= 0) {
    fprintf(stderr, "video: invalid CUDA NV12 frame %dx%d\n",
        hw->width, hw->height);
    return -1;
  }

  device = (AVHWDeviceContext *)video->hw_device_ctx->data;
  if (device->type != AV_HWDEVICE_TYPE_CUDA || !device->hwctx) {
    fprintf(stderr, "video: CUDA device context has unexpected type\n");
    return -1;
  }
  cuda = (AVCUDADeviceContext *)device->hwctx;
  if (!cuda->cuda_ctx) {
    fprintf(stderr, "video: CUDA device context has no CUDA context\n");
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    return -1;
  }
  owner->hw = hw;
  owner->frame = NULL;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_CUDA;
  out->width = hw->width;
  out->height = hw->height;
  out->pts = compute_pts(video, hw);
  out->colorspace = frame_colorspace(hw, hw->height);
  out->color_range = frame_color_range(hw);
  out->u.cuda.data[0] = (uintptr_t)hw->data[0];
  out->u.cuda.data[1] = (uintptr_t)hw->data[1];
  out->u.cuda.linesize[0] = hw->linesize[0];
  out->u.cuda.linesize[1] = hw->linesize[1];
  out->u.cuda.cuda_context = (void *)cuda->cuda_ctx;
  out->owner = owner;
  return 0;
}

static int map_cpu_frame(struct Video *video, AVFrame *decoded,
    struct VideoFrame *out)
{
  AVFrame *cpu = NULL;
  struct VideoFrameOwner *owner;
  int ret;

  if (video->backend == DECODE_VAAPI || video->backend == DECODE_CUDA) {
    if (decoded->format != (video->backend == DECODE_VAAPI
            ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_CUDA)) {
      fprintf(stderr, "video: unexpected decoded pixel format %s\n",
          av_get_pix_fmt_name(decoded->format));
      return -1;
    }

    cpu = av_frame_alloc();
    if (!cpu) {
      fprintf(stderr, "video: out of memory\n");
      return -1;
    }
    ret = av_hwframe_transfer_data(cpu, decoded, 0);
    if (ret < 0) {
      log_av("av_hwframe_transfer_data", ret);
      av_frame_free(&cpu);
      return -1;
    }
    ret = av_frame_copy_props(cpu, decoded);
    if (ret < 0) {
      log_av("av_frame_copy_props", ret);
      av_frame_free(&cpu);
      return -1;
    }
  } else if (decoded->format == AV_PIX_FMT_NV12) {
    cpu = decoded;
  } else {
    cpu = av_frame_alloc();
    if (!cpu) {
      fprintf(stderr, "video: out of memory\n");
      return -1;
    }
    cpu->format = AV_PIX_FMT_NV12;
    cpu->width = decoded->width;
    cpu->height = decoded->height;
    ret = av_frame_get_buffer(cpu, 32);
    if (ret < 0) {
      log_av("av_frame_get_buffer", ret);
      av_frame_free(&cpu);
      return -1;
    }
    video->sws = sws_getCachedContext(video->sws,
        decoded->width, decoded->height, decoded->format,
        decoded->width, decoded->height, AV_PIX_FMT_NV12,
        SWS_BILINEAR, NULL, NULL, NULL);
    if (!video->sws) {
      fprintf(stderr, "video: sws_getCachedContext failed\n");
      av_frame_free(&cpu);
      return -1;
    }
    sws_scale(video->sws, (const uint8_t * const *)decoded->data,
        decoded->linesize, 0, decoded->height, cpu->data, cpu->linesize);
    ret = av_frame_copy_props(cpu, decoded);
    if (ret < 0) {
      log_av("av_frame_copy_props", ret);
      av_frame_free(&cpu);
      return -1;
    }
  }

  if (cpu->format != AV_PIX_FMT_NV12 || !cpu->data[0] || !cpu->data[1]) {
    fprintf(stderr, "video: CPU transfer did not produce NV12 (got %s)\n",
        av_get_pix_fmt_name(cpu->format));
    if (cpu != decoded)
      av_frame_free(&cpu);
    return -1;
  }

  owner = malloc(sizeof(*owner));
  if (!owner) {
    fprintf(stderr, "video: out of memory\n");
    if (cpu != decoded)
      av_frame_free(&cpu);
    return -1;
  }
  owner->hw = cpu != decoded ? decoded : NULL;
  owner->frame = cpu;

  memset(out, 0, sizeof(*out));
  out->kind = VIDEO_FRAME_CPU_NV12;
  out->width = decoded->width;
  out->height = decoded->height;
  out->pts = compute_pts(video, decoded);
  out->colorspace = frame_colorspace(decoded, decoded->height);
  out->color_range = frame_color_range(decoded);
  out->u.cpu.data[0] = cpu->data[0];
  out->u.cpu.data[1] = cpu->data[1];
  out->u.cpu.linesize[0] = cpu->linesize[0];
  out->u.cpu.linesize[1] = cpu->linesize[1];
  out->owner = owner;
  return 0;
}

int video_next_frame(struct Video *video, struct VideoFrame *frame)
{
  AVFrame *decoded;
  int ret;

  if (!video || !frame) {
    fprintf(stderr, "video: invalid argument\n");
    return -1;
  }

  decoded = av_frame_alloc();
  if (!decoded) {
    fprintf(stderr, "video: out of memory\n");
    return -1;
  }

  for (;;) {
    ret = avcodec_receive_frame(video->codec, decoded);
    if (ret == 0) {
      int map_ret;

      if (video->backend == DECODE_VAAPI && !video->cpu_transfer)
        map_ret = map_dmabuf_frame(video, decoded, frame);
      else if (video->backend == DECODE_CUDA && !video->cpu_transfer)
        map_ret = map_cuda_frame(video, decoded, frame);
      else
        map_ret = map_cpu_frame(video, decoded, frame);

      if (map_ret != 0) {
        av_frame_free(&decoded);
        return -1;
      }
      return 0;
    }

    if (ret == AVERROR_EOF) {
      av_frame_free(&decoded);
      return 1;
    }

    if (ret != AVERROR(EAGAIN)) {
      log_av("avcodec_receive_frame", ret);
      av_frame_free(&decoded);
      return -1;
    }

    if (video->pkt_pending) {
      ret = avcodec_send_packet(video->codec, video->pkt);
      if (ret == 0) {
        video->pkt_pending = 0;
        av_packet_unref(video->pkt);
        continue;
      }
      if (ret == AVERROR(EAGAIN)) {
        fprintf(stderr, "video: decoder stalled sending packet\n");
        av_frame_free(&decoded);
        return -1;
      }
      log_av("avcodec_send_packet", ret);
      av_frame_free(&decoded);
      return -1;
    }

    if (video->demux_eof) {
      if (video->drain_sent) {
        av_frame_free(&decoded);
        return 1;
      }

      ret = avcodec_send_packet(video->codec, NULL);
      if (ret == 0 || ret == AVERROR_EOF) {
        video->drain_sent = 1;
        continue;
      }
      if (ret == AVERROR(EAGAIN)) {
        fprintf(stderr, "video: decoder stalled during flush\n");
        av_frame_free(&decoded);
        return -1;
      }
      log_av("avcodec_send_packet(NULL)", ret);
      av_frame_free(&decoded);
      return -1;
    }

    for (;;) {
      av_packet_unref(video->pkt);
      ret = av_read_frame(video->fmt, video->pkt);
      if (ret == AVERROR_EOF) {
        video->demux_eof = 1;
        break;
      }
      if (ret < 0) {
        log_av("av_read_frame", ret);
        av_frame_free(&decoded);
        return -1;
      }
      if (video->pkt->stream_index == video->stream_index) {
        video->pkt_pending = 1;
        break;
      }
      av_packet_unref(video->pkt);
    }
  }
}

int video_rewind(struct Video *video)
{
  int ret;

  if (!video) {
    fprintf(stderr, "video: invalid argument\n");
    return -1;
  }

  ret = av_seek_frame(video->fmt, video->stream_index, video->start_ts,
      AVSEEK_FLAG_BACKWARD);
  if (ret < 0) {
    log_av("av_seek_frame", ret);
    return -1;
  }

  avcodec_flush_buffers(video->codec);
  av_packet_unref(video->pkt);

  video->pkt_pending = 0;
  video->demux_eof = 0;
  video->drain_sent = 0;
  video->last_pts = 0.0;
  video->have_last_pts = 0;

  return 0;
}

void video_frame_release(struct VideoFrame *frame)
{
  struct VideoFrameOwner *owner;

  if (!frame)
    return;

  owner = frame->owner;
  if (owner) {
    av_frame_free(&owner->frame);
    av_frame_free(&owner->hw);
    free(owner);
  }
  memset(frame, 0, sizeof(*frame));
}

void video_close(struct Video *video)
{
  if (!video)
    return;

  if (video->sws)
    sws_freeContext(video->sws);
  av_packet_free(&video->pkt);
  avcodec_free_context(&video->codec);
  av_buffer_unref(&video->hw_device_ctx);
  avformat_close_input(&video->fmt);
  free(video);
}

double video_aspect(const struct Video *video)
{
  if (!video || video->aspect <= 0.0)
    return 1.0;
  return video->aspect;
}
