#include "connection.hpp"
#include "picker.hpp"
#include "../common/log.hpp"
#include "display.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "../common/wire.hpp"
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include <dirent.h>
#include <poll.h>
#include <time.h>
#include <algorithm>
#include <fcntl.h>
#include <sys/file.h>
#include <string>
#include <vector>

// Is the session behind viewer socket `sock` ("xwm-<name>.viewer.sock", an
// entry of the runtime directory `dir`) still running?  A crashed server
// leaves its socket file behind, but libwayland holds an flock on
// "<name>.lock" for as long as the server lives.  The lock is opened
// relative to the directory already being listed, by a single file name
// (readdir names contain no '/'), without following symlinks.
static bool session_running(DIR *dir, const char *sock)
{
    std::string name(sock + 4);
    size_t      end = name.rfind(".viewer.sock");
    if (end == std::string::npos || name.find('/') != std::string::npos) return false;
    name.resize(end);
    name += ".lock";
    int fd = openat(dirfd(dir), name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    bool held = flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    close(fd); // also drops our lock, if we got it
    return held;
}

// --run: ask the server behind `server_path` to start `cmd` (a
// NULL-terminated argv) as an app of its session (XWM_MSG_RUN).  The server
// starts it in its own environment, so the app gets the session's display
// and the server's working directory, namespaces and variables, wherever
// this viewer runs.  Waits up to 5 s for the answer; returns main's exit
// status.
static int run_in_session(const char *server_path, char **cmd)
{
    std::vector<uint8_t> payload(sizeof(xwm_run));
    uint32_t             argc = 0;
    for (char **a = cmd; *a; ++a, ++argc) payload.insert(payload.end(), *a, *a + strlen(*a) + 1);
    if (argc > XWM_RUN_MAX_ARGC || payload.size() > XWM_RUN_MAX_BYTES) {
        fprintf(stderr, "xw-view: --run command too long\n");
        return 1;
    }
    xwm_run req{};
    req.token = 1;
    req.argc  = argc;
    memcpy(payload.data(), &req, sizeof(req));

    ViewerConnection conn;
    if (!conn.connect_unix(server_path)) {
        fprintf(stderr, "xw-view: failed to connect to %s\n", server_path);
        return 1;
    }

    // Everything but HELLO and our answer (the session's windows) is skipped.
    bool            sent = false;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    xwm_msg_header       hdr;
    std::vector<uint8_t> msg;
    for (;;) {
        int r;
        while ((r = conn.next_message(&hdr, &msg, 64u * 1024 * 1024)) == 1) {
            if (hdr.msg_type == XWM_MSG_HELLO && !sent) {
                xwm_hello hello{};
                memcpy(&hello, msg.data(), std::min(msg.size(), sizeof(hello)));
                if (msg.size() < sizeof(hello) ||
                    !xwm_agree_version(XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION,
                                       hello.min_version, hello.version)) {
                    fprintf(stderr, "xw-view: the server speaks protocol %u..%u, we speak %u..%u\n",
                            hello.min_version, hello.version, XWM_PROTOCOL_MIN_VERSION,
                            XWM_PROTOCOL_VERSION);
                    return 1;
                }
                if (!xwm_send(conn.fd(), XWM_MSG_RUN, payload.data(), (uint32_t)payload.size())) {
                    perror("xw-view: send");
                    return 1;
                }
                sent = true;
            } else if (hdr.msg_type == XWM_MSG_RUN_RESULT && sent &&
                       msg.size() >= sizeof(xwm_run_result)) {
                xwm_run_result res;
                memcpy(&res, msg.data(), sizeof(res));
                if (res.token != req.token) continue;
                if (res.error) {
                    fprintf(stderr, "xw-view: server could not run %s: %s\n", cmd[0],
                            strerror(res.error));
                    return 1;
                }
                printf("xw-view: started %s (pid %d)\n", cmd[0], res.pid);
                return 0;
            }
        }
        if (r < 0) {
            fprintf(stderr, "xw-view: bad message from server\n");
            return 1;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long left =
            5000 - ((now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L);
        struct pollfd pfd = {conn.fd(), POLLIN, 0};
        int           n   = left > 0 ? poll(&pfd, 1, (int)left) : 0;
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "xw-view: no answer from server\n");
            return 1;
        }
        if (!conn.read_available(1 << 20)) {
            fprintf(stderr, "xw-view: server closed the connection\n");
            return 1;
        }
    }
}

int main(int argc, char *argv[])
{
    // A clipboard reader may close its pipe between poll and write.
    signal(SIGPIPE, SIG_IGN);

    // Log lines appear as they happen even when stdout is a file or pipe.
    setvbuf(stdout, nullptr, _IOLBF, 0);

    bool                  list_sessions  = false;
    bool                  real_popups    = false;
    const char           *server_path    = nullptr;
    const char           *filter_pattern = nullptr;
    char                **run_cmd        = nullptr;
    std::string           session_sock;
    std::vector<uint32_t> filter_ids;

    // Options taking a value consume the following argument; unknown
    // arguments (and a value-taking option at the end) are ignored.
    int i = 1;
    while (i < argc) {
        const char *opt     = argv[i++];
        const bool  has_val = i < argc; // value, if any, is argv[i]
        if (strcmp(opt, "--list") == 0) {
            list_sessions = true;
        } else if (strcmp(opt, "--real-popups") == 0) {
            real_popups = true;
        } else if (strcmp(opt, "--server") == 0 && has_val) {
            server_path = argv[i++];
        } else if (strcmp(opt, "--session") == 0 && has_val) {
            const char *name = argv[i++];
            if (!name[0] || strchr(name, '/')) {
                fprintf(stderr, "xw-view: invalid --session name '%s'\n", name);
                return 1;
            }
            const char *rt = getenv("XDG_RUNTIME_DIR");
            session_sock   = std::string(rt ? rt : "/tmp") + "/xwm-" + name + ".viewer.sock";
            server_path    = session_sock.c_str();
        } else if (strcmp(opt, "--run") == 0) {
            // Everything after --run (or after a "--" following it) is the
            // program and its arguments.
            if (i < argc && strcmp(argv[i], "--") == 0) i++;
            // argv[argc] is NULL, so argv + i is a NULL-terminated list.
            if (i >= argc) {
                fprintf(stderr, "xw-view: --run needs a program\n");
                return 1;
            }
            run_cmd = argv + i;
            break;
        } else if (strcmp(opt, "--filter") == 0 && has_val) {
            filter_pattern = argv[i++];
        } else if (strcmp(opt, "--surface") == 0 && has_val) {
            const char *arg  = argv[i++];
            char       *end  = nullptr;
            errno            = 0;
            unsigned long id = strtoul(arg, &end, 10);
            if (arg[0] < '0' || arg[0] > '9' || *end != '\0' || errno != 0 || id > UINT32_MAX) {
                fprintf(stderr, "xw-view: invalid --surface id '%s'\n", arg);
                return 1;
            }
            filter_ids.push_back((uint32_t)id);
        }
    }

    if (list_sessions) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt) rt = "/tmp";
        DIR *d = opendir(rt);
        if (d) {
            struct dirent *e;
            bool           found = false;
            while ((e = readdir(d))) {
                if (strncmp(e->d_name, "xwm-", 4) == 0 && strstr(e->d_name, ".viewer.sock") &&
                    session_running(d, e->d_name)) {
                    std::cout << rt << "/" << e->d_name << "\n";
                    found = true;
                }
            }
            closedir(d);
            if (!found) std::cout << "(no active sessions)\n";
        }
        return 0;
    }

    if (!server_path) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt) rt = "/tmp";
        static char def[256];
        snprintf(def, sizeof(def), "%s/xwm-wayland-0.viewer.sock", rt);
        server_path = def;
    }

    if (run_cmd) return run_in_session(server_path, run_cmd);

    picker_handle_signals();
    ViewerConnection conn;
    XWM_LOG_INFO << "xw-view: connecting to " << server_path << "\n";
    if (!conn.connect_unix(server_path)) {
        std::cerr << "xw-view: failed to connect to server\n";
        return 1;
    }

    ViewerDisplay disp;
    if (!disp.init()) {
        std::cerr << "xw-view: failed to initialise display\n";
        return 1;
    }

    if (filter_pattern) {
        disp.impl_->filter_pattern = filter_pattern;
        XWM_LOG_INFO << "xw-view: filter pattern '" << filter_pattern << "'\n";
    }
    disp.impl_->real_popups = real_popups;
    for (uint32_t id : filter_ids) {
        disp.impl_->filter_ids.insert(id);
        XWM_LOG_INFO << "xw-view: filter surface id=" << id << "\n";
    }

    // Send ATTACH_ACK.  Our real output is reported once the event loop
    // starts (picker_run), when the display state is given the connection.
    xwm_attach_ack ack{XWM_PROTOCOL_VERSION};
    xwm_send(conn.fd(), XWM_MSG_ATTACH_ACK, &ack, sizeof(ack));

    // Attach input capture (non-fatal if no seat available)
    input_init(disp.impl_, &conn);

    XWM_LOG_INFO << "xw-view: running\n";
    disp.run(conn);
    return 0;
}
