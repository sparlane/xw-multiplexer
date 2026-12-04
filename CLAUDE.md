# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build

```sh
make all      # build xw-server and xw-view binaries
make check    # build and run the smoke test suite (exits 0 on pass)
make clean    # remove all build artifacts and generated files
make format        # reformat all tracked C/C++ files with clang-format
make format-check  # fail if any file isn't formatted (run by CI)
make leak-check    # tests against an LSan build of the server (and viewer, if WAYLAND_DISPLAY is set)
make asan-check    # tests against an ASan+UBSan build (errors fatal)
make tidy          # clang-tidy with .clang-tidy; any finding fails
make scan          # clang static analyzer (scan-build) over a rebuild; reports in scan-report/
```

**CI** (`.github/workflows/ci.yml`) runs `format-check`, `check`, `leak-check` + `asan-check`, and `tidy` + `scan` on every push and PR; all must pass. CI uses the LLVM 18 tools: pass `CLANG_TIDY=clang-tidy-18` / `SCAN_BUILD=scan-build-18` if your defaults differ. `.github/workflows/codeql.yml` runs GitHub CodeQL (results in the Security tab, not a merge gate). New clang-tidy findings should be fixed, not suppressed; if a check is genuinely wrong for this codebase, disable it in `.clang-tidy` with a comment saying why.

**Formatting** is enforced in CI: run `make format` before committing. The style lives in `.clang-format` (LLVM-based, 4-space indent, 100 columns, aligned declarations/assignments, includes not reordered). CI uses clang-format 18 (`CLANG_FORMAT=clang-format-18`); other major versions can format differently. The one-time reformat commit is listed in `.git-blame-ignore-revs`; use `git config blame.ignoreRevsFile .git-blame-ignore-revs` locally.

Build flags: `-O2 -g -ggdb -Wall -Werror -fsanitize=undefined`.
Dependencies resolved via `pkg-config`: `wayland-server xkbcommon pixman-1 zlib` (server), `wayland-client zlib` (viewer).

**Generated files** (`xdg-shell-server.{c,h}` and `xdg-shell-client.{c,h}`) are produced by `wayland-scanner` from `/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml` and are gitignored. Make regenerates them automatically.

Required system packages: `wayland` (libwayland-server + libwayland-client), `wayland-protocols`, `wayland-scanner`, `xkbcommon`, `pixman`, `zlib`.

## Binaries

| Binary | Role |
|--------|------|
| `xw-server` | Headless Wayland compositor — Wayland apps set `WAYLAND_DISPLAY` to connect here |
| `xw-view` | Viewer — connects to `xw-server` over XWM protocol and renders surfaces in a real compositor window |

```sh
./xw-server --socket xwm-test        # listen on $XDG_RUNTIME_DIR/xwm-test
./xw-view /run/user/1000/xwm-xwm-test.viewer.sock   # attach viewer
```

## Architecture

A Wayland compositor/multiplexer — like tmux for GUI apps. Clients connect to `xw-server` as their compositor; one or more `xw-view` instances connect over a separate Unix socket and render the session to a real display.

### File layout

```
common/
  wire.hpp            — XWM binary protocol (message types, payloads, xwm_send/xwm_recv_header)
server/
  state.hpp           — xwm_state: top-level compositor state shared across modules
  main.cpp            — wl_display setup, global registration, event loop, --socket flag
  compositor.cpp/.hpp — wl_compositor + wl_surface: double-buffering, shm pixel snapshot, wl_callback
  xdg_shell.cpp/.hpp  — xdg_wm_base + xdg_surface + xdg_toplevel: configure handshake
  session.cpp/.hpp    — viewer Unix socket, non-blocking per-viewer queues, frame broadcast, input dispatch, primary-viewer tracking
  seat.cpp/.hpp       — wl_seat + wl_keyboard + wl_pointer: xkbcommon keymap, input forwarding
  output.cpp/.hpp     — wl_output: geometry + mode advertisement
  data_device.cpp/.hpp— wl_data_device_manager stub (required for GTK apps to start)
viewer/
  main.cpp            — arg parsing, connect to xw-server viewer socket, run event loops
  connection.cpp/.hpp — XWM socket: non-blocking buffered reader (read_available/next_message), blocking writes
  display.cpp/.hpp    — wayland-client window: SHM buffer rendering, xdg_toplevel presentation
  display_impl.hpp    — internal display state shared between display.cpp modules
  input.cpp/.hpp      — captures keyboard/pointer from real compositor, sends XWM input events
tests/
  test_client.c       — Wayland client: creates surface, completes configure handshake, commits buffer
  test_viewer_connect.c — connects to viewer socket, sends ATTACH_ACK, waits for XWM_MSG_FRAME
  test_slow_viewer.c  — a viewer that never reads must not stall frame callbacks or other viewers
  test_clipboard_large.c — 1 MiB SEL_FETCHED dribbled in small writes reaches the app intact
  test_viewer_conn.cpp — unit test for the viewer's buffered reader (no server needed)
```

Note: `main.cpp` and `xw-multiplexer` at the repo root are an earlier single-file prototype — no longer built by the Makefile.

### Key patterns

- **Server globals**: each Wayland global has a `_bind` callback that allocates per-client state and calls `wl_resource_set_implementation`. Destructors (`*_destroy`) free heap allocations.
- **Frame pacing**: a 60Hz `wl_event_loop_add_timer` fires `session_tick`, which snapshots committed surfaces and broadcasts `XWM_MSG_FRAME` to all attached viewers.
- **XWM protocol** (`common/wire.hpp`): 8-byte header (`msg_type` + `payload_length`) followed by a typed payload. Messages: `HELLO`, `SURFACE_NEW/DEL`, `FRAME`, `INPUT_KEY/PTR`, `ATTACH_ACK`. Frames carry raw or zlib-compressed pixels.
- **Viewer I/O**: viewer sockets are non-blocking on the server. Every outbound message goes through `viewer_enqueue()` into a per-viewer queue drained on `WL_EVENT_WRITABLE`; never write to a viewer fd directly. FRAME (per surface) and CURSOR messages coalesce (a queued, unstarted older one is dropped). A viewer whose backlog exceeds `XWM_VIEWER_QUEUE_LIMIT` bytes (default 128 MiB) is disconnected. Inbound data is buffered per viewer and only complete messages are dispatched. Viewers are referenced by a stable `id`, not by fd.
- **Primary viewer**: the first viewer to send `ATTACH_ACK` becomes primary and receives forwarded input events from the server's `wl_seat`.

## Tests

`make check` runs nine tests sequentially against one live `xw-server` (viewer socket at `$XDG_RUNTIME_DIR/xwm-<name>.viewer.sock`; `XDG_RUNTIME_DIR` must be set). Test 9 doesn't use the server:

1. **Pixel commit** (`test_client`) — commits a 64×64 buffer, frame callback fires within 2 s.
2. **Viewer frame receipt** (`test_viewer_connect`) — viewer receives `XWM_MSG_FRAME`/`SURFACE_NEW`.
3. **Surface lifecycle** (`test_viewer_lifecycle` + `test_titled_client`) — HELLO, SURFACE_NEW, TITLE, APP_ID, FRAME, DEL.
4. **Multi-viewer** (`test_viewer_multi`) — two viewers both receive frames.
5. **Keyboard input** (`test_input`) and 6. **pointer input** (`test_pointer`) forwarded viewer → app.
7. **Slow viewer** (`test_slow_viewer`) — a viewer that never reads doesn't stall frame callbacks or another viewer.
8. **Large clipboard** (`test_clipboard_large`) — 1 MiB SEL_FETCHED split across many writes reaches the app intact.
9. **Viewer reader** (`test_viewer_conn`) — unit test of `viewer/connection.cpp` over a socketpair.

The sequence lives in `tests/run_tests.sh`, shared by `check`, `leak-check` and `asan-check`; add new integration tests there. It makes UBSan reports fatal (`halt_on_error=1`) and requires the server to exit 0 on SIGTERM, so a sanitizer error in the server fails the run even if every test passed. Tests are plain C except `test_viewer_conn.cpp` (C++, links `viewer/connection.cpp`); the test clients themselves are not sanitizer-instrumented, except `test_viewer_conn-asan` in `asan-check`. `leak-check`'s xw-view step needs a real compositor (`WAYLAND_DISPLAY`) and is skipped otherwise.

## Known gaps

- `xdg_popup` geometry computed as 0,0,1,1 placeholder
- `wl_region` input regions tracked but not used in pointer hit-testing
- `XWM_ENC_DIRTY` encoding not implemented — server sends only raw (`XWM_ENC_RAW`) or zlib full-frame (`XWM_ENC_ZLIB`)
- Session snapshots are in-memory only; no persistence across server restart
- No EGL/GPU surface support — only software `wl_shm`
