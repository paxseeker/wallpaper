#include "cli.h"
#include "client.h"
#include "daemon.h"

int main(int argc, char **argv)
{
  struct CliCommand command;

  if (cli_parse_args(argc, argv, &command) != 0) {
    cli_print_usage(argv && argv[0] ? argv[0] : "wallpaper");
    return 1;
  }
  if (command.kind == CLI_DAEMON)
    return daemon_run(command.background) == 0 ? 0 : 1;
  return client_execute(&command) == 0 ? 0 : 1;
}
