# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build

```sh
make          # build xw-multiplexer binary
make clean    # not defined; delete xw-multiplexer and *.o manually if needed
```

Build flags: `-O2 -g -ggdb -Wall -Werror`. Dependencies resolved via `pkg-config wayland-server`.

**Generated files** (`xdg-shell-server.c` / `xdg-shell-server.h`) are produced by `wayland-scanner` from `/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml` and are gitignored. Make regenerates them automatically when building.

Required system packages: `wayland` (libwayland-server), `wayland-protocols`, `wayland-scanner`.

## Architecture

This is an early-stage Wayland compositor/multiplexer written in C++. It acts as a Wayland server that Wayland clients connect to, with the intent of multiplexing or proxying those clients.

**Single-file structure** — all logic lives in `main.cpp`:

- `xwm_state` — top-level compositor state (currently empty)
- **`wl_compositor` global** — handles `create_surface` and `create_region` requests; each bound client gets an `xwm_compositor_data`
- **`wl_surface` implementation** — stubs for attach, damage, frame, commit, etc.; each surface carries `xwm_surface_data`
- **`xdg_wm_base` global** (XDG Shell) — handles `create_positioner`, `get_xdg_surface`, `pong`; each bound client gets `xwm_xdg_wm_base_data`
- **`xdg_surface` implementation** — stubs for get_toplevel, get_popup, set_window_geometry, ack_configure
- `main()` — creates the `wl_display`, registers globals (compositor v4, SHM, data device manager v3, xdg_wm_base v4), then runs the event loop

The pattern throughout: each Wayland global has a `_bind` callback that allocates per-client data and calls `wl_resource_set_implementation`. Per-resource destructor functions (`*_destroy`) free the per-client heap allocation.

Currently all request handlers are log-only stubs. The multiplexer/proxy behavior is not yet implemented.
