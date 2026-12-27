#ifndef WALLPAPER_SERVER_H
#define WALLPAPER_SERVER_H

#include <poll.h>
#include <stdint.h>

#include "ipc.h"

struct IpcServer;

typedef int (*IpcRequestHandler)(void *data, uint64_t client_id,
    const struct IpcRequest *request, struct IpcResponse *response);

struct IpcServer *server_create(const char *socket_path,
    IpcRequestHandler handler, void *data);
void server_destroy(struct IpcServer *server);
int server_listen_fd(const struct IpcServer *server);
int server_client_count(const struct IpcServer *server);
int server_client_fd(const struct IpcServer *server, int index);
short server_client_events(const struct IpcServer *server, int index);
int server_accept(struct IpcServer *server);
int server_client_ready(struct IpcServer *server, int fd, short revents);
int server_respond(struct IpcServer *server, uint64_t client_id,
    const struct IpcResponse *response);

#endif
