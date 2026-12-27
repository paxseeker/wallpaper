#include "gpu.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *gpu_kind_name(enum GpuKind kind)
{
  switch (kind) {
    case GPU_AUTO: return "auto";
    case GPU_INTEL: return "intel";
    case GPU_AMD: return "amd";
    case GPU_NVIDIA: return "nvidia";
    case GPU_SOFTWARE: return "software";
    default: return "unknown";
  }
}

const char *decode_backend_name(enum DecodeBackend backend)
{
  switch (backend) {
    case DECODE_VAAPI: return "vaapi";
    case DECODE_CUDA: return "cuda";
    case DECODE_SOFTWARE: return "software";
    default: return "unknown";
  }
}

int gpu_kind_parse(const char *value, enum GpuKind *out)
{
  if (!value || !out)
    return -1;

  if (strcmp(value, "auto") == 0)
    *out = GPU_AUTO;
  else if (strcmp(value, "intel") == 0)
    *out = GPU_INTEL;
  else if (strcmp(value, "amd") == 0)
    *out = GPU_AMD;
  else if (strcmp(value, "nvidia") == 0)
    *out = GPU_NVIDIA;
  else if (strcmp(value, "software") == 0)
    *out = GPU_SOFTWARE;
  else
    return -1;

  return 0;
}

static enum GpuKind kind_from_vendor(unsigned int vendor)
{
  switch (vendor) {
    case 0x8086: return GPU_INTEL;
    case 0x1002: return GPU_AMD;
    case 0x10de: return GPU_NVIDIA;
    default: return GPU_UNKNOWN;
  }
}

enum GpuKind gpu_kind_from_device_path(const char *path)
{
  char name[64];
  char sysfs[160];
  FILE *file;
  unsigned int vendor = 0;
  const char *base;

  if (!path)
    return GPU_UNKNOWN;

  base = strrchr(path, '/');
  base = base ? base + 1 : path;
  if (strlen(base) >= sizeof(name))
    return GPU_UNKNOWN;
  snprintf(name, sizeof(name), "%s", base);
  snprintf(sysfs, sizeof(sysfs), "/sys/class/drm/%s/device/vendor", name);

  file = fopen(sysfs, "r");
  if (!file)
    return GPU_UNKNOWN;
  if (fscanf(file, "%x", &vendor) != 1)
    vendor = 0;
  fclose(file);

  return kind_from_vendor(vendor);
}

static void inventory_add(struct GpuInventory *inventory, enum GpuKind kind,
    const char *device)
{
  if (!inventory || inventory->count >= GPU_MAX_DEVICES)
    return;
  inventory->devices[inventory->count].kind = kind;
  snprintf(inventory->devices[inventory->count].device,
      sizeof(inventory->devices[inventory->count].device), "%s", device);
  inventory->count++;
}

int gpu_inventory_scan(struct GpuInventory *inventory)
{
  DIR *dir;
  struct dirent *entry;

  if (!inventory)
    return -1;
  memset(inventory, 0, sizeof(*inventory));

  dir = opendir("/sys/class/drm");
  if (dir) {
    while ((entry = readdir(dir)) != NULL) {
      char devpath[64];
      enum GpuKind kind;

      if (strncmp(entry->d_name, "renderD", 7) != 0)
        continue;
      if (strlen(entry->d_name) > 54)
        continue;
      snprintf(devpath, sizeof(devpath), "/dev/dri/%.54s", entry->d_name);
      if (access(devpath, F_OK) != 0)
        continue;

      kind = gpu_kind_from_device_path(devpath);
      if (kind == GPU_INTEL || kind == GPU_AMD)
        inventory_add(inventory, kind, devpath);
    }
    closedir(dir);
  }

  if (access("/dev/nvidiactl", F_OK) == 0 &&
      access("/dev/nvidia0", F_OK) == 0)
    inventory_add(inventory, GPU_NVIDIA, "0");

  return 0;
}

static const struct GpuDevice *find_device(const struct GpuInventory *inventory,
    enum GpuKind kind, const char *preferred)
{
  const struct GpuDevice *first = NULL;
  int i;

  for (i = 0; i < inventory->count; i++) {
    const struct GpuDevice *dev = &inventory->devices[i];

    if (dev->kind != kind)
      continue;
    if (preferred && preferred[0] && strcmp(dev->device, preferred) == 0)
      return dev;
    if (!first)
      first = dev;
  }
  return first;
}

static int choose(struct GpuSelection *out, enum GpuKind decode_gpu,
    const struct GpuDevice *device, int cpu_transfer)
{
  memset(out, 0, sizeof(*out));
  out->decode_gpu = decode_gpu;
  if (decode_gpu == GPU_NVIDIA)
    out->backend = DECODE_CUDA;
  else if (decode_gpu == GPU_SOFTWARE)
    out->backend = DECODE_SOFTWARE;
  else
    out->backend = DECODE_VAAPI;
  if (device)
    snprintf(out->device, sizeof(out->device), "%s", device->device);
  out->cpu_transfer = cpu_transfer;
  return 0;
}

static int choose_vaapi(struct GpuSelection *out, enum GpuKind kind,
    const struct GpuDevice *device, enum GpuKind render_gpu,
    const char *render_node)
{
  int cpu_transfer = 1;

  if (render_gpu == kind &&
      (!render_node || !render_node[0] ||
       strcmp(render_node, device->device) == 0))
    cpu_transfer = 0;

  return choose(out, kind, device, cpu_transfer);
}

int gpu_select(enum GpuKind requested, enum GpuKind render_gpu,
    const char *render_node, const struct GpuInventory *inventory,
    int cuda_interop, struct GpuSelection *out)
{
  const struct GpuDevice *device;
  static const enum GpuKind fallback_order[] = {
    GPU_INTEL, GPU_AMD, GPU_NVIDIA
  };
  size_t i;

  if (!inventory || !out)
    return -1;

  if (requested == GPU_SOFTWARE)
    return choose(out, GPU_SOFTWARE, NULL, 1);

  if (requested != GPU_AUTO) {
    if (requested != GPU_INTEL && requested != GPU_AMD &&
        requested != GPU_NVIDIA)
      return -1;

    device = find_device(inventory, requested,
        render_gpu == requested ? render_node : NULL);
    if (!device)
      return -1;
    if (requested == GPU_NVIDIA)
      return choose(out, GPU_NVIDIA, device,
          render_gpu == GPU_NVIDIA && cuda_interop ? 0 : 1);
    return choose_vaapi(out, requested, device, render_gpu, render_node);
  }

  if (render_gpu == GPU_INTEL || render_gpu == GPU_AMD) {
    device = find_device(inventory, render_gpu, render_node);
    if (device)
      return choose_vaapi(out, render_gpu, device, render_gpu, render_node);
  } else if (render_gpu == GPU_NVIDIA) {
    device = find_device(inventory, GPU_NVIDIA, NULL);
    if (device)
      return choose(out, GPU_NVIDIA, device, cuda_interop ? 0 : 1);
  }

  for (i = 0; i < sizeof(fallback_order) / sizeof(fallback_order[0]); i++) {
    device = find_device(inventory, fallback_order[i], NULL);
    if (!device)
      continue;
    if (fallback_order[i] == GPU_NVIDIA)
      return choose(out, GPU_NVIDIA, device,
          render_gpu == GPU_NVIDIA && cuda_interop ? 0 : 1);
    return choose_vaapi(out, fallback_order[i], device, render_gpu,
        render_node);
  }

  return choose(out, GPU_SOFTWARE, NULL, 1);
}

void gpu_inventory_print(const struct GpuInventory *inventory)
{
  int i;

  if (!inventory)
    return;
  if (inventory->count == 0) {
    fprintf(stderr, "  no hardware decode devices found\n");
    return;
  }
  for (i = 0; i < inventory->count; i++) {
    fprintf(stderr, "  available: %s (%s)\n",
        gpu_kind_name(inventory->devices[i].kind),
        inventory->devices[i].device);
  }
}
