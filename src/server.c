#define _GNU_SOURCE

#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum ClientState {
  CLIENT_READING_HEADER,
  CLIENT_READING_PAYLOAD,
  CLIENT_PENDING,
  CLIENT_WRITING_RESPONSE,
};

struct IpcClient {
  int fd;
  uint64_t id;
  enum ClientState state;
  uint8_t header[4];
  size_t header_have;
  uint8_t *payload;
  uint32_t payload_len;
  size_t payload_have;
  uint8_t *output;
  size_t output_len;
  size_t output_off;
  int close_after_write;
};

struct IpcServer {
  int listen_fd;
  char *socket_path;
  IpcRequestHandler handler;
  void *data;
  struct IpcClient *clients[IPC_MAX_CLIENTS];
  int client_count;
  uint64_t next_client_id;
};

static struct IpcClient *find_client_by_fd(struct IpcServer *server, int fd)
{
  int i;

  for (i = 0; i < server->client_count; i++) {
    if (server->clients[i]->fd == fd)
      return server->clients[i];
  }
  return NULL;
}

static struct IpcClient *find_client_by_id(struct IpcServer *server,
    uint64_t id)
{
  int i;

  for (i = 0; i < server->client_count; i++) {
    if (server->clients[i]->id == id)
      return server->clients[i];
  }
  return NULL;
}

static void close_client(struct IpcServer *server, struct IpcClient *client)
{
  int i;

  if (!server || !client)
    return;
  for (i = 0; i < server->client_count; i++) {
    if (server->clients[i] != client)
      continue;
    free(client->payload);
    free(client->output);
    if (client->fd >= 0)
      close(client->fd);
    free(client);
    server->clients[i] = server->clients[server->client_count - 1];
    server->clients[server->client_count - 1] = NULL;
    server->client_count--;
    return;
  }
}

static int queue_response(struct IpcServer *server,
    struct IpcClient *client, const struct IpcResponse *response)
{
  uint8_t *payload = NULL;
  size_t payload_len = 0;
  uint8_t *frame;
  size_t frame_len;

  (void)server;
  if (ipc_encode_response(response, &payload, &payload_len) != 0)
    return -1;
  frame_len = payload_len + 4;
  frame = malloc(frame_len);
  if (!frame) {
    free(payload);
    return -1;
  }
  ipc_write_be32(frame, (uint32_t)payload_len);
  memcpy(frame + 4, payload, payload_len);
  free(payload);

  free(client->output);
  client->output = frame;
  client->output_len = frame_len;
  client->output_off = 0;
  free(client->payload);
  client->payload = NULL;
  client->payload_len = 0;
  client->payload_have = 0;
  client->state = CLIENT_WRITING_RESPONSE;
  client->close_after_write = 1;
  return 0;
}

static int flush_client(struct IpcClient *client)
{
  while (client->output_off < client->output_len) {
    ssize_t n = send(client->fd, client->output + client->output_off,
        client->output_len - client->output_off, MSG_NOSIGNAL);

    if (n > 0) {
      client->output_off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      return 0;
    return -1;
  }
  return client->close_after_write ? 1 : 0;
}

static void reject_invalid_request(struct IpcServer *server,
    struct IpcClient *client)
{
  uint16_t opcode = 0;
  struct IpcResponse error = {0};
  int flush_ret;

  if (client->payload_len >= 4)
    opcode = (uint16_t)(((uint16_t)client->payload[2] << 8) |
        (uint16_t)client->payload[3]);
  if (opcode != IPC_OP_SET && opcode != IPC_OP_CLEAR &&
      opcode != IPC_OP_LIST) {
    close_client(server, client);
    return;
  }
  error.opcode = opcode;
  error.status = IPC_STATUS_INVALID;
  error.message = "invalid request";
  if (queue_response(server, client, &error) != 0) {
    close_client(server, client);
    return;
  }
  flush_ret = flush_client(client);
  if (flush_ret != 0)
    close_client(server, client);
}

static void handle_complete_request(struct IpcServer *server,
    struct IpcClient *client)
{
  struct IpcRequest request;
  struct IpcResponse response;
  int rc;
  int queued;
  int flush_ret;

  memset(&response, 0, sizeof(response));
  if (ipc_decode_request(client->payload, client->payload_len,
      &request) != 0) {
    reject_invalid_request(server, client);
    return;
  }
  free(client->payload);
  client->payload = NULL;
  client->payload_len = 0;
  client->payload_have = 0;

  rc = server->handler ? server->handler(server->data, client->id,
      &request, &response) : -1;
  ipc_request_free(&request);

  if (rc == 1) {
    ipc_response_free(&response);
    client->state = CLIENT_PENDING;
    return;
  }
  if (rc != 0) {
    ipc_response_free(&response);
    close_client(server, client);
    return;
  }

  queued = queue_response(server, client, &response);
  ipc_response_free(&response);
  if (queued != 0) {
    close_client(server, client);
    return;
  }
  flush_ret = flush_client(client);
  if (flush_ret != 0)
    close_client(server, client);
}

static void read_client_request(struct IpcServer *server,
    struct IpcClient *client)
{
  for (;;) {
    if (client->state == CLIENT_READING_HEADER) {
      ssize_t n = recv(client->fd, client->header + client->header_have,
          4 - client->header_have, 0);

      if (n > 0) {
        uint32_t len;

        client->header_have += (size_t)n;
        if (client->header_have < 4)
          continue;
        len = ipc_read_be32(client->header);
        if (len == 0 || len > IPC_MAX_FRAME) {
          close_client(server, client);
          return;
        }
        client->payload = malloc(len);
        if (!client->payload) {
          close_client(server, client);
          return;
        }
        client->payload_len = len;
        client->payload_have = 0;
        client->state = CLIENT_READING_PAYLOAD;
        continue;
      }
      if (n == 0) {
        close_client(server, client);
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      close_client(server, client);
      return;
    }

    if (client->state == CLIENT_READING_PAYLOAD) {
      ssize_t n = recv(client->fd, client->payload + client->payload_have,
          client->payload_len - client->payload_have, 0);

      if (n > 0) {
        client->payload_have += (size_t)n;
        if (client->payload_have < client->payload_len)
          continue;
        handle_complete_request(server, client);
        return;
      }
      if (n == 0) {
        close_client(server, client);
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      close_client(server, client);
      return;
    }
    return;
  }
}

struct IpcServer *server_create(const char *socket_path,
    IpcRequestHandler handler, void *data)
{
  struct IpcServer *server;
  struct sockaddr_un addr;
  mode_t old_mask;
  int fd = -1;
  int bound = 0;

  if (!socket_path || !handler)
    return NULL;
  if (strlen(socket_path) >= sizeof(addr.sun_path))
    return NULL;

  server = calloc(1, sizeof(*server));
  if (!server)
    return NULL;
  server->listen_fd = -1;
  server->handler = handler;
  server->data = data;
  server->next_client_id = 1;
  server->socket_path = strdup(socket_path);
  if (!server->socket_path)
    goto fail;

  fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    goto fail;

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
  unlink(socket_path);
  old_mask = umask(0077);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    umask(old_mask);
    goto fail;
  }
  umask(old_mask);
  bound = 1;
  if (chmod(socket_path, 0600) != 0)
    goto fail;
  if (listen(fd, 16) != 0)
    goto fail;

  server->listen_fd = fd;
  return server;

fail:
  if (fd >= 0)
    close(fd);
  if (bound)
    unlink(socket_path);
  free(server->socket_path);
  free(server);
  return NULL;
}

void server_destroy(struct IpcServer *server)
{
  if (!server)
    return;
  while (server->client_count > 0)
    close_client(server, server->clients[0]);
  if (server->listen_fd >= 0)
    close(server->listen_fd);
  if (server->socket_path) {
    unlink(server->socket_path);
    free(server->socket_path);
  }
  free(server);
}

int server_listen_fd(const struct IpcServer *server)
{
  if (!server)
    return -1;
  return server->listen_fd;
}

int server_client_count(const struct IpcServer *server)
{
  if (!server)
    return 0;
  return server->client_count;
}

int server_client_fd(const struct IpcServer *server, int index)
{
  if (!server || index < 0 || index >= server->client_count)
    return -1;
  return server->clients[index]->fd;
}

short server_client_events(const struct IpcServer *server, int index)
{
  if (!server || index < 0 || index >= server->client_count)
    return 0;
  switch (server->clients[index]->state) {
  case CLIENT_READING_HEADER:
  case CLIENT_READING_PAYLOAD:
    return POLLIN;
  case CLIENT_WRITING_RESPONSE:
    return POLLOUT;
  case CLIENT_PENDING:
  default:
    return 0;
  }
}

int server_accept(struct IpcServer *server)
{
  if (!server || server->listen_fd < 0)
    return -1;
  for (;;) {
    int fd = accept4(server->listen_fd, NULL, NULL,
        SOCK_NONBLOCK | SOCK_CLOEXEC);
    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    struct IpcClient *client;

    if (fd < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return 0;
      return -1;
    }
    if (server->client_count >= IPC_MAX_CLIENTS) {
      close(fd);
      continue;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred.uid != geteuid()) {
      close(fd);
      continue;
    }
    client = calloc(1, sizeof(*client));
    if (!client) {
      close(fd);
      continue;
    }
    client->fd = fd;
    client->id = server->next_client_id++;
    if (server->next_client_id == 0)
      server->next_client_id = 1;
    client->state = CLIENT_READING_HEADER;
    server->clients[server->client_count++] = client;
  }
}

int server_client_ready(struct IpcServer *server, int fd, short revents)
{
  struct IpcClient *client;
  int flush_ret;

  if (!server || fd < 0)
    return -1;
  client = find_client_by_fd(server, fd);
  if (!client)
    return -1;
  if (revents & (POLLERR | POLLNVAL)) {
    close_client(server, client);
    return 0;
  }
  switch (client->state) {
  case CLIENT_READING_HEADER:
  case CLIENT_READING_PAYLOAD:
    if (revents & (POLLIN | POLLHUP))
      read_client_request(server, client);
    else if (revents & POLLHUP)
      close_client(server, client);
    break;
  case CLIENT_PENDING:
    if (revents & POLLHUP)
      close_client(server, client);
    break;
  case CLIENT_WRITING_RESPONSE:
    if (revents & POLLOUT) {
      flush_ret = flush_client(client);
      if (flush_ret != 0)
        close_client(server, client);
    } else if (revents & POLLHUP) {
      close_client(server, client);
    }
    break;
  }
  return 0;
}

int server_respond(struct IpcServer *server, uint64_t client_id,
    const struct IpcResponse *response)
{
  struct IpcClient *client;
  int flush_ret;

  if (!server || !response)
    return -1;
  client = find_client_by_id(server, client_id);
  if (!client || client->state != CLIENT_PENDING)
    return -1;
  if (queue_response(server, client, response) != 0) {
    close_client(server, client);
    return -1;
  }
  flush_ret = flush_client(client);
  if (flush_ret < 0) {
    close_client(server, client);
    return -1;
  }
  if (flush_ret > 0)
    close_client(server, client);
  return 0;
}
