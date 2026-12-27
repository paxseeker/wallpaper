#include "ipc.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_set_request_roundtrip(void)
{
  struct IpcRequest in = {0};
  struct IpcRequest out = {0};
  uint8_t *buf = NULL;
  size_t len = 0;

  in.opcode = IPC_OP_SET;
  in.flags = 0;
  in.gpu = "nvidia";
  in.video_path = "/tmp/a b.mp4";
  in.outputs = (char *[]){"DP-1", "HDMI-A-1"};
  in.output_count = 2;

  assert(ipc_encode_request(&in, &buf, &len) == 0);
  assert(buf != NULL && len > 0);
  assert(ipc_decode_request(buf, len, &out) == 0);
  assert(out.opcode == IPC_OP_SET && out.flags == 0);
  assert(strcmp(out.gpu, "nvidia") == 0);
  assert(strcmp(out.video_path, "/tmp/a b.mp4") == 0);
  assert(out.output_count == 2);
  assert(strcmp(out.outputs[0], "DP-1") == 0);
  assert(strcmp(out.outputs[1], "HDMI-A-1") == 0);

  free(buf);
  ipc_request_free(&out);
}

static void test_clear_and_list_requests(void)
{
  struct IpcRequest clear = {0};
  struct IpcRequest decoded = {0};
  uint8_t *buf = NULL;
  size_t len = 0;

  clear.opcode = IPC_OP_CLEAR;
  clear.flags = IPC_FLAG_ALL_OUTPUTS;
  assert(ipc_encode_request(&clear, &buf, &len) == 0);
  assert(ipc_decode_request(buf, len, &decoded) == 0);
  assert(decoded.opcode == IPC_OP_CLEAR);
  assert(decoded.flags == IPC_FLAG_ALL_OUTPUTS);
  assert(decoded.output_count == 0);
  free(buf);
  ipc_request_free(&decoded);

  clear.opcode = IPC_OP_LIST;
  clear.flags = 0;
  buf = NULL;
  len = 0;
  assert(ipc_encode_request(&clear, &buf, &len) == 0);
  assert(ipc_decode_request(buf, len, &decoded) == 0);
  assert(decoded.opcode == IPC_OP_LIST);
  free(buf);
  ipc_request_free(&decoded);
}

static void test_response_roundtrip(void)
{
  struct IpcResponse in = {0};
  struct IpcResponse out = {0};
  struct IpcOutputInfo list[2] = {0};
  struct IpcSetResult assigned[1] = {0};
  uint8_t *buf = NULL;
  size_t len = 0;

  in.opcode = IPC_OP_LIST;
  in.status = IPC_STATUS_OK;
  in.message = "outputs";
  list[0].name = "DP-1";
  list[0].assigned = 1;
  list[0].video_path = "/tmp/video.mp4";
  list[0].playback_id = 7;
  list[0].shared_count = 2;
  list[0].decode_desc = "decode=intel backend=vaapi device=/dev/dri/renderD128 transfer=dmabuf";
  list[1].name = "HDMI-A-1";
  list[1].assigned = 0;
  list[1].video_path = "";
  list[1].decode_desc = "";
  in.list = list;
  in.list_count = 2;
  assert(ipc_encode_response(&in, &buf, &len) == 0);
  assert(ipc_decode_response(buf, len, &out) == 0);
  assert(out.opcode == IPC_OP_LIST);
  assert(out.status == IPC_STATUS_OK);
  assert(strcmp(out.message, "outputs") == 0);
  assert(out.list_count == 2);
  assert(strcmp(out.list[0].name, "DP-1") == 0);
  assert(out.list[0].assigned == 1);
  assert(strcmp(out.list[0].video_path, "/tmp/video.mp4") == 0);
  assert(out.list[0].playback_id == 7);
  assert(out.list[0].shared_count == 2);
  assert(strcmp(out.list[0].decode_desc,
      "decode=intel backend=vaapi device=/dev/dri/renderD128 transfer=dmabuf") == 0);
  assert(strcmp(out.list[1].name, "HDMI-A-1") == 0);
  assert(out.list[1].assigned == 0);
  free(buf);
  ipc_response_free(&out);

  memset(&in, 0, sizeof(in));
  memset(&out, 0, sizeof(out));
  assigned[0].output = "DP-1";
  assigned[0].playback_id = 42;
  in.opcode = IPC_OP_SET;
  in.status = IPC_STATUS_OK;
  in.message = "assigned 1 output(s)";
  in.assigned = assigned;
  in.assigned_count = 1;
  buf = NULL;
  len = 0;
  assert(ipc_encode_response(&in, &buf, &len) == 0);
  assert(ipc_decode_response(buf, len, &out) == 0);
  assert(out.opcode == IPC_OP_SET);
  assert(out.assigned_count == 1);
  assert(strcmp(out.assigned[0].output, "DP-1") == 0);
  assert(out.assigned[0].playback_id == 42);
  free(buf);
  ipc_response_free(&out);
}

static void test_encoded_request_malformed(void)
{
  struct IpcRequest in = {0};
  struct IpcRequest out = {0};
  uint8_t *buf = NULL;
  size_t len = 0;
  uint8_t *copy;

  in.opcode = IPC_OP_SET;
  in.gpu = "auto";
  in.video_path = "/tmp/v.mp4";
  assert(ipc_encode_request(&in, &buf, &len) == 0);

  assert(ipc_decode_request(NULL, 0, &out) == -1);
  assert(ipc_decode_request(buf, 0, &out) == -1);
  assert(ipc_decode_request(buf, len - 1, &out) == -1);
  ipc_request_free(&out);

  copy = malloc(len);
  assert(copy != NULL);
  memcpy(copy, buf, len);
  copy[1] ^= 0x01;
  assert(ipc_decode_request(copy, len, &out) == -1);
  ipc_request_free(&out);

  memcpy(copy, buf, len);
  copy[3] = 99;
  assert(ipc_decode_request(copy, len, &out) == -1);
  ipc_request_free(&out);

  memcpy(copy, buf, len);
  copy[7] |= 0x02;
  assert(ipc_decode_request(copy, len, &out) == -1);
  ipc_request_free(&out);

  memcpy(copy, buf, len);
  ipc_write_be32(copy + 8, 0xffffffffu);
  assert(ipc_decode_request(copy, len, &out) == -1);
  ipc_request_free(&out);

  {
    uint8_t *trailing = malloc(len + 1);
    assert(trailing != NULL);
    memcpy(trailing, buf, len);
    trailing[len] = 0;
    assert(ipc_decode_request(trailing, len + 1, &out) == -1);
    ipc_request_free(&out);
    free(trailing);
  }

  free(copy);
  free(buf);

  {
    char *outputs[65];
    for (int i = 0; i < 65; i++)
      outputs[i] = "OUT";
    in.outputs = outputs;
    in.output_count = 65;
    buf = NULL;
    len = 0;
    assert(ipc_encode_request(&in, &buf, &len) == -1);
    free(buf);
  }
}

static void test_encoded_response_malformed(void)
{
  struct IpcResponse in = {0};
  struct IpcResponse out = {0};
  struct IpcOutputInfo info = {0};
  uint8_t *buf = NULL;
  size_t len = 0;
  uint8_t *copy;

  info.name = "DP-1";
  info.assigned = 0;
  info.video_path = "";
  info.decode_desc = "";
  in.opcode = IPC_OP_LIST;
  in.status = IPC_STATUS_OK;
  in.message = "ok";
  in.list = &info;
  in.list_count = 1;
  assert(ipc_encode_response(&in, &buf, &len) == 0);

  assert(ipc_decode_response(NULL, 0, &out) == -1);
  assert(ipc_decode_response(buf, 0, &out) == -1);
  assert(ipc_decode_response(buf, len - 1, &out) == -1);
  ipc_response_free(&out);

  copy = malloc(len);
  assert(copy != NULL);

  memcpy(copy, buf, len);
  copy[1] ^= 0x01;
  assert(ipc_decode_response(copy, len, &out) == -1);
  ipc_response_free(&out);

  memcpy(copy, buf, len);
  ipc_write_be32(copy + 4, 99);
  assert(ipc_decode_response(copy, len, &out) == -1);
  ipc_response_free(&out);

  memcpy(copy, buf, len);
  ipc_write_be32(copy + 8, 0xffffffffu);
  assert(ipc_decode_response(copy, len, &out) == -1);
  ipc_response_free(&out);

  {
    uint8_t *trailing = malloc(len + 1);
    assert(trailing != NULL);
    memcpy(trailing, buf, len);
    trailing[len] = 0;
    assert(ipc_decode_response(trailing, len + 1, &out) == -1);
    ipc_response_free(&out);
    free(trailing);
  }

  free(copy);
  free(buf);
}

int main(void)
{
  test_set_request_roundtrip();
  test_clear_and_list_requests();
  test_response_roundtrip();
  test_encoded_request_malformed();
  test_encoded_response_malformed();
  printf("ipc tests passed\n");
  return 0;
}
