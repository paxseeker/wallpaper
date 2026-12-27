# Client/Daemon Architecture with Shared Multi-Output Playback Design

Date: 2026-12-27
Status: Approved
Branch: `feature/client-daemon-shared-wallpaper`

## Goal

Refactor `wallpaper` from a single process that owns one output and one
decoder into a client/daemon architecture:

- A background daemon owns the Wayland connection, EGL/GLES renderer(s),
  decoders, playback clocks, and output layer surfaces.
- The CLI is a thin client that sends commands over a Unix domain socket.
- Applying the same video with the same decode selection to multiple outputs
  uses one decoder, one playback clock, one decoded frame stream, and one set
  of source GPU textures.

The project answer to "can two or more monitors share one without extra
memory?" is:

- **Shared:** decoder context and internal frame pool, current decoded frame
  (DMA-BUF, CPU NV12, or CUDA), imported `EGLImage`, source GL textures, and
  per-frame upload/CUDA-to-GL copy work.
- **Not shared:** each output still owns its layer surface, EGLSurface/swap
  chain, and compositor-visible render target at its own resolution. Those
  buffers cannot be eliminated by the daemon.

Sharing is governed by file identity plus the resolved GPU/decode selection.
Different video files or different decode selections do not share a decoder or
source texture.

## Non-Goals for v1

- Audio, pause/resume/seek, playlists, static image wallpapers.
- Persistent configuration across daemon restarts.
- Content-based deduplication of different files.
- Sharing GL textures across distinct `EGLDisplay`s or distinct render GPUs.
- Multiple EGL render GPUs inside one daemon. All outputs render through the
  daemon's single shared EGL context; the compositor remains responsible for
  any cross-GPU scanout.
- Changes to existing `--gpu auto|intel|amd|nvidia|software` semantics.
- Rotation metadata, 10-bit/HDR, or formats unsupported by the existing
  decode/render pipeline.

## Process Architecture

A single `wallpaper` executable has two roles.

### Daemon

The daemon is a per-Wayland-display singleton discovered through a Unix domain
socket. It owns:

- One Wayland client connection (`wl_display`, registry, output list,
  compositor, layer shell).
- One shared `RenderCore` (EGLDisplay, EGLContext, EGLConfig, shader programs,
  shared source textures). It is created lazily with the first configured
  output surface and kept until daemon exit.
- One `OutputView` per output that currently has a wallpaper surface.
- A list of `Playback` objects, each with one `Video` decoder and one shared
  clock/frame stream.
- The IPC listener and active client connections.
- All state is single-threaded. Wayland, IPC, EGL/GLES, and FFmpeg calls run on
  the daemon's main loop thread; no locks are required between them.

The daemon can also be run in the foreground with `wallpaper daemon` for
debugging. When auto-spawned, the daemon detaches from the invoking terminal
with `setsid`, redirects stdin to `/dev/null`, and appends diagnostics to its
log file. Manual foreground daemons log to stderr.

### Client CLI

The client parses arguments, validates the local environment, connects to the
daemon socket, sends one request, prints any response, and exits. It does not
connect to Wayland or initialize EGL/GLES.

Commands:

- `wallpaper set [--gpu auto|intel|amd|nvidia|software] <video> [output...]`
  - Without outputs or `--all`, target the first output reported by the
    compositor (preserves current behavior).
  - `--all`: target every currently known output.
  - Explicit output names may be repeated and are deduplicated in order.
  - `--all` combined with explicit output names is a usage error.
- `wallpaper clear [output...] | wallpaper clear --all`
  - At least one output or `--all` is required.
  - `clear` is idempotent for an existing output that has no wallpaper.
  - If no daemon is running, `clear` succeeds as a no-op.
- `wallpaper list`
  - Lists all known outputs in Wayland output order, including unassigned
    outputs. Each assigned output shows video path, Playback ID, number of
    outputs sharing that Playback, and decode/transfer information.
  - If no daemon is running, prints `no active wallpapers` and exits 0
    without starting a daemon.
- `wallpaper <video> [output...]` is a legacy alias for
  `wallpaper set <video> [output...]`.
- `wallpaper daemon` runs the daemon in the foreground.
- `wallpaper daemon --background` is the internal detached entry point used by
  auto-start; it is not part of the normal user-facing workflow.

Reserved command words (`set`, `clear`, `list`, `daemon`) are recognized only
as the first argument. A video file whose name collides with one of them can
be passed as `./<name>` or after `set`.

### Socket Path, Permissions, and Auto-Start

- Runtime directory: `$XDG_RUNTIME_DIR/wallpaper`, created with mode `0700` if
  missing.
- Socket path:
  `$XDG_RUNTIME_DIR/wallpaper/daemon-<hash>.sock`, where `<hash>` is the
  16-hex-digit FNV-1a 64-bit hash of the exact `WAYLAND_DISPLAY` value. This
  keeps separate Wayland displays in the same `XDG_RUNTIME_DIR` isolated.
- Log path: `$XDG_RUNTIME_DIR/wallpaper/daemon-<hash>.log`.
- Socket file mode `0600`. The daemon verifies `SO_PEERCRED` and accepts only
  connections whose effective UID matches its own.
- Auto-spawn is used only by `set`. `clear` and `list` never spawn a daemon.
  If no daemon is reachable, `clear` succeeds as a no-op and `list` reports no
  active wallpapers.
- Auto-spawn procedure:
  1. Client forks and execs `wallpaper daemon --background` with the current
     `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR`, and related Wayland environment.
  2. Daemon takes an exclusive non-blocking `flock` on
     `$XDG_RUNTIME_DIR/wallpaper/daemon-<hash>.lock`. Failure means another
     daemon is already running or starting; it exits 0. The lock holder
     removes a stale socket path before `bind()`.
  3. Client retries connect until the daemon responds or a 5-second startup
     timeout expires. On timeout it reports failure and points to the log file.
- Daemon exits cleanly when the last `Playback`/assignment is cleared or all
  outputs are removed. On exit it destroys all layer surfaces and GPU/decoder
  resources, closes the listener, and unlinks the socket.

## Shared Playback Model

### Share Key and Merge Rule

Each `set` resolves its request into a `PlaybackKey`:

```c
struct PlaybackKey {
  dev_t video_dev;
  ino_t video_ino;
  enum GpuKind decode_gpu;
  enum DecodeBackend backend;
  char device[64];
  int cpu_transfer;
};
```

- Video identity is `(st_dev, st_ino)` from `stat()` on the requested path.
  Symlinks and hard links to the same file therefore merge.
- GPU fields are the resolved `GpuSelection` produced by the existing
  `gpu_inventory_scan`/`gpu_select` logic using the daemon's render GPU and the
  requested `--gpu`. Requests with different requested tokens that resolve to
  the same selection (for example `auto` resolving to `intel`) merge.
- The Playback retains the user-facing video path from its first creation for
  listing/logging; the key does not depend on path spelling.
- If a matching active Playback exists, all newly targeted outputs attach to
  it without opening another `Video`.
- If no matching Playback exists, the daemon opens one new `Video` and decodes
  its first frame before committing the request.
- Changing a target output from one Playback to another detaches it from the
  old Playback. If that was the old Playback's last output, the old Playback
  is destroyed and its decoder freed.

### Playback State and Synchronization

A `Playback` owns:

- `PlaybackKey` and display path.
- One `struct Video *`.
- One shared clock: `start_time`, `prev_pts`, `has_prev_pts`,
  `frame_duration`, and current `VideoFrame` plus `has_current`.
- A list of attached `OutputView`s.
- A stable numeric Playback ID for `list` output.
- An active/failed state.

All attached outputs display the same frame at the same video timestamp. Each
output independently computes its cover-fit viewport and crop for its own
logical/pixel dimensions and scale, so different resolutions and aspect ratios
share the same source frame without stretching.

Joining an existing Playback:

1. The new output's surface is created and configured before commit.
2. The output attaches to the existing Playback without changing its clock or
   decoder state.
3. The daemon immediately draws the Playback's current frame to the newly
   attached output (if the Playback has a current frame), then includes it in
   normal ticks. It does not restart, seek, or advance the shared decoder.

The existing frame pacing rules are preserved per Playback:

- `frame_duration` is inferred from adjacent timestamps when the delta is
  between 0.001 s and 1.0 s.
- Late frames are skipped by advancing until the current frame is due, using
  the shared `start_time + pts + frame_duration` check.
- End of stream rewinds the shared `Video`, sets `start_time = now`, and
  resets timestamp tracking for the Playback.

## Sharing and Memory Accounting

For N outputs attached to one Playback:

- **One** FFmpeg demuxer/codec context and hardware frame pool.
- **One** current decoded `AVFrame`/DMA-BUF/CPU NV12/CUDA frame for the
  Playback, held until every attached output has completed its present step
  for that tick.
- **One** `RenderCore` import/upload per frame:
  - VA-API DMA-BUF: one `EGLImage` + external texture binding per source frame.
  - CPU NV12: one Y/UV texture upload per source frame.
  - CUDA: one CUDA-to-GL copy into shared Y/UV textures per source frame.
- **N** output layer surfaces, EGLSurfaces, and compositor-facing render
  targets, each at its own pixel size/scale. Compositor swap-chain allocation is
  driver/compositor dependent and cannot be shared by the daemon.
- **No** per-output decoder, decoded frame copy, `EGLImage` import, source
  texture set, or CPU/CUDA upload copy for the same Playback.

`Playback.current` owns the frame. `RenderCore` only borrows it while preparing
and sampling the shared texture. Source texture/`EGLImage` cleanup for the
previous frame happens only after all attached outputs have finished their
draw/present calls for the current frame.

## Renderer Refactor

Split the current monolithic `Renderer` into two concepts.

### `RenderCore` (one per daemon)

- Owns `EGLDisplay`, `EGLConfig`, `EGLContext`, extension entry points,
  compiled shader programs, VAO/VBO, and shared source texture resources
  (DMA external texture/`EGLImage`, CPU Y/UV textures and staging buffer, CUDA
  interop state and Y/UV textures).
- `render_core_init(display, first_output_surface)`: sets up EGL using the
  first configured output's Wayland surface, queries render GPU and CUDA
  interop availability, and keeps the context alive afterward.
- `render_core_prepare_frame(core, frame)`: performs the one-time per-frame
  source preparation (DMA import, CPU upload, or CUDA copy) and makes the
  shared textures ready for sampling.
- `render_core_clear_frame(core)`: destroys/releases the current imported
  source resources after the last output is done with it.
- Holds the shared vertex/fragment programs and common GL state; no output
  dimensions live here.

### `OutputSurface` (one per assigned output)

- Owns the `wl_surface`, `zwlr_layer_surface_v1`, `wl_egl_window`,
  `EGLSurface`, output identity, pixel dimensions, and video aspect.
- Created when an output is first targeted by `set`, configured through the
  layer-shell configure event, and destroyed when cleared or removed.
- `output_surface_draw(surface, core, frame)`: makes the shared `EGLContext`
  current with this output's `EGLSurface`, binds the shared source texture,
  sets the per-output cover viewport/crop, and draws.
- `output_surface_present(surface, core)`: calls `eglSwapBuffers` for this
  output and flushes the Wayland connection.
- Resize/configure replaces only this output's dimensions and EGL window
  surface dimensions; `RenderCore` and other outputs are unaffected.

The single shared `EGLContext` targets each configured `EGLSurface` in turn
during a tick. Programs, textures, and CUDA interop objects remain in the same
context and are reused across outputs.

## Daemon Event Loop and Command Transactions

### Event Loop

The daemon runs one `poll()` loop over:

- The Wayland display fd (`wl_display_get_fd`).
- The IPC listening socket fd.
- Active client connection fds (non-blocking framed reads/writes).
- A timeout equal to the nearest Playback frame deadline, capped at 1 second
  as in the existing wallpaper loop.

On each iteration it dispatches Wayland events, handles ready client
connections, flushes Wayland, then ticks each Playback whose deadline is due.

### Playback Tick

When `now >= playback->start_time + current.pts`:

1. Ensure the current frame is decoded. `render_core_prepare_frame` is called
   once per newly current frame (tracked by a per-Playback/render-frame
   prepared flag), not once per output or once per presentation.
2. For every attached output with a configured surface, draw using that
   output's viewport/aspect and present. If drawing or presenting fails for
   one output, log the error, destroy/detach that output view, and continue
   with remaining outputs.
3. After all attached outputs have been handled, release `current` and clear
   the shared source resources.
4. Advance the Playback using the existing late-frame skip and EOF rewind
   rules.

New frames are decoded only by the Playback's single decoder. Outputs never
decode independently.

### `set` Transaction

`set` is atomic with respect to existing assignments:

1. Validate arguments, target output names, and `--all` exclusivity.
2. Validate the video path and obtain `(st_dev, st_ino)` with `stat()`.
3. Ensure all target outputs exist in the current Wayland output list.
4. For targets that need a new surface, create layer surfaces and wait for
   configure events while the event loop continues serving Wayland and
   clients. Surface configure failure or timeout fails the request; any newly
   created surfaces are destroyed. If this transaction also created
   `RenderCore` and must roll back, destroy that `RenderCore` as well.
5. Resolve GPU selection. If no matching Playback exists, open a new `Video`
   and decode the first frame. Failure destroys any surfaces/`RenderCore`
   created by this transaction and leaves existing assignments untouched.
6. Commit: detach each target from its old Playback (destroying empty old
   Playbacks), attach each target to the matching/new Playback, and draw the
   current frame to newly attached outputs.
7. Reply success with any created Playback IDs.

The request waits for configure only when a new output surface is needed.
Attaching another output to an already configured surface is immediate.

### `clear` Transaction

1. Validate that all named target outputs are known; otherwise return an
   error without changes.
2. Detach each target from its Playback and destroy its `OutputSurface`.
3. Destroy Playbacks whose attached-output list becomes empty.
4. Reply success.
5. If no Playback remains, leave the main loop and exit the daemon.

When an output disappears from the Wayland registry, perform the same detach
and surface cleanup automatically for that output and destroy any Playback
left without outputs.

### Errors and Cleanup

- Invalid command/arguments, unknown output, invalid or unplayable video,
  unavailable GPU selection, configure failure, or decoder failure are
  returned as structured errors to the requesting client. Existing
  assignments remain unchanged for failed `set`/`clear` transactions.
- A failure while rendering/presenting one output detaches that output; other
  outputs on the same Playback continue.
- A decoder failure marks that Playback failed, destroys it, and logs the
  error. Other Playbacks are unaffected.
- `SIGINT`/`SIGTERM`, Wayland disconnect, or fatal IPC error stops the loop and
  tears down client connections, output surfaces, Playbacks, `RenderCore`,
  and the socket/lock state in dependency order.

## IPC Protocol

Use `SOCK_STREAM` with one request and one response per connection, then close.
Frames are length-prefixed with a 4-byte big-endian payload length. All
integers are big-endian. Strings are UTF-8 with a 4-byte length prefix and no
required NUL terminator.

Request payload common fields:

- `u16 protocol_version` (currently 1)
- `u16 opcode`: `SET`, `CLEAR`, `LIST`
- `u32 flags`: bit 0 = `ALL_OUTPUTS`
- Operation-specific fields:
  - `SET`: `u32 gpu_string_length`, GPU string; `u32 video_string_length`,
    video path; `u32 output_count`, then that many output-name strings.
  - `CLEAR`: `u32 output_count`, then output-name strings.
  - `LIST`: no extra fields.

Response payload common fields:

- `u16 protocol_version` (currently 1)
- `u16 opcode` (echoes the request operation so SET/LIST response
  payloads are self-describing)
- `i32 status` (0 success, nonzero error code as defined in
  `include/ipc.h`; client treats any nonzero as failure)
- `u32 message_string_length`, human-readable message
- `LIST` success adds:
  - `u32 output_count`
  - For each output: output name, assignment flag, video path, Playback ID,
    shared count, resolved GPU/backend/transfer description. Unassigned
    outputs carry empty/zero assignment fields.
- `SET` success adds `u32 assigned_count`, then each target output name and
  resulting Playback ID.

Limits and validation:

- Maximum frame size 1 MiB, maximum string length `PATH_MAX`, maximum output
  count 64, maximum active clients 32.
- Reject unsupported protocol version, unknown opcode/flag bits, malformed
  lengths, truncated frames, or oversized frames with an error response when
  possible and close the connection.
- Client connections are non-blocking in the daemon loop with bounded input
  and output buffers so a slow or stalled client cannot block rendering.
- Request and response parsing/serialization live in a standalone
  `src/ipc.c`/`include/ipc.h` module with no Wayland/EGL dependencies.

## Module Layout

New/refactored modules:

- `include/daemon.h` / `src/daemon.c`: daemon state, event loop, socket
  listener, auto-start lock, command dispatch, lifecycle.
- `include/playback.h` / `src/playback.c`: share key, Playback/OutputView
  registry state, attach/detach/merge/refcount/clock helpers. Pure state logic
  testable without Wayland/EGL.
- `include/ipc.h` / `src/ipc.c`: protocol constants, request/response
  encoding/decoding, validation.
- `include/render_core.h` / `src/render_core.c` and
  `include/output_surface.h` / `src/output_surface.c`: split from
  `renderer.c`; existing rendering logic is reused inside this split.
- `include/client.h` / `src/client.c`: CLI subcommand parsing, socket
  connect, auto-spawn, request/response printing.
- `src/main.c`: dispatch between client mode and foreground/background daemon
  mode.
- `src/wallpaper.c` / `include/wallpaper.h`: remove the single-output run loop
  once daemon playback owns pacing; reusable pieces move into Playback/RenderCore.
- `src/wayland.c`, `src/output.c`, `src/video.c`, `src/gpu.c`,
  `src/cuda_gl.c`, `src/cover.c`: reused with minimal interface adjustments.
- `meson.build`: add new sources and tests; no new external dependency is
  required for IPC or daemon locking.

## Tests

Automated unit tests:

- `tests/test_playback.c`:
  - Same `(dev, ino)` + same resolved selection merges into one Playback.
  - Same file with different resolved GPU selection creates separate
    Playbacks.
  - Different files do not merge.
  - Attach/detach and refcount transitions, including destroying only the
    last-reference Playback.
  - Moving an output between Playbacks updates both counts correctly.
  - Joining an existing Playback preserves its clock/current-frame state.
  - Late-frame skip and EOF rewind state transitions.
- `tests/test_ipc.c`:
  - Round-trip encode/decode for SET/CLEAR/LIST requests and responses.
  - Boundary strings, empty output list, and LIST output records.
  - Rejection of truncated, oversized, unknown-version, unknown-opcode, and
    malformed-length frames.
- CLI argument parsing tests:
  - `set`, legacy alias, `clear`, `list`, `daemon`, `--gpu` forms, `--all`,
    repeated output names, `--`, and invalid combinations.
- Existing `cover`, `output`, `yuv`, and `gpu` tests continue to pass.

Manual/integration verification on a real Wayland session:

1. `wallpaper set video.mp4 DP-1 HDMI-A-1`: both outputs play synchronized;
   `wallpaper list` shows the same Playback ID and shared count 2; only one
   decoder is present.
2. `wallpaper set video.mp4 eDP-1` while the Playback is running: the third
   output joins the same Playback and shows the current frame without restart.
3. Different aspect ratios/resolutions show correct per-output cover crops
   with the shared source texture.
4. `wallpaper clear DP-1` leaves the shared Playback alive for other outputs;
   `wallpaper clear --all` destroys it and the daemon exits. The next `set`
   auto-starts a new daemon.
5. Two different videos (or the same video with different resolved GPU
   selections) run as independent Playbacks.
6. Single-output legacy invocation and `--gpu` behavior still work.
7. Output removal/resize and Wayland disconnect clean up surfaces and exit
   without stale sockets or stuck daemons.
8. `meson test` passes, and `nix flake check`/build succeeds if Nix is
   available.
