#include "config.h"
#include "ipc.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_text(const char *path, const char *text)
{
  FILE *f = fopen(path, "wb");

  assert(f != NULL);
  assert(fputs(text, f) >= 0);
  assert(fclose(f) == 0);
}

static char *read_text(const char *path, size_t *len_out)
{
  FILE *f = fopen(path, "rb");
  char *buf;
  long len;

  assert(f != NULL);
  assert(fseek(f, 0, SEEK_END) == 0);
  len = ftell(f);
  assert(len >= 0);
  assert(fseek(f, 0, SEEK_SET) == 0);
  buf = malloc((size_t)len + 1);
  assert(buf != NULL);
  assert(fread(buf, 1, (size_t)len, f) == (size_t)len);
  buf[len] = '\0';
  assert(fclose(f) == 0);
  if (len_out)
    *len_out = (size_t)len;
  return buf;
}

static int has_temp_file(const char *dir)
{
  DIR *d = opendir(dir);
  struct dirent *ent;

  assert(d != NULL);
  while ((ent = readdir(d)) != NULL) {
    if (strstr(ent->d_name, ".tmp.") != NULL) {
      closedir(d);
      return 1;
    }
  }
  closedir(d);
  return 0;
}

static void test_path_and_empty_load(const char *base)
{
  char buf[PATH_MAX];
  char expected[PATH_MAX];
  struct Config config = {0};

  assert(snprintf(expected, sizeof(expected), "%s/xdg/wallpaper/config",
      base) > 0);
  {
    char xdg[PATH_MAX];
    char home[PATH_MAX];

    assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
    assert(snprintf(home, sizeof(home), "%s/home", base) > 0);
    assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
    assert(config_path(buf, sizeof(buf)) == 0);
    assert(strcmp(buf, expected) == 0);

    assert(unsetenv("XDG_CONFIG_HOME") == 0);
    assert(setenv("HOME", home, 1) == 0);
    assert(config_path(buf, sizeof(buf)) == 0);
    assert(snprintf(expected, sizeof(expected), "%s/home/.config/wallpaper/"
        "config", base) > 0);
    assert(strcmp(buf, expected) == 0);

    assert(unsetenv("HOME") == 0);
    assert(config_path(buf, sizeof(buf)) == -1);

    assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
  }

  assert(config_load(&config) == 0);
  assert(config.count == 0);
  config_free(&config);
  assert(config.entries == NULL && config.count == 0);
}

static void test_roundtrip(const char *base)
{
  char xdg[PATH_MAX];
  char path[PATH_MAX];
  char wallpaper_dir[PATH_MAX];
  struct stat st;
  struct Config config = {0};
  struct Config loaded = {0};

  assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
  assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
  assert(config_path(path, sizeof(path)) == 0);
  assert(snprintf(wallpaper_dir, sizeof(wallpaper_dir), "%s/wallpaper",
      xdg) > 0);

  assert(config_set_entry(&config, "DP-1", "/tmp/a b=c.mp4", GPU_AUTO) == 0);
  assert(config_set_entry(&config, "eDP-1", "/home/u/video #2.mp4",
      GPU_NVIDIA) == 0);
  assert(config_save(&config) == 0);

  assert(stat(wallpaper_dir, &st) == 0 && S_ISDIR(st.st_mode));
  assert((st.st_mode & 0777) == 0700);
  assert(stat(path, &st) == 0 && S_ISREG(st.st_mode));
  assert((st.st_mode & 0777) == 0600);
  assert(!has_temp_file(wallpaper_dir));

  assert(config_load(&loaded) == 0);
  assert(loaded.count == 2);
  assert(strcmp(loaded.entries[0].output, "DP-1") == 0);
  assert(strcmp(loaded.entries[0].video_path, "/tmp/a b=c.mp4") == 0);
  assert(loaded.entries[0].gpu == GPU_AUTO);
  assert(strcmp(loaded.entries[1].output, "eDP-1") == 0);
  assert(strcmp(loaded.entries[1].video_path, "/home/u/video #2.mp4") == 0);
  assert(loaded.entries[1].gpu == GPU_NVIDIA);

  config_free(&config);
  config_free(&loaded);
}

static void test_parse_manual(const char *base)
{
  char xdg[PATH_MAX];
  char path[PATH_MAX];
  struct Config config = {0};

  assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
  assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
  assert(config_path(path, sizeof(path)) == 0);
  {
    char dir[PATH_MAX];

    assert(snprintf(dir, sizeof(dir), "%s/wallpaper", xdg) > 0);
    assert(mkdir(xdg, 0700) == 0 || errno == EEXIST);
    assert(mkdir(dir, 0700) == 0 || errno == EEXIST);
  }
  write_text(path,
      "# comment\r\n"
      "\r\n"
      "[DP-1]\r\n"
      "video=/old.mp4\r\n"
      "gpu=intel\r\n"
      "\r\n"
      "[DP-1]\r\n"
      "video=/tmp/a b=c.mp4\r\n"
      "gpu=amd\r\n"
      "\r\n"
      "[eDP-1]\r\n"
      "video=/video2.mp4\r\n"
      "unknown=foo\r\n"
      "\r\n"
      "[badgpu]\r\n"
      "video=/x.mp4\r\n"
      "gpu=bogus\r\n"
      "\r\n"
      "[missing]\r\n"
      "gpu=auto\r\n"
      "\r\n"
      "malformed line\r\n"
      "[HDMI-A-1]\r\n"
      "video=/v3.mp4\r\n");

  assert(config_load(&config) == 0);
  assert(config.count == 3);
  assert(strcmp(config.entries[0].output, "DP-1") == 0);
  assert(strcmp(config.entries[0].video_path, "/tmp/a b=c.mp4") == 0);
  assert(config.entries[0].gpu == GPU_AMD);
  assert(strcmp(config.entries[1].output, "eDP-1") == 0);
  assert(strcmp(config.entries[1].video_path, "/video2.mp4") == 0);
  assert(config.entries[1].gpu == GPU_AUTO);
  assert(strcmp(config.entries[2].output, "HDMI-A-1") == 0);
  assert(strcmp(config.entries[2].video_path, "/v3.mp4") == 0);
  assert(config.entries[2].gpu == GPU_AUTO);
  config_free(&config);
}

static void test_entry_limit(const char *base)
{
  char xdg[PATH_MAX];
  char path[PATH_MAX];
  struct Config config = {0};
  FILE *f;
  unsigned i;

  assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
  assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
  assert(config_path(path, sizeof(path)) == 0);
  f = fopen(path, "wb");
  assert(f != NULL);
  for (i = 0; i < IPC_MAX_OUTPUTS + 1; i++)
    fprintf(f, "[OUT-%u]\nvideo=/v-%u.mp4\ngpu=software\n\n", i, i);
  assert(fclose(f) == 0);

  assert(config_load(&config) == 0);
  assert(config.count == IPC_MAX_OUTPUTS);
  assert(strcmp(config.entries[0].output, "OUT-0") == 0);
  assert(config.entries[0].gpu == GPU_SOFTWARE);
  assert(strcmp(config.entries[IPC_MAX_OUTPUTS - 1].output, "OUT-63") == 0);
  config_free(&config);
}

static void test_helpers(void)
{
  struct Config config = {0};

  assert(config_set_entry(&config, "DP-1", "/v1.mp4", GPU_AUTO) == 0);
  assert(config_set_entry(&config, "eDP-1", "/v2.mp4", GPU_INTEL) == 0);
  assert(config_set_entry(&config, "DP-1", "/v3.mp4", GPU_NVIDIA) == 0);
  assert(config.count == 2);
  assert(strcmp(config.entries[0].output, "DP-1") == 0);
  assert(strcmp(config.entries[0].video_path, "/v3.mp4") == 0);
  assert(config.entries[0].gpu == GPU_NVIDIA);
  assert(strcmp(config.entries[1].output, "eDP-1") == 0);
  assert(config_set_entry(&config, "X", "/v.mp4", GPU_UNKNOWN) == -1);
  assert(config_set_entry(&config, "", "/v.mp4", GPU_AUTO) == -1);
  assert(config_remove_output(&config, "missing") == 0);
  assert(config.count == 2);
  assert(config_remove_output(&config, "DP-1") == 0);
  assert(config.count == 1);
  assert(strcmp(config.entries[0].output, "eDP-1") == 0);
  config_remove_all(&config);
  assert(config.count == 0 && config.entries == NULL);
  config_free(&config);
}

static void test_failed_save(const char *base)
{
  char xdg[PATH_MAX];
  char path[PATH_MAX];
  char dir[PATH_MAX];
  char *before;
  struct Config config = {0};
  struct Config after = {0};

  assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
  assert(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);
  assert(config_path(path, sizeof(path)) == 0);
  assert(snprintf(dir, sizeof(dir), "%s/wallpaper", xdg) > 0);
  assert(config_set_entry(&config, "DP-1", "/keep.mp4", GPU_AUTO) == 0);
  assert(config_save(&config) == 0);
  before = read_text(path, NULL);

  assert(config_remove_all != NULL);
  config_remove_all(&config);
  assert(config_set_entry(&config, "DP-1", "/changed.mp4", GPU_NVIDIA) == 0);
  assert(chmod(dir, 0500) == 0);
  assert(config_save(&config) == -1);
  assert(chmod(dir, 0700) == 0);

  {
    char *now = read_text(path, NULL);

    assert(strcmp(before, now) == 0);
    free(now);
  }
  assert(config_load(&after) == 0);
  assert(after.count == 1);
  assert(strcmp(after.entries[0].video_path, "/keep.mp4") == 0);
  assert(after.entries[0].gpu == GPU_AUTO);
  free(before);
  config_free(&after);
  config_free(&config);
}

int main(void)
{
  char tmpl[] = "/tmp/wallpaper-config-XXXXXX";
  char base[PATH_MAX];
  char config_file[PATH_MAX];
  char xdg[PATH_MAX];
  char wallpaper_dir[PATH_MAX];

  assert(mkdtemp(tmpl) != NULL);
  assert(snprintf(base, sizeof(base), "%s", tmpl) > 0);

  test_path_and_empty_load(base);
  test_roundtrip(base);
  test_parse_manual(base);
  test_entry_limit(base);
  test_helpers();
  test_failed_save(base);

  assert(snprintf(xdg, sizeof(xdg), "%s/xdg", base) > 0);
  assert(snprintf(wallpaper_dir, sizeof(wallpaper_dir), "%s/wallpaper",
      xdg) > 0);
  assert(snprintf(config_file, sizeof(config_file), "%s/config",
      wallpaper_dir) > 0);
  (void)unlink(config_file);
  (void)rmdir(wallpaper_dir);
  (void)rmdir(xdg);
  (void)rmdir(base);
  printf("config tests passed\n");
  return 0;
}
