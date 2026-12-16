#ifndef _WAYLAND_H
#define _WAYLAND_H

#include "output.h"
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
  struct OutputVertor output_vertor;
};

int wayland_init(struct Wayland* wl);

void wayland_roundtrip(struct Wayland* wl);

void wayland_destroy(struct Wayland* wl);

#endif
