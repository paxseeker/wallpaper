#ifndef _WAYLAND_H
#define _WAYLAND_H

#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>

struct zwlr_layer_shell_v1;
struct wp_viewporter;

struct Wayland {
  struct wl_display* display;
  struct wl_registry* registry;
  struct wl_compositor* compositor;
  struct wl_shm* shm;
  struct zwlr_layer_shell_v1* layer_shell;
  struct wp_viewporter* viewporter;
};

int wayland_init(struct Wayland* wl);

void wayland_roundtrip(struct Wayland* wl);

void wayland_destory(struct Wayland* wl);

#endif
