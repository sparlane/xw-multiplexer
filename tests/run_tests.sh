#!/bin/sh
# Run the integration test sequence against one xw-server instance.
#
# usage: tests/run_tests.sh [--label NAME] [--conn-test BIN] [--viewer BIN] SERVER_BIN
#
#   --label NAME     tag used in the socket name and messages (default: check)
#   --conn-test BIN  viewer reader unit test to run (default: tests/test_viewer_conn)
#   --viewer BIN     also start this xw-view against the session (needs a real
#                    compositor in WAYLAND_DISPLAY; skipped otherwise) and fail
#                    if it exits non-zero after SIGTERM (e.g. LSan found leaks)
#
# Sanitizer settings come from the environment (ASAN_OPTIONS, LSAN_OPTIONS);
# UBSan reports are always made fatal.  The server is stopped with SIGTERM and
# must exit 0, so sanitizer errors in the server fail the run even when every
# test passed.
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

# The default build compiles UBSan in recover mode (report and continue);
# halt so undefined behaviour fails the tests instead of scrolling past.
UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}"
export UBSAN_OPTIONS

real_display=${WAYLAND_DISPLAY:-}
sock=xwm-$label-$$
vsock=$XDG_RUNTIME_DIR/xwm-$sock.viewer.sock
failed=

"$server" --socket "$sock" &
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
wait $vpid; check test_viewer_connect $?

./tests/test_viewer_lifecycle "$vsock" & vpid=$!
sleep 0.1
WAYLAND_DISPLAY=$sock ./tests/test_titled_client
wait $vpid; check test_viewer_lifecycle $?

./tests/test_viewer_multi "$vsock" & vpid=$!
sleep 0.1
WAYLAND_DISPLAY=$sock ./tests/test_client
wait $vpid; check test_viewer_multi $?

WAYLAND_DISPLAY=$sock ./tests/test_input "$vsock"
check test_input $?
WAYLAND_DISPLAY=$sock ./tests/test_pointer "$vsock"
check test_pointer $?
WAYLAND_DISPLAY=$sock ./tests/test_slow_viewer "$vsock"
check test_slow_viewer $?
WAYLAND_DISPLAY=$sock ./tests/test_clipboard_large "$vsock"
check test_clipboard_large $?
"$conn_test"
check test_viewer_conn $?

if [ -n "$viewer" ]; then
    if [ -n "$real_display" ]; then
        WAYLAND_DISPLAY=$real_display "$viewer" --server "$vsock" & xvpid=$!
        sleep 0.4
        if kill -0 $xvpid 2>/dev/null; then
            WAYLAND_DISPLAY=$sock ./tests/test_client >/dev/null 2>&1
            sleep 0.2
            kill -TERM $xvpid 2>/dev/null
            wait $xvpid; check xw-view $?
        else
            wait $xvpid
            echo "$label: viewer SKIP (xw-view exited before the test could run)"
        fi
    else
        echo "$label: viewer SKIP (WAYLAND_DISPLAY not set)"
    fi
fi

kill -TERM $spid 2>/dev/null
wait $spid; check xw-server $?

if [ -n "$failed" ]; then
    echo "$label: FAIL:$failed"
    exit 1
fi
echo "$label: PASS"
