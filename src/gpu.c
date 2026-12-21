#include "gpu.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int gpu_kind_parse(const char *value, enum GpuKind *kind)
{
  if (!value || !kind)
    return -1;
  if (strcmp(value, "auto") == 0)
    *kind = GPU_AUTO;
  else if (strcmp(value, "intel") == 0)
    *kind = GPU_INTEL;
  else if (strcmp(value, "amd") == 0)
    *kind = GPU_AMD;
  else if (strcmp(value, "nvidia") == 0)
    *kind = GPU_NVIDIA;
  else if (strcmp(value, "software") == 0)
    *kind = GPU_SOFTWARE;
  else
    return -1;
  return 0;
}

const char *gpu_kind_name(enum GpuKind kind)
{
  switch (kind) {
  case GPU_AUTO:
    return "auto";
  case GPU_INTEL:
    return "intel";
  case GPU_AMD:
    return "amd";
  case GPU_NVIDIA:
    return "nvidia";
  case GPU_SOFTWARE:
    return "software";
  }
  return "unknown";
}

enum GpuKind gpu_kind_from_vendor(unsigned vendor_id)
{
  if (vendor_id == 0x8086)
    return GPU_INTEL;
  if (vendor_id == 0x1002 || vendor_id == 0x1022)
    return GPU_AMD;
  if (vendor_id == 0x10de)
    return GPU_NVIDIA;
  return GPU_SOFTWARE;
}

static int read_vendor_id(const char *path, unsigned *vendor_id)
{
  const char *name;
  char sysfs_path[256];
  FILE *file;
  unsigned value;

  if (!path || !vendor_id)
    return -1;
  name = strrchr(path, '/');
  name = name ? name + 1 : path;
  snprintf(sysfs_path, sizeof(sysfs_path),
      "/sys/class/drm/%s/device/vendor", name);
  file = fopen(sysfs_path, "r");
  if (!file)
    return -1;
  if (fscanf(file, "%x", &value) != 1) {
    fclose(file);
    return -1;
  }
  fclose(file);
  *vendor_id = value;
  return 0;
}

enum GpuKind gpu_kind_from_device_path(const char *path)
{
  unsigned vendor_id;

  if (read_vendor_id(path, &vendor_id) != 0)
    return GPU_SOFTWARE;
  return gpu_kind_from_vendor(vendor_id);
}

static void read_driver_name(const char *render_node, char *driver,
    size_t driver_size)
{
  const char *name;
  char sysfs_path[256];
  char target[256];
  ssize_t length;
  const char *base;

  driver[0] = '\0';
  if (!render_node || driver_size == 0)
    return;
  name = strrchr(render_node, '/');
  name = name ? name + 1 : render_node;
  snprintf(sysfs_path, sizeof(sysfs_path),
      "/sys/class/drm/%s/device/driver", name);
  length = readlink(sysfs_path, target, sizeof(target) - 1);
  if (length <= 0)
    return;
  target[length] = '\0';
  base = strrchr(target, '/');
  base = base ? base + 1 : target;
  snprintf(driver, driver_size, "%s", base);
}

static int compare_device(const void *left, const void *right)
{
  const struct GpuDevice *a = left;
  const struct GpuDevice *b = right;

  return strcmp(a->render_node, b->render_node);
}

int gpu_inventory_scan(struct GpuInventory *inventory)
{
  DIR *dir;
  struct dirent *entry;

  if (!inventory)
    return -1;
  memset(inventory, 0, sizeof(*inventory));
  dir = opendir("/dev/dri");
  if (!dir)
    return 0;
  while ((entry = readdir(dir)) != NULL) {
    char node[64];
    enum GpuKind kind;

    if (strncmp(entry->d_name, "renderD", 7) != 0)
      continue;
    if (inventory->count >= 8)
      break;
    if (strlen(entry->d_name) > 54)
      continue;
    snprintf(node, sizeof(node), "/dev/dri/%.54s", entry->d_name);
    kind = gpu_kind_from_device_path(node);
    if (kind != GPU_INTEL && kind != GPU_AMD && kind != GPU_NVIDIA)
      continue;
    inventory->devices[inventory->count].kind = kind;
    snprintf(inventory->devices[inventory->count].render_node,
        sizeof(inventory->devices[inventory->count].render_node), "%s", node);
    read_driver_name(node,
        inventory->devices[inventory->count].driver,
        sizeof(inventory->devices[inventory->count].driver));
    inventory->count++;
  }
  closedir(dir);
  qsort(inventory->devices, inventory->count, sizeof(inventory->devices[0]),
      compare_device);
  return 0;
}

void gpu_inventory_print(const struct GpuInventory *inventory)
{
  size_t index;

  fprintf(stderr, "gpu: available devices:");
  if (!inventory || inventory->count == 0) {
    fprintf(stderr, " (none)\n");
    return;
  }
  fprintf(stderr, "\n");
  for (index = 0; index < inventory->count; index++) {
    const struct GpuDevice *device = &inventory->devices[index];

    fprintf(stderr, "  %s (%s, %s, %s)\n",
        device->render_node, gpu_kind_name(device->kind),
        device->driver[0] ? device->driver : "unknown",
        "hardware decode");
  }
}

static const struct GpuDevice *find_device(const struct GpuInventory *inventory,
    enum GpuKind kind)
{
  size_t index;

  for (index = 0; index < inventory->count; index++) {
    if (inventory->devices[index].kind == kind)
      return &inventory->devices[index];
  }
  return NULL;
}

static void choose_vaapi(struct GpuSelection *selection,
    enum GpuKind requested,
    const struct GpuDevice *device,
    enum GpuKind render_gpu,
    const char *render_node)
{
  const char *node = device->render_node;

  selection->decode_gpu = requested;
  selection->backend = VIDEO_BACKEND_VAAPI;
  snprintf(selection->device, sizeof(selection->device), "%s", node);
  selection->cpu_transfer = render_gpu != requested;
  if (render_node && render_node[0] &&
      strcmp(render_node, node) != 0)
    selection->cpu_transfer = 1;
}

static void choose_device(struct GpuSelection *selection,
    const struct GpuDevice *device,
    enum GpuKind render_gpu,
    const char *render_node)
{
  if (device->kind == GPU_NVIDIA) {
    selection->decode_gpu = GPU_NVIDIA;
    selection->backend = VIDEO_BACKEND_CUDA;
    snprintf(selection->device, sizeof(selection->device), "%s",
        device->render_node);
    selection->cpu_transfer = 1;
    return;
  }
  choose_vaapi(selection, device->kind, device, render_gpu, render_node);
}

static void choose_software(struct GpuSelection *selection)
{
  selection->decode_gpu = GPU_SOFTWARE;
  selection->backend = VIDEO_BACKEND_SOFTWARE;
  selection->device[0] = '\0';
  selection->cpu_transfer = 1;
}

int gpu_select(const struct GpuInventory *inventory,
    enum GpuKind requested,
    enum GpuKind render_gpu,
    const char *render_node,
    struct GpuSelection *selection)
{
  const struct GpuDevice *device = NULL;

  if (!inventory || !selection)
    return -1;
  memset(selection, 0, sizeof(*selection));

  if (requested == GPU_SOFTWARE) {
    choose_software(selection);
    return 0;
  }

  if (requested != GPU_AUTO) {
    device = find_device(inventory, requested);
    if (!device) {
      fprintf(stderr, "gpu: requested decode GPU '%s' is not available\n",
          gpu_kind_name(requested));
      gpu_inventory_print(inventory);
      return -1;
    }
    choose_device(selection, device, render_gpu, render_node);
    return 0;
  }

  if (render_gpu == GPU_INTEL || render_gpu == GPU_AMD ||
      render_gpu == GPU_NVIDIA) {
    device = find_device(inventory, render_gpu);
    if (device) {
      choose_device(selection, device, render_gpu, render_node);
      return 0;
    }
  }

  if (render_gpu != GPU_INTEL) {
    device = find_device(inventory, GPU_INTEL);
    if (device) {
      choose_device(selection, device, render_gpu, render_node);
      return 0;
    }
  }
  if (render_gpu != GPU_AMD) {
    device = find_device(inventory, GPU_AMD);
    if (device) {
      choose_device(selection, device, render_gpu, render_node);
      return 0;
    }
  }
  if (render_gpu != GPU_NVIDIA) {
    device = find_device(inventory, GPU_NVIDIA);
    if (device) {
      choose_device(selection, device, render_gpu, render_node);
      return 0;
    }
  }

  choose_software(selection);
  return 0;
}
