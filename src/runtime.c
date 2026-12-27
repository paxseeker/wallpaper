#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

uint64_t runtime_display_hash(const char *wayland_display)
{
  const unsigned char *p = (const unsigned char *)(wayland_display
      ? wayland_display : "");
  uint64_t hash = 14695981039346656037ULL;

  while (*p) {
    hash ^= (uint64_t)*p++;
    hash *= 1099511628211ULL;
  }
  return hash;
}

static const char *runtime_display_name(void)
{
  const char *display = getenv("WAYLAND_DISPLAY");

  if (!display || !display[0])
    display = "wayland-0";
  return display;
}

int runtime_paths(char *socket_path, size_t socket_size, char *log_path,
    size_t log_size)
{
  const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
  const char *display = runtime_display_name();
  uint64_t hash;
  int n;

  if (!runtime_dir || !runtime_dir[0])
    return -1;
  if (!socket_path || !log_path || socket_size == 0 || log_size == 0)
    return -1;
  hash = runtime_display_hash(display);

  n = snprintf(socket_path, socket_size, "%s/wallpaper/daemon-%016llx.sock",
      runtime_dir, (unsigned long long)hash);
  if (n < 0 || (size_t)n >= socket_size)
    return -1;
  n = snprintf(log_path, log_size, "%s/wallpaper/daemon-%016llx.log",
      runtime_dir, (unsigned long long)hash);
  if (n < 0 || (size_t)n >= log_size)
    return -1;
  return 0;
}

int runtime_dir_ensure(void)
{
  const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
  char path[PATH_MAX];
  struct stat st;
  int n;

  if (!runtime_dir || !runtime_dir[0])
    return -1;
  n = snprintf(path, sizeof(path), "%s/wallpaper", runtime_dir);
  if (n < 0 || (size_t)n >= sizeof(path))
    return -1;
  if (mkdir(path, 0700) != 0 && errno != EEXIST)
    return -1;
  if (chmod(path, 0700) != 0)
    return -1;
  if (stat(path, &st) != 0)
    return -1;
  if (!S_ISDIR(st.st_mode))
    return -1;
  return 0;
}

int runtime_lock_acquire(void)
{
  char socket_path[PATH_MAX];
  char log_path[PATH_MAX];
  char lock_path[PATH_MAX];
  size_t sock_len;
  int fd;
  int saved_errno;
  int n;

  if (runtime_dir_ensure() != 0)
    return -1;
  if (runtime_paths(socket_path, sizeof(socket_path), log_path,
      sizeof(log_path)) != 0)
    return -1;
  sock_len = strlen(socket_path);
  if (sock_len < 5 || strcmp(socket_path + sock_len - 5, ".sock") != 0)
    return -1;
  n = snprintf(lock_path, sizeof(lock_path), "%.*s.lock",
      (int)(sock_len - 5), socket_path);
  if (n < 0 || (size_t)n >= sizeof(lock_path))
    return -1;

  fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0)
    return -1;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return -1;
  }
  (void)fchmod(fd, 0600);
  return fd;
}

void runtime_lock_release(int fd)
{
  if (fd >= 0)
    close(fd);
}
