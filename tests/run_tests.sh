#!/bin/sh
# Run the integration test sequence against one xw-server instance.
#
# usage: tests/run_tests.sh [--label NAME] [--conn-test BIN] [--viewer BIN] SERVER_BIN
#
#   --label NAME     tag used in the socket name and messages (default: check)
#   --conn-test BIN  viewer reader unit test to run (default: tests/test_viewer_conn)
#   --viewer BIN     also start this xw-view against the session (needs a
#                    compositor in WAYLAND_DISPLAY; skipped otherwise) and fail
#                    if it exits non-zero after SIGTERM (e.g. LSan found leaks)
#
# Every test process's exit status is checked, including the app clients
# that drive the viewer-side tests.  Sanitizer settings come from the
# environment (ASAN_OPTIONS, LSAN_OPTIONS); UBSan reports from a checking
# build are always made fatal.  The server is stopped with SIGTERM and must exit 0, so sanitizer
# errors in the server fail the run even when every test passed.
set -u

label=check
conn_test=./tests/test_viewer_conn
viewer=
while [ $# -gt 1 ]; do
    case $1 in
    --label)     label=$2;     shift 2 ;;
    --conn-test) conn_test=$2; shift 2 ;;
    --viewer)    viewer=$2;    shift 2 ;;
    *) echo "run_tests: unknown option $1" >&2; exit 2 ;;
    esac
done
[ $# -eq 1 ] || { echo "usage: $0 [options] SERVER_BIN" >&2; exit 2; }
server=$1
: "${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR must be set to run the tests}"

# The checking builds (xw-*-lsan, xw-server-asan) include UBSan; halt on
# its first report so undefined behaviour fails the tests instead of
# scrolling past.  (The release binary `make check` uses has no sanitizers.)
# Inherited options go first: the last occurrence wins, so halt_on_error=1
# can't be overridden from the environment.
UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}print_stacktrace=1:halt_on_error=1"
export UBSAN_OPTIONS

real_display=${WAYLAND_DISPLAY:-}
sock=xwm-$label-$$
vsock=$XDG_RUNTIME_DIR/xwm-$sock.viewer.sock
failed=

XWM_TEST_ENV=server "$server" --socket "$sock" &
spid=$!
i=0
while [ ! -S "$vsock" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.1

check() { # name status
    [ "$2" -eq 0 ] || failed="$failed $1($2)"
}

WAYLAND_DISPLAY=$sock ./tests/test_client
check test_client $?

./tests/test_viewer_connect "$vsock" & vpid=$!
sleep 0.1
WAYLAND_DISPLAY=$sock ./tests/test_client
check test_viewer_connect/test_client $?
wait $vpid; check test_viewer_connect $?

./tests/test_viewer_lifecycle "$vsock" & vpid=$!
sleep 0.1
WAYLAND_DISPLAY=$sock ./tests/test_titled_client
check test_viewer_lifecycle/test_titled_client $?
wait $vpid; check test_viewer_lifecycle $?

./tests/test_viewer_multi "$vsock" & vpid=$!
sleep 0.1
WAYLAND_DISPLAY=$sock ./tests/test_client
check test_viewer_multi/test_client $?
wait $vpid; check test_viewer_multi $?

WAYLAND_DISPLAY=$sock ./tests/test_input "$vsock"
check test_input $?
WAYLAND_DISPLAY=$sock ./tests/test_pointer "$vsock"
check test_pointer $?
WAYLAND_DISPLAY=$sock ./tests/test_slow_viewer "$vsock"
check test_slow_viewer $?
WAYLAND_DISPLAY=$sock ./tests/test_clipboard_large "$vsock"
check test_clipboard_large $?
WAYLAND_DISPLAY=$sock ./tests/test_clipboard_limit "$vsock"
check test_clipboard_limit $?
WAYLAND_DISPLAY=$sock ./tests/test_frame_damage "$vsock"
check test_frame_damage $?
WAYLAND_DISPLAY=$sock ./tests/test_primary_env "$vsock"
check test_primary_env $?
WAYLAND_DISPLAY=$sock ./tests/test_seat_clients "$vsock"
check test_seat_clients $?
WAYLAND_DISPLAY=$sock ./tests/test_popup "$vsock"
check test_popup $?
WAYLAND_DISPLAY=$sock ./tests/test_input_region "$vsock"
check test_input_region $?
WAYLAND_DISPLAY=$sock ./tests/test_subsurface "$vsock"
check test_subsurface $?
WAYLAND_DISPLAY=$sock ./tests/test_unmap "$vsock"
check test_unmap $?
./tests/test_viewer_uid "$vsock"
check test_viewer_uid $?
WAYLAND_DISPLAY=$sock ./tests/test_hostile_client
check test_hostile_client $?
WAYLAND_DISPLAY=$sock ./tests/test_version "$vsock"
check test_version $?
WAYLAND_DISPLAY=$sock ./tests/test_scroll "$vsock"
check test_scroll $?
WAYLAND_DISPLAY=$sock ./tests/test_presentation "$vsock"
check test_presentation $?
WAYLAND_DISPLAY=$sock ./tests/test_cursor_shape "$vsock"
check test_cursor_shape $?
WAYLAND_DISPLAY=$sock ./tests/test_primary_selection "$vsock"
check test_primary_selection $?
WAYLAND_DISPLAY=$sock ./tests/test_viewporter "$vsock"
check test_viewporter $?
WAYLAND_DISPLAY=$sock ./tests/test_fractional_scale "$vsock"
check test_fractional_scale $?
WAYLAND_DISPLAY=$sock ./tests/test_window_geometry "$vsock"
check test_window_geometry $?
WAYLAND_DISPLAY=$sock ./tests/test_window_state "$vsock"
check test_window_state $?
WAYLAND_DISPLAY=$sock ./tests/test_decoration "$vsock"
check test_decoration $?
# xw-view end to end: it views this session, inside a second ("outer")
# server playing the real compositor, whose viewer is the test.
osock=xwm-$label-outer-$$
ovsock=$XDG_RUNTIME_DIR/xwm-$osock.viewer.sock
XWM_HOLD_BUFFERS=1 "$server" --no-run --socket "$osock" >/dev/null &
opid=$!
i=0
while [ ! -S "$ovsock" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
WAYLAND_DISPLAY=$sock ./tests/test_nested "$vsock" "$osock" "$ovsock" ./xw-view
check test_nested $?
GSK_RENDERER=cairo GTK_A11Y=none WAYLAND_DISPLAY=$osock ./tests/test_configure
check test_configure $?
kill -TERM $opid 2>/dev/null
wait $opid; check outer/xw-server $?
# xw-view --run: the server starts the program, in its own environment
# (XWM_TEST_ENV and the working directory are the server's), with the
# session's display and never the real one.
runout=$XDG_RUNTIME_DIR/xwm-$label-$$.run
rm -f "$runout"
XWM_TEST_ENV=viewer WAYLAND_DISPLAY=bogus DISPLAY=:99 \
    ./xw-view --session "$sock" --run -- sh -c \
    'printf "%s|%s|%s|%s|%s" "$WAYLAND_DISPLAY" "${DISPLAY-unset}" "${WAYLAND_SOCKET-unset}" "$XWM_TEST_ENV" "$PWD" > "$0.tmp" && mv "$0.tmp" "$0"' \
    "$runout" >/dev/null
check xw-view-run $?
i=0
while [ ! -f "$runout" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
out=$(cat "$runout" 2>/dev/null)
rm -f "$runout"
[ "$out" = "$sock|unset|unset|server|$PWD" ] || { echo "xw-view --run env: '$out'"; check xw-view-run-env 1; }
# An app started that way reaches viewers.
./tests/test_viewer_connect "$vsock" & vpid=$!
sleep 0.1
./xw-view --server "$vsock" --run ./tests/test_client >/dev/null
check xw-view-run/test_client $?
wait $vpid; check xw-view-run/test_viewer_connect $?
# Failures are reported: no such program, no such session.
if ./xw-view --session "$sock" --run ./tests/no-such-program 2>/dev/null; then
    check xw-view-run-missing 1
fi
if ./xw-view --session "nosuch-$$" --run true 2>/dev/null; then check xw-view-run-dead 1; fi
"$conn_test"
check test_viewer_conn $?
./tests/test_clipboard_sends
check test_clipboard_sends $?
./tests/test_frame_codec
check test_frame_codec $?
./tests/test_positioner
check test_positioner $?

if [ -n "$viewer" ]; then
    if [ -n "$real_display" ]; then
        vlog=$XDG_RUNTIME_DIR/xwm-$label-$$.viewer.log
        # Use the same software renderer as test_configure on headless Weston.
        GSK_RENDERER=cairo GTK_A11Y=none XWM_LOG=debug WAYLAND_DISPLAY=$real_display \
            "$viewer" --server "$vsock" >"$vlog" 2>&1 &
        xvpid=$!
        # GTK startup under sanitizers can take more than ten seconds on CI.
        # The short-lived client must not exit before the viewer handles HELLO.
        i=0
        while ! grep -q "connected to session" "$vlog" && kill -0 $xvpid 2>/dev/null &&
            [ $i -lt 300 ]; do sleep 0.1; i=$((i + 1)); done
        if kill -0 $xvpid 2>/dev/null; then
            if grep -q "connected to session" "$vlog"; then
                WAYLAND_DISPLAY=$sock ./tests/test_client >/dev/null 2>&1
                check xw-view/test_client $?
                # The app's window reached the viewer.
                i=0
                while ! grep -q "new surface id=" "$vlog" && [ $i -lt 50 ]; do
                    sleep 0.1; i=$((i + 1))
                done
                grep -q "new surface id=" "$vlog" || check xw-view-surface 1
            else
                echo "$label: timed out waiting for xw-view to attach"
                check xw-view-attach 1
            fi
            kill -TERM $xvpid 2>/dev/null
            wait $xvpid; check xw-view $?
        else
            # Exited before it could be tested (crash, failed startup,
            # sanitizer error): a failure, whatever its exit status.
            wait $xvpid; status=$?
            echo "$label: xw-view exited early (status $status)"
            check xw-view-early-exit 1
        fi
        case "$failed" in *xw-view*) cat "$vlog" ;; esac
        rm -f "$vlog"
    else
        echo "$label: viewer SKIP (WAYLAND_DISPLAY not set)"
    fi
fi

kill -TERM $spid 2>/dev/null
wait $spid; check xw-server $?

# Second server with a tiny XWM_FRAME_COMPRESS_MAX: nearly every FRAME is
# compressed on the worker thread.  The frame tests must hold there too.
sock2=xwm-$label-worker-$$
vsock2=$XDG_RUNTIME_DIR/xwm-$sock2.viewer.sock
# (XWM_FRAME_WORKER=1: whatever the environment says, this run is about it.)
# It also runs with --no-run, which must refuse XWM_MSG_RUN.
XWM_FRAME_WORKER=1 XWM_FRAME_COMPRESS_MAX=4096 "$server" --no-run --socket "$sock2" &
spid2=$!
i=0
while [ ! -S "$vsock2" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.1
WAYLAND_DISPLAY=$sock2 ./tests/test_frame_damage "$vsock2"
check worker/test_frame_damage $?
WAYLAND_DISPLAY=$sock2 ./tests/test_frame_large "$vsock2"
check worker/test_frame_large $?
WAYLAND_DISPLAY=$sock2 ./tests/test_slow_viewer "$vsock2"
check worker/test_slow_viewer $?
if ./xw-view --session "$sock2" --run true 2>/dev/null; then check no-run 1; fi
kill -TERM $spid2 2>/dev/null
wait $spid2; check worker/xw-server $?

# Third server pinging apps every 300 ms, for test_ping, and pacing frame
# callbacks every 500 ms while no viewer is attached, for test_idle_frames.
# The intervals leave room for a loaded machine: a stalled test process must
# not look like an unresponsive app or a slow wake-up.
sock3=xwm-$label-ping-$$
vsock3=$XDG_RUNTIME_DIR/xwm-$sock3.viewer.sock
XWM_FRAME_WORKER=0 XWM_PING_INTERVAL_MS=300 XWM_IDLE_FRAME_INTERVAL_MS=500 "$server" --socket "$sock3" &
spid3=$!
i=0
while [ ! -S "$vsock3" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.1
WAYLAND_DISPLAY=$sock3 ./tests/test_ping "$vsock3"
check test_ping $?
WAYLAND_DISPLAY=$sock3 ./tests/test_idle_frames "$vsock3"
check test_idle_frames $?
WAYLAND_DISPLAY=$sock3 ./tests/test_frame_large "$vsock3"
check synchronous/test_frame_large $?
kill -TERM $spid3 2>/dev/null
wait $spid3; check ping/xw-server $?

if [ -n "$failed" ]; then
    echo "$label: FAIL:$failed"
    exit 1
fi
echo "$label: PASS"
