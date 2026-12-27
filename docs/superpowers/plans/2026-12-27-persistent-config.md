# Persistent Wallpaper Configuration Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Persist output assignments (`video`, `output`, `gpu`) in a readable XDG config file, update it on successful `set`/`clear`, and restore assignments automatically when the daemon starts.

**Architecture:** Add a pure `config` module for path resolution, parsing, updating, and atomic rewriting. The daemon loads the config once after Wayland initialization, restores entries sequentially through the existing set transaction mechanism, defers external `set`/`clear` requests until startup restore finishes, and records successful external `set`/`clear` changes back to the file.

**Tech Stack:** C, Meson/Ninja, POSIX filesystem/atomic rename, existing daemon Wayland/EGL and IPC transaction code.

**Spec:** `docs/superpowers/specs/2026-12-27-persistent-config-design.md`

## Global Constraints

- Do not add new external dependencies.
- Config path: `$XDG_CONFIG_HOME/wallpaper/config`, fallback `$HOME/.config/wallpaper/config`; directory mode `0700`, file mode `0600`.
- Config format is readable INI-like: `[output]`, `video=<path>`, optional `gpu=<auto|intel|amd|nvidia|software>` defaulting to `auto`.
- GPU field stores the raw preference string, not the resolved decode selection.
- Missing config file loads as empty; malformed entries are skipped with warnings; duplicate output sections use the last entry.
- Writes are atomic (same-directory temporary file, fsync, close, rename).
- Restore is daemon-only, sequential through regular set transactions, and internal (no IPC response, no config rewrite). Failed restore entries are logged and skipped, and stay in config for the next start.
- External `SET`/`CLEAR` received during startup restore are deferred (at most one) and processed after restore; `LIST` is immediate.
- Config changes happen only after successful external commands. A failed config write logs a warning but does not roll back committed runtime assignments.
- Existing 9 tests and `set`/`clear` atomicity must keep passing. Build/test commands run inside `nix develop`.

## Review Focus

- **Concurrent first client request after spawn:** auto-spawned daemon restoring config must not answer the triggering `set` with busy or apply it before restoring existing entries; one deferred request is processed after restore. Covered by daemon deferral logic and manual restart test.
- **Missing or malformed config entries:** missing video/output or invalid syntax must skip only that entry, log a warning, keep the entry in the file, and let other entries restore. Covered in config tests and restore error path.
- **Paths containing spaces or `=`:** parser must split keys at the first `=` and preserve path contents. Covered in config tests.
- **Failed save after a successful command:** disk/permission failure must leave the live assignment active and report the warning without corrupting an existing config file. Covered by config atomic-write test and daemon warning path.
- **Idle exit during restore:** daemon must not exit between restored entries or before deferred requests are processed. Covered by exit-condition change checking active restore/deferred state.

---

### Task 1: Config Module and Unit Tests

**Files:**
- Create: `include/config.h`
- Create: `src/config.c`
- Create: `tests/test_config.c`
- Modify: `meson.build`

**Interfaces:**
- Produces:
  - `struct ConfigEntry { char *output; char *video_path; enum GpuKind gpu; };`
  - `struct Config { struct ConfigEntry *entries; size_t count; };`
  - `int config_path(char *path, size_t size);`
  - `int config_load(struct Config *config);`
  - `int config_save(const struct Config *config);`
  - `void config_free(struct Config *config);`
  - `int config_set_entry(struct Config *config, const char *output, const char *video_path, enum GpuKind gpu);`
  - `int config_remove_output(struct Config *config, const char *output);`
  - `void config_remove_all(struct Config *config);`
- Consumes: `gpu_kind_parse`, `gpu_kind_name`, `IPC_MAX_OUTPUTS`, `IPC_MAX_STRING`.

- [ ] **Step 1: Write failing config tests**

Create `tests/test_config.c` asserting:
- `config_path` uses `XDG_CONFIG_HOME`, falls back to `$HOME/.config`, and returns `-1` when both are unset.
- Missing file loads an empty config.
- Save/load round-trip for two outputs, including path with spaces and `=` (`"/tmp/a b=c.mp4"`), all GPU names, and omitted `gpu=` defaulting to `GPU_AUTO`.
- Manual file with comments, blank lines, CRLF, duplicate `[DP-1]` sections (last wins), unknown key ignored, invalid `gpu=bogus`, missing `video`, malformed line, and > `IPC_MAX_OUTPUTS` entries (only first `IPC_MAX_OUTPUTS` valid unique outputs loaded).
- `config_set_entry` adds/replaces in order, `config_remove_output` removes or no-ops, `config_remove_all` empties.
- Directory mode `0700`, file mode `0600`, no leftover `*.tmp.*` files after save.
- Failed save (chmod config directory read-only after saving old content) returns `-1` and leaves old file content intact; restore permissions before cleanup.

Use `mkdtemp("/tmp/wallpaper-config-XXXXXX")`, set/unset env vars with `setenv`/`unsetenv`, assert with `<assert.h>`, and remove temp tree at the end.

- [ ] **Step 2: Register test and verify failure**

Add to `meson.build`:

```meson
config_test = executable(
  'test_config',
  ['tests/test_config.c', 'src/config.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('config', config_test)
```

Run `nix develop --command bash -c 'meson setup --reconfigure build >/dev/null && meson compile -C build config_test'`. Expected: fail because config sources do not exist.

- [ ] **Step 3: Implement config module**

`src/config.c`:
- Path resolution via `XDG_CONFIG_HOME` or `HOME/.config`, with `snprintf` bounds checks.
- Parser uses `getline`, strips trailing `\r\n`, trims ASCII spaces/tabs around section names/keys/values, ignores blank/`#` comment lines, splits keys at first `=`, handles `[section]`, validates GPU through `gpu_kind_parse`, requires non-empty video and output, limits string lengths to `IPC_MAX_STRING` and entries to `IPC_MAX_OUTPUTS`, warns to stderr for skipped malformed entries, and flushes an entry when leaving a section/EOF.
- `config_set_entry` validates arguments, replaces matching output strings in place, or appends; rejects `GPU_UNKNOWN` and capacity overflow.
- Save ensures the `wallpaper` config directory exists (create with `0700`, verify directory), uses `mkstemp` on `<config_path>.tmp.XXXXXX`, `fchmod(0600)`, writes sections in order (`[output]\nvideo=...\ngpu=...\n\n`), `fflush` + `fsync` + `fclose`, renames, and unlinks temp on any failure. Empty config writes an empty file.
- Free/remove helpers tolerate NULL and partially initialized structs.

- [ ] **Step 4: Run tests**

Run `nix develop --command bash -c 'meson compile -C build && meson test -C build config --print-errorlogs'`. Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add include/config.h src/config.c tests/test_config.c meson.build
git commit -m "feat: add persistent wallpaper config module"
```

---

### Task 2: Daemon Save, Restore, and Request Deferral

**Files:**
- Modify: `src/daemon.c`

**Interfaces:**
- Consumes: Task 1 `config_load`, `config_save`, `config_set_entry`, `config_remove_output`, `config_remove_all`, `config_free`; existing `ipc_encode_request`/`ipc_decode_request` for deep-copying deferred requests; `server_respond`.
- Produces: daemon startup restore queue, deferred external request slot, config save hooks on successful `set`/`clear`.

- [ ] **Step 1: Add daemon state and config initialization/teardown**

In `src/daemon.c`:
- Include `config.h`.
- Add `int internal;` to `struct PendingSet`.
- Add to `struct Daemon`:
  - `struct Config config;`
  - `size_t restore_index;`
  - `struct DeferredRequest *deferred;` where `DeferredRequest` stores `uint64_t client_id` and owned `struct IpcRequest request`.
- In `daemon_run` after `wayland_init` succeeds, call `config_load(&d.config)`. On failure log `wallpaper daemon: failed to load config` and leave an empty config, continuing startup. If loaded entries exist, log the count; restore starts in the event loop.
- In `daemon_teardown`, free deferred request with `ipc_request_free`, free its struct, and call `config_free(&d.config)`.
- Add `daemon_restore_active(d)` = `d->restore_index < d->config.count`.

- [ ] **Step 2: Refactor set start for internal and external requests**

Split existing `daemon_handle_set` into:
- `static int daemon_start_set(struct Daemon *d, uint64_t client_id, const struct IpcRequest *req, struct IpcResponse *response, int internal)` containing current validation/target/view/pending creation logic, setting `pending->internal = internal`.
- `static int daemon_handle_set(...)` wrapper calling `daemon_start_set(..., 0)`.

Add helper `daemon_restore_step(struct Daemon *d)`:
- Return if `d->pending`, `d->restore_index >= d->config.count`, or restore inactive.
- Build a zeroed local `IpcRequest` with opcode `IPC_OP_SET`, gpu string from `gpu_kind_name(entry->gpu)`, video path from entry->video_path, one-element output array pointing to entry->output.
- Call `daemon_start_set(..., internal=1)` with zeroed response.
- If it returns `0` (immediate error) or `-1`: log `wallpaper daemon: failed to restore '<video>' on output '<output>': <message>` and increment `d->restore_index`; free response if any.
- If it returns `1`, pending is active and `restore_index` advances only when pending completes/fails.

- [ ] **Step 3: Complete/fail internal restore and record external config changes**

In `daemon_fail_pending`:
- For internal pending, do not call `server_respond`; log restore failure with video path/output id and increment `d->restore_index`.
- For external pending, keep existing response behavior.

In `daemon_complete_pending` success path:
- For internal pending, log restored output/video, increment `d->restore_index`, skip response and skip config writes.
- For external pending, before freeing pending, update config for each target output that exists and has a binding in `d->playbacks` after commit: `config_set_entry(&d->config, output->name, pending->video_path, requested_gpu)`. If any helper or `config_save` fails, log a warning to stderr but still return success response.

In `daemon_handle_clear` after runtime detach/view cleanup succeeds:
- If `req->flags & IPC_FLAG_ALL_OUTPUTS`, call `config_remove_all(&d->config)`; otherwise for each target output id still present in output list, call `config_remove_output(&d->config, out->name)`.
- Call `config_save`; on failure log warning but keep success response.

- [ ] **Step 4: Defer external changes during restore and process after**

Add deep-copy helper for `IpcRequest` using `ipc_encode_request` + `ipc_decode_request` (free encoded buffer), and `daemon_free_deferred`.

Split existing `daemon_handle_request` switch into `daemon_dispatch_request` (same behavior) and wrapper `daemon_handle_request`:
- If request opcode is `SET` or `CLEAR` and (`daemon_restore_active(d)` or `d->deferred != NULL`):
  - If `d->pending != NULL` or `d->deferred != NULL`, respond `IPC_STATUS_BUSY` with existing message.
  - Otherwise store deep-copied request and client_id in `d->deferred` and return `1` (client stays pending).
- Otherwise call `daemon_dispatch_request`; `LIST` remains immediate and never deferred.

Add `daemon_deferred_step(struct Daemon *d)`:
- Return unless `d->deferred && !d->pending && !daemon_restore_active(d)`.
- Detach deferred slot, dispatch copied request. If dispatch returns `1`, pending transaction will later respond with stored client_id; if returns `0`, send response via `server_respond` (or send an error response if handler returns `-1`); then free response/request/struct.

In the event loop:
- Call `daemon_restore_step` and `daemon_deferred_step` each iteration while no active pending transaction (before polling is fine as long as they do not race; call both after exit check and before poll).
- Extend idle exit condition so it does not break while `daemon_restore_active(d)` or `d->deferred != NULL`.

- [ ] **Step 5: Build and run all existing tests**

Run `nix develop --command bash -c 'meson compile -C build && meson test -C build --print-errorlogs'`. Expected: all 10 tests PASS (including new `config`).

- [ ] **Step 6: Manual smoke tests in isolated runtime**

With a temp `XDG_RUNTIME_DIR` and temp `XDG_CONFIG_HOME`:
1. Set a video on `DP-1` and `eDP-1`; verify config file contains both sections with video and `gpu=auto`, modes 0600/0700.
2. `clear DP-1`; verify DP-1 section removed and eDP-1 remains.
3. Terminate daemon (SIGTERM), start daemon background, verify eDP-1 restored from config and log shows restore, `shared=1`.
4. Add a config entry with missing video and valid entry; restart daemon and verify valid restores, missing is logged/skipped and remains in config.
5. Verify `clear --all` empties config and daemon exits.
6. Verify failed `set` (missing video) leaves config unchanged.
7. Verify first `set` after restart with existing config restores old entries and then applies new set (deferral race).

- [ ] **Step 7: Commit**

```bash
git add src/daemon.c
git commit -m "feat: save and restore wallpaper config in daemon"
```

---

### Task 3: Documentation and Final Verification

**Files:**
- Modify: `README.md`
- Modify: `README.zh-CN.md`

- [ ] **Step 1: Update READMEs**

In both languages:
- Remove persistence across restarts from out-of-scope list.
- Add "Configuration" section documenting `$XDG_CONFIG_HOME/wallpaper/config` (fallback `~/.config/wallpaper/config`), permissions, INI-like format with example including `video=` and `gpu=`, automatic save on successful `set`/`clear`, automatic sequential restore at daemon startup, malformed/missing entry skip behavior and preservation for next start, raw GPU preference storage, no hot reload, missing config file as empty, and save-failure warning behavior.
- Update troubleshooting with config location and log warning notes.
- Ensure commands use `wallpaper` (no `./build/wallpaper`).

- [ ] **Step 2: Full build/test and git review**

Run `nix develop --command bash -c 'meson setup --reconfigure build >/dev/null && meson compile -C build && meson test -C build --print-errorlogs'`. Expected: 10/10 PASS. Check `git status --short`, `git diff --check`, and commit docs.

```bash
git add README.md README.zh-CN.md
git commit -m "docs: document persistent wallpaper configuration"
```
