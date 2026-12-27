#include "cli.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int parse(int argc, char **argv, struct CliCommand *cmd)
{
  memset(cmd, 0xaa, sizeof(*cmd));
  return cli_parse_args(argc, argv, cmd);
}

static void test_set_forms(void)
{
  char *argv[] = {"wallpaper", "set", "--gpu=amd", "video.mp4",
      "DP-1", "HDMI-A-1", "DP-1"};
  struct CliCommand cmd;
  char *all_argv[] = {"wallpaper", "set", "--gpu", "software", "--all",
      "video.mp4"};
  char *dashdash_argv[] = {"wallpaper", "set", "--", "--all"};
  char *bad_argv1[] = {"wallpaper", "set", "video.mp4", "--all"};
  char *bad_argv2[] = {"wallpaper", "set", "--all", "video.mp4", "DP-1"};
  char *bad_argv3[] = {"wallpaper", "set", "--gpu", "bogus", "video.mp4"};
  char *bad_argv4[] = {"wallpaper", "set", "--gpu"};
  char *bad_argv5[] = {"wallpaper", "set", "--bad", "video.mp4"};
  char *bad_argv6[] = {"wallpaper", "set"};
  char *bad_argv7[] = {"wallpaper", "set", "--"};
  char *bad_argv8[] = {"wallpaper", "set", "video.mp4", "--gpu", "amd"};

  assert(parse(7, argv, &cmd) == 0);
  assert(cmd.kind == CLI_SET);
  assert(cmd.gpu == GPU_AMD);
  assert(strcmp(cmd.video_path, "video.mp4") == 0);
  assert(cmd.output_count == 2);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);
  assert(strcmp(cmd.outputs[1], "HDMI-A-1") == 0);
  assert(cmd.all_outputs == 0);
  assert(cmd.background == 0);

  assert(parse(6, all_argv, &cmd) == 0);
  assert(cmd.kind == CLI_SET);
  assert(cmd.gpu == GPU_SOFTWARE);
  assert(cmd.all_outputs == 1);
  assert(cmd.output_count == 0);
  assert(strcmp(cmd.video_path, "video.mp4") == 0);

  assert(parse(4, dashdash_argv, &cmd) == 0);
  assert(strcmp(cmd.video_path, "--all") == 0);
  assert(cmd.output_count == 0);

  assert(parse(4, bad_argv1, &cmd) == -1);
  assert(parse(5, bad_argv2, &cmd) == -1);
  assert(parse(5, bad_argv3, &cmd) == -1);
  assert(parse(3, bad_argv4, &cmd) == -1);
  assert(parse(4, bad_argv5, &cmd) == -1);
  assert(parse(2, bad_argv6, &cmd) == -1);
  assert(parse(3, bad_argv7, &cmd) == -1);
  assert(parse(5, bad_argv8, &cmd) == -1);
}

static void test_legacy(void)
{
  struct CliCommand cmd;
  char *argv[] = {"wallpaper", "video.mp4"};
  char *gpu_argv[] = {"wallpaper", "--gpu", "nvidia", "video.mp4", "DP-1"};
  char *gpu_eq_argv[] = {"wallpaper", "--gpu=amd", "video.mp4"};
  char *dedupe_argv[] = {"wallpaper", "video.mp4", "DP-1", "DP-1"};
  char *all_argv[] = {"wallpaper", "--all", "video.mp4"};
  char *dashdash_argv[] = {"wallpaper", "--", "--all"};

  assert(parse(2, argv, &cmd) == 0);
  assert(cmd.kind == CLI_SET);
  assert(cmd.gpu == GPU_AUTO);
  assert(strcmp(cmd.video_path, "video.mp4") == 0);
  assert(cmd.output_count == 0);
  assert(cmd.all_outputs == 0);

  assert(parse(5, gpu_argv, &cmd) == 0);
  assert(cmd.gpu == GPU_NVIDIA);
  assert(cmd.output_count == 1);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);

  assert(parse(3, gpu_eq_argv, &cmd) == 0);
  assert(cmd.gpu == GPU_AMD);

  assert(parse(4, dedupe_argv, &cmd) == 0);
  assert(cmd.output_count == 1);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);

  assert(parse(3, all_argv, &cmd) == -1);

  assert(parse(3, dashdash_argv, &cmd) == 0);
  assert(strcmp(cmd.video_path, "--all") == 0);
}

static void test_clear(void)
{
  struct CliCommand cmd;
  char *argv[] = {"wallpaper", "clear", "DP-1"};
  char *dedupe_argv[] = {"wallpaper", "clear", "DP-1", "DP-1", "HDMI-A-1"};
  char *all_argv[] = {"wallpaper", "clear", "--all"};
  char *bad_no_target[] = {"wallpaper", "clear"};
  char *bad_mix1[] = {"wallpaper", "clear", "--all", "DP-1"};
  char *bad_mix2[] = {"wallpaper", "clear", "DP-1", "--all"};
  char *bad_gpu[] = {"wallpaper", "clear", "--gpu", "amd"};

  assert(parse(3, argv, &cmd) == 0);
  assert(cmd.kind == CLI_CLEAR);
  assert(cmd.output_count == 1);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);
  assert(cmd.all_outputs == 0);

  assert(parse(5, dedupe_argv, &cmd) == 0);
  assert(cmd.output_count == 2);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);
  assert(strcmp(cmd.outputs[1], "HDMI-A-1") == 0);

  assert(parse(3, all_argv, &cmd) == 0);
  assert(cmd.kind == CLI_CLEAR);
  assert(cmd.all_outputs == 1);
  assert(cmd.output_count == 0);

  assert(parse(2, bad_no_target, &cmd) == -1);
  assert(parse(4, bad_mix1, &cmd) == -1);
  assert(parse(4, bad_mix2, &cmd) == -1);
  assert(parse(4, bad_gpu, &cmd) == -1);
}

static void test_list_daemon_and_limits(void)
{
  struct CliCommand cmd;
  char *list_argv[] = {"wallpaper", "list"};
  char *list_extra[] = {"wallpaper", "list", "extra"};
  char *list_all[] = {"wallpaper", "list", "--all"};
  char *daemon_argv[] = {"wallpaper", "daemon"};
  char *daemon_bg[] = {"wallpaper", "daemon", "--background"};
  char *daemon_bad[] = {"wallpaper", "daemon", "--bad"};
  char *daemon_extra[] = {"wallpaper", "daemon", "--background", "extra"};
  char *no_args[] = {"wallpaper"};
  char *argv[70];
  char names[65][16];
  int i;

  assert(parse(2, list_argv, &cmd) == 0);
  assert(cmd.kind == CLI_LIST);
  assert(cmd.output_count == 0);

  assert(parse(3, list_extra, &cmd) == -1);
  assert(parse(3, list_all, &cmd) == -1);

  assert(parse(2, daemon_argv, &cmd) == 0);
  assert(cmd.kind == CLI_DAEMON);
  assert(cmd.background == 0);

  assert(parse(3, daemon_bg, &cmd) == 0);
  assert(cmd.kind == CLI_DAEMON);
  assert(cmd.background == 1);

  assert(parse(3, daemon_bad, &cmd) == -1);
  assert(parse(4, daemon_extra, &cmd) == -1);
  assert(parse(1, no_args, &cmd) == -1);
  assert(parse(0, no_args, &cmd) == -1);

  argv[0] = "wallpaper";
  argv[1] = "set";
  argv[2] = "video.mp4";
  for (i = 0; i < 65; i++) {
    snprintf(names[i], sizeof(names[i]), "OUT-%d", i);
    argv[3 + i] = names[i];
  }
  assert(parse(3 + 64, argv, &cmd) == 0);
  assert(cmd.output_count == 64);
  assert(parse(3 + 65, argv, &cmd) == -1);
}

int main(void)
{
  test_set_forms();
  test_legacy();
  test_clear();
  test_list_daemon_and_limits();
  printf("cli tests passed\n");
  return 0;
}
