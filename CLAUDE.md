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

Build flags: `-O2 -g -ggdb -Wall -Wshadow -Werror`; the shipped `xw-server`/`xw-view` have no sanitizers. The checking builds add them: `xw-server-lsan`/`xw-view-lsan` (LSan + UBSan, `leak-check`) and `xw-server-asan` (ASan + UBSan, errors fatal, `asan-check`); `make check` tests the release binary. Tests are built with `-Wall -Wshadow` (warnings, not errors) and `make tidy` turns compiler warnings in them into errors.
Dependencies resolved via `pkg-config`: `wayland-server xkbcommon pixman-1 zlib` (server), `wayland-client zlib gtk4` (viewer).

**Generated files** (`xdg-shell-server.{c,h}` and `xdg-shell-client.{c,h}`) are produced by `wayland-scanner` from `/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml` and are gitignored. Make regenerates them automatically.

Required system packages: `wayland` (libwayland-server + libwayland-client), `wayland-protocols`, `wayland-scanner`, `xkbcommon`, `pixman`, `zlib`, `gtk4` (viewer). The server needs `XDG_RUNTIME_DIR` and exits if it can't create its viewer socket.

## Binaries

| Binary | Role |
|--------|------|
| `xw-server` | Headless Wayland compositor — Wayland apps set `WAYLAND_DISPLAY` to connect here |
| `xw-view` | Viewer — connects to `xw-server` over XWM protocol and renders surfaces in a real compositor window |

```sh
./xw-server --socket xwm-test        # listen on $XDG_RUNTIME_DIR/xwm-test
./xw-view --server /run/user/1000/xwm-xwm-test.viewer.sock   # attach viewer
./xw-view --session xwm-test --run foot   # ask the server to start an app in the session (RUN)
./xw-server --socket xwm-test --no-run    # refuse RUN requests
```

## Architecture

A Wayland compositor/multiplexer — like tmux for GUI apps. Clients connect to `xw-server` as their compositor; one or more `xw-view` instances connect over a separate Unix socket and render the session to a real display.

### File layout

```
common/
  wire.hpp            — XWM binary protocol (message types, payloads, XWM_PROTOCOL_VERSION, xwm_send)
  frame_codec.cpp/.hpp— FRAME encode (server) / apply-to-framebuffer (viewer): damage rects, zlib
server/
  state.hpp           — xwm_state: top-level compositor state shared across modules
  main.cpp            — wl_display setup, global registration, event loop, --socket flag
  compositor.cpp/.hpp — wl_compositor + wl_surface: double-buffering, shm pixel snapshot, wl_callback
  xdg_shell.cpp/.hpp  — xdg_wm_base + xdg_surface + xdg_toplevel + xdg_popup: configure handshake
  positioner.cpp/.hpp — xdg_positioner placement (anchor, gravity, flip/slide/resize), no Wayland deps
  runner.cpp/.hpp     — posix_spawn of programs a viewer asked for (RUN): server env + session display
  session.cpp/.hpp    — viewer Unix socket, non-blocking per-viewer queues, inbound dispatch (input, RUN, reports), primary-viewer tracking
  session_frames.cpp  — per-viewer damage, lazy FRAME encoding, frame cache, compression worker thread
  session_clipboard.cpp — app clipboard/DnD data read from pipes and sent to viewers; SEL/DND senders
  session_impl.hpp    — internal to session*.cpp: viewer_conn, out_msg, frame_job, xwm_session
  seat.cpp/.hpp       — wl_seat + wl_keyboard + wl_pointer: keyboard/pointer focus, per-client delivery, keymap (from the primary viewer)
  output.cpp/.hpp     — wl_output: advertises the primary viewer's output (size/refresh/scale), wl_surface.enter
  data_device.cpp/.hpp— wl_data_device_manager stub (required for GTK apps to start)
viewer/
  main.cpp            — arg parsing, connect to xw-server viewer socket, run event loops; `--run` sends RUN and waits for RUN_RESULT
  connection.cpp/.hpp — XWM socket: non-blocking buffered reader (read_available/next_message), blocking writes
  display.cpp/.hpp    — wayland-client window: SHM buffer rendering, xdg_toplevel presentation
  display_popup.cpp   — popups: subsurfaces of their parent, or real xdg_popups (--real-popups)
  display_clipboard.cpp — clipboard and drag-and-drop between the server and the real compositor
  display_impl.hpp    — internal display state and functions shared between the display*.cpp files
  input.cpp/.hpp      — captures keyboard/pointer from real compositor, sends XWM input events
  picker.cpp/.hpp     — GTK 4 window listing the session's surfaces (show/hide); owns the main loop (picker_run)
tests/
  test_client.c       — Wayland client: creates surface, completes configure handshake, commits buffer
  test_viewer_connect.c — connects to viewer socket, sends ATTACH_ACK, waits for XWM_MSG_FRAME
  test_slow_viewer.c  — a viewer that never reads must not stall frame callbacks or other viewers
  test_clipboard_large.c — 1 MiB SEL_FETCHED dribbled in small writes reaches the app intact
  test_viewer_conn.cpp — unit test for the viewer's buffered reader (no server needed)
  test_frame_damage.cpp — damage-rect FRAMEs rebuild the app's buffer exactly (padded stride, stalled/late viewers)
  test_frame_codec.cpp — unit test for common/frame_codec.cpp: round trips, compression choice, malformed input
  test_primary_env.cpp — output size/scale, keymap and repeat follow the primary viewer; key/modifier forwarding
  test_seat_clients.cpp — two apps: keyboard/pointer events reach only the focused surface's client
  test_popup.cpp      — popup configure/viewer positions, nested constraint, reposition, positioner errors
  test_positioner.cpp — unit test for server/positioner.cpp
  test_input_region.cpp — input regions reach viewers in image coordinates (holes, late viewer, extremes)
  test_hostile_client.cpp — odd or abusive Wayland requests must not crash or corrupt the server
```

### Key patterns

- **Server globals**: each Wayland global has a `_bind` callback that allocates per-client state and calls `wl_resource_set_implementation`. Destructors (`*_destroy`) free heap allocations.
- **Frame pacing**: on each `wl_surface.commit` with a new buffer, `surface_commit` copies the buffer into a tightly packed snapshot (cropped to the window geometry) and passes the damage, in snapshot coordinates, to `session_broadcast_frame`. A commit without a new buffer sends no FRAME (a changed input region still goes out as `SURFACE_INPUT_REGION`), unless it changes the buffer scale: the snapshot (the buffer is already released) is then resent at the new scale, and its popups' positions with it. A 60Hz `wl_event_loop_add_timer` (`compositor_tick`) fires pending frame callbacks: every `wl_surface.frame` request gets one (kept in a `wl_list`, unlinked by each callback's destructor), however many come per commit.
- **XWM protocol** (`common/wire.hpp`): 8-byte header (`msg_type` + `payload_length`) followed by a typed payload. Messages: `HELLO`, `SURFACE_NEW/DEL`, `POPUP_POSITION`, `SURFACE_INPUT_REGION`, `POPUP_PLACE/PLACED/DONE/ABANDON`, `FRAME`, `INPUT_KEY/PTR`, `ATTACH_ACK`, `RUN/RUN_RESULT`. `HELLO` carries `XWM_PROTOCOL_VERSION` (8); viewer and server must match. A `FRAME` covers the whole surface (`num_rects == 0`) or a list of damage rects, with RAW or ZLIB pixels, and carries the surface's `buffer_scale` (the viewer sets it on its window so scale-N content shows at its logical size); the format is documented in `common/frame_codec.hpp`, and both sides must use that code to encode/decode.
- **Viewer I/O**: viewer sockets are non-blocking on the server. Every outbound message goes through `viewer_enqueue()` into a per-viewer queue drained on `WL_EVENT_WRITABLE`; never write to a viewer fd directly. FRAMEs are lazy: each viewer accumulates damage per surface (`viewer_surface`) and has at most one placeholder queue entry per surface, encoded from the latest snapshot only when it reaches the front of the queue (`encode_frame_for_viewer`). A slow viewer therefore gets one update covering all damage since its last frame. A viewer gets a full frame first, after `SURFACE_NEW`, and whenever size or format changes. Compression is zlib level 1. Updates up to `XWM_FRAME_COMPRESS_MAX` raw bytes (default 1 MiB) are compressed on the event loop; bigger ones go to a worker thread (`frame_worker`) with a copy of the snapshot, the viewer's queue waits at that entry (`out_msg.job`), viewers needing the same update share the job, and an eventfd wakes the loop when it's done (`on_frame_worker_done`). `XWM_FRAME_WORKER=0` disables the worker (big updates then go raw, as they do if its thread or eventfd can't be set up); a worker result too big for the wire is dropped and the viewer's next frame for that surface is a full one, and `XWM_FRAME_COMPRESS=0` turns compression off. CURSOR messages carry the cursor surface's buffer scale (the viewer sets it, so a scale-N cursor shows at its logical size; the hotspot is logical) and coalesce (a queued, unstarted older one is dropped). A viewer whose backlog exceeds `XWM_VIEWER_QUEUE_LIMIT` bytes (default 128 MiB) is disconnected. Inbound data is buffered per viewer and only complete messages are dispatched. Viewers are referenced by a stable `id`, not by fd.
- **Input focus** (`seat.cpp`): every `wl_keyboard` and `wl_pointer` is tracked (`keyboard_resources`, `pointer_resources`); events go to *all* resources of the focused surface's client and never to other clients. Keyboard focus moves to a new toplevel when it's created and to the surface an `INPUT_KEY` (key or modifiers-only) names; `surface_id` 0 keeps the current focus, and an id that no longer exists drops the event. A focus change sends `leave` to the old client (which must then treat all keys as released) and `enter` with the keys currently held (`keys_down`) followed by the current modifiers to the new one. A keyboard or pointer bound by the focused client gets `enter` too. Pointer events also name their surface: one for a surface other than the pointer focus moves focus there first (re-entering the focused surface is a motion). While buttons are held the pointer is implicitly grabbed: focus doesn't change, events for other surfaces are dropped, the release goes to the grabbing client, and an enter that arrived during the grab is applied after it. When the primary viewer changes, keys and buttons held through the old one are released and pointer focus is dropped (`seat_release_all`). The viewer forwards releases for its held keys when the real compositor takes keyboard focus away. Focus (and a grab) is dropped silently when its surface is destroyed (destroy listeners). Serials sent with input events are remembered: `input_serials` (the last 64 key and button-press serials, with their client), `held_presses` (the press serials of the buttons still held) and `pointer_enters` (the latest enter serial on each `wl_pointer` of the pointer focus); a client's records are dropped when it disconnects (`xwm_client_watch`). Requests that must follow input are checked: `wl_pointer.set_cursor` needs pointer focus and the latest enter's serial on that `wl_pointer` (else ignored); `xdg_toplevel.move/resize` and `wl_data_device.start_drag` need the press serial of a button that is still held, sent to that client (else ignored / the drag source is cancelled); `xdg_popup.grab` needs a recent key or button serial of the client, not an enter (else `popup_done` at once); `wl_data_device.set_selection` needs keyboard focus or such a serial (else the source is cancelled).
- **Primary viewer**: the first viewer to connect is primary; a viewer that sends keyboard input, a pointer enter, a button press or a scroll claims it (motion, releases and leaves don't; the server tracks each viewer's pointer position, so a click that claims primary first enters the surface where that viewer's pointer is), and when the primary disconnects the next viewer is promoted. Only the primary's input is forwarded to apps, and the session follows the primary's display: each viewer reports the real output its windows are on (`VIEWER_OUTPUT`: size, refresh, scale) and its real keyboard's keymap and repeat settings (`VIEWER_KEYMAP`). The server remembers every viewer's reports and applies the primary's (`apply_primary_env`): every bound `wl_output` gets the new geometry/mode/scale/done, every `wl_keyboard` the new keymap/repeat info, and configured toplevels get `configure_bounds` (logical output size) plus their last configure again. Keymaps (at most 256 KiB) are compiled with xkbcommon when received, at most once per 100 ms per viewer (a burst collapses to its latest keymap, compiled when the interval ends; identical text isn't recompiled); one that doesn't compile is ignored, keeping that viewer's last good keymap. A `NO_KEYMAP` report falls back to the built-in US keymap. Repeat settings are clamped to 0–1000 keys/s and 0–10000 ms. Buffer and output scales are accepted up to `XWM_MAX_BUFFER_SCALE` (256). A primary that hasn't reported anything leaves the current settings in place. Window-geometry crops are in logical units and are multiplied by the buffer scale. `INPUT_KEY` is either a key (its modifier fields are ignored) or, with `key == XWM_KEY_MODIFIERS_ONLY`, a modifier update.
- **Input regions** (`compositor.cpp`): `wl_region` keeps a pixman region (coordinates clamped to ±2^30, more than `XWM_MAX_REGION_RECTS` rects collapse to the bounding box); `set_input_region` is double-buffered. On each commit `surface_update_viewer_input` translates the current region into the viewer image's coordinates (minus the crop, clipped to the image; in buffer pixels when the image isn't a whole number of logical units, as the viewer then shows it at scale 1) and sends `SURFACE_INPUT_REGION` if it differs from what viewers have (default after `SURFACE_NEW`: the whole surface). It goes out before the commit's FRAME, and right after `SURFACE_NEW` for a newly announced surface or a late viewer, so content is never shown with a stale region. The viewer sets it on its real `wl_surface` (toplevel or popup subsurface), so the real compositor does the hit-testing; the server doesn't filter pointer events itself.
- **Running apps** (`runner.cpp`, `session.cpp` `handle_run`): `xw-view --run PROG ARGS...` connects, waits for `HELLO`, sends `RUN` (token, argc, NUL-terminated strings filling the payload) without `ATTACH_ACK`, and waits up to 5 s for `RUN_RESULT` (token, pid, errno), skipping everything else; it doesn't view. The server checks the peer's uid (`SO_PEERCRED`) against its own and `--no-run` (else `EPERM`), validates the strings (else `EINVAL`), and `posix_spawnp`s the program in its own environment and working directory: `WAYLAND_DISPLAY` = the session's socket name, `DISPLAY`/`WAYLAND_SOCKET` removed, toolkits forced to Wayland, stdin `/dev/null`, `setsid`, default signals and empty mask. The server ignores `SIGCHLD`, so children are reaped by the kernel. A run connection is an ordinary viewer meanwhile (it gets `HELLO` and snapshots, and is primary if no other viewer is connected).
- **Real popups** (`xdg_shell.cpp` `popup_start_placement`, viewer `handle_popup_place`): a popup's initial configure follows its initial commit. If there is a primary viewer, the server first sends it `POPUP_PLACE` (token, grab/reposition/reactive flags, the positioner with the anchor rect in the parent image's coordinates, i.e. plus `surface_popup_image_offset`). A viewer run with `--real-popups` creates a real `xdg_popup` on the parent's real xdg_surface (a configured toplevel or real popup; grab with its latest button/key serial), and answers `POPUP_PLACED` with the real compositor's configure (image coordinates; the server subtracts the offset and configures the app); later real configures go as `POPUP_PLACED` token 0, and `popup_done` as `POPUP_DONE`. Without the option, with no real parent, or for a reactive popup on a compositor without reactive positioners, it declines at once; the server also falls back to its own placement after 250 ms without an answer (and right away if it can't set the timer). An answer is converted with the image offset its request was sent with. Only the primary viewer's answers count; a stale token is ignored, and the viewer tags each real configure with the token of the request that caused it (`repositioned`). The server stops using a viewer's placement (`POPUP_ABANDON` to viewers, then the popup's position; viewers replace the real popup with a subsurface) when the viewer doesn't answer in time, when the primary viewer changes, or when the parent's image moves under the popup (crop or scale change); a request still out is then answered by the server's own placement. `popup_done` reaches the app at most once whichever path dismisses it (denied grab, click elsewhere, the real compositor), and a dismissed popup isn't configured. `xdg_popup.reposition` takes the same path. Viewer-placed popups aren't re-placed by the server on output changes (the real compositor does that). Real popups render into their own surface once configured and ignore `POPUP_POSITION`; they're destroyed deepest first.
- **Popups** (`xdg_shell.cpp`, `positioner.cpp`): placement follows the xdg_positioner rules (anchor point, gravity, offset; per axis flip only if the flipped position fits, then slide, then resize). Configure positions are relative to the parent's window geometry; viewers get them relative to the parent's image as cropped (`surface_popup_viewer_pos`: the crop is clamped into the buffer, so it isn't always the geometry origin; subsurface positions are relative to the parent surface instead), so `SURFACE_NEW.popup_x/y` and `POPUP_POSITION` map 1:1 to subsurface positions, and a parent whose crop moves resends its children's positions (a popup's parent may itself be a popup). Placement is done in 64 bits and clamped, so extreme client values can't overflow. The constraint area is the primary viewer's logical output with the toplevel assumed at its origin (no client, the viewer included, knows where its window really is), offset by the ancestor popups' positions. `xdg_popup.reposition` re-places the popup, sends `repositioned` + configure and tells viewers (`POPUP_POSITION`); reactive popups are also re-placed when the output changes. A flip inverts the offset on that axis too. A popup that is its own parent is `xdg_wm_base.invalid_popup_parent`; dismissing a popup resets its surface's role even before its first commit. An incomplete positioner (no size or anchor rect) is `xdg_wm_base.invalid_positioner`; bad sizes/enums are `xdg_positioner.invalid_input`. Every xdg object unlinks its peers when destroyed, in either order (a disconnecting client's objects die in id order: wl_surface before xdg_surface before its role object).

## Tests

`make check` runs seventeen tests sequentially against one live `xw-server` (viewer socket at `$XDG_RUNTIME_DIR/xwm-<name>.viewer.sock`; `XDG_RUNTIME_DIR` must be set). Tests 15–17 don't use the server:

1. **Pixel commit** (`test_client`) — commits a 64×64 buffer, frame callback fires within 2 s.
2. **Viewer frame receipt** (`test_viewer_connect`) — viewer receives `XWM_MSG_FRAME`/`SURFACE_NEW`.
3. **Surface lifecycle** (`test_viewer_lifecycle` + `test_titled_client`) — HELLO, SURFACE_NEW, TITLE, APP_ID, FRAME, DEL.
4. **Multi-viewer** (`test_viewer_multi`) — two viewers both receive frames.
5. **Keyboard input** (`test_input`) and 6. **pointer input** (`test_pointer`) forwarded viewer → app.
7. **Slow viewer** (`test_slow_viewer`) — a viewer that never reads doesn't stall frame callbacks or another viewer.
8. **Large clipboard** (`test_clipboard_large`) — 1 MiB SEL_FETCHED split across many writes reaches the app intact.
9. **Damage frames** (`test_frame_damage`) — padded-stride buffer, small damage sent as a small rect update, no FRAME without a new buffer, stalled viewer converges on the final image in few frames, late viewer gets a full frame.
10. **Primary viewer's environment** (`test_primary_env`) — output size/scale/refresh, keymap and repeat follow the primary viewer (and are ignored from others, or when the keymap doesn't compile), toplevels get new bounds, `wl_surface.enter`, scale-2 frames with a cropped geometry, Shift held across a key press, scales above 8, repeat clamping, keymap rate limiting, `NO_KEYMAP`, a scale-2 cursor's `CURSOR` carries its buffer scale and logical hotspot (and `set_cursor` with another serial than the latest enter's is ignored).
11. **Per-client input** (`test_seat_clients`) — two apps (one with two keyboards): focus moves on map, key and modifier events; enter carries held keys and modifiers; keys and pointer events reach only the focused client; stale surface ids are dropped; implicit pointer grab; pointer retargeting; late-bound keyboard/pointer get enter; a primary-viewer switch releases held keys; a click takes primary back (enter first, then the press; the old primary's motion is then dropped); a destroyed focused surface drops focus; `move` only with the serial of a button press still held (not one already released); `set_selection` refused without keyboard focus, even with a keyboard-enter serial.
12. **Popups** (`test_popup`) — configure and viewer position agree under a shadowed window geometry, a nested popup is flipped by the output edge (constraint offset by its parent), reposition sends repositioned/configure/`POPUP_POSITION`, viewer positions follow a parent's clamped crop (negative geometry), a popup dismissed before its first commit stays hidden, reactive popups are re-placed on an output change, placement by a viewer (`POPUP_PLACE` after the initial commit with grab flag and image-space anchor, no configure before the answer, a non-primary viewer's answer ignored, answer converted to geometry coordinates, reposition, stale/unsolicited answers, `POPUP_DONE` once even with a click elsewhere, the answer converted with its request's offset, `POPUP_ABANDON` on a primary change and on the timeout, 250 ms fallback, nothing before the initial commit; a popup dismissed by a denied grab is never configured), incomplete or zero-sized positioners and self-parented popups are protocol errors, a grab with a serial the app wasn't sent dismisses the popup (and the killed client's open popup doesn't crash the server).
13. **Input regions** (`test_input_region`) — a region set before the first buffer arrives after SURFACE_NEW in image coordinates (translated by the crop, clipped), a region with a hole, back to the whole surface, a late viewer gets the current region, an unchanged commit sends nothing, extreme coordinates are clamped, a scale-2 image the viewer shows at scale 1 gets the region in buffer pixels; the region always precedes its frame.
14. **Hostile clients** (`test_hostile_client`) — unusual or abusive Wayland requests, each on its own connection, followed by a check that the server still answers: several frame callbacks per commit (and across quick commits) all fire, callbacks pending at disconnect, requests on a `wl_subsurface` whose surface or parent was destroyed (it is inert). Memory errors that don't crash show up under `asan-check`.
15. **Viewer reader** (`test_viewer_conn`) — unit test of `viewer/connection.cpp` over a socketpair.
16. **Frame codec** (`test_frame_codec`) — encode/apply round trips and rejection of malformed FRAMEs.
17. **Positioner** (`test_positioner`) — anchors, gravities, offset, flip/slide/resize per the xdg-shell rules (a flip inverts the offset), constraint areas off the origin, extreme values without overflow (built with UBSan).

The run also checks `xw-view --run` (the program gets the server's environment and working directory, not the viewer's, the session's `WAYLAND_DISPLAY` and no `DISPLAY`/`WAYLAND_SOCKET`; an app started that way reaches viewers; a missing program, a session that isn't running and a `--no-run` server are reported as failures), so the test targets also build `xw-view`.

The sequence lives in `tests/run_tests.sh`, shared by `check`, `leak-check` and `asan-check`; add new integration tests there. After the main run it starts a second server (with `--no-run`) with `XWM_FRAME_COMPRESS_MAX=4096` and runs `test_frame_damage` and `test_slow_viewer` again, so nearly every FRAME goes through the compression worker. It makes UBSan reports fatal (`halt_on_error=1`) and requires the server to exit 0 on SIGTERM, so a sanitizer error in a checking build of the server fails the run even if every test passed. Tests are plain C except `test_viewer_conn.cpp`, `test_frame_codec.cpp`, `test_frame_damage.cpp`, `test_primary_env.cpp`, `test_seat_clients.cpp`, `test_popup.cpp`, `test_input_region.cpp`, `test_hostile_client.cpp` and `test_positioner.cpp` (C++, linking the code they test); the test clients themselves are not sanitizer-instrumented, except `test_viewer_conn-asan` in `asan-check` and `test_positioner` (UBSan). `leak-check`'s xw-view step needs a real compositor (`WAYLAND_DISPLAY`) and is skipped otherwise.

## Known gaps

- Real popups in the viewer are opt-in (`xw-view --real-popups`) until they have been tried with real compositors; without it, popups are placed by xw-server against the primary viewer's output with the toplevel assumed at its top-left (the real window position is unknown), so a menu can be flipped or slid needlessly, or left off-screen. Nested popups whose parent the viewer shows as a subsurface are placed by the server
- Reactive popups are re-placed only when the output changes; `set_parent_size`/`set_parent_configure` are ignored (a parent resize doesn't re-place them)
- The viewer keeps one full copy of each surface's pixels (`framebuffers`) besides its SHM buffers; it is also what show-after-hide and pending-surface promotion use
- Damage is mapped through `wl_surface.set_buffer_scale`, but any non-normal buffer transform falls back to full damage
- One wl_output only: the session follows the primary viewer's current output, not a multi-monitor layout; fractional scale isn't supported (integer `wl_output.scale` only)
- Session snapshots are in-memory only; no persistence across server restart
- No EGL/GPU surface support — only software `wl_shm`
