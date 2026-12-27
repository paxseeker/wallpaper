#ifndef _GPU_H
#define _GPU_H

#include <stddef.h>

#define GPU_MAX_DEVICES 16

enum GpuKind {
  GPU_AUTO,
  GPU_INTEL,
  GPU_AMD,
  GPU_NVIDIA,
  GPU_SOFTWARE,
  GPU_UNKNOWN
};

enum DecodeBackend {
  DECODE_VAAPI,
  DECODE_CUDA,
  DECODE_SOFTWARE
};

struct GpuDevice {
  enum GpuKind kind;
  char device[64];
};

struct GpuInventory {
  struct GpuDevice devices[GPU_MAX_DEVICES];
  int count;
};

struct GpuSelection {
  enum GpuKind decode_gpu;
  enum DecodeBackend backend;
  char device[64];
  int cpu_transfer;
};

const char *gpu_kind_name(enum GpuKind kind);
const char *decode_backend_name(enum DecodeBackend backend);
int gpu_kind_parse(const char *value, enum GpuKind *out);
enum GpuKind gpu_kind_from_device_path(const char *path);
int gpu_inventory_scan(struct GpuInventory *inventory);
int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    int cuda_interop, struct GpuSelection *out);
void gpu_inventory_print(const struct GpuInventory *inventory);

#endif
