#ifndef GPU_H
#define GPU_H

#include "video.h"
#include <stddef.h>

enum GpuKind {
  GPU_AUTO,
  GPU_INTEL,
  GPU_AMD,
  GPU_NVIDIA,
  GPU_SOFTWARE
};

struct GpuDevice {
  enum GpuKind kind;
  char render_node[64];
  char driver[32];
};

struct GpuInventory {
  struct GpuDevice devices[8];
  size_t count;
};

struct GpuSelection {
  enum GpuKind decode_gpu;
  enum VideoBackend backend;
  char device[64];
  int cpu_transfer;
};

int gpu_kind_parse(const char *value, enum GpuKind *kind);
const char *gpu_kind_name(enum GpuKind kind);
enum GpuKind gpu_kind_from_vendor(unsigned vendor_id);
enum GpuKind gpu_kind_from_device_path(const char *path);

int gpu_inventory_scan(struct GpuInventory *inventory);
void gpu_inventory_print(const struct GpuInventory *inventory);

int gpu_select(const struct GpuInventory *inventory,
    enum GpuKind requested,
    enum GpuKind render_gpu,
    const char *render_node,
    struct GpuSelection *selection);

#endif
