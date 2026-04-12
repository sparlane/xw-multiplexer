# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build

```sh
make all      # build xw-server and xw-view binaries
make check    # build and run the smoke test suite (exits 0 on pass)
make clean    # remove all build artifacts and generated files
```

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
  session.cpp/.hpp    — viewer Unix socket, frame broadcast, input dispatch, primary-viewer tracking
  seat.cpp/.hpp       — wl_seat + wl_keyboard + wl_pointer: xkbcommon keymap, input forwarding
  output.cpp/.hpp     — wl_output: geometry + mode advertisement
  data_device.cpp/.hpp— wl_data_device_manager stub (required for GTK apps to start)
viewer/
  main.cpp            — arg parsing, connect to xw-server viewer socket, run event loops
  connection.cpp/.hpp — XWM socket reader: parses frames, surfaces, posts to display
  display.cpp/.hpp    — wayland-client window: SHM buffer rendering, xdg_toplevel presentation
  display_impl.hpp    — internal display state shared between display.cpp modules
  input.cpp/.hpp      — captures keyboard/pointer from real compositor, sends XWM input events
tests/
  test_client.c       — Wayland client: creates surface, completes configure handshake, commits buffer
  test_viewer_connect.c — connects to viewer socket, sends ATTACH_ACK, waits for XWM_MSG_FRAME
```

Note: `main.cpp` and `xw-multiplexer` at the repo root are an earlier single-file prototype — no longer built by the Makefile.

### Key patterns

- **Server globals**: each Wayland global has a `_bind` callback that allocates per-client state and calls `wl_resource_set_implementation`. Destructors (`*_destroy`) free heap allocations.
- **Frame pacing**: a 60Hz `wl_event_loop_add_timer` fires `session_tick`, which snapshots committed surfaces and broadcasts `XWM_MSG_FRAME` to all attached viewers.
- **XWM protocol** (`common/wire.hpp`): 8-byte header (`msg_type` + `payload_length`) followed by a typed payload. Messages: `HELLO`, `SURFACE_NEW/DEL`, `FRAME`, `INPUT_KEY/PTR`, `ATTACH_ACK`. Frames carry raw or zlib-compressed pixels.
- **Primary viewer**: the first viewer to send `ATTACH_ACK` becomes primary and receives forwarded input events from the server's `wl_seat`.

## Tests

`make check` runs two smoke tests sequentially against a live `xw-server`:

1. **Pixel commit** — `tests/test_client` connects as a Wayland client, commits a 64×64 solid-blue buffer, and verifies the frame callback fires within 2 s. Exits 0 on success.
2. **Viewer frame receipt** — `tests/test_viewer_connect` connects to the viewer socket and verifies it receives an `XWM_MSG_FRAME` (or `XWM_MSG_SURFACE_NEW`) within 2 s. Exits 0 on success.

Both tests are plain C, compiled without UBSan. The check target manages server lifetime (background process, killed after tests).

## Known gaps

- `xdg_popup` geometry computed as 0,0,1,1 placeholder
- `wl_region` input regions tracked but not used in pointer hit-testing
- `XWM_ENC_DIRTY` encoding not implemented — server sends only raw (`XWM_ENC_RAW`) or zlib full-frame (`XWM_ENC_ZLIB`)
- Session snapshots are in-memory only; no persistence across server restart
- No EGL/GPU surface support — only software `wl_shm`
