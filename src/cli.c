#include "cli.h"

#include <stdio.h>
#include <string.h>

static int add_output(struct CliCommand *out, const char *name)
{
  int i;

  if (!name || name[0] == '\0')
    return -1;
  for (i = 0; i < out->output_count; i++) {
    if (strcmp(out->outputs[i], name) == 0)
      return 0;
  }
  if (out->output_count >= 64)
    return -1;
  out->outputs[out->output_count++] = name;
  return 0;
}

static int parse_set_or_legacy(int argc, char **argv, int i, int allow_all,
    struct CliCommand *out)
{
  int options_done = 0;
  int saw_video = 0;

  out->kind = CLI_SET;
  out->gpu = GPU_AUTO;
  while (i < argc) {
    const char *arg = argv[i];

    if (!saw_video) {
      if (!options_done && strcmp(arg, "--") == 0) {
        options_done = 1;
        i++;
        continue;
      }
      if (!options_done && strcmp(arg, "--all") == 0) {
        if (!allow_all)
          return -1;
        out->all_outputs = 1;
        i++;
        continue;
      }
      if (!options_done && strcmp(arg, "--gpu") == 0) {
        if (i + 1 >= argc)
          return -1;
        if (gpu_kind_parse(argv[i + 1], &out->gpu) != 0)
          return -1;
        i += 2;
        continue;
      }
      if (!options_done && strncmp(arg, "--gpu=", 6) == 0) {
        if (gpu_kind_parse(arg + 6, &out->gpu) != 0)
          return -1;
        i++;
        continue;
      }
      if (!options_done && arg[0] == '-')
        return -1;
      if (arg[0] == '\0')
        return -1;
      out->video_path = arg;
      saw_video = 1;
      i++;
      continue;
    }

    if (arg[0] == '-')
      return -1;
    if (add_output(out, arg) != 0)
      return -1;
    i++;
  }

  if (!saw_video)
    return -1;
  if (out->all_outputs && out->output_count > 0)
    return -1;
  return 0;
}

int cli_parse_args(int argc, char **argv, struct CliCommand *out)
{
  const char *first;
  int i;

  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  if (argc < 1 || !argv || !argv[0])
    return -1;
  if (argc < 2)
    return -1;
  first = argv[1];

  if (strcmp(first, "list") == 0) {
    if (argc != 2)
      return -1;
    out->kind = CLI_LIST;
    return 0;
  }

  if (strcmp(first, "daemon") == 0) {
    out->kind = CLI_DAEMON;
    if (argc == 2)
      return 0;
    if (argc == 3 && strcmp(argv[2], "--background") == 0) {
      out->background = 1;
      return 0;
    }
    return -1;
  }

  if (strcmp(first, "clear") == 0) {
    out->kind = CLI_CLEAR;
    for (i = 2; i < argc; i++) {
      const char *arg = argv[i];

      if (arg[0] == '-') {
        if (strcmp(arg, "--all") == 0) {
          out->all_outputs = 1;
          continue;
        }
        return -1;
      }
      if (add_output(out, arg) != 0)
        return -1;
    }
    if (!out->all_outputs && out->output_count == 0)
      return -1;
    if (out->all_outputs && out->output_count > 0)
      return -1;
    return 0;
  }

  if (strcmp(first, "set") == 0)
    return parse_set_or_legacy(argc, argv, 2, 1, out);

  return parse_set_or_legacy(argc, argv, 1, 0, out);
}

void cli_print_usage(const char *program)
{
  const char *name = program && program[0] ? program : "wallpaper";

  fprintf(stderr,
      "Usage:\n"
      "  %s set [--gpu auto|intel|amd|nvidia|software] [--all] <video> [output...]\n"
      "  %s clear [--all] [output...]\n"
      "  %s list\n"
      "  %s daemon [--background]\n"
      "  %s [--gpu auto|intel|amd|nvidia|software] <video> [output...]\n",
      name, name, name, name, name);
}
