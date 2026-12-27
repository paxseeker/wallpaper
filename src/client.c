#include "client.h"

#include "cli.h"
#include "gpu.h"
#include "ipc.h"
#include "runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int build_request(const struct CliCommand *command,
    struct IpcRequest *request)
{
  uint32_t i;

  if (!command || !request)
    return -1;
  memset(request, 0, sizeof(*request));
  if (command->kind == CLI_LIST) {
    request->opcode = IPC_OP_LIST;
    return 0;
  }
  if (command->kind != CLI_SET && command->kind != CLI_CLEAR)
    return -1;
  request->opcode = command->kind == CLI_SET ? IPC_OP_SET : IPC_OP_CLEAR;
  request->flags = command->all_outputs ? IPC_FLAG_ALL_OUTPUTS : 0;
  if (command->kind == CLI_SET) {
    if (!command->video_path)
      goto fail;
    request->gpu = strdup(gpu_kind_name(command->gpu));
    request->video_path = strdup(command->video_path);
    if (!request->gpu || !request->video_path)
      goto fail;
  }
  if (command->output_count < 0 ||
      command->output_count > (int)IPC_MAX_OUTPUTS)
    goto fail;
  if (command->output_count > 0) {
    request->outputs = calloc((size_t)command->output_count,
        sizeof(*request->outputs));
    if (!request->outputs)
      goto fail;
    for (i = 0; i < (uint32_t)command->output_count; i++) {
      if (!command->outputs[i])
        goto fail;
      request->outputs[i] = strdup(command->outputs[i]);
      if (!request->outputs[i])
        goto fail;
      request->output_count = i + 1;
    }
  }
  return 0;

fail:
  ipc_request_free(request);
  return -1;
}

static int connect_daemon(const char *socket_path)
{
  struct sockaddr_un addr;
  int fd;

  if (!socket_path || strlen(socket_path) >= sizeof(addr.sun_path)) {
    errno = EINVAL;
    return -1;
  }
  fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    int saved = errno;

    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

static int spawn_daemon(void)
{
  char exe_path[4096];
  ssize_t n;
  pid_t pid;

  n = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
  if (n > 0 && (size_t)n < sizeof(exe_path))
    exe_path[n] = '\0';
  else
    snprintf(exe_path, sizeof(exe_path), "/proc/self/exe");

  pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    execl(exe_path, "wallpaperd", "daemon", "--background",
        (char *)NULL);
    fprintf(stderr, "wallpaper: failed to start daemon: %s\n",
        strerror(errno));
    _exit(127);
  }
  return 0;
}

static void sleep_milliseconds(long milliseconds)
{
  struct timespec req;

  req.tv_sec = milliseconds / 1000;
  req.tv_nsec = (milliseconds % 1000) * 1000000L;
  while (nanosleep(&req, &req) != 0 && errno == EINTR)
    ;
}

static int connect_or_spawn(const char *socket_path, int allow_spawn)
{
  int fd;
  int saved;
  struct timespec start;

  fd = connect_daemon(socket_path);
  if (fd >= 0)
    return fd;
  saved = errno;
  if (!allow_spawn) {
    errno = saved;
    return -1;
  }
  if (saved != ENOENT && saved != ECONNREFUSED) {
    errno = saved;
    return -1;
  }
  if (spawn_daemon() != 0)
    return -1;

  if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
    start.tv_sec = 0;
    start.tv_nsec = 0;
  }
  for (;;) {
    struct timespec now;
    double elapsed;

    fd = connect_daemon(socket_path);
    if (fd >= 0)
      return fd;
    saved = errno;
    if (saved != ENOENT && saved != ECONNREFUSED && saved != EAGAIN) {
      errno = saved;
      return -1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
      elapsed = (double)(now.tv_sec - start.tv_sec) +
          (double)(now.tv_nsec - start.tv_nsec) / 1000000000.0;
      if (elapsed >= 5.0) {
        errno = saved;
        return -1;
      }
    }
    sleep_milliseconds(20);
  }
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
    if (n == 0) {
      errno = EPIPE;
      return -1;
    }
    return -1;
  }
  return 0;
}

static int send_request_frame(int fd, const struct IpcRequest *request)
{
  uint8_t *payload = NULL;
  size_t payload_len = 0;
  uint8_t header[4];
  int rc;

  if (ipc_encode_request(request, &payload, &payload_len) != 0) {
    errno = EINVAL;
    return -1;
  }
  ipc_write_be32(header, (uint32_t)payload_len);
  rc = write_all(fd, header, sizeof(header));
  if (rc == 0)
    rc = write_all(fd, payload, payload_len);
  if (rc != 0) {
    int saved = errno;

    free(payload);
    errno = saved;
    return -1;
  }
  free(payload);
  return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t len)
{
  size_t have = 0;

  while (have < len) {
    ssize_t n = recv(fd, buf + have, len - have, 0);

    if (n > 0) {
      have += (size_t)n;
      continue;
    }
    if (n == 0) {
      errno = ECONNRESET;
      return -1;
    }
    if (errno == EINTR)
      continue;
    return -1;
  }
  return 0;
}

static int recv_response_frame(int fd, struct IpcResponse *response)
{
  struct timeval timeout = {.tv_sec = 10, .tv_usec = 0};
  uint8_t header[4];
  uint8_t *payload;
  uint32_t payload_len;
  int rc;

  if (!response)
    return -1;
  memset(response, 0, sizeof(*response));
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
          sizeof(timeout)) != 0)
    return -1;
  if (read_exact(fd, header, sizeof(header)) != 0)
    return -1;
  payload_len = ipc_read_be32(header);
  if (payload_len == 0 || payload_len > IPC_MAX_FRAME) {
    errno = EPROTO;
    return -1;
  }
  payload = malloc(payload_len);
  if (!payload)
    return -1;
  if (read_exact(fd, payload, payload_len) != 0) {
    int saved = errno;

    free(payload);
    errno = saved;
    return -1;
  }
  rc = ipc_decode_response(payload, payload_len, response);
  free(payload);
  if (rc != 0)
    errno = EPROTO;
  return rc;
}

static int print_response(const struct CliCommand *command,
    const struct IpcResponse *response)
{
  uint32_t i;

  if (!command || !response)
    return -1;
  if (response->status != IPC_STATUS_OK) {
    fprintf(stderr, "%s\n",
        response->message && response->message[0]
            ? response->message : "request failed");
    return -1;
  }
  if (command->kind == CLI_LIST) {
    for (i = 0; i < response->list_count; i++) {
      const struct IpcOutputInfo *info = &response->list[i];

      if (info->assigned) {
        printf("%s: %s playback=%u shared=%u %s\n",
            info->name ? info->name : "",
            info->video_path ? info->video_path : "",
            info->playback_id, info->shared_count,
            info->decode_desc ? info->decode_desc : "");
      } else {
        printf("%s: none\n", info->name ? info->name : "");
      }
    }
    return 0;
  }
  printf("%s\n", response->message ? response->message : "");
  return 0;
}

int client_execute(const struct CliCommand *command)
{
  char socket_path[4096];
  char log_path[4096];
  struct IpcRequest request;
  struct IpcResponse response;
  int allow_spawn;
  int fd;
  int rc;

  if (!command)
    return -1;
  if (runtime_paths(socket_path, sizeof(socket_path), log_path,
          sizeof(log_path)) != 0) {
    fprintf(stderr, "wallpaper: failed to determine runtime paths\n");
    return -1;
  }
  if (build_request(command, &request) != 0) {
    fprintf(stderr, "wallpaper: failed to build request\n");
    return -1;
  }

  allow_spawn = command->kind == CLI_SET;
  fd = connect_or_spawn(socket_path, allow_spawn);
  if (fd < 0) {
    int saved = errno;

    if (!allow_spawn && (saved == ENOENT || saved == ECONNREFUSED)) {
      if (command->kind == CLI_LIST)
        printf("no active wallpapers\n");
      ipc_request_free(&request);
      return 0;
    }
    if (allow_spawn) {
      fprintf(stderr,
          "wallpaper: failed to connect to daemon: %s (log: %s)\n",
          strerror(saved), log_path);
    } else {
      fprintf(stderr, "wallpaper: failed to connect to daemon: %s\n",
          strerror(saved));
    }
    ipc_request_free(&request);
    return -1;
  }

  if (send_request_frame(fd, &request) != 0) {
    int saved = errno;

    fprintf(stderr, "wallpaper: failed to send request: %s\n",
        strerror(saved));
    close(fd);
    ipc_request_free(&request);
    return -1;
  }
  ipc_request_free(&request);

  rc = recv_response_frame(fd, &response);
  if (rc != 0) {
    int saved = errno;

    fprintf(stderr, "wallpaper: failed to receive response: %s\n",
        strerror(saved));
    close(fd);
    ipc_response_free(&response);
    return -1;
  }
  close(fd);
  rc = print_response(command, &response);
  ipc_response_free(&response);
  return rc;
}
