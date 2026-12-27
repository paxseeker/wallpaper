#ifndef WALLPAPER_CONFIG_H
#define WALLPAPER_CONFIG_H

#include "gpu.h"

#include <stddef.h>

struct ConfigEntry {
  char *output;
  char *video_path;
  enum GpuKind gpu;
};

struct Config {
  struct ConfigEntry *entries;
  size_t count;
};

int config_path(char *path, size_t size);
int config_load(struct Config *config);
int config_save(const struct Config *config);
void config_free(struct Config *config);
int config_set_entry(struct Config *config, const char *output,
    const char *video_path, enum GpuKind gpu);
int config_remove_output(struct Config *config, const char *output);
void config_remove_all(struct Config *config);

#endif
