#include "wayland.h"

#include "wlr-layer-shell-unstable-v1-client.h"
#include "viewporter-client.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client-protocol.h>

#define WL_OUTPUT_MAX_VERSION 4

static void output_geometry(void *data, struct wl_output *wl_output,
    int32_t x, int32_t y, int32_t physical_width, int32_t physical_height,
    int32_t subpixel, const char *make, const char *model, int32_t transform)
{
    (void)data;
    (void)wl_output;
    (void)x;
    (void)y;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
}

static void output_mode(void *data, struct wl_output *wl_output,
    uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    struct Output *out = data;

    if (flags & WL_OUTPUT_MODE_CURRENT) {
        out->width = width;
        out->height = height;
    }

    (void)wl_output;
    (void)refresh;
}

static void output_done(void *data, struct wl_output *wl_output)
{
    struct Output *out = data;

    printf("output %s: %dx%d\n", out->name ? out->name : "(unnamed)",
        out->width, out->height);

    (void)wl_output;
}

static void output_scale(void *data, struct wl_output *wl_output, int32_t factor)
{
    struct Output *out = data;

    out->scale = factor;

    (void)wl_output;
}

static void output_name(void *data, struct wl_output *wl_output, const char *name)
{
    struct Output *out = data;

    free(out->name);
    out->name = name ? strdup(name) : NULL;

    (void)wl_output;
}

static void output_description(void *data, struct wl_output *wl_output,
    const char *description)
{
    (void)data;
    (void)wl_output;
    (void)description;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void registry_global(void *data, struct wl_registry *registry,
    uint32_t name, const char *interface, uint32_t version)
{
    struct Wayland *wl = data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        wl->compositor = wl_registry_bind(registry, name,
            &wl_compositor_interface, version);
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        wl->layer_shell = wl_registry_bind(registry, name,
            &zwlr_layer_shell_v1_interface, version);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        wl->shm = wl_registry_bind(registry, name,
            &wl_shm_interface, version);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        wl->viewporter = wl_registry_bind(registry, name,
            &wp_viewporter_interface, version);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        uint32_t bind_version = version < WL_OUTPUT_MAX_VERSION
            ? version : WL_OUTPUT_MAX_VERSION;

        struct wl_output *output = wl_registry_bind(registry, name,
            &wl_output_interface, bind_version);
        if (!output) {
            fprintf(stderr, "failed to bind wl_output\n");
            return;
        }

        if (output_add(&wl->output_vertor, output) != 0) {
            wl_output_destroy(output);
            return;
        }

        struct Output *out;
        out = wl_container_of(wl->output_vertor.output_list.next, out, link);
        out->global_name = name;

        if (wl_output_add_listener(output, &output_listener, out) != 0) {
            fprintf(stderr, "wayland: failed to add wl_output listener\n");
            output_remove(&wl->output_vertor, output);
            wl_output_destroy(output);
            return;
        }
    }

    printf("%s, version:%d\n", interface, version);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
    uint32_t name)
{
    struct Wayland *wl = data;
    struct Output *out, *tmp;

    wl_list_for_each_safe(out, tmp, &wl->output_vertor.output_list, link) {
        if (out->global_name == name) {
            struct wl_output *output = out->output;
            output_remove(&wl->output_vertor, output);
            wl_output_destroy(output);
            return;
        }
    }

    (void)registry;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

int wayland_init(struct Wayland *wl) {
    if (!wl) {
        fprintf(stderr, "wayland: wl is NULL\n");
        return -1;
    }

    memset(wl, 0, sizeof(*wl));

    if (output_vertor_init(&wl->output_vertor) != 0) {
        fprintf(stderr, "wayland: failed to init output vector\n");
        return -1;
    }

    wl->display = wl_display_connect(NULL);
    if (!wl->display) {
        fprintf(stderr, "wayland: failed to connect to display: %s\n",
            strerror(errno));
        return -1;
    }

    wl->registry = wl_display_get_registry(wl->display);
    if (!wl->registry) {
        fprintf(stderr, "wayland: failed to get registry: %s\n",
            strerror(errno));
        return -1;
    }
    wl_registry_add_listener(wl->registry, &registry_listener, wl);

    if (wl_display_roundtrip(wl->display) < 0) {
        fprintf(stderr, "wayland: failed to get globals: %s\n",
            strerror(errno));
        return -1;
    }

    if (wl_display_roundtrip(wl->display) < 0) {
        fprintf(stderr, "wayland: failed to get output events: %s\n",
            strerror(errno));
        return -1;
    }

    if (!wl->compositor) {
        fprintf(stderr, "wayland: missing required global wl_compositor\n");
        return -1;
    }
    if (!wl->layer_shell) {
        fprintf(stderr,
            "wayland: missing required global zwlr_layer_shell_v1\n");
        return -1;
    }
    if (!wl->shm) {
        fprintf(stderr, "wayland: missing required global wl_shm\n");
        return -1;
    }
    if (!wl->viewporter) {
        fprintf(stderr, "wayland: missing required global wp_viewporter\n");
        return -1;
    }

    return 0;
}

void wayland_roundtrip(struct Wayland *wl) {
    if (!wl || !wl->display) {
        fprintf(stderr, "wayland: cannot roundtrip, invalid wayland state\n");
        return;
    }

    if (wl_display_roundtrip(wl->display) < 0)
        fprintf(stderr, "wayland: roundtrip failed: %s\n", strerror(errno));
}

void wayland_destroy(struct Wayland *wl) {
    if (!wl) return;

    if (wl->output_vertor.output_list.next) {
        struct Output *out, *tmp;

        wl_list_for_each_safe(out, tmp, &wl->output_vertor.output_list, link) {
            if (out->output) wl_output_destroy(out->output);
        }
        output_vertor_destory(&wl->output_vertor);
    }

    if (wl->viewporter) wp_viewporter_destroy(wl->viewporter);
    if (wl->shm) wl_shm_destroy(wl->shm);
    if (wl->layer_shell) zwlr_layer_shell_v1_destroy(wl->layer_shell);
    if (wl->compositor) wl_compositor_destroy(wl->compositor);
    if (wl->registry) wl_registry_destroy(wl->registry);
    if (wl->display) {
        wl_display_flush(wl->display);
        wl_display_disconnect(wl->display);
    }
    memset(wl, 0, sizeof(*wl));
}
