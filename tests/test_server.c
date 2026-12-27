#include "server.h"
#include "ipc.h"

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct TestCtx {
  int calls;
  int deferred;
  uint64_t pending_id;
  uint16_t last_opcode;
};

static int test_handler(void *data, uint64_t client_id,
    const struct IpcRequest *request, struct IpcResponse *response)
{
  struct TestCtx *ctx = data;

  ctx->calls++;
  ctx->last_opcode = request->opcode;
  if (ctx->deferred) {
    ctx->pending_id = client_id;
    return 1;
  }
  response->opcode = request->opcode;
  response->status = IPC_STATUS_OK;
  response->message = strdup("ok");
  return response->message ? 0 : -1;
}

static int pump_server(struct IpcServer *server, int timeout_ms)
{
  struct pollfd pfds[1 + IPC_MAX_CLIENTS];
  int fds[IPC_MAX_CLIENTS];
  int count = server_client_count(server);
  int n = 1;
  int i;
  int ret;

  pfds[0].fd = server_listen_fd(server);
  pfds[0].events = POLLIN;
  pfds[0].revents = 0;
  for (i = 0; i < count; i++) {
    fds[i] = server_client_fd(server, i);
    pfds[n].fd = fds[i];
    pfds[n].events = server_client_events(server, i);
    pfds[n].revents = 0;
    n++;
  }
  ret = poll(pfds, n, timeout_ms);
  if (ret <= 0)
    return ret;
  if (pfds[0].revents & POLLIN)
    server_accept(server);
  for (i = 0; i < count; i++) {
    if (pfds[1 + i].revents)
      server_client_ready(server, fds[i], pfds[1 + i].revents);
  }
  return ret;
}

static int connect_client(const char *socket_path)
{
  struct sockaddr_un addr;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);

  assert(fd >= 0);
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  assert(strlen(socket_path) < sizeof(addr.sun_path));
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
  assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  return fd;
}

static int write_all(int fd, const uint8_t *buf, size_t len)
{
  size_t off = 0;

  while (off < len) {
    ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);

    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    return -1;
  }
  return 0;
}

static void send_request(int fd, const struct IpcRequest *request)
{
  uint8_t *payload = NULL;
  size_t payload_len = 0;
  uint8_t header[4];

  assert(ipc_encode_request(request, &payload, &payload_len) == 0);
  ipc_write_be32(header, (uint32_t)payload_len);
  assert(write_all(fd, header, 4) == 0);
  assert(write_all(fd, payload, payload_len) == 0);
  free(payload);
}

static int read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms)
{
  size_t have = 0;

  while (have < len) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    ssize_t n;
    int ret = poll(&pfd, 1, timeout_ms);

    if (ret < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (ret == 0)
      return -2;
    if (pfd.revents & (POLLERR | POLLNVAL))
      return -1;
    n = recv(fd, buf + have, len - have, 0);
    if (n > 0) {
      have += (size_t)n;
      continue;
    }
    if (n == 0)
      return -1;
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
      continue;
    return -1;
  }
  return 0;
}

static int recv_response(int fd, struct IpcResponse *response)
{
  uint8_t header[4];
  uint8_t *payload;
  uint32_t len;
  int rc;

  if (read_exact(fd, header, 4, 1000) != 0)
    return -1;
  len = ipc_read_be32(header);
  if (len == 0 || len > IPC_MAX_FRAME)
    return -1;
  payload = malloc(len);
  if (!payload)
    return -1;
  rc = read_exact(fd, payload, len, 1000);
  if (rc != 0) {
    free(payload);
    return -1;
  }
  rc = ipc_decode_response(payload, len, response);
  free(payload);
  return rc;
}

static void accept_one(struct IpcServer *server)
{
  assert(pump_server(server, 500) > 0);
  assert(server_client_count(server) == 1);
}

int main(void)
{
  char tmpl[] = "/tmp/wallpaper-server-XXXXXX";
  char dir[512];
  char socket_path[512];
  struct TestCtx ctx = {0};
  struct IpcServer *server;
  struct IpcRequest request = {0};
  struct IpcResponse response = {0};
  struct stat st;
  int fd;
  int calls_before;
  uint8_t header[4];
  char byte;

  assert(mkdtemp(tmpl) != NULL);
  snprintf(dir, sizeof(dir), "%s", tmpl);
  snprintf(socket_path, sizeof(socket_path), "%s/daemon-test.sock", dir);

  server = server_create(socket_path, test_handler, &ctx);
  assert(server != NULL);
  assert(stat(socket_path, &st) == 0);
  assert(S_ISSOCK(st.st_mode));
  assert((st.st_mode & 0777) == 0600);

  /* Synchronous request/response. */
  fd = connect_client(socket_path);
  accept_one(server);
  request.opcode = IPC_OP_LIST;
  send_request(fd, &request);
  assert(pump_server(server, 500) > 0);
  assert(server_client_count(server) == 0);
  assert(recv_response(fd, &response) == 0);
  assert(response.opcode == IPC_OP_LIST);
  assert(response.status == IPC_STATUS_OK);
  assert(response.message && strcmp(response.message, "ok") == 0);
  assert(response.list_count == 0);
  ipc_response_free(&response);
  close(fd);
  assert(ctx.calls >= 1);
  assert(ctx.last_opcode == IPC_OP_LIST);

  /* Deferred response. */
  ctx.deferred = 1;
  ctx.pending_id = 0;
  fd = connect_client(socket_path);
  accept_one(server);
  send_request(fd, &request);
  assert(pump_server(server, 500) > 0);
  assert(server_client_count(server) == 1);
  assert(ctx.pending_id != 0);
  {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 50) == 0);
  }
  memset(&response, 0, sizeof(response));
  response.opcode = IPC_OP_LIST;
  response.status = IPC_STATUS_OK;
  response.message = strdup("deferred");
  assert(server_respond(server, ctx.pending_id, &response) == 0);
  ipc_response_free(&response);
  if (pump_server(server, 100) > 0) {
    /* Flush any partial write. */
  }
  assert(server_client_count(server) == 0);
  memset(&response, 0, sizeof(response));
  assert(recv_response(fd, &response) == 0);
  assert(response.opcode == IPC_OP_LIST);
  assert(response.status == IPC_STATUS_OK);
  assert(response.message && strcmp(response.message, "deferred") == 0);
  ipc_response_free(&response);
  close(fd);
  ctx.deferred = 0;

  /* Malformed oversized frame closes the connection. */
  fd = connect_client(socket_path);
  accept_one(server);
  ipc_write_be32(header, IPC_MAX_FRAME + 1);
  assert(write_all(fd, header, 4) == 0);
  assert(pump_server(server, 500) > 0);
  assert(server_client_count(server) == 0);
  {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    ssize_t n;
    int ret = poll(&pfd, 1, 500);

    assert(ret > 0);
    n = recv(fd, &byte, 1, 0);
    assert(n == 0 || n > 0);
  }
  close(fd);

  /* Truncated payload closes the connection. */
  {
    struct IpcRequest list_req = {0};
    uint8_t *payload = NULL;
    size_t payload_len = 0;

    list_req.opcode = IPC_OP_LIST;
    assert(ipc_encode_request(&list_req, &payload, &payload_len) == 0);
    fd = connect_client(socket_path);
    accept_one(server);
    ipc_write_be32(header, (uint32_t)(payload_len + 10));
    assert(write_all(fd, header, 4) == 0);
    assert(write_all(fd, payload, payload_len) == 0);
    assert(shutdown(fd, SHUT_WR) == 0);
    free(payload);
    assert(pump_server(server, 500) > 0);
    assert(server_client_count(server) == 0);
    close(fd);
  }

  /* Unknown version returns an invalid-request error and closes. */
  {
    uint8_t *payload = NULL;
    size_t payload_len = 0;

    request.opcode = IPC_OP_LIST;
    assert(ipc_encode_request(&request, &payload, &payload_len) == 0);
    payload[1] ^= 0x01;
    fd = connect_client(socket_path);
    accept_one(server);
    ipc_write_be32(header, (uint32_t)payload_len);
    assert(write_all(fd, header, 4) == 0);
    assert(write_all(fd, payload, payload_len) == 0);
    free(payload);
    assert(pump_server(server, 500) > 0);
    assert(server_client_count(server) == 0);
    memset(&response, 0, sizeof(response));
    assert(recv_response(fd, &response) == 0);
    assert(response.opcode == IPC_OP_LIST);
    assert(response.status == IPC_STATUS_INVALID);
    ipc_response_free(&response);
    close(fd);
  }

  /* Server remains usable after malformed input. */
  calls_before = ctx.calls;
  fd = connect_client(socket_path);
  accept_one(server);
  request.opcode = IPC_OP_LIST;
  send_request(fd, &request);
  assert(pump_server(server, 500) > 0);
  assert(server_client_count(server) == 0);
  memset(&response, 0, sizeof(response));
  assert(recv_response(fd, &response) == 0);
  assert(response.opcode == IPC_OP_LIST);
  assert(response.status == IPC_STATUS_OK);
  ipc_response_free(&response);
  close(fd);
  assert(ctx.calls == calls_before + 1);

  server_destroy(server);
  assert(access(socket_path, F_OK) != 0 && errno == ENOENT);
  assert(rmdir(dir) == 0);
  printf("server tests passed\n");
  return 0;
}
