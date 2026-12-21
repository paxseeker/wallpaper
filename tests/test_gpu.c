#include "gpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void add_device(struct GpuInventory *inv, enum GpuKind kind,
    const char *device)
{
  assert(inv->count < GPU_MAX_DEVICES);
  inv->devices[inv->count].kind = kind;
  snprintf(inv->devices[inv->count].device,
      sizeof(inv->devices[inv->count].device), "%s", device);
  inv->count++;
}

static void test_parse(void)
{
  enum GpuKind kind;

  assert(gpu_kind_parse("auto", &kind) == 0 && kind == GPU_AUTO);
  assert(gpu_kind_parse("intel", &kind) == 0 && kind == GPU_INTEL);
  assert(gpu_kind_parse("amd", &kind) == 0 && kind == GPU_AMD);
  assert(gpu_kind_parse("nvidia", &kind) == 0 && kind == GPU_NVIDIA);
  assert(gpu_kind_parse("software", &kind) == 0 && kind == GPU_SOFTWARE);
  assert(gpu_kind_parse("vulkan", &kind) == -1);
  assert(gpu_kind_parse(NULL, &kind) == -1);
}

static void test_auto(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  add_device(&inv, GPU_AMD, "/dev/dri/renderD129");
  add_device(&inv, GPU_NVIDIA, "0");

  assert(gpu_select(GPU_AUTO, GPU_INTEL, "/dev/dri/renderD128",
      &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.backend == DECODE_VAAPI);
  assert(strcmp(sel.device, "/dev/dri/renderD128") == 0);
  assert(sel.cpu_transfer == 0);

  assert(gpu_select(GPU_AUTO, GPU_NVIDIA, "", &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_NVIDIA);
  assert(sel.backend == DECODE_CUDA);
  assert(strcmp(sel.device, "0") == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_INTEL);
  assert(sel.cpu_transfer == 1);

  {
    struct GpuInventory empty = {0};
    assert(gpu_select(GPU_AUTO, GPU_UNKNOWN, "", &empty, &sel) == 0);
    assert(sel.decode_gpu == GPU_SOFTWARE);
    assert(sel.backend == DECODE_SOFTWARE);
    assert(sel.cpu_transfer == 1);
  }
}

static void test_explicit(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  add_device(&inv, GPU_AMD, "/dev/dri/renderD129");

  assert(gpu_select(GPU_AMD, GPU_INTEL, "/dev/dri/renderD128",
      &inv, &sel) == 0);
  assert(sel.decode_gpu == GPU_AMD);
  assert(strcmp(sel.device, "/dev/dri/renderD129") == 0);
  assert(sel.cpu_transfer == 1);

  assert(gpu_select(GPU_NVIDIA, GPU_INTEL, "", &inv, &sel) == -1);
  assert(gpu_select(GPU_INTEL, GPU_AMD, "", &inv, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_SOFTWARE, GPU_INTEL, "", &inv, &sel) == 0);
  assert(sel.backend == DECODE_SOFTWARE);
}

static void test_render_node_mismatch(void)
{
  struct GpuInventory inv = {0};
  struct GpuSelection sel;

  add_device(&inv, GPU_INTEL, "/dev/dri/renderD128");
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD129",
      &inv, &sel) == 0);
  assert(sel.cpu_transfer == 1);
  assert(gpu_select(GPU_INTEL, GPU_INTEL, "/dev/dri/renderD128",
      &inv, &sel) == 0);
  assert(sel.cpu_transfer == 0);
}

int main(void)
{
  test_parse();
  test_auto();
  test_explicit();
  test_render_node_mismatch();
  printf("gpu tests passed\n");
  return 0;
}
