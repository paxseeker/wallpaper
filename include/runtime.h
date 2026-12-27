#ifndef WALLPAPER_RUNTIME_H
#define WALLPAPER_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

uint64_t runtime_display_hash(const char *wayland_display);
int runtime_paths(char *socket_path, size_t socket_size, char *log_path,
    size_t log_size);
int runtime_dir_ensure(void);
int runtime_lock_acquire(void);
void runtime_lock_release(int fd);

#endif
