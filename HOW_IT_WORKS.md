# How xw-multiplexer works

Imagine starting a terminal on your workstation, leaving a build running and
checking it from a laptop later. The terminal stays connected to the same
Wayland compositor throughout. Only the viewer changes.

## One session, two sockets

The [quick start](README.md#quick-start) names the session `work`. That gives
`xw-server` two Unix sockets under `$XDG_RUNTIME_DIR`.

| Socket | Who connects | What travels over it |
| --- | --- | --- |
| `work` | Wayland apps such as `foot` | Wayland requests and events |
| `xwm-work.viewer.sock` | Each `xw-view` | Window updates, input and session commands using the XWM protocol |

The server acts as a desktop for the apps, even with no monitor attached.
Each viewer creates separate windows on its own desktop. Detaching closes
that viewer's connection. The terminal keeps its connection to `work`, so
the build can continue. Restarting the server ends the session.

## Where does the app run?

These commands both start a terminal in `work` when run on the server machine.
The difference is who launches it.

```sh
WAYLAND_DISPLAY=work foot
./xw-view --session work --run foot
```

The first command launches `foot` from your shell, in its current directory.
The second asks the server to find `foot` in its own `PATH` and launch it in
the server's working directory. This matters when the server runs as a
service, in a container or on another machine.

The server sets `WAYLAND_DISPLAY=work`, clears `DISPLAY` and asks common
toolkits such as GTK and Qt to use Wayland. The app inherits the server's
standard output and error. The command prints the new PID and exits without attaching a
viewer. Start the server with `--no-run` to disable this launch method.

## What happens when you attach?

1. The viewer and server agree on an XWM protocol version. The server sends
   the current windows and their latest pixels, so even an idle terminal
   appears immediately without waiting for the app to redraw.
2. As the build prints output, the server sends the changed rectangles,
   compressing them when worthwhile. A blinking cursor takes little traffic.
   Resizing the terminal can require a full window update.
3. Each viewer has its own queue. If one falls behind, the server combines
   pending changes and sends the latest pixels when that viewer catches up.

With everyone detached, the server slows frame callbacks to once a second
by default. This reduces animation work while the build keeps running.

## What if two viewers are open?

Both see the same terminal and shell history. Each viewer can hide windows
independently. For example, `./xw-view --session work --filter foot` initially
shows windows matching `foot` in their title or app ID. Filtering happens in
the viewer, so it doesn't reduce the data sent over the connection.

One viewer at a time controls input. The first viewer starts as primary.
Typing, clicking, scrolling or moving the pointer into a window can take
control. Apps then follow that viewer's screen size, scale and keyboard
layout. It also bridges the clipboard and primary selection. When it
disconnects, the server promotes another attached viewer if one remains.

## What changes over SSH?

The [SSH example](README.md#remote-viewing-over-ssh) forwards the viewer
socket from the workstation to the laptop. The laptop calls it `remote-work`,
while the workstation and its apps still call the session `work`.

```text
laptop                                      workstation
xw-view ↔ xwm-remote-work.viewer.sock ↔ SSH ↔ xwm-work.viewer.sock ↔ xw-server
```

The server accepts connections from its own user. With SSH forwarding, the
remote end connects as your SSH login user. Use the workstation's runtime
directory for the remote path and the laptop's for the local path.

SSH's `-fN` puts the tunnel in the background after authentication without
starting a remote command. Closing the viewer leaves the tunnel available
for reattachment. If the tunnel goes away, recreate it and reconnect to
the running session.
