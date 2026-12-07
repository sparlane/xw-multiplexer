# xw-multiplexer

**A terminal multiplexer (like tmux or screen) for Wayland GUI apps.** Run graphical apps inside a
headless Wayland compositor that keeps them alive, then attach to them from one or more viewers,
detach, and reattach later. Closing the viewer doesn't close the apps.

It may help you if you want to:

- keep a GUI app running when its window is closed, and pick it back up later (detach/reattach);
- show the same app in several viewers at once, with the active viewer driving input;
- pull one window, or a group of windows, out of a session into your desktop;
- keep long-running graphical tools in a session that outlives your desktop session.

Related tools you may also be looking at: [waypipe](https://gitlab.freedesktop.org/mstoeckl/waypipe)
(forwards Wayland apps over a connection, but they die with it), [xpra](https://xpra.org/)
(persistent remote sessions for X11 and more), and VNC/RDP servers such as wayvnc (which share a
whole desktop, not individual windows). xw-multiplexer is aimed at **per-window, persistent,
multi-viewer** sessions for native Wayland apps.

> **Status: experimental.** It works with common GTK and other xdg-shell apps, but see
> [limitations](#limitations) before relying on it.

## How it works

```
 Wayland apps ──(Wayland)──▶ xw-server ──(XWM protocol, Unix socket)──▶ xw-view ──▶ your compositor
 (GTK, Qt, ...)               headless                                   one or more
                              compositor                                 viewers
```

- **`xw-server`** is a headless Wayland compositor. Apps connect to it as if it were their
  desktop (`WAYLAND_DISPLAY`). It keeps each window's pixels and state, and serves them to viewers
  over a separate Unix socket.
- **`xw-view`** connects to that socket and shows each app window as a real window in your
  compositor, forwarding keyboard and pointer input back. Several viewers can attach to one session.
  One viewer is primary: the first to attach, then whichever you last typed in, clicked or
  scrolled in, or moved the pointer into. Its input reaches the apps, and the session follows its screen size, scale and
  keyboard layout.

Updates are sent as damaged rectangles (zstd-compressed when worthwhile), and a slow viewer never
stalls the apps or the other viewers.

## Building

Requirements: a C++17 compiler, `make`, `pkg-config`, and the development packages for
libwayland (server and client), `wayland-protocols`, `wayland-scanner`, xkbcommon, pixman, zlib, zstd and
GTK 4 (for the viewer). On Debian/Ubuntu:

```sh
sudo apt-get install build-essential pkg-config \
    libwayland-dev libwayland-bin wayland-protocols \
    libxkbcommon-dev libpixman-1-dev zlib1g-dev libzstd-dev libgtk-4-dev
make            # builds xw-server and xw-view
make check      # runs the test suite (needs XDG_RUNTIME_DIR)
sudo make install   # into /usr/local/bin; PREFIX=... and DESTDIR=... change that
```

### Debian packages

`debian/` builds two packages, `xw-server` and `xw-view` (only the viewer needs GTK, so a
headless machine can take just the server). Build them with
[docker-debuild](https://github.com/sparlane/docker-debuild), which installs the build
dependencies itself and leaves the `.deb`s in the source directory:

```sh
docker run --rm -v "$(pwd)":/package docker-debuild
```

or with `debuild -us -uc` (or `dpkg-buildpackage -us -uc -b`) after
`sudo apt-get install devscripts equivs && sudo mk-build-deps -i debian/control`. The build runs
`make check`; set `DEB_BUILD_OPTIONS=nocheck` to skip it. The binaries get
`dpkg-buildflags`' hardening options. To release, add an entry with `dch -v <version>`
(the package is native, so the version has no Debian revision).

## Usage

Start a session (the name is the Wayland socket apps will use). Start it detached from your
terminal, as a user service or with `setsid`, so closing the terminal or logging out of a desktop
session doesn't end it (a plain `&` job is killed with the terminal):

```sh
systemd-run --user --unit=xw-work "$PWD/xw-server" --socket work   # or: setsid -f ./xw-server --socket work
```

Run apps in it (the server starts them, detached):

```sh
./xw-view --session work --run gnome-text-editor
./xw-view --session work --run foot
```

`xw-view --run` asks `xw-server` to start the program, so it runs where the server runs: with the
server's environment, working directory and namespaces (useful when the server lives in a
container, on another login or under systemd), detached in its own session, with
`WAYLAND_DISPLAY` set to the session and `DISPLAY` removed, and with GTK, Qt, SDL, Firefox and
Electron asked for their Wayland backend so the app can't end up on your real desktop. `xw-view`
prints the new pid and exits; the app's output goes to the server's. Start the server with
`--no-run` to refuse such requests. Setting `WAYLAND_DISPLAY=work` yourself works too.

Attach a viewer from your desktop. The viewer socket is `$XDG_RUNTIME_DIR/xwm-<name>.viewer.sock`:

```sh
./xw-view --list                                          # list running sessions
./xw-view --server "$XDG_RUNTIME_DIR/xwm-work.viewer.sock"
```

Close the viewer to detach; the apps keep running. Run `xw-view` again to reattach.

Viewer options:

| Option | Meaning |
|--------|---------|
| `--server PATH` | Viewer socket to connect to (default `$XDG_RUNTIME_DIR/xwm-wayland-0.viewer.sock`) |
| `--session NAME` | Same as `--server $XDG_RUNTIME_DIR/xwm-NAME.viewer.sock` |
| `--list` | Print the viewer sockets of running sessions and exit |
| `--run PROG [ARGS...]` | Don't view: have the server start `PROG` as an app of the session (everything after `--run` is the command; `PROG` is looked up in the server's `PATH`) |
| `--filter TEXT` | Show a window once its title or app-id contains `TEXT` (ASCII case-insensitive); a window that's already shown stays shown |
| `--surface ID` | Only show the window with this surface id (repeatable) |
| `--real-popups` | Show menus as real popups of your compositor, which places them using the window's real position (experimental) |

The viewer also opens a small window listing the session's windows, where each one can be shown or
hidden.

Both programs log connections and similar events to stdout. Set `XWM_LOG=debug` for per-request
detail when something misbehaves, or `XWM_LOG=warn` for problems only.

While no viewer is attached the server answers apps' frame requests only once a second, so
animating apps left running in a detached session use little CPU; set
`XWM_IDLE_FRAME_INTERVAL_MS` to change that (16 keeps them at 60Hz).

### Viewing a session on another machine

The viewer socket is a plain Unix socket, so OpenSSH can forward it. Run the server on the remote
machine as usual, then forward its viewer socket to a local one named like a session's and attach
to that:

```sh
ssh -fN -o StreamLocalBindUnlink=yes -o ExitOnForwardFailure=yes \
    -L "$XDG_RUNTIME_DIR/xwm-remote-work.viewer.sock:/run/user/1000/xwm-work.viewer.sock" host
./xw-view --session remote-work
```

`-f` makes ssh ask for any password or passphrase first and only then go to the background, where
it no longer reads the terminal (backgrounding it with `&` instead leaves it reading from the
shell, so it takes some of what you type). With `ExitOnForwardFailure`, it goes to the background
only once the forward is set up. To close the tunnel afterwards, kill that ssh process
(e.g. `pkill -f xwm-remote-work.viewer.sock`).

Use the remote `$XDG_RUNTIME_DIR` in the second path (`ssh host 'echo $XDG_RUNTIME_DIR'`). The
server only accepts viewers running as its own user; over the tunnel the connection comes from
your `sshd` process on the remote machine, which runs as you, so it is accepted. ssh creates the
local socket readable by you only. `./xw-view --session remote-work --run foot` starts `foot` on
the remote machine, since the server does the starting. Updates are already compressed, so ssh's
`-C` gains little; on a slow link a full-window update can take a moment, while small changes
(typing, a blinking cursor) are sent as small rectangles.

## Limitations

- Software rendering only (`wl_shm`); apps that require GPU buffers (EGL/dmabuf) won't display.
- One output: the session follows the primary viewer's current screen. A fractional scale
  reaches apps only through `wp_fractional_scale_v1` (apps that don't use it see the integer
  scale).
- Popup menus are placed as if the window were at the top-left of the screen, since the server
  can't know where the viewer's window really is, unless the viewer runs with `--real-popups`
  (experimental), which lets your compositor place them.
- Sessions live in memory; restarting `xw-server` ends them.
- Viewer and server must speak a common protocol version (they agree on one when the viewer
  connects; versions before 10 can't negotiate and must match exactly).

See [CLAUDE.md](CLAUDE.md) for the architecture, protocol and test details.

## Contributing

`make format` before committing; CI runs formatting, the tests, LSan/ASan/UBSan builds, clang-tidy
and the clang static analyzer on every pull request (see CLAUDE.md for the targets).
