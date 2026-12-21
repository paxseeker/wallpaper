#include "gpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void add_device(struct GpuInventory *inventory,
    enum GpuKind kind, const char *node, const char *driver)
{
  struct GpuDevice *device = &inventory->devices[inventory->count++];

  memset(device, 0, sizeof(*device));
  device->kind = kind;
  snprintf(device->render_node, sizeof(device->render_node), "%s", node);
  snprintf(device->driver, sizeof(device->driver), "%s", driver);
}

int main(void)
{
  struct GpuInventory inventory;
  struct GpuSelection selection;
  enum GpuKind kind;

  assert(gpu_kind_parse("auto", &kind) == 0 && kind == GPU_AUTO);
  assert(gpu_kind_parse("intel", &kind) == 0 && kind == GPU_INTEL);
  assert(gpu_kind_parse("amd", &kind) == 0 && kind == GPU_AMD);
  assert(gpu_kind_parse("nvidia", &kind) == 0 && kind == GPU_NVIDIA);
  assert(gpu_kind_parse("software", &kind) == 0 && kind == GPU_SOFTWARE);
  assert(gpu_kind_parse("other", &kind) == -1);
  assert(gpu_kind_from_vendor(0x8086) == GPU_INTEL);
  assert(gpu_kind_from_vendor(0x1002) == GPU_AMD);
  assert(gpu_kind_from_vendor(0x10de) == GPU_NVIDIA);
  assert(gpu_kind_from_vendor(0x1234) == GPU_SOFTWARE);

  memset(&inventory, 0, sizeof(inventory));
  add_device(&inventory, GPU_INTEL, "/dev/dri/renderD128", "i915");
  add_device(&inventory, GPU_NVIDIA, "/dev/dri/renderD129", "nvidia");

  assert(gpu_select(&inventory, GPU_AUTO, GPU_INTEL,
      "/dev/dri/renderD128", &selection) == 0);
  assert(selection.decode_gpu == GPU_INTEL);
  assert(selection.backend == VIDEO_BACKEND_VAAPI);
  assert(strcmp(selection.device, "/dev/dri/renderD128") == 0);
  assert(selection.cpu_transfer == 0);

  assert(gpu_select(&inventory, GPU_AUTO, GPU_NVIDIA,
      "/dev/dri/renderD129", &selection) == 0);
  assert(selection.decode_gpu == GPU_NVIDIA);
  assert(selection.backend == VIDEO_BACKEND_CUDA);
  assert(selection.cpu_transfer == 1);

  assert(gpu_select(&inventory, GPU_AUTO, GPU_INTEL,
      "/dev/dri/renderD999", &selection) == 0);
  assert(selection.decode_gpu == GPU_INTEL);
  assert(selection.cpu_transfer == 1);

  assert(gpu_select(&inventory, GPU_NVIDIA, GPU_INTEL,
      "/dev/dri/renderD128", &selection) == 0);
  assert(selection.decode_gpu == GPU_NVIDIA);
  assert(selection.backend == VIDEO_BACKEND_CUDA);
  assert(selection.cpu_transfer == 1);

  assert(gpu_select(&inventory, GPU_SOFTWARE, GPU_INTEL,
      "/dev/dri/renderD128", &selection) == 0);
  assert(selection.decode_gpu == GPU_SOFTWARE);
  assert(selection.backend == VIDEO_BACKEND_SOFTWARE);
  assert(selection.cpu_transfer == 1);

  assert(gpu_select(&inventory, GPU_AMD, GPU_INTEL,
      "/dev/dri/renderD128", &selection) == -1);

  inventory.count = 0;
  assert(gpu_select(&inventory, GPU_AUTO, GPU_INTEL,
      "/dev/dri/renderD128", &selection) == 0);
  assert(selection.decode_gpu == GPU_SOFTWARE);
  assert(selection.backend == VIDEO_BACKEND_SOFTWARE);

  return 0;
}
