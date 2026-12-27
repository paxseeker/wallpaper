# Client/Daemon Shared Playback Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the single-output foreground wallpaper process with a thin CLI client and a background Wayland/EGL daemon that shares one decoder, clock, decoded frame, and source GL textures across all outputs assigned the same video and decode selection.

**Architecture:** Keep the existing Wayland, FFmpeg/VA-API/CUDA, GPU selection, cover, and YUV modules. Add a pure playback registry, an IPC protocol and non-blocking Unix-socket server, runtime path/lock helpers, and a split renderer (`RenderCore` shared per daemon, `OutputSurface` per output). The daemon owns the single Wayland event loop and transaction state; the client only parses commands, auto-spawns the daemon on `set`, and exchanges framed IPC messages.

**Tech Stack:** C, Meson/Ninja, Wayland client + wlr-layer-shell, EGL/OpenGL ES 2, FFmpeg, VA-API/CUDA interop, POSIX sockets/flock/poll.

**Spec:** `docs/superpowers/specs/2026-12-27-client-daemon-shared-wallpaper-design.md`

## Global Constraints

- Do not add new external dependencies.
- Daemon is single-threaded: all Wayland, EGL/GLES, FFmpeg, IPC, and playback state run on the main loop thread.
- No `wl_shm` and no CPU-frame copies for the existing DMA-BUF path.
- Runtime directory `$XDG_RUNTIME_DIR/wallpaper` is mode `0700`; socket mode is `0600`; accept only peers with matching effective UID via `SO_PEERCRED`.
- IPC: network byte order, 4-byte big-endian frame length prefix, max frame 1 MiB, max string `PATH_MAX`, max 64 outputs, max 32 clients; reject unknown version/opcode/flag bits.
- All outputs use the daemon's single shared `EGLDisplay`/`EGLContext`; one `Playback` per `(st_dev, st_ino)` + resolved `GpuSelection`.
- Existing `--gpu auto|intel|amd|nvidia|software` semantics remain unchanged; legacy `wallpaper <video> [output...]` remains supported; no output means first compositor output.
- `set` and `clear` are atomic: failed transactions leave existing assignments untouched.
- Existing `cover`, `output`, `yuv`, and `gpu` tests must keep passing; build via `meson setup build`, `meson compile -C build`, `meson test -C build`.

## Review Focus

- **File identity and merge:** applying the same video via a symlink/hardlink or a different `--gpu` token that resolves to the same selection must reuse one Playback; a different resolved selection must not merge. Tested in Task 2.
- **Malformed IPC input:** truncated, oversized, unknown-version/opcode frames must not crash or stall the daemon; after an error the server still accepts and serves the next client. Tested in Tasks 1 and 4.
- **CLI conflicts:** `--all` with explicit outputs, `clear` without targets, repeated output names, unknown options, and option forms (`--gpu x`, `--gpu=x`, `--`) must be rejected or deduplicated before any request is sent. Tested in Task 3.
- **Shared-output refcounting:** moving or clearing one output in a shared Playback must keep the Playback alive until the last output leaves; joining an existing Playback must preserve its clock/current frame. Tested in Task 2.
- **Clock edge cases:** first frame initialization, inferred frame duration, late-frame skipping, and EOF rewind must preserve shared synchronization. Tested in Task 2.

---

### Task 1: IPC Protocol Types and Codec

**Files:**
- Create: `include/ipc.h`
- Create: `src/ipc.c`
- Create: `tests/test_ipc.c`
- Modify: `meson.build`

**Interfaces:**
- Produces:
  - `enum IpcOpcode { IPC_OP_SET = 1, IPC_OP_CLEAR = 2, IPC_OP_LIST = 3 };`
  - `#define IPC_FLAG_ALL_OUTPUTS 1u`, `IPC_MAX_FRAME`, `IPC_MAX_STRING`, `IPC_MAX_OUTPUTS`, `IPC_MAX_CLIENTS`
  - `enum IpcStatus { IPC_STATUS_OK = 0, IPC_STATUS_ERROR = 1, IPC_STATUS_INVALID = 2, IPC_STATUS_BUSY = 3, IPC_STATUS_NOT_FOUND = 4 };`
  - `struct IpcRequest { uint16_t opcode; uint32_t flags; char *gpu; char *video_path; char **outputs; uint32_t output_count; };`
  - `struct IpcOutputInfo { char *name; int assigned; char *video_path; uint32_t playback_id; uint32_t shared_count; char *decode_desc; };`
  - `struct IpcSetResult { char *output; uint32_t playback_id; };`
  - `struct IpcResponse { uint16_t opcode; int32_t status; char *message; struct IpcSetResult *assigned; uint32_t assigned_count; struct IpcOutputInfo *list; uint32_t list_count; };`
  - `int ipc_encode_request(const struct IpcRequest *req, uint8_t **buf, size_t *len);`
  - `int ipc_decode_request(const uint8_t *buf, size_t len, struct IpcRequest *out);`
  - `int ipc_encode_response(const struct IpcResponse *resp, uint8_t **buf, size_t *len);`
  - `int ipc_decode_response(const uint8_t *buf, size_t len, struct IpcResponse *out);`
  - `void ipc_request_free(struct IpcRequest *req);`
  - `void ipc_response_free(struct IpcResponse *resp);`
  - `uint32_t ipc_read_be32(const uint8_t *p); void ipc_write_be32(uint8_t *p, uint32_t v);` (frame length helpers used by server/client)
- Wire format matches the spec: request payload `u16 version=1, u16 opcode, u32 flags`, then op-specific strings/arrays; response payload `u16 version=1, u16 opcode, i32 status, message string`, then `LIST` output records or `SET` assigned records. Strings are `u32 length + bytes`, with no terminating NUL.

- [ ] **Step 1: Write the failing codec tests**

In `tests/test_ipc.c`, include `ipc.h`, `assert.h`, `stdlib.h`, `string.h`, and define a helper `make_set_request()` plus tests that assert:

```c
static void test_set_roundtrip(void)
{
  struct IpcRequest in = {0};
  struct IpcRequest out = {0};
  uint8_t *buf = NULL;
  size_t len = 0;

  in.opcode = IPC_OP_SET;
  in.flags = 0;
  in.gpu = "nvidia";
  in.video_path = "/tmp/a b.mp4";
  in.outputs = (char *[]){"DP-1", "HDMI-A-1"};
  in.output_count = 2;
  assert(ipc_encode_request(&in, &buf, &len) == 0);
  assert(len > 0);
  assert(ipc_decode_request(buf, len, &out) == 0);
  assert(out.opcode == IPC_OP_SET && out.flags == 0);
  assert(strcmp(out.gpu, "nvidia") == 0);
  assert(strcmp(out.video_path, "/tmp/a b.mp4") == 0);
  assert(out.output_count == 2);
  assert(strcmp(out.outputs[0], "DP-1") == 0);
  assert(strcmp(out.outputs[1], "HDMI-A-1") == 0);
  free(buf);
  ipc_request_free(&out);
}
```

Add corresponding tests for: `CLEAR` with `--all`, `LIST` request; `LIST` response containing one assigned and one unassigned output (assert all fields); `SET` response with assigned records; malformed inputs `len == 0`, truncated payload, string length larger than remaining bytes, output count > `IPC_MAX_OUTPUTS`, unknown version (flip version byte), unknown opcode, unknown flag bit, and malformed response status/records. Every malformed decode must return `-1` and leave `out` safe to pass to the free function.

- [ ] **Step 2: Register the test and verify it fails**

In `meson.build`, add:

```meson
ipc_test = executable(
  'test_ipc',
  ['tests/test_ipc.c', 'src/ipc.c'],
  include_directories: include_directories('./include'),
)
test('ipc', ipc_test)
```

Run: `meson setup build && meson compile -C build test_ipc` (if `build` already exists use `meson compile -C build`). Expected: compile fails because `include/ipc.h` and `src/ipc.c` do not exist.

- [ ] **Step 3: Implement `include/ipc.h` and `src/ipc.c`**

Implement bounds-checked big-endian string/array readers and writers, deep-copy construction for decode, and free functions that tolerate partially initialized structs. Validate all limits and reject trailing bytes after a valid payload. `ipc_write_be32`/`ipc_read_be32` are the 4-byte frame-length helpers; server/client framing uses them around the payload returned by encode/decode.

- [ ] **Step 4: Run the IPC tests**

Run: `meson compile -C build && meson test -C build ipc --print-errorlogs`. Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add include/ipc.h src/ipc.c tests/test_ipc.c meson.build
git commit -m "feat: add daemon IPC protocol codec"
```

---

### Task 2: Playback Registry and Shared Clock State

**Files:**
- Create: `include/playback.h`
- Create: `src/playback.c`
- Create: `tests/test_playback.c`
- Modify: `meson.build`

**Interfaces:**
- Produces (public structs/fields are declared in `include/playback.h`):
  - `struct PlaybackKey { dev_t video_dev; ino_t video_ino; enum GpuKind decode_gpu; enum DecodeBackend backend; char device[64]; int cpu_transfer; };`
  - `struct PlaybackOps { void (*release_frame)(struct VideoFrame *frame); void (*destroy_video)(void *video); };`
  - `struct Playback { struct wl_list link; uint32_t id; struct PlaybackKey key; char *video_path; void *video; double video_aspect; struct VideoFrame current; int has_current; int frame_prepared; double start_time; double prev_pts; int has_prev_pts; double frame_duration; struct wl_list outputs; };`
  - `struct PlaybackOutput { struct wl_list link; struct Playback *playback; uint32_t output_id; void *view; };`
  - `struct PlaybackRegistry { struct wl_list playbacks; struct wl_list outputs; uint32_t next_id; struct PlaybackOps ops; };`
  - `void playback_registry_init(struct PlaybackRegistry *reg, const struct PlaybackOps *ops);`
  - `void playback_registry_destroy(struct PlaybackRegistry *reg);`
  - `int playback_key_from_path(const char *path, const struct GpuSelection *selection, struct PlaybackKey *out);`
  - `int playback_key_equal(const struct PlaybackKey *a, const struct PlaybackKey *b);`
  - `struct Playback *playback_find(struct PlaybackRegistry *reg, const struct PlaybackKey *key);`
  - `struct Playback *playback_create(struct PlaybackRegistry *reg, const struct PlaybackKey *key, const char *video_path, void *video, double aspect);`
  - `void playback_destroy(struct PlaybackRegistry *reg, struct Playback *playback);` (requires zero attached outputs)
  - `int playback_registry_empty(const struct PlaybackRegistry *reg);`
  - `struct PlaybackOutput *playback_output_find(struct PlaybackRegistry *reg, uint32_t output_id);`
  - `int playback_attach_output(struct PlaybackRegistry *reg, struct Playback *playback, uint32_t output_id, void *view);` (fails if `output_id` is already attached)
  - `struct Playback *playback_detach_output(struct PlaybackRegistry *reg, uint32_t output_id);` (returns old Playback, frees the binding)
  - `int playback_output_count(const struct Playback *playback);`
  - `void playback_set_initial_frame(struct Playback *playback, struct VideoFrame *frame, double now);`
  - `int playback_frame_due(const struct Playback *playback, double now);`
  - `void playback_current_presented(struct Playback *playback);`
  - `int playback_accept_next_frame(struct Playback *playback, struct VideoFrame *frame, double now);` (returns `1` for skipped, `0` for accepted, `-1` for invalid input)
  - `void playback_rewind_clock(struct Playback *playback, double now);`
- Clock semantics: `playback_set_initial_frame` transfers `*frame` into `current` (caller's frame is zeroed), sets `start_time = now - pts`, `prev_pts = pts`, `has_prev_pts = 1`, default `frame_duration = 1.0/30.0`. `playback_accept_next_frame` infers duration from `pts - prev_pts` when in `(0.001, 1.0)`, skips and releases the frame (returning `1`) when `start_time + pts + frame_duration < now` while updating `prev_pts`, and otherwise stores it as `current` (`has_current = 1`, `frame_prepared = 0`). `playback_current_presented` records `prev_pts`, releases `current` through `ops.release_frame`, clears `has_current` and `frame_prepared`. `playback_rewind_clock` sets `start_time = now` and `has_prev_pts = 0`.

- [ ] **Step 1: Write failing playback tests**

In `tests/test_playback.c`, use no-op callbacks that count releases/destroys, and test:

```c
static struct PlaybackKey key_for(dev_t dev, ino_t ino, enum GpuKind gpu,
    enum DecodeBackend backend, const char *device, int cpu_transfer)
{
  struct PlaybackKey key = {0};
  key.video_dev = dev;
  key.video_ino = ino;
  key.decode_gpu = gpu;
  key.backend = backend;
  snprintf(key.device, sizeof(key.device), "%s", device);
  key.cpu_transfer = cpu_transfer;
  return key;
}
```

Assertions:
- Creating two keys with identical fields have `playback_key_equal(...) == 1`; changing any of dev/ino/gpu/backend/device/cpu_transfer makes it `0`.
- `playback_create` assigns increasing IDs and `playback_find` finds the matching key; `playback_registry_empty` transitions correctly.
- `playback_attach_output(reg, pb, 100, (void *)1)` makes `playback_output_find(reg, 100)->view == (void *)1`; attaching output 100 again fails; attaching output 101 increments count to 2; `playback_detach_output(reg, 100)` returns `pb`, leaves output 101 attached; detaching 101 returns `pb` and count is 0; `playback_destroy` calls `destroy_video` once and frees path/current frame. Also test moving output 100 from pb1 to pb2: detach returns pb1, pb1 count becomes 0, attaching to pb2 makes pb2 count 1 and `playback_output_find(reg, 100)->playback == pb2`.
- Clock: initial frame has `has_current == 1`, `start_time` offset, `frame_due(pb, 11.0)` true for pts 1.0 at now 10.0; `current_presented` releases and clears current; accept next frame at pts 1.033 updates duration to ~0.033; feed a frame older than `start_time + pts + duration` and assert return `1`, release count increments, and `has_current == 0`; then accept a due frame and assert return `0`, `has_current == 1`; `rewind_clock(pb, 20.0)` sets `start_time == 20.0` and `has_prev_pts == 0`.
- File identity: create a temp directory with `mkdtemp`, create `video.mp4` via `mkstemp`/`write`, then `link()` a hardlink and `symlink()` a symlink; assert `playback_key_from_path` for all three paths produces equal `playback_key_equal` keys for the same `GpuSelection`, and a different selection produces a non-equal key. Remove temp files at end.
- `playback_registry_destroy` releases all frames, destroys all videos, and frees all output bindings (including a binding whose PB is destroyed via registry teardown).

- [ ] **Step 2: Register the test and verify it fails**

Add to `meson.build`:

```meson
playback_test = executable(
  'test_playback',
  ['tests/test_playback.c', 'src/playback.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('playback', playback_test)
```

Run: `meson compile -C build test_playback`. Expected: compile fails because `include/playback.h` and `src/playback.c` do not exist.

- [ ] **Step 3: Implement `include/playback.h` and `src/playback.c`**

Use `wl_list` for all lists and `wl_list_for_each_safe` for destruction. `playback_key_from_path` uses `stat()` (follows symlinks, reports the underlying inode), copies the `GpuSelection` fields into the key, and returns `-1` on `stat` failure or null/invalid args. `playback_destroy` calls the injected ops, frees `video_path`, and does not free `view` pointers owned by the daemon.

- [ ] **Step 4: Run playback tests**

Run: `meson compile -C build && meson test -C build playback --print-errorlogs`. Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add include/playback.h src/playback.c tests/test_playback.c meson.build
git commit -m "feat: add shared playback registry and clock state"
```

---

### Task 3: CLI Argument Parser

**Files:**
- Create: `include/cli.h`
- Create: `src/cli.c`
- Create: `tests/test_cli.c`
- Modify: `meson.build`

**Interfaces:**
- Produces:
  - `enum CliCommandKind { CLI_SET, CLI_CLEAR, CLI_LIST, CLI_DAEMON };`
  - `struct CliCommand { enum CliCommandKind kind; enum GpuKind gpu; const char *video_path; const char *outputs[64]; int output_count; int all_outputs; int background; };`
  - `int cli_parse_args(int argc, char **argv, struct CliCommand *out);` (returns 0 on valid command, -1 on usage error)
  - `void cli_print_usage(const char *program);`
- Parsing rules: first argument `set|clear|list|daemon` selects a subcommand; otherwise the legacy form is parsed as `set` with default GPU `GPU_AUTO`. For `set` and legacy, `--gpu <value>`, `--gpu=<value>`, and (for `set` only) `--all` are recognized only before the video path; `--` ends option parsing before the video path. After the video path every token is an output name, and a token starting with `-` is an unknown-option error. `clear` requires `--all` or at least one output; `--all` with explicit outputs is an error; duplicate output names are removed preserving first occurrence; `list` takes no arguments; `daemon` accepts only optional `--background`. Unknown options, missing values, missing video, invalid GPU names, and extra arguments on `list`/`clear` forms return `-1`.

- [ ] **Step 1: Write failing CLI parser tests**

In `tests/test_cli.c`, include `cli.h`, `assert.h`, `string.h`, and write a helper that runs an argument vector and returns the parse result. Assertions:

```c
static void test_set_forms(void)
{
  char *argv[] = {"wallpaper", "set", "--gpu=amd", "video.mp4",
      "DP-1", "HDMI-A-1", "DP-1"};
  struct CliCommand cmd;
  assert(cli_parse_args(6, argv, &cmd) == 0);
  assert(cmd.kind == CLI_SET);
  assert(cmd.gpu == GPU_AMD);
  assert(strcmp(cmd.video_path, "video.mp4") == 0);
  assert(cmd.output_count == 2);
  assert(strcmp(cmd.outputs[0], "DP-1") == 0);
  assert(strcmp(cmd.outputs[1], "HDMI-A-1") == 0);
  assert(cmd.all_outputs == 0);
}
```

Add tests for legacy `{"wallpaper", "video.mp4"}` (first output default means `output_count == 0`, `gpu == GPU_AUTO`), legacy with `--gpu nvidia`, `set --all video.mp4`, `set video.mp4 --all` (error: options are only valid before the video path), `set -- --all` treats `--all` as video path, `clear DP-1` and `clear --all`, `clear` with no target (error), `clear --all DP-1` (error), `list` with an extra arg (error), `daemon --background`, `daemon --bad` (error), invalid GPU value (error), missing `--gpu` value (error), unknown option (error), and `set` without video (error).

- [ ] **Step 2: Register the test and verify it fails**

Add to `meson.build`:

```meson
cli_test = executable(
  'test_cli',
  ['tests/test_cli.c', 'src/cli.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('cli', cli_test)
```

Run: `meson compile -C build test_cli`. Expected: compile fails because `include/cli.h` and `src/cli.c` do not exist.

- [ ] **Step 3: Implement `include/cli.h` and `src/cli.c`**

Keep parsing pure (no I/O, no env access, no allocation). `cli_print_usage` prints the subcommands and legacy usage matching the spec, including `set`, `clear --all`, `list`, `daemon`, `--gpu`, and legacy `<video> [output...]`.

- [ ] **Step 4: Run CLI tests**

Run: `meson compile -C build && meson test -C build cli --print-errorlogs`. Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add include/cli.h src/cli.c tests/test_cli.c meson.build
git commit -m "feat: add client CLI argument parser"
```

---

### Task 4: Runtime Paths/Lock and Non-Blocking IPC Server

**Files:**
- Create: `include/runtime.h`
- Create: `src/runtime.c`
- Create: `tests/test_runtime.c`
- Create: `include/server.h`
- Create: `src/server.c`
- Create: `tests/test_server.c`
- Modify: `meson.build`

**Interfaces:**
- `include/runtime.h` produces:
  - `uint64_t runtime_display_hash(const char *wayland_display);` (FNV-1a 64 over exact bytes)
  - `int runtime_paths(char *socket_path, size_t socket_size, char *log_path, size_t log_size);` (reads `XDG_RUNTIME_DIR` and `WAYLAND_DISPLAY`, defaulting missing `WAYLAND_DISPLAY` to `"wayland-0"`; returns `-1` if `XDG_RUNTIME_DIR` is missing/empty or buffers too small)
  - `int runtime_dir_ensure(void);` (creates `$XDG_RUNTIME_DIR/wallpaper` with `0700`, verifies it is a directory)
  - `int runtime_lock_acquire(void);` (returns an open locked fd `>= 0`, or `-1`; returns `-1` with `errno == EWOULDBLOCK` when another daemon holds it)
  - `void runtime_lock_release(int fd);`
- `include/server.h` produces:
  - `typedef int (*IpcRequestHandler)(void *data, uint64_t client_id, const struct IpcRequest *request, struct IpcResponse *response);` return `0` = response filled synchronously, `1` = pending (daemon will call `server_respond` later), `< 0` = close without reply.
  - `struct IpcServer;`
  - `struct IpcServer *server_create(const char *socket_path, IpcRequestHandler handler, void *data);` (unlinks existing path, binds `SOCK_STREAM` non-blocking, listens, sets socket mode `0600`; checks `SO_PEERCRED` on accept and rejects mismatched UID)
  - `void server_destroy(struct IpcServer *server);` (closes clients/listener, unlinks socket path)
  - `int server_listen_fd(const struct IpcServer *server);`
  - `int server_client_count(const struct IpcServer *server);`
  - `int server_client_fd(const struct IpcServer *server, int index);`
  - `short server_client_events(const struct IpcServer *server, int index);`
  - `int server_accept(struct IpcServer *server);` (non-blocking accept loop, up to 32 clients)
  - `int server_client_ready(struct IpcServer *server, int fd, short revents);` (reads/writes non-blocking buffers, decodes complete frame, invokes handler, encodes/frees response, closes after sync response; malformed framing returns an error response when possible and closes)
  - `int server_respond(struct IpcServer *server, uint64_t client_id, const struct IpcResponse *response);` (completes a pending request; encodes and frees response; no-op/error if client vanished; the handler receives `client_id` from `server_client_ready` and stores it for later use)

- [ ] **Step 1: Write failing runtime tests**

In `tests/test_runtime.c`, create a temp dir with `mkdtemp`, set `XDG_RUNTIME_DIR` and `WAYLAND_DISPLAY` with `setenv`, and assert:

```c
char sock[256], log[256];
assert(runtime_display_hash("wayland-0") == runtime_display_hash("wayland-0"));
assert(runtime_display_hash("wayland-0") != runtime_display_hash("wayland-1"));
assert(runtime_paths(sock, sizeof(sock), log, sizeof(log)) == 0);
assert(strstr(sock, "/wallpaper/daemon-") != NULL);
assert(strstr(sock, ".sock") != NULL);
assert(strstr(log, "/wallpaper/daemon-") != NULL && strstr(log, ".log") != NULL);
assert(runtime_dir_ensure() == 0);
int lock1 = runtime_lock_acquire();
assert(lock1 >= 0);
int lock2 = runtime_lock_acquire();
assert(lock2 == -1 && errno == EWOULDBLOCK);
runtime_lock_release(lock1);
```

Also assert `runtime_paths` fails when `XDG_RUNTIME_DIR` is unset, and `runtime_dir_ensure` leaves the directory mode `0700` (use `stat` and mask permissions).

- [ ] **Step 2: Write failing server tests**

In `tests/test_server.c`, use a temp socket path under a `mkdtemp` directory. Provide a handler that increments a call counter and either fills a synchronous `LIST` response or returns `1` for deferred mode (controlled by a flag in the test context). Test:
1. `server_create` succeeds; a client `socket()`/`connect()` succeeds; drive `server_accept` then `server_client_ready` in a small poll loop; for a `LIST` request the client receives a decodable response with `IPC_STATUS_OK` and the handler was called once.
2. Deferred mode: handler returns `1`; verify client has not yet received a full response, then call `server_respond(server, client_id, &response)` and verify the client receives the response.
3. Malformed input: connect a second client, send a 4-byte header claiming `IPC_MAX_FRAME + 1`, run poll/server handling, assert the client sees EOF or an error response; then connect a third client with a valid request and assert it still succeeds (server remains responsive).
4. `server_destroy` removes the socket path.

Use non-blocking client sockets or `poll()` with a 1-second timeout so tests cannot hang. Close all fds and clean temp files.

- [ ] **Step 3: Register tests and verify failure**

Add to `meson.build`:

```meson
runtime_test = executable(
  'test_runtime',
  ['tests/test_runtime.c', 'src/runtime.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('runtime', runtime_test)

server_test = executable(
  'test_server',
  ['tests/test_server.c', 'src/server.c', 'src/ipc.c'],
  include_directories: include_directories('./include'),
)
test('server', server_test)
```

Run: `meson compile -C build test_runtime test_server`. Expected: compile fails because the new headers/sources do not exist.

- [ ] **Step 4: Implement runtime and server modules**

Runtime implementation uses `open(..., O_CREAT|O_RDWR, 0600)` and `flock(fd, LOCK_EX|LOCK_NB)` on `daemon-<hash>.lock`; ensure `runtime_dir_ensure` is called before opening. Server connection state stores input/output buffers (bounded by `IPC_MAX_FRAME`), expected payload length header, pending/sent state, and `client_id` counter. On `POLLHUP`/`POLLERR`/`POLLNVAL`, close and free the client. When a deferred response is sent, mark the connection `close_after_write = 1`. `server_client_ready` never blocks reading/writing.

- [ ] **Step 5: Run runtime and server tests**

Run: `meson compile -C build && meson test -C build runtime server --print-errorlogs`. Expected: PASS. If `test_server` cannot complete a read/write in one call, loop on `poll()` with `server_client_fd`/`server_client_events` until received/EAGAIN.

- [ ] **Step 6: Commit**

```bash
git add include/runtime.h src/runtime.c tests/test_runtime.c \
  include/server.h src/server.c tests/test_server.c meson.build
git commit -m "feat: add runtime paths/lock and non-blocking IPC server"
```

### Task 5: Split Renderer into Shared RenderCore and Per-Output OutputSurface

**Files:**
- Create: `include/render_core.h`
- Create: `src/render_core.c`
- Create: `include/output_surface.h`
- Create: `src/output_surface.c`
- Modify: `src/wallpaper.c`
- Delete: `include/renderer.h`, `src/renderer.c`
- Modify: `meson.build`

**Interfaces:**
- `include/output_surface.h` produces:
  - `struct OutputSurface;`
  - `struct OutputSurface *output_surface_create(struct Wayland *wl, struct Output *output);`
  - `void output_surface_destroy(struct OutputSurface *surface);`
  - `int output_surface_is_configured(const struct OutputSurface *surface);`
  - `int output_surface_is_closed(const struct OutputSurface *surface);`
  - `int output_surface_pixel_width(const struct OutputSurface *surface);`
  - `int output_surface_pixel_height(const struct OutputSurface *surface);`
  - `uint32_t output_surface_global_name(const struct OutputSurface *surface);`
  - `void output_surface_set_aspect(struct OutputSurface *surface, double aspect);`
- `include/render_core.h` produces:
  - `struct RenderCore;`
  - `struct RenderCore *render_core_create(struct wl_display *display, struct OutputSurface *first_surface);`
  - `void render_core_destroy(struct RenderCore *core);`
  - `int render_core_attach_output(struct RenderCore *core, struct OutputSurface *surface);`
  - `int render_core_resize_output(struct RenderCore *core, struct OutputSurface *surface, int width, int height);`
  - `void render_core_detach_output(struct RenderCore *core, struct OutputSurface *surface);`
  - `int render_core_gpu_info(struct RenderCore *core, enum GpuKind *kind, char *render_node, size_t render_node_size);`
  - `int render_core_cuda_interop_available(struct RenderCore *core);`
  - `int render_core_prepare_frame(struct RenderCore *core, const struct VideoFrame *frame);`
  - `void render_core_clear_frame(struct RenderCore *core);`
  - `int render_core_draw(struct RenderCore *core, struct OutputSurface *surface, const struct VideoFrame *frame);`
  - `int render_core_present(struct RenderCore *core, struct OutputSurface *surface);`
- Behavior:
  - `OutputSurface` owns `wl_surface`, `zwlr_layer_surface_v1`, layer-shell configure/closed listener, configured/closed flags, logical/pixel dimensions, scale handling, and `video_aspect`; it creates and commits the background layer surface exactly as `wallpaper.c` does today and sets `wl_surface_set_buffer_scale` on configure.
  - `RenderCore` owns the single `EGLDisplay`, `EGLConfig`, `EGLContext`, shader programs, VAO/VBO, extension pointers, shared DMA external texture/`EGLImage`, shared CPU Y/UV textures/staging, CUDA interop objects/textures, and GPU-kind/CUDA-available detection. It creates one `wl_egl_window` + `EGLSurface` per attached `OutputSurface` keyed by surface pointer.
  - `render_core_prepare_frame` performs import/upload/CUDA copy once for the frame and stores the prepared kind/textures; it does not draw. `render_core_draw` only makes the target surface current, computes per-output cover transform from `output_surface` dimensions and aspect, binds the already-prepared shared texture(s), and draws. `render_core_present` calls `eglSwapBuffers` for that output and flushes the Wayland display. `render_core_clear_frame` destroys the current DMA-BUF texture/image and clears the prepared flag; CPU/CUDA textures remain allocated for reuse until core destroy.
  - Creating/destroying/resizing an `OutputSurface` only affects that output's EGL window/surface; `RenderCore` and other outputs remain valid.

- [ ] **Step 1: Create the new renderer modules**

Copy the rendering logic from `src/renderer.c` into `src/render_core.c`/`src/output_surface.c` and split it as described. Move layer-surface creation/listener/configure logic out of `src/wallpaper.c` into `output_surface.c`. Keep all existing shader source, cover transform, YUV matrix, DMA-BUF import validation, error messages, and CUDA interop calls behavior-compatible.

- [ ] **Step 2: Adapt `src/wallpaper.c` to the new APIs**

Replace its local layer-surface/EGL windows with `OutputSurface` and `RenderCore`. Create the `OutputSurface` after selecting the target output; wait for `output_surface_is_configured`/`closed`; create `RenderCore`; query GPU/CUDA; set aspect on the surface; in the loop call `render_core_resize_output` when surface dimensions change, and call `render_core_prepare_frame`, `render_core_draw`, `render_core_present`, `render_core_clear_frame`, `video_frame_release` per frame. Keep `wallpaper_run`'s signature unchanged for this task so `main.c` still works. Destroy `RenderCore` and `OutputSurface` in teardown.

- [ ] **Step 3: Update Meson sources and remove old renderer**

In `meson.build`, replace `src/renderer.c` with `src/render_core.c` and `src/output_surface.c`; remove `include/renderer.h`/`src/renderer.c`.

Run: `meson compile -C build`. Expected: build succeeds with no references to `renderer.h`/`renderer.c`.

- [ ] **Step 4: Run existing tests**

Run: `meson test -C build --print-errorlogs`. Expected: all existing tests (`cover`, `output`, `yuv`, `gpu`) still pass.

- [ ] **Step 5: Commit**

```bash
git add include/render_core.h src/render_core.c include/output_surface.h \
  src/output_surface.c src/wallpaper.c meson.build include/renderer.h \
  src/renderer.c
git commit -m "refactor: split renderer into shared core and output surfaces"
```

---

### Task 6: Daemon Main Loop, Output Tracking, and Shared Playback Tick

**Files:**
- Create: `include/daemon.h`
- Create: `src/daemon.c`
- Modify: `meson.build`

**Interfaces:**
- Produces: `int daemon_run(int background);` (returns 0 on clean TTY/signal exit, nonzero on startup failure; `background != 0` performs `setsid()`, redirects stdin to `/dev/null` and stdout/stderr to the runtime log file in append mode).
- Internal daemon structures in `src/daemon.c`:
  - `struct OutputView { struct wl_list link; uint32_t output_id; struct OutputSurface *surface; int assigned; };`
  - `struct Daemon { struct Wayland wl; struct RenderCore *core; struct GpuInventory inventory; int inventory_scanned; enum GpuKind render_gpu; char render_node[64]; int render_gpu_known; struct PlaybackRegistry playbacks; struct IpcServer *server; struct wl_list views; int stop; int had_playback; struct PendingSet *pending; };` (`PendingSet` is completed in Task 7; `pending` may be unused until then.)
- Internal functions to implement in this task (exact names/signatures):
  - `static struct Output *daemon_find_output_by_global(struct Daemon *d, uint32_t id);`
  - `static struct Output *daemon_find_output_by_name(struct Daemon *d, const char *name);`
  - `static struct OutputView *daemon_find_view(struct Daemon *d, uint32_t id);`
  - `static void daemon_fill_list_response(struct Daemon *d, struct IpcResponse *resp);`
  - `static void daemon_advance_playback(struct Daemon *d, struct Playback *pb, double now);`
  - `static void daemon_playback_tick(struct Daemon *d, double now);`
  - `static void daemon_cleanup_lost_outputs(struct Daemon *d);`
  - `static int daemon_handle_request(void *data, uint64_t client_id, const struct IpcRequest *request, struct IpcResponse *response);`
  - `static int daemon_next_timeout_ms(struct Daemon *d, double now, double *next_deadline);`
- IPC handling in this task: implement `LIST` fully using current Wayland outputs, current Playback bindings, and playback metadata (`video_path`, `id`, `playback_output_count`, resolved `decode_gpu`/`backend`/`device`/`cpu_transfer` formatted into `decode_desc`). Return `IPC_STATUS_ERROR` "set/clear handled in next task" for SET/CLEAR; Task 7 replaces that branch.
- Playback tick behavior: for each Playback with `has_current` and `playback_frame_due(pb, now)`: if `core` is NULL, skip/error (no set yet); if `frame_prepared == 0`, call `render_core_prepare_frame(core, &pb->current)` once and set `frame_prepared = 1`; iterate attached `PlaybackOutput` bindings using the `view` pointer to get the `OutputView`/`OutputSurface`; for each attached output call `render_core_draw` then `render_core_present`; on output failure log and detach/destroy only that output view/binding; after all outputs, call `render_core_clear_frame(core)` then `playback_current_presented(pb)`; if the Playback still has outputs, decode the next frame with `video_next_frame(pb->video, &frame)` in a loop:
  - return `< 0`: log error, destroy Playback;
  - return `1` (EOF): call `video_rewind(pb->video)`, `playback_rewind_clock(pb, now_seconds())`, continue decode;
  - return `0`: call `playback_accept_next_frame(pb, &frame, now)`; if it returns `1` (skipped), continue decode; if `0`, stop loop with new current frame; if `<0`, release frame if needed, destroy Playback.
  - After destroying any Playback, stop iterating it safely with `wl_list_for_each_safe`; if it had a prepared frame, clear core frame before destroy.
- `daemon_cleanup_lost_outputs`: scan `views`; if `daemon_find_output_by_global` is NULL, detach its `PlaybackOutput` binding if present via `playback_detach_output`, destroy the Playback if now empty, call `render_core_detach_output` if core exists, call `output_surface_destroy`, remove/free the view. When a Playback becomes empty and `video_close` runs through the Playback ops, release/free its frame through `video_frame_release` wrapper.
- Playback ops on daemon init: `release_frame = video_frame_release`, `destroy_video` wrapper calling `video_close`.
- Main loop and lifecycle:
  1. Call `runtime_dir_ensure()` and `runtime_paths()`; then if background: `setsid()`, open the log path with `O_WRONLY|O_CREAT|O_APPEND` mode `0600`, redirect stdin to `/dev/null` and stdout/stderr to the log fd; set `umask(0077)`.
  2. Install `SIGINT`/`SIGTERM` handlers that set a `volatile sig_atomic_t` stop flag; acquire `runtime_lock_acquire()`; if lock fails with `EWOULDBLOCK` exit 0 (another daemon owns it); any other error log and return nonzero.
  3. `wayland_init(&d.wl)`; `playback_registry_init(&d.playbacks, ops)`; `wl_list_init(&d.views)`; `server_create(socket_path, daemon_handle_request, &d)`. On failure clean up already-created pieces and unlock.
  4. Loop until stop flag, Wayland disconnect, or (`had_playback && playback_registry_empty(&d.playbacks) && pending == NULL && server_client_count(d.server) == 0`):
     - Compute `timeout_ms` from nearest due Playback (`start_time + current.pts`) capped at 1000 ms; build `pollfd` array: `[0]` = `wl_display_get_fd(d.wl.display)` (`POLLIN`), `[1]` = `server_listen_fd(d.server)` (`POLLIN`), then each `server_client_fd/events` for existing clients.
     - `poll()` handling `EINTR`; on `POLLIN` for wl fd call `wl_display_dispatch`; call `wl_display_dispatch_pending` and `wl_display_flush` (ignore `EAGAIN`); on `POLLERR|POLLHUP|POLLNVAL` for wl fd set stop; if listen fd readable call `server_accept`; for each existing client snapshot if ready call `server_client_ready(server, fd, revents)`; then `daemon_cleanup_lost_outputs(d)`; for each view with a configured surface and `d->core != NULL`, call `render_core_resize_output(d->core, view->surface, output_surface_pixel_width(view->surface), output_surface_pixel_height(view->surface))` (no-op when unchanged); `daemon_playback_tick(d, now_seconds())`; for each PB if `playback_output_count > 0` set `had_playback = 1`.
  5. Teardown in order: destroy all Playbacks (releases frames/videos), iterate views: `render_core_detach_output` if core, `output_surface_destroy`, free view; `render_core_destroy`; `server_destroy`; `wayland_destroy`; `runtime_lock_release(lock_fd)`; return 0.
- Do not wire `main.c` to `daemon_run` yet; this task only compiles and links the daemon module into the executable.

- [ ] **Step 1: Implement daemon header and initial daemon module**

Write `include/daemon.h` and `src/daemon.c` with the structures/loop/tick/LIST handling above (SET/CLEAR stubs). Use monotonic `now_seconds()` via `clock_gettime(CLOCK_MONOTONIC)` as in current `wallpaper.c`. Add `src/daemon.c`, `src/ipc.c`, `src/playback.c`, `src/runtime.c`, `src/server.c` to the executable sources in `meson.build` (keep existing files until Task 8 removes them).

- [ ] **Step 2: Build and run tests**

Run: `meson compile -C build && meson test -C build --print-errorlogs`. Expected: build succeeds; existing and new unit tests pass.

- [ ] **Step 3: Commit**

```bash
git add include/daemon.h src/daemon.c meson.build
git commit -m "feat: add daemon event loop and shared playback ticking"
```

---

### Task 7: Atomic SET/CLEAR Transactions, Pending Configure, and Hot-Removal

**Files:**
- Modify: `src/daemon.c`
- Modify: `src/runtime.c` only if background log/redirect helpers are needed; otherwise no change.

**Interfaces:**
- Add internal `struct PendingSet` and single pointer `struct PendingSet *pending` in `struct Daemon`. `PendingSet` stores the client id, copied request strings/flags, deadline, and per-target entries `{ uint32_t output_id; int created_view; }` plus counts; it must not retain `OutputView *` pointers across loop iterations—always re-find views by output id so hot-removal cannot leave dangling pointers.
- Add internal functions:
  - `static int daemon_resolve_targets(struct Daemon *d, const struct IpcRequest *req, uint32_t *ids, uint32_t *count_out, struct IpcResponse *error_resp);`
  - `static struct OutputView *daemon_ensure_view(struct Daemon *d, struct Output *output, int *created);`
  - `static void daemon_destroy_view(struct Daemon *d, struct OutputView *view);`
  - `static int daemon_ensure_core(struct Daemon *d, struct OutputSurface *first_surface, int *created_core, struct IpcResponse *error_resp);`
  - `static int daemon_prepare_playback(struct Daemon *d, const struct IpcRequest *req, const struct PlaybackKey *key, double now, struct Playback **pb_out, struct IpcResponse *error_resp);`
  - `static void daemon_fail_pending(struct Daemon *d, const char *message);`
  - `static void daemon_complete_pending(struct Daemon *d, double now);`
  - `static void daemon_pending_step(struct Daemon *d, double now);`
  - `static void daemon_free_pending(struct PendingSet *pending);`
  - `static int daemon_handle_set(struct Daemon *d, uint64_t client_id, const struct IpcRequest *req, struct IpcResponse *response);`
  - `static int daemon_handle_clear(struct Daemon *d, const struct IpcRequest *req, struct IpcResponse *response);`
- Target resolution rules:
  - `IPC_FLAG_ALL_OUTPUTS` on SET: all current Wayland outputs in list order; error if none.
  - Explicit outputs on SET/CLEAR: resolve exact `Output.name`; error `IPC_STATUS_NOT_FOUND` if any name is unknown; deduplicate by `global_name` preserving first occurrence. Compiler-compositor outputs with no name cannot be selected explicitly (same as current behavior).
  - SET with neither flag nor outputs: first Wayland output; error if none.
  - CLEAR requires `--all` or at least one explicit output; codec/client already rejects empty, daemon also validates.
- `SET` transaction flow:
  1. If `pending != NULL`, return `IPC_STATUS_BUSY` ("another wallpaper change is in progress").
  2. Parse GPU string with `gpu_kind_parse`; require nonempty video path. Resolve target output IDs and validate outputs exist. Copy request strings/target IDs into a heap `PendingSet`; set `deadline = now + 5.0`.
  3. For each target ID, find existing `OutputView`; if none create `OutputSurface` and `OutputView`, mark the pending target entry `created_view = 1`, and keep the new view in `d.views`. If an `OutputSurface` exists but is closed, fail transaction and roll back new views. Existing views assigned to another Playback are reused unchanged until commit.
  4. `daemon_handle_set` always returns `1` with the connection pending after creating `PendingSet` (even if all surfaces are already configured); the daemon loop calls `daemon_pending_step` on its next iteration, which runs `daemon_complete_pending` once all new surfaces are configured. Do not modify existing playbacks in the handler.
  5. `daemon_pending_step`: check timeout and that every target output still exists (and its view still exists) and every new surface is not closed; if any new surface is not yet configured return. Then run `daemon_complete_pending`.
- `daemon_complete_pending` steps:
  1. If `d->core == NULL`: call `render_core_create(d->wl.display, first_target_surface)`; set `created_core = 1`. If inventory not scanned, call `gpu_inventory_scan`; query `render_core_gpu_info` into `d->render_gpu`/`d->render_node`; store `render_gpu_known = 1`. For each other target surface not already attached call `render_core_attach_output`; record newly attached surfaces for rollback. If `d->core` already exists, attach only newly created surfaces.
  2. Resolve `GpuSelection` with `gpu_select(requested_gpu, d->render_gpu, d->render_node, &d->inventory, render_core_cuda_interop_available(d->core), &selection)`. On failure roll back and reply error.
  3. Compute `PlaybackKey` via `playback_key_from_path(video_path, &selection, &key)`. Find existing `Playback` with `playback_find`; if absent open `struct Video *video = video_open(video_path, &selection)`, decode first frame with `video_next_frame(video, &first)` (fail on `< 0`; return error "video has no decodable frames" on `1`), get `video_aspect(video)`, create `Playback` via `playback_create(&d->playbacks, &key, video_path, video, aspect)`, and call `playback_set_initial_frame(pb, &first, now)`. If an existing `pb` matches, keep its decoder/clock/current frame and aspect.
  4. Commit atomically after all fallible preparation succeeds:
     - For each target output: if it has an old `PlaybackOutput` binding whose playback differs from `pb`, `playback_detach_output` it and destroy old `Playback` via `playback_destroy` if `playback_output_count(old_pb) == 0` (clear shared core frame first if `old_pb->frame_prepared`); ensure the output has an `OutputView`; set `view->assigned = 1`; call `playback_attach_output(&d->playbacks, pb, output_id, view)`; call `output_surface_set_aspect(view->surface, pb->video_aspect)`.
     - For newly attached outputs to an existing `pb` with `pb->has_current`: if `pb->frame_prepared == 0`, call `render_core_prepare_frame(d->core, &pb->current)` once and set `pb->frame_prepared = 1`; call `render_core_draw(d->core, view->surface, &pb->current)` and `render_core_present(d->core, view->surface)` to show the current frame immediately. On draw/present failure, log and detach only that output (destroying a newly created view/surface if it was created by this transaction) and continue; if no outputs remain on `pb`, destroy `pb`.
     - Mark `d->had_playback = 1` if any playback exists.
  5. Fill response `opcode = IPC_OP_SET`, `status = IPC_STATUS_OK`, message `"assigned %u output(s)"`, one `IpcSetResult` per unique target with output name and `pb->id` (use the attached target id for each). Send with `server_respond(d->server, pending->client_id, &resp)` and free pending.
  6. On any failure before commit: destroy only views/surfaces whose `created_view` is set and that still exist in `d.views` (they may already have been removed by hot-removal), detach only surfaces newly attached in this transaction, destroy `RenderCore` if `created_core`, free pending, and call `server_respond` with an error status/message. Never detach/modify previously committed outputs.
- `CLEAR` transaction flow (synchronous handler; return `IPC_STATUS_BUSY` if `pending != NULL`):
  1. Resolve target IDs (for `--all` use all current outputs; do not treat empty list with no flag as default). Validate names and dedupe.
  2. For each target: if `OutputView` exists, detach binding via `playback_detach_output` if present; if old PB has zero outputs, `playback_destroy` it (if core exists and its frame was prepared, `render_core_clear_frame` as needed); `render_core_detach_output` if core exists; `output_surface_destroy`; remove/free view. If output has no view/binding, no-op.
  3. Fill response status OK, message `"cleared %u output(s)"` where the count is the number of resolved target IDs (`assigned_count = 0`, `list = NULL`).
  4. Leave the main loop's exit condition `had_playback && registry_empty && pending == NULL && server_client_count == 0` to stop daemon after the response connection closes.
- Output loss (cleanup path): if a view being removed is referenced by a pending transaction target, leave pending to fail in its next `daemon_pending_step`; after cleanup, `daemon_cleanup_lost_outputs` follows Task 6 detach/destroy semantics. If all playbacks empty after cleanup and `had_playback` is set, daemon exits when clients/pending are drained.
- `daemon_handle_request` dispatch: LIST always allowed; SET (`IPC_OP_SET`) -> `daemon_handle_set`; CLEAR (`IPC_OP_CLEAR`) -> `daemon_handle_clear`; unknown opcode -> `IPC_STATUS_INVALID`. `server` owns freeing request after handler returns; pending copies all strings/IDs.

- [ ] **Step 1: Implement pending SET/CLEAR transactions**

Modify `src/daemon.c` with the structures and functions above. Add `daemon_pending_step(d, now_seconds())` to the main loop after `daemon_cleanup_lost_outputs` and before `daemon_playback_tick`; ensure pending failures call `server_respond` with an error response and never leave stale `OutputView`s or `PlaybackOutput` bindings.

- [ ] **Step 2: Build and test**

Run: `meson compile -C build && meson test -C build --print-errorlogs`. Expected: build succeeds; all unit tests pass (daemon integration is verified manually in Task 9).

- [ ] **Step 3: Commit**

```bash
git add src/daemon.c
git commit -m "feat: add atomic daemon set and clear transactions"
```

---

### Task 8: Client Transport/Auto-Spawn, Main Dispatch, and Legacy Removal

**Files:**
- Create: `include/client.h`
- Create: `src/client.c`
- Modify: `src/main.c`
- Delete: `src/wallpaper.c`, `include/wallpaper.h`
- Modify: `meson.build`

**Interfaces:**
- `include/client.h` produces `int client_execute(const struct CliCommand *command);` (returns 0 success, -1 failure).
- `src/client.c` internal helpers:
  - `static int connect_daemon(const char *socket_path);`
  - `static int spawn_daemon(void);` (fork/exec `/proc/self/exe` with args `wallpaper daemon --background`, child stdin/out/err initially inherited or closed; daemon handles log redirection; return 0 if fork/exec attempted)
  - `static int connect_or_spawn(const char *socket_path, int allow_spawn);` (requirement: for SET retry connect for up to 5 seconds with ~20 ms sleeps after spawn; for LIST/CLEAR do a single connect; treat ENOENT/ECONNREFUSED with allow_spawn=0 as no-daemon)
  - `static int send_request_frame(int fd, const struct IpcRequest *req);`
  - `static int recv_response_frame(int fd, struct IpcResponse *resp);` (4-byte big-endian length prefix; set `SO_RCVTIMEO` 10s; read exact bytes; decode)
  - `static int print_response(const struct CliCommand *cmd, const struct IpcResponse *resp);`
- `client_execute` behavior:
  - Build `IpcRequest` with duplicated strings: SET has `opcode=IPC_OP_SET`, `flags = cmd->all_outputs ? IPC_FLAG_ALL_OUTPUTS : 0`, `gpu = gpu_kind_name(cmd->gpu)`, video path, output names; CLEAR has opcode CLEAR, flags all, outputs; LIST has opcode LIST. Free request with `ipc_request_free` after sending.
  - Get paths via `runtime_paths`. For SET call `connect_or_spawn(path, 1)`; if spawn/connect fails, print error and mention log path, return -1. For CLEAR/LIST call `connect_or_spawn(path, 0)`: if no daemon, LIST prints `no active wallpapers` to stdout and returns 0; CLEAR returns 0 with no output. Other socket errors report and return -1.
  - On response status != `IPC_STATUS_OK`: print `resp.message` (fallback generic) to stderr and return -1.
  - On success: SET/CLEAR print `resp.message` to stdout; LIST for each `IpcOutputInfo`: if `assigned` print `"%s: %s playback=%u shared=%u %s\n"` with `name, video_path, playback_id, shared_count, decode_desc`; else print `"%s: none\n"` with `name`. Return 0.
- `src/main.c`:
  - `#include "cli.h"`, `"client.h"`, `"daemon.h"`.
  - Parse with `cli_parse_args(argc, argv, &cmd)`; on failure call `cli_print_usage(argv[0])` and return 1.
  - If `cmd.kind == CLI_DAEMON`, return `daemon_run(cmd.background) == 0 ? 0 : 1`; else return `client_execute(&cmd) == 0 ? 0 : 1`.
  - Remove old `find_output`, `parse_args`, `print_usage`, and old `Wayland`/`wallpaper_run` boilerplate.
- Final executable source list in `meson.build`:
  `src/main.c`, `src/client.c`, `src/cli.c`, `src/daemon.c`, `src/server.c`, `src/runtime.c`, `src/ipc.c`, `src/playback.c`, `src/wayland.c`, `src/output.c`, `src/video.c`, `src/gpu.c`, `src/yuv.c`, `src/render_core.c`, `src/output_surface.c`, `src/cuda_gl.c`, `src/cover.c` plus protocol sources. Remove `src/wallpaper.c`; keep all test targets.
- Legacy `wallpaper <video> [output...]` is handled entirely by `cli_parse_args` mapping to `CLI_SET`; no separate runtime path.

- [ ] **Step 1: Implement client transport and main dispatch**

Create `include/client.h`/`src/client.c` and rewrite `src/main.c` as above. Remove `src/wallpaper.c` and `include/wallpaper.h`; update `meson.build` sources. Keep existing `protocol` scanner rules and library dependencies unchanged.

- [ ] **Step 2: Build, test, and smoke-check no-daemon paths**

Run: `meson compile -C build && meson test -C build --print-errorlogs`. Expected: PASS.
Then run:
- `XDG_RUNTIME_DIR=$(mktemp -d) ./build/wallpaper list` -> prints `no active wallpapers`, exit 0, does not spawn a daemon.
- `./build/wallpaper list extra` -> usage error, exit nonzero.
- `XDG_RUNTIME_DIR=$(mktemp -d) ./build/wallpaper clear --all` -> exit 0 without spawning a daemon.

- [ ] **Step 3: Commit**

```bash
git add include/client.h src/client.c src/main.c meson.build
git rm src/wallpaper.c include/wallpaper.h
git commit -m "feat: wire client/daemon CLI and remove legacy runner"
```

---

### Task 9: Documentation and Full Verification

**Files:**
- Modify: `README.md`
- Modify: `README.zh-CN.md`

**Interfaces:**
- Documentation must describe:
  - CLI commands: `set`, `clear`, `list`, `daemon`, legacy invocation, `--gpu`, `--all`, default first output.
  - Auto-spawn/lifecycle: CLI starts daemon on `set`, daemon exits after last wallpaper is cleared/removed, socket/log location and permissions.
  - Architecture/data flow: daemon owns Wayland/EGL/decoders; client is thin CLI.
  - Shared memory behavior: same file + same resolved decode selection shares one decoder, frame, source textures; each output still has its own layer surface/render target; cross-GPU texture sharing out of scope.
  - Updated project structure listing new modules.
- Keep the bilingual READMEs consistent with each other.

- [ ] **Step 1: Update both READMEs**

Replace the single-process usage/working-principle/project-structure sections with the client/daemon commands and shared-playback explanation. Preserve the existing dependency, build, Nix, troubleshooting, and license sections, updating troubleshooting for daemon log/socket hints.

- [ ] **Step 2: Run full automated verification**

Run: `meson setup build` (if needed), `meson compile -C build`, `meson test -C build --print-errorlogs`. Expected: build succeeds and all tests (`cover`, `output`, `yuv`, `gpu`, `ipc`, `playback`, `cli`, `runtime`, `server`) pass.
Run `git status --short` and confirm only intended files are present and no build/local artifacts are tracked.

- [ ] **Step 3: Manual Wayland verification checklist (record results in final report; perform when a Wayland session is available)**

1. Start with two outputs: `./build/wallpaper set video.mp4 DP-1 HDMI-A-1`; confirm both display synchronized playback; `./build/wallpaper list` shows one Playback ID with `shared=2`.
2. Add a third output while playing: `./build/wallpaper set video.mp4 eDP-1`; confirm it joins without restarting/duplicating decode; `shared=3`.
3. Test different aspect/resolution outputs and confirm per-output cover cropping with shared source frame.
4. `./build/wallpaper clear DP-1` leaves Playback alive for remaining outputs; `./build/wallpaper clear --all` destroys it and daemon exits; next `set` auto-starts daemon; check socket/log and `pgrep wallpaper` have no leaked/stuck daemon.
5. Run two different videos (or same video with different resolved `--gpu` selections) on separate outputs and confirm independent playbacks.
6. Test legacy `./build/wallpaper video.mp4` and `--gpu`; test output removal/resize and Wayland disconnect cleanup.
7. Optionally run `nix build` when Nix is available.

- [ ] **Step 4: Commit**

```bash
git add README.md README.zh-CN.md
git commit -m "docs: document client-daemon architecture and shared playback"
```

