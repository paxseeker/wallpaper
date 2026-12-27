#include "ipc.h"

#include <stdlib.h>
#include <string.h>

struct IpcWriter {
  uint8_t *data;
  size_t len;
  size_t cap;
  int failed;
};

struct IpcReader {
  const uint8_t *data;
  size_t len;
  size_t pos;
  int failed;
};

uint32_t ipc_read_be32(const uint8_t *p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
      ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void ipc_write_be32(uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static uint16_t read_be16(const uint8_t *p)
{
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void write_be16(uint8_t *p, uint16_t v)
{
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static void writer_init(struct IpcWriter *w)
{
  memset(w, 0, sizeof(*w));
}

static int writer_reserve(struct IpcWriter *w, size_t extra)
{
  size_t need;
  size_t cap;
  uint8_t *data;

  if (w->failed)
    return -1;
  if (extra > IPC_MAX_FRAME || w->len > IPC_MAX_FRAME - extra) {
    w->failed = 1;
    return -1;
  }
  need = w->len + extra;
  if (need <= w->cap)
    return 0;
  cap = w->cap ? w->cap : 256;
  while (cap < need)
    cap *= 2;
  if (cap > IPC_MAX_FRAME)
    cap = IPC_MAX_FRAME;
  data = realloc(w->data, cap);
  if (!data) {
    w->failed = 1;
    return -1;
  }
  w->data = data;
  w->cap = cap;
  return 0;
}

static void writer_u16(struct IpcWriter *w, uint16_t v)
{
  if (writer_reserve(w, 2) < 0)
    return;
  write_be16(w->data + w->len, v);
  w->len += 2;
}

static void writer_u32(struct IpcWriter *w, uint32_t v)
{
  if (writer_reserve(w, 4) < 0)
    return;
  ipc_write_be32(w->data + w->len, v);
  w->len += 4;
}

static void writer_string(struct IpcWriter *w, const char *s)
{
  size_t len;

  if (!s)
    s = "";
  len = strlen(s);
  if (len > IPC_MAX_STRING) {
    w->failed = 1;
    return;
  }
  writer_u32(w, (uint32_t)len);
  if (writer_reserve(w, len) < 0)
    return;
  memcpy(w->data + w->len, s, len);
  w->len += len;
}

static int writer_finish(struct IpcWriter *w, uint8_t **buf, size_t *len)
{
  if (w->failed) {
    free(w->data);
    w->data = NULL;
    return -1;
  }
  if (w->len == 0) {
    free(w->data);
    w->data = NULL;
    return -1;
  }
  *buf = w->data;
  *len = w->len;
  w->data = NULL;
  return 0;
}

static void reader_init(struct IpcReader *r, const uint8_t *buf, size_t len)
{
  r->data = buf;
  r->len = len;
  r->pos = 0;
  r->failed = 0;
}

static int reader_take(struct IpcReader *r, size_t n, const uint8_t **out)
{
  if (r->failed || n > r->len - r->pos) {
    r->failed = 1;
    return -1;
  }
  *out = r->data + r->pos;
  r->pos += n;
  return 0;
}

static uint16_t reader_u16(struct IpcReader *r)
{
  const uint8_t *p;

  if (reader_take(r, 2, &p) < 0)
    return 0;
  return read_be16(p);
}

static uint32_t reader_u32(struct IpcReader *r)
{
  const uint8_t *p;

  if (reader_take(r, 4, &p) < 0)
    return 0;
  return ipc_read_be32(p);
}

static char *reader_string(struct IpcReader *r)
{
  uint32_t len;
  const uint8_t *p;
  char *s;

  len = reader_u32(r);
  if (r->failed || len > IPC_MAX_STRING) {
    r->failed = 1;
    return NULL;
  }
  if (reader_take(r, len, &p) < 0)
    return NULL;
  s = malloc((size_t)len + 1);
  if (!s) {
    r->failed = 1;
    return NULL;
  }
  if (len)
    memcpy(s, p, len);
  s[len] = '\0';
  return s;
}

static int reader_done(const struct IpcReader *r)
{
  return !r->failed && r->pos == r->len;
}

void ipc_request_free(struct IpcRequest *req)
{
  uint32_t i;

  if (!req)
    return;
  free(req->gpu);
  free(req->video_path);
  if (req->outputs) {
    for (i = 0; i < req->output_count; i++)
      free(req->outputs[i]);
    free(req->outputs);
  }
  memset(req, 0, sizeof(*req));
}

void ipc_response_free(struct IpcResponse *resp)
{
  uint32_t i;

  if (!resp)
    return;
  free(resp->message);
  if (resp->assigned) {
    for (i = 0; i < resp->assigned_count; i++)
      free(resp->assigned[i].output);
    free(resp->assigned);
  }
  if (resp->list) {
    for (i = 0; i < resp->list_count; i++) {
      free(resp->list[i].name);
      free(resp->list[i].video_path);
      free(resp->list[i].decode_desc);
    }
    free(resp->list);
  }
  memset(resp, 0, sizeof(*resp));
}

static int valid_opcode(uint16_t opcode)
{
  return opcode == IPC_OP_SET || opcode == IPC_OP_CLEAR ||
      opcode == IPC_OP_LIST;
}

static int valid_status(int32_t status)
{
  return status >= IPC_STATUS_OK && status <= IPC_STATUS_NOT_FOUND;
}

static int validate_request(const struct IpcRequest *req)
{
  if (!req || !valid_opcode(req->opcode))
    return -1;
  if (req->flags & ~IPC_FLAG_ALL_OUTPUTS)
    return -1;
  if (req->output_count > IPC_MAX_OUTPUTS)
    return -1;
  if (req->output_count > 0 && !req->outputs)
    return -1;
  switch (req->opcode) {
  case IPC_OP_SET:
    if (!req->gpu || !req->video_path)
      return -1;
    if ((req->flags & IPC_FLAG_ALL_OUTPUTS) && req->output_count > 0)
      return -1;
    break;
  case IPC_OP_CLEAR:
    if ((req->flags & IPC_FLAG_ALL_OUTPUTS) && req->output_count > 0)
      return -1;
    if (!(req->flags & IPC_FLAG_ALL_OUTPUTS) && req->output_count == 0)
      return -1;
    break;
  case IPC_OP_LIST:
    if (req->flags != 0 || req->output_count != 0)
      return -1;
    break;
  default:
    return -1;
  }
  return 0;
}

int ipc_encode_request(const struct IpcRequest *req, uint8_t **buf,
    size_t *len)
{
  struct IpcWriter w;
  uint32_t i;

  if (!buf || !len)
    return -1;
  *buf = NULL;
  *len = 0;
  if (validate_request(req) < 0)
    return -1;

  writer_init(&w);
  writer_u16(&w, IPC_PROTOCOL_VERSION);
  writer_u16(&w, req->opcode);
  writer_u32(&w, req->flags);
  if (req->opcode == IPC_OP_SET) {
    writer_string(&w, req->gpu);
    writer_string(&w, req->video_path);
    writer_u32(&w, req->output_count);
  } else if (req->opcode == IPC_OP_CLEAR) {
    writer_u32(&w, req->output_count);
  }
  if (req->opcode == IPC_OP_SET || req->opcode == IPC_OP_CLEAR) {
    for (i = 0; i < req->output_count; i++) {
      if (!req->outputs[i]) {
        w.failed = 1;
        break;
      }
      writer_string(&w, req->outputs[i]);
    }
  }
  return writer_finish(&w, buf, len);
}

int ipc_decode_request(const uint8_t *buf, size_t len,
    struct IpcRequest *out)
{
  struct IpcReader r;
  uint16_t version;
  uint32_t i;

  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  if (!buf || len == 0 || len > IPC_MAX_FRAME)
    return -1;
  reader_init(&r, buf, len);
  version = reader_u16(&r);
  out->opcode = reader_u16(&r);
  out->flags = reader_u32(&r);
  if (r.failed || version != IPC_PROTOCOL_VERSION ||
      !valid_opcode(out->opcode) ||
      (out->flags & ~IPC_FLAG_ALL_OUTPUTS))
    goto fail;

  if (out->opcode == IPC_OP_SET) {
    out->gpu = reader_string(&r);
    out->video_path = reader_string(&r);
    out->output_count = reader_u32(&r);
    if (r.failed || out->output_count > IPC_MAX_OUTPUTS)
      goto fail;
    if (out->output_count > 0) {
      out->outputs = calloc(out->output_count, sizeof(*out->outputs));
      if (!out->outputs)
        goto fail;
      for (i = 0; i < out->output_count; i++) {
        out->outputs[i] = reader_string(&r);
        if (r.failed)
          goto fail;
      }
    }
    if ((out->flags & IPC_FLAG_ALL_OUTPUTS) && out->output_count > 0)
      goto fail;
  } else if (out->opcode == IPC_OP_CLEAR) {
    out->output_count = reader_u32(&r);
    if (r.failed || out->output_count > IPC_MAX_OUTPUTS ||
        ((out->flags & IPC_FLAG_ALL_OUTPUTS) && out->output_count > 0) ||
        (!(out->flags & IPC_FLAG_ALL_OUTPUTS) && out->output_count == 0))
      goto fail;
    if (out->output_count > 0) {
      out->outputs = calloc(out->output_count, sizeof(*out->outputs));
      if (!out->outputs)
        goto fail;
      for (i = 0; i < out->output_count; i++) {
        out->outputs[i] = reader_string(&r);
        if (r.failed)
          goto fail;
      }
    }
  } else if (out->opcode == IPC_OP_LIST) {
    if (out->flags != 0)
      goto fail;
  } else {
    goto fail;
  }

  if (!reader_done(&r))
    goto fail;
  return 0;

fail:
  ipc_request_free(out);
  return -1;
}

static int validate_response(const struct IpcResponse *resp)
{
  if (!resp || !valid_opcode(resp->opcode) || !valid_status(resp->status))
    return -1;
  if (resp->opcode == IPC_OP_LIST && resp->list_count > IPC_MAX_OUTPUTS)
    return -1;
  if (resp->opcode == IPC_OP_SET && resp->assigned_count > IPC_MAX_OUTPUTS)
    return -1;
  if (resp->message && strlen(resp->message) > IPC_MAX_STRING)
    return -1;
  if (resp->status != IPC_STATUS_OK) {
    if (resp->list_count != 0 || resp->assigned_count != 0)
      return -1;
    return 0;
  }
  if (resp->opcode == IPC_OP_LIST) {
    uint32_t i;

    if (resp->list_count > 0 && !resp->list)
      return -1;
    if (resp->assigned_count != 0)
      return -1;
    for (i = 0; i < resp->list_count; i++) {
      const struct IpcOutputInfo *info = &resp->list[i];

      if (!info->name || !info->video_path || !info->decode_desc)
        return -1;
      if (info->assigned != 0 && info->assigned != 1)
        return -1;
      if (!info->assigned &&
          (info->video_path[0] != '\0' || info->playback_id != 0 ||
           info->shared_count != 0 || info->decode_desc[0] != '\0'))
        return -1;
      if (strlen(info->name) > IPC_MAX_STRING ||
          strlen(info->video_path) > IPC_MAX_STRING ||
          strlen(info->decode_desc) > IPC_MAX_STRING)
        return -1;
    }
  } else if (resp->opcode == IPC_OP_SET) {
    uint32_t i;

    if (resp->assigned_count > 0 && !resp->assigned)
      return -1;
    if (resp->list_count != 0)
      return -1;
    for (i = 0; i < resp->assigned_count; i++) {
      if (!resp->assigned[i].output)
        return -1;
      if (strlen(resp->assigned[i].output) > IPC_MAX_STRING)
        return -1;
    }
  } else {
    if (resp->list_count != 0 || resp->assigned_count != 0)
      return -1;
  }
  return 0;
}

int ipc_encode_response(const struct IpcResponse *resp, uint8_t **buf,
    size_t *len)
{
  struct IpcWriter w;
  uint32_t i;

  if (!buf || !len)
    return -1;
  *buf = NULL;
  *len = 0;
  if (validate_response(resp) < 0)
    return -1;

  writer_init(&w);
  writer_u16(&w, IPC_PROTOCOL_VERSION);
  writer_u16(&w, resp->opcode);
  writer_u32(&w, (uint32_t)resp->status);
  writer_string(&w, resp->message);
  if (resp->status == IPC_STATUS_OK) {
    if (resp->opcode == IPC_OP_LIST) {
      writer_u32(&w, resp->list_count);
      for (i = 0; i < resp->list_count; i++) {
        const struct IpcOutputInfo *info = &resp->list[i];

        writer_string(&w, info->name);
        writer_u32(&w, info->assigned ? 1u : 0u);
        writer_string(&w, info->video_path);
        writer_u32(&w, info->playback_id);
        writer_u32(&w, info->shared_count);
        writer_string(&w, info->decode_desc);
      }
    } else if (resp->opcode == IPC_OP_SET) {
      writer_u32(&w, resp->assigned_count);
      for (i = 0; i < resp->assigned_count; i++) {
        writer_string(&w, resp->assigned[i].output);
        writer_u32(&w, resp->assigned[i].playback_id);
      }
    }
  }
  return writer_finish(&w, buf, len);
}

int ipc_decode_response(const uint8_t *buf, size_t len,
    struct IpcResponse *out)
{
  struct IpcReader r;
  uint16_t version;
  uint32_t raw_status;
  uint32_t i;

  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  if (!buf || len == 0 || len > IPC_MAX_FRAME)
    return -1;
  reader_init(&r, buf, len);
  version = reader_u16(&r);
  out->opcode = reader_u16(&r);
  raw_status = reader_u32(&r);
  if (r.failed || version != IPC_PROTOCOL_VERSION ||
      !valid_opcode(out->opcode) || raw_status > IPC_STATUS_NOT_FOUND)
    goto fail;
  out->status = (int32_t)raw_status;
  out->message = reader_string(&r);
  if (r.failed)
    goto fail;

  if (out->status == IPC_STATUS_OK) {
    if (out->opcode == IPC_OP_LIST) {
      out->list_count = reader_u32(&r);
      if (r.failed || out->list_count > IPC_MAX_OUTPUTS)
        goto fail;
      if (out->list_count > 0) {
        out->list = calloc(out->list_count, sizeof(*out->list));
        if (!out->list)
          goto fail;
        for (i = 0; i < out->list_count; i++) {
          struct IpcOutputInfo *info = &out->list[i];

          info->name = reader_string(&r);
          info->assigned = (int)reader_u32(&r);
          info->video_path = reader_string(&r);
          info->playback_id = reader_u32(&r);
          info->shared_count = reader_u32(&r);
          info->decode_desc = reader_string(&r);
          if (r.failed || (info->assigned != 0 && info->assigned != 1))
            goto fail;
          if (!info->assigned &&
              (info->video_path[0] != '\0' || info->playback_id != 0 ||
               info->shared_count != 0 || info->decode_desc[0] != '\0'))
            goto fail;
        }
      }
    } else if (out->opcode == IPC_OP_SET) {
      out->assigned_count = reader_u32(&r);
      if (r.failed || out->assigned_count > IPC_MAX_OUTPUTS)
        goto fail;
      if (out->assigned_count > 0) {
        out->assigned = calloc(out->assigned_count,
            sizeof(*out->assigned));
        if (!out->assigned)
          goto fail;
        for (i = 0; i < out->assigned_count; i++) {
          out->assigned[i].output = reader_string(&r);
          out->assigned[i].playback_id = reader_u32(&r);
          if (r.failed)
            goto fail;
        }
      }
    }
  }

  if (!reader_done(&r))
    goto fail;
  return 0;

fail:
  ipc_response_free(out);
  return -1;
}
