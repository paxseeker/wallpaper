#define _GNU_SOURCE

#include "config.h"
#include "ipc.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int gpu_kind_valid(enum GpuKind gpu)
{
  return gpu == GPU_AUTO || gpu == GPU_INTEL || gpu == GPU_AMD ||
      gpu == GPU_NVIDIA || gpu == GPU_SOFTWARE;
}

static char *trim_ascii(char *s)
{
  char *end;

  if (!s)
    return NULL;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
    s++;
  end = s + strlen(s);
  while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
      end[-1] == '\r' || end[-1] == '\n'))
    end--;
  *end = '\0';
  return s;
}

int config_path(char *path, size_t size)
{
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  int n;

  if (!path || size == 0)
    return -1;
  if (xdg && xdg[0])
    n = snprintf(path, size, "%s/wallpaper/config", xdg);
  else if (home && home[0])
    n = snprintf(path, size, "%s/.config/wallpaper/config", home);
  else
    return -1;
  if (n < 0 || (size_t)n >= size) {
    path[0] = '\0';
    return -1;
  }
  return 0;
}

static int ensure_dir(const char *path)
{
  char buf[PATH_MAX];
  size_t len;
  size_t i;
  int n;

  if (!path || !path[0])
    return -1;
  n = snprintf(buf, sizeof(buf), "%s", path);
  if (n < 0 || (size_t)n >= sizeof(buf))
    return -1;
  len = strlen(buf);
  while (len > 1 && buf[len - 1] == '/')
    buf[--len] = '\0';

  for (i = (buf[0] == '/' ? 1 : 0);; i++) {
    char saved;
    struct stat st;

    if (buf[i] != '\0' && buf[i] != '/')
      continue;
    saved = buf[i];
    buf[i] = '\0';
    if (buf[0] != '\0') {
      if (mkdir(buf, 0700) != 0 && errno != EEXIST)
        return -1;
      if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    }
    if (saved == '\0')
      break;
    buf[i] = saved;
  }
  return 0;
}

int config_set_entry(struct Config *config, const char *output,
    const char *video_path, enum GpuKind gpu)
{
  size_t i;

  if (!config || !output || !output[0] || !video_path || !video_path[0] ||
      !gpu_kind_valid(gpu))
    return -1;
  if (strlen(output) >= IPC_MAX_STRING ||
      strlen(video_path) >= IPC_MAX_STRING)
    return -1;

  for (i = 0; i < config->count; i++) {
    if (strcmp(config->entries[i].output, output) == 0) {
      char *copy = strdup(video_path);

      if (!copy)
        return -1;
      free(config->entries[i].video_path);
      config->entries[i].video_path = copy;
      config->entries[i].gpu = gpu;
      return 0;
    }
  }
  if (config->count >= IPC_MAX_OUTPUTS)
    return -1;

  {
    char *out_copy = strdup(output);
    char *video_copy = strdup(video_path);
    struct ConfigEntry *entries;

    if (!out_copy || !video_copy) {
      free(out_copy);
      free(video_copy);
      return -1;
    }
    entries = realloc(config->entries,
        (config->count + 1) * sizeof(*config->entries));
    if (!entries) {
      free(out_copy);
      free(video_copy);
      return -1;
    }
    config->entries = entries;
    entries[config->count].output = out_copy;
    entries[config->count].video_path = video_copy;
    entries[config->count].gpu = gpu;
    config->count++;
  }
  return 0;
}

int config_remove_output(struct Config *config, const char *output)
{
  size_t i;

  if (!config || !output)
    return -1;
  for (i = 0; i < config->count; i++) {
    if (strcmp(config->entries[i].output, output) != 0)
      continue;
    free(config->entries[i].output);
    free(config->entries[i].video_path);
    if (i + 1 < config->count)
      memmove(&config->entries[i], &config->entries[i + 1],
          (config->count - i - 1) * sizeof(*config->entries));
    config->count--;
    if (config->count == 0) {
      free(config->entries);
      config->entries = NULL;
    }
    return 0;
  }
  return 0;
}

void config_remove_all(struct Config *config)
{
  size_t i;

  if (!config)
    return;
  for (i = 0; i < config->count; i++) {
    free(config->entries[i].output);
    free(config->entries[i].video_path);
  }
  free(config->entries);
  config->entries = NULL;
  config->count = 0;
}

void config_free(struct Config *config)
{
  config_remove_all(config);
}

static void flush_section(struct Config *config, const char *output,
    char **video_path, enum GpuKind *gpu, int invalid)
{
  if (!output)
    return;
  if (invalid) {
    fprintf(stderr, "wallpaper config: skipping invalid entry '%s'\n",
        output);
  } else if (!*video_path || !(*video_path)[0]) {
    fprintf(stderr, "wallpaper config: skipping '%s': missing video\n",
        output);
  } else if (config_set_entry(config, output, *video_path, *gpu) != 0) {
    fprintf(stderr, "wallpaper config: skipping '%s': too many entries or "
        "out of memory\n", output);
  }
  free(*video_path);
  *video_path = NULL;
  *gpu = GPU_AUTO;
}

int config_load(struct Config *config)
{
  char path[PATH_MAX];
  struct Config loaded = {0};
  FILE *f;
  char *line = NULL;
  size_t line_cap = 0;
  ssize_t line_len;
  char output[IPC_MAX_STRING];
  int have_section = 0;
  int section_invalid = 0;
  char *video_path = NULL;
  enum GpuKind gpu = GPU_AUTO;

  if (!config)
    return -1;
  if (config_path(path, sizeof(path)) != 0)
    return -1;
  f = fopen(path, "rb");
  if (!f) {
    if (errno == ENOENT) {
      config->entries = NULL;
      config->count = 0;
      return 0;
    }
    return -1;
  }

  output[0] = '\0';
  while ((line_len = getline(&line, &line_cap, f)) >= 0) {
    char *text;
    char *eq;

    (void)line_len;
    text = trim_ascii(line);
    if (!text[0] || text[0] == '#')
      continue;
    if (text[0] == '[') {
      size_t len = strlen(text);
      char *name;

      if (len < 3 || text[len - 1] != ']') {
        fprintf(stderr, "wallpaper config: malformed section line: %s\n",
            text);
        continue;
      }
      text[len - 1] = '\0';
      name = trim_ascii(text + 1);
      if (have_section)
        flush_section(&loaded, output, &video_path, &gpu, section_invalid);
      have_section = 1;
      section_invalid = 0;
      gpu = GPU_AUTO;
      video_path = NULL;
      output[0] = '\0';
      if (!name[0] || strlen(name) >= sizeof(output)) {
        fprintf(stderr, "wallpaper config: skipping invalid section\n");
        section_invalid = 1;
      } else {
        snprintf(output, sizeof(output), "%s", name);
      }
      continue;
    }

    eq = strchr(text, '=');
    if (!eq) {
      fprintf(stderr, "wallpaper config: malformed line: %s\n", text);
      continue;
    }
    *eq = '\0';
    {
      char *key = trim_ascii(text);
      char *value = trim_ascii(eq + 1);

      if (!have_section) {
        fprintf(stderr, "wallpaper config: key outside section: %s\n", key);
        continue;
      }
      if (strcmp(key, "video") == 0) {
        char *copy;

        if (!value[0] || strlen(value) >= IPC_MAX_STRING) {
          fprintf(stderr, "wallpaper config: invalid video path for '%s'\n",
              output);
          section_invalid = 1;
          continue;
        }
        copy = strdup(value);
        if (!copy) {
          free(line);
          fclose(f);
          flush_section(&loaded, output, &video_path, &gpu,
              section_invalid);
          config_free(&loaded);
          return -1;
        }
        free(video_path);
        video_path = copy;
      } else if (strcmp(key, "gpu") == 0) {
        enum GpuKind parsed;

        if (!value[0] || gpu_kind_parse(value, &parsed) != 0 ||
            !gpu_kind_valid(parsed)) {
          fprintf(stderr, "wallpaper config: invalid gpu '%s' for '%s'\n",
              value, output);
          section_invalid = 1;
        } else {
          gpu = parsed;
        }
      }
    }
  }
  if (ferror(f)) {
    free(line);
    fclose(f);
    if (have_section)
      flush_section(&loaded, output, &video_path, &gpu, section_invalid);
    config_free(&loaded);
    return -1;
  }
  if (have_section)
    flush_section(&loaded, output, &video_path, &gpu, section_invalid);
  free(line);
  fclose(f);
  *config = loaded;
  return 0;
}

int config_save(const struct Config *config)
{
  char path[PATH_MAX];
  char dir[PATH_MAX];
  char tmp[PATH_MAX];
  char *slash;
  size_t dir_len;
  size_t i;
  int n;
  int fd;
  int ok = 1;
  FILE *f;

  if (!config)
    return -1;
  if (config_path(path, sizeof(path)) != 0)
    return -1;
  slash = strrchr(path, '/');
  if (!slash)
    return -1;
  dir_len = (size_t)(slash - path);
  if (dir_len == 0) {
    snprintf(dir, sizeof(dir), "/");
  } else {
    if (dir_len >= sizeof(dir))
      return -1;
    memcpy(dir, path, dir_len);
    dir[dir_len] = '\0';
  }
  if (ensure_dir(dir) != 0)
    return -1;
  n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
  if (n < 0 || (size_t)n >= sizeof(tmp))
    return -1;
  fd = mkstemp(tmp);
  if (fd < 0)
    return -1;
  if (fchmod(fd, 0600) != 0) {
    int saved = errno;

    close(fd);
    unlink(tmp);
    errno = saved;
    return -1;
  }
  f = fdopen(fd, "w");
  if (!f) {
    int saved = errno;

    close(fd);
    unlink(tmp);
    errno = saved;
    return -1;
  }
  for (i = 0; i < config->count; i++) {
    const struct ConfigEntry *entry = &config->entries[i];

    if (fprintf(f, "[%s]\nvideo=%s\ngpu=%s\n\n", entry->output,
            entry->video_path, gpu_kind_name(entry->gpu)) < 0) {
      ok = 0;
      break;
    }
  }
  if (ok && fflush(f) != 0)
    ok = 0;
  if (ok && fsync(fileno(f)) != 0)
    ok = 0;
  if (fclose(f) != 0)
    ok = 0;
  if (!ok) {
    int saved = errno;

    unlink(tmp);
    if (saved)
      errno = saved;
    return -1;
  }
  if (rename(tmp, path) != 0) {
    int saved = errno;

    unlink(tmp);
    errno = saved;
    return -1;
  }
  return 0;
}
