#pragma once
#include <sys/types.h>
#include <string>
#include <vector>

// Start `argv` (argv[0] searched in PATH) as an app of the session whose
// Wayland socket is `wayland_display`: the server's environment with
// WAYLAND_DISPLAY set to it, DISPLAY and WAYLAND_SOCKET removed and the
// common toolkits asked for Wayland; stdin from /dev/null, stdout/stderr
// the server's, in a new session, with default signal dispositions and an
// empty signal mask.  Returns 0 and sets *pid, or an errno value.  Children
// are reaped by the kernel (xw-server ignores SIGCHLD).
int runner_spawn(const std::string &wayland_display, const std::vector<std::string> &argv,
                 pid_t *pid);
