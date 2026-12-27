#include "runtime.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
  char tmpl[] = "/tmp/wallpaper-runtime-XXXXXX";
  char dir[PATH_MAX];
  char wallpaper_dir[PATH_MAX];
  char lock_path[PATH_MAX];
  char sock[PATH_MAX];
  char sock_orig[PATH_MAX];
  char log[PATH_MAX];
  struct stat st;
  int lock1;
  int lock2;
  int lock3;
  size_t n;

  assert(runtime_display_hash("wayland-0") ==
      runtime_display_hash("wayland-0"));
  assert(runtime_display_hash("wayland-0") !=
      runtime_display_hash("wayland-1"));

  assert(mkdtemp(tmpl) != NULL);
  snprintf(dir, sizeof(dir), "%s", tmpl);
  assert(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);
  assert(setenv("WAYLAND_DISPLAY", "wayland-test", 1) == 0);

  assert(runtime_paths(sock, sizeof(sock), log, sizeof(log)) == 0);
  assert(strstr(sock, "/wallpaper/daemon-") != NULL);
  assert(strstr(sock, ".sock") != NULL);
  assert(strstr(log, "/wallpaper/daemon-") != NULL);
  assert(strstr(log, ".log") != NULL);
  snprintf(sock_orig, sizeof(sock_orig), "%s", sock);

  assert(runtime_dir_ensure() == 0);
  snprintf(wallpaper_dir, sizeof(wallpaper_dir), "%s/wallpaper", dir);
  assert(stat(wallpaper_dir, &st) == 0);
  assert(S_ISDIR(st.st_mode));
  assert((st.st_mode & 0777) == 0700);

  lock1 = runtime_lock_acquire();
  assert(lock1 >= 0);
  lock2 = runtime_lock_acquire();
  assert(lock2 == -1 && errno == EWOULDBLOCK);
  runtime_lock_release(lock1);

  lock3 = runtime_lock_acquire();
  assert(lock3 >= 0);
  runtime_lock_release(lock3);

  assert(unsetenv("WAYLAND_DISPLAY") == 0);
  assert(runtime_paths(sock, sizeof(sock), log, sizeof(log)) == 0);
  assert(strcmp(sock, sock_orig) != 0);
  assert(strstr(sock, ".sock") != NULL);

  assert(unsetenv("XDG_RUNTIME_DIR") == 0);
  assert(runtime_paths(sock, sizeof(sock), log, sizeof(log)) == -1);
  assert(runtime_dir_ensure() == -1);
  assert(runtime_lock_acquire() == -1);

  snprintf(lock_path, sizeof(lock_path), "%s", sock_orig);
  n = strlen(lock_path);
  assert(n >= 5 && strcmp(lock_path + n - 5, ".sock") == 0);
  snprintf(lock_path + n - 5, sizeof(lock_path) - (n - 5), ".lock");
  assert(unlink(lock_path) == 0);
  assert(rmdir(wallpaper_dir) == 0);
  assert(rmdir(dir) == 0);

  printf("runtime tests passed\n");
  return 0;
}
