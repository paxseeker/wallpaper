#ifndef WALLPAPER_CLI_H
#define WALLPAPER_CLI_H

#include "gpu.h"

enum CliCommandKind {
  CLI_SET,
  CLI_CLEAR,
  CLI_LIST,
  CLI_DAEMON,
};

struct CliCommand {
  enum CliCommandKind kind;
  enum GpuKind gpu;
  const char *video_path;
  const char *outputs[64];
  int output_count;
  int all_outputs;
  int background;
};

int cli_parse_args(int argc, char **argv, struct CliCommand *out);
void cli_print_usage(const char *program);

#endif
