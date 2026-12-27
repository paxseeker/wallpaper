#ifndef WALLPAPER_IPC_H
#define WALLPAPER_IPC_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define IPC_PROTOCOL_VERSION 1u
#define IPC_FLAG_ALL_OUTPUTS 1u
#define IPC_MAX_FRAME (1024u * 1024u)
#define IPC_MAX_STRING PATH_MAX
#define IPC_MAX_OUTPUTS 64u
#define IPC_MAX_CLIENTS 32u

enum IpcOpcode {
  IPC_OP_SET = 1,
  IPC_OP_CLEAR = 2,
  IPC_OP_LIST = 3,
};

enum IpcStatus {
  IPC_STATUS_OK = 0,
  IPC_STATUS_ERROR = 1,
  IPC_STATUS_INVALID = 2,
  IPC_STATUS_BUSY = 3,
  IPC_STATUS_NOT_FOUND = 4,
};

struct IpcRequest {
  uint16_t opcode;
  uint32_t flags;
  char *gpu;
  char *video_path;
  char **outputs;
  uint32_t output_count;
};

struct IpcOutputInfo {
  char *name;
  int assigned;
  char *video_path;
  uint32_t playback_id;
  uint32_t shared_count;
  char *decode_desc;
};

struct IpcSetResult {
  char *output;
  uint32_t playback_id;
};

struct IpcResponse {
  uint16_t opcode;
  int32_t status;
  char *message;
  struct IpcSetResult *assigned;
  uint32_t assigned_count;
  struct IpcOutputInfo *list;
  uint32_t list_count;
};

int ipc_encode_request(const struct IpcRequest *req, uint8_t **buf,
    size_t *len);
int ipc_decode_request(const uint8_t *buf, size_t len,
    struct IpcRequest *out);
int ipc_encode_response(const struct IpcResponse *resp, uint8_t **buf,
    size_t *len);
int ipc_decode_response(const uint8_t *buf, size_t len,
    struct IpcResponse *out);
void ipc_request_free(struct IpcRequest *req);
void ipc_response_free(struct IpcResponse *resp);

uint32_t ipc_read_be32(const uint8_t *p);
void ipc_write_be32(uint8_t *p, uint32_t v);

#endif
