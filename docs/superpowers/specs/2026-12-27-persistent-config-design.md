# Persistent Wallpaper Configuration Design

Date: 2026-12-27
Status: Approved
Branch: `feature/client-daemon-shared-wallpaper`

## Goal

Persist wallpaper assignments (`video path`, `output`, and GPU preference) in a
user-readable config file so assignments survive daemon restarts and can be
restored automatically when the daemon starts.

The daemon remains the source of truth for live playback state. The CLI remains
a thin client; it does not read or write the config file directly.

## Non-Goals

- Hot reloading the config file while the daemon is running.
- Reloading config on `SIGHUP`.
- Restoring entries automatically when an output is hot-plugged after startup;
  entries for temporarily missing outputs are skipped at startup and retried on
  the next daemon start.
- Systemd/autostart integration.
- Audio, playlists, pause/seek, or static images.

## Config File

### Location and Permissions

- Path: `$XDG_CONFIG_HOME/wallpaper/config` when `XDG_CONFIG_HOME` is set and
  non-empty.
- Fallback when `XDG_CONFIG_HOME` is unset/empty:
  `$HOME/.config/wallpaper/config`.
- If neither path can be determined, config loading/saving is unavailable; the
  daemon logs a warning and continues without persistence.
- The `wallpaper` config directory is created with mode `0700` if missing. The
  config file is written with mode `0600`.
- A missing config file is treated as an empty config, not an error.

### Format

UTF-8/plain-text INI-like format with one section per output:

```ini
# wallpaper assignments
[DP-1]
video=/home/user/Videos/wallpaper.mp4
gpu=auto

[eDP-1]
video=/home/user/Videos/another.mp4
gpu=intel
```

Rules:

- Lines are separated by `\n`; a trailing `\r` is accepted.
- Blank lines and lines whose first non-whitespace character is `#` are
  ignored. Inline comments are not supported, so `#` is allowed in paths.
- `[<output>]` starts an output entry. Output names are trimmed of surrounding
  ASCII spaces/tabs inside the brackets and must be non-empty.
- Keys are `video` and `gpu`, split at the first `=`. The key is trimmed and
  matched case-sensitively. The value is trimmed of leading/trailing ASCII
  spaces/tabs. Paths may contain spaces and `=` characters.
- `video` is required for an entry; `gpu` defaults to `auto` when omitted.
- Allowed `gpu` values are `auto`, `intel`, `amd`, `nvidia`, and `software`.
- Unknown keys are ignored. Malformed lines, invalid GPU values, entries
  missing `video`, and entries beyond `IPC_MAX_OUTPUTS` are skipped with a
  warning written to stderr.
- Duplicate sections replace the earlier entry for the same output (last one
  wins).
- The GPU field stores the raw preference string (`auto`, `intel`, etc.), not
  the resolved GPU/decode selection. On restore the daemon resolves it again
  using current hardware, matching normal `--gpu` semantics.
- Entries are stored and rewritten in config order. New outputs append; an
  existing output is updated in place.

## Config Module

Add a standalone pure module without new dependencies:

- `include/config.h`
- `src/config.c`
- `tests/test_config.c`

Responsibilities:

- Resolve the config path from environment variables.
- Create the config directory with mode `0700`.
- Parse a config file into a dynamically allocated list of entries:
  output name, video path, and parsed `enum GpuKind`.
- Serialize entries back to the text format.
- Atomically write the file: write to a temporary file in the same directory
  (mode `0600`), flush/`fsync`, close, then `rename` over the target; remove the
  temporary file on failure.
- Provide helpers to replace/add an output entry and remove one or all entries.
- Tolerate partially initialized structures in free/cleanup functions.

Suggested public API:

```c
struct ConfigEntry {
  char *output;
  char *video_path;
  enum GpuKind gpu;
};

struct Config {
  struct ConfigEntry *entries;
  size_t count;
};

int config_path(char *path, size_t size);
int config_load(struct Config *config);
int config_save(const struct Config *config);
void config_free(struct Config *config);
int config_set_entry(struct Config *config, const char *output,
    const char *video_path, enum GpuKind gpu);
int config_remove_output(struct Config *config, const char *output);
void config_remove_all(struct Config *config);
```

`config_load` returns `0` both for a loaded config and a missing file (with an
empty config); it returns `-1` for unrecoverable errors such as allocation
failure or `config_path` failure. Malformed entries are skipped individually.

## Daemon Integration

### Loading and Startup Restore

After Wayland initialization has discovered outputs, the daemon loads the
config. Config entries are restored automatically whenever the daemon starts,
whether via `wallpaper set` auto-spawn or foreground/background
`wallpaper daemon`.

Restore behavior:

- Entries are restored sequentially, one output entry at a time, reusing the
  existing set transaction path (GPU selection, playback sharing, output surface
  configure, rollback).
- A restored entry behaves like `set --gpu <stored-gpu> <video> <output>`.
- Multiple restored entries with the same video file and resolved selection
  share one playback through the existing registry key, clock, frame stream,
  and source textures.
- If an entry fails (output not found, video missing/unreadable, decode failure,
  renderer failure, configure timeout, etc.), the daemon logs the failure and
  continues with the remaining entries. The failed entry stays in the config
  file so a later daemon start can retry it.
- Restoring an entry is internal: it produces no IPC response and does not
  rewrite the config file.
- The daemon does not take the idle-exit path while startup restore entries
  remain pending; it only exits automatically after restore has finished and
  the normal last-playback-cleared condition is met.
- Config is loaded only once at startup. Manual edits take effect on the next
  daemon start.

### Interaction with Client Requests

- `LIST` requests are always answered immediately.
- External `SET`/`CLEAR` requests received while startup restore is still in
  progress are deferred (at most one) and processed after restore completes, so
  an auto-spawned `set` issued right after startup cannot race ahead of the
  restored assignments or get a busy error from internal restore.
- A second external `SET`/`CLEAR` while one is already deferred (or while a
  normal client transaction is pending) receives the existing busy response.
- Once restore finishes, normal single-pending-client transaction behavior is
  unchanged.

### Saving Changes

- Config updates happen only after a successful external command:
  - `SET` success (including legacy invocation): for each successfully assigned
    target output, add or replace its config entry with the requested video
    path and raw GPU preference, then save atomically. Entries for other
    outputs are untouched.
  - Explicit `CLEAR` success: remove the named output entries and save.
  - `clear --all` success: remove all config entries, including entries for
    outputs currently absent, and save an empty config.
  - Runtime cleanup when an output disappears does not modify the config file;
    its entry is retried on the next daemon start.
- Failed `set`/`clear` transactions leave the config file untouched.
- `clear` with no daemon remains a successful no-op and does not modify the
  config file; clearing an existing output with no wallpaper remains
  idempotent.
- If saving the config file fails, log a warning to stderr; the already
  committed runtime assignment remains active and the command still succeeds.

## Testing

Add a `config` unit test target in Meson covering:

- Config path resolution with `XDG_CONFIG_HOME`, fallback to `HOME/.config`, and
  failure when both are unavailable.
- Creating the config directory with mode `0700` and writing the file with mode
  `0600`.
- Missing file load as empty config.
- Round-trip save/load with comments, blank lines, CRLF, spaces and `=` inside
  video paths, optional `gpu` defaulting to `auto`, and all GPU names.
- Duplicate output sections (last wins), unknown keys, invalid GPU values,
  missing `video`, malformed lines, and entry-count limit handling.
- Add/replace/remove/remove-all helpers.
- Atomic save leaves no temporary file on success and does not corrupt an
  existing file on a failed write when a failure can be induced.

Existing unit tests must keep passing. Manual verification should cover:
auto-save after `set`/`clear`, daemon restart restoring assignments and shared
playback, missing video/output entry skipped while others restore, manual edit
applied on next daemon start, and failed `set` leaving config untouched.

## Documentation

Update `README.md` and `README.zh-CN.md`:

- Remove persistence from the out-of-scope list.
- Document config path, format, automatic save/restore behavior, failure
  behavior, and that manual edits take effect on the next daemon start.
- Add a config file example and lifecycle notes.
