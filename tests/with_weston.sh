#!/bin/sh
# Run a command against a headless weston started for it.
#
# usage: tests/with_weston.sh COMMAND [ARGS...]
#
# Weston listens on a private socket in $XDG_RUNTIME_DIR, the command runs
# with WAYLAND_DISPLAY set to it, and weston is stopped afterwards.  The
# command's exit status is returned; weston's log is shown if it fails.
set -u
: "${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR must be set}"
[ $# -gt 0 ] || { echo "usage: $0 COMMAND [ARGS...]" >&2; exit 2; }
command -v weston >/dev/null || { echo "with_weston: weston not found" >&2; exit 2; }

sock=xwm-weston-$$
log=$XDG_RUNTIME_DIR/$sock.log
weston --backend=headless --renderer=pixman --socket="$sock" --idle-time=0 --no-config \
    >"$log" 2>&1 &
wpid=$!
i=0
while [ ! -S "$XDG_RUNTIME_DIR/$sock" ] && kill -0 $wpid 2>/dev/null && [ $i -lt 100 ]; do
    sleep 0.1
    i=$((i + 1))
done
if [ ! -S "$XDG_RUNTIME_DIR/$sock" ]; then
    echo "with_weston: weston didn't start" >&2
    cat "$log" >&2
    kill $wpid 2>/dev/null
    rm -f "$log"
    exit 1
fi

WAYLAND_DISPLAY=$sock "$@"
status=$?

kill -TERM $wpid 2>/dev/null
wait $wpid 2>/dev/null
[ $status -eq 0 ] || { echo "with_weston: weston log:" >&2; cat "$log" >&2; }
rm -f "$log"
exit $status
