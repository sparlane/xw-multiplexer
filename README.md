# xw-multiplexer

**Like tmux for Wayland apps.** Start an app once, show its windows on one or more
desktops, and reconnect later. Each window appears separately on your desktop.

> Experimental. See [limitations](#limitations) before relying on it.

## Quick start

After [building](#building), start a session named `work`, launch a terminal in it
(replace `foot` with any installed Wayland app), and attach a viewer.

```sh
systemd-run --user --unit=xw-work "$PWD/xw-server" --socket work
./xw-view --session work --run foot
./xw-view --session work
```

- **Detach** by closing the viewer's window list or using your desktop's close
  button on any displayed window. This detaches the entire viewer. Apps keep running.
- **Reattach** by repeating the last command. Run it again for a second viewer.
- **Hide one window** using the switches in the viewer's window list.
- **End the session** with `systemctl --user stop xw-work`. Save your work first.

Without systemd, start the server with `setsid -f ./xw-server --socket work`.
The session lasts as long as the server does. Logging out may stop user services.

## How it works

```text
Wayland apps ──▶ xw-server ── Unix socket ──▶ xw-view ──▶ your Wayland desktop
```

`xw-server` is a headless compositor. It keeps each window's state and sends changed
rectangles to viewers, using zstd compression when worthwhile. With no viewers it
answers frame requests once a second by default (`XWM_IDLE_FRAME_INTERVAL_MS`).

When an app unmaps a window, it disappears from all viewers, including viewers
that connect later. Remapping the window shows its new content on each viewer.

The first viewer is primary. Typing, clicking, scrolling or moving the pointer into
a window can transfer control. The server releases held keys and buttons on each
switch. Late key releases, modifier updates and pointer events for closed windows
can't take control back. After a switch, the first click or scroll uses the new
primary viewer's last known pointer position for that window.

The session follows the primary viewer's screen size, scale and keyboard layout,
and shares the clipboard and primary selection with it.

Read [How it works](HOW_IT_WORKS.md) for a walkthrough of app launches, reconnection
and remote viewing over SSH.

## Viewer options

| Option | Effect |
| --- | --- |
| `--list` | List running sessions by socket path. |
| `--session NAME` | Connect to `$XDG_RUNTIME_DIR/xwm-NAME.viewer.sock` (default name `wayland-0`). |
| `--server PATH` | Connect directly to a viewer socket. |
| `--run PROG [ARGS...]` | Launch the command on the server, print its PID and exit. Put this option last. |
| `--filter TEXT` | Show windows once their title or app ID matches the substring (ASCII case-insensitive). |
| `--surface ID` | Show a specific window. Repeat for more windows. |
| `--real-popups` | Let your desktop place menus relative to their windows (experimental). |

`--run` uses the server's environment, working directory and output. It sets
`WAYLAND_DISPLAY` to the session and removes `DISPLAY`. Start `xw-server` with
`--no-run` to disable remote launches. Local apps can also connect directly
with `WAYLAND_DISPLAY=work foot`.

Set `XWM_LOG=debug` for detailed logs or `XWM_LOG=warn` for problems only.

## Remote viewing over SSH

Start the session on the remote machine. Replace `host` and `/run/user/1000`
below with the host and its runtime directory (`ssh host 'echo $XDG_RUNTIME_DIR'`).
Connect as the user running the server.

```sh
ssh -fN -o StreamLocalBindUnlink=yes -o ExitOnForwardFailure=yes \
    -L "$XDG_RUNTIME_DIR/xwm-remote-work.viewer.sock:/run/user/1000/xwm-work.viewer.sock" host
./xw-view --session remote-work
```

`./xw-view --session remote-work --run foot` starts a terminal on the remote machine.
Stop the background SSH process when you're done with the tunnel.

## Building

Use a C++17 compiler. On Debian or Ubuntu, install the dependencies and build with

```sh
sudo apt-get install build-essential pkg-config \
    libwayland-dev libwayland-bin wayland-protocols \
    libxkbcommon-dev libpixman-1-dev zlib1g-dev libzstd-dev libgtk-4-dev
make
make check          # needs XDG_RUNTIME_DIR
sudo make install   # optional, defaults to /usr/local/bin
```

### Debian packages

Only `xw-view` needs GTK. Build separate server and viewer packages with
[docker-debuild](https://github.com/sparlane/docker-debuild) or run
`dpkg-buildpackage -us -uc -b` with the dependencies in [debian/control](debian/control).

```sh
docker run --rm -v "$(pwd)":/package docker-debuild
```

## Limitations

- Apps need software rendering (`wl_shm`). GPU-only buffers won't display.
- The session has one output. Fractional scaling requires `wp_fractional_scale_v1`.
- Default popup placement assumes the parent window is at the screen origin.
- Each viewer can send up to 64 clipboard, primary selection and drag transfers
  at once and buffer up to 64 MiB in total. Excess transfers return no data.
  Protocol 26 matches replies by request ID. With older peers, same-type requests
  wait for the previous reply. If that reply never arrives, reconnect to retry.
  Sources have 10 seconds to provide data. Readers waiting for a reply get EOF
  after 15 seconds or when the selection or primary viewer changes.
- Surfaces can be up to 16,384 pixels per side and 67,108,864 pixels in total.
  The server splits updates that would exceed the 64 MiB message payload limit
  into horizontal strips. Protocol 27 viewers display the image once all strips
  arrive. Older viewers fill in the image progressively, starting from a blank
  frame on attachment or resize.
- If the connection stalls, the viewer queues up to 4,096 outgoing messages
  or 64 MiB, whichever comes first. It combines consecutive unsent pointer
  motions on the same surface. If another message won't fit, the viewer
  disconnects so the server can release held keys and buttons.
- Sessions live in memory. Server and viewer need a common protocol version.

## Contributing

Run `make format` and `make check` before committing. See [CLAUDE.md](CLAUDE.md)
for architecture, protocol details, packaging and additional test targets.
