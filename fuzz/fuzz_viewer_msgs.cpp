// libFuzzer target: what a viewer sends the server.
//
// The server (every module but main.cpp) runs in-process with RUN refused.
// Each input is sent, after an ATTACH_ACK, as the message stream of a new
// viewer connection: framing, the per-message handlers (outputs, keymaps,
// input, popups, clipboard) and disconnect all see arbitrary bytes.  No app
// is connected, so handlers naming a surface mostly find none.
#include "../server/compositor.hpp"
#include "../server/data_device.hpp"
#include "../server/output.hpp"
#include "../server/primary_selection.hpp"
#include "../server/viewporter.hpp"
#include "../server/fractional_scale.hpp"
#include "../server/decoration.hpp"
#include "../server/seat.hpp"
#include "../server/session.hpp"
#include "../server/state.hpp"
#include "../server/xdg_shell.hpp"
#include "../common/wire.hpp"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static wl_display *display;
static std::string viewer_sock;

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
    setenv("XWM_LOG", "warn", 1);
    setenv("XKB_LOG_LEVEL", "critical", 1); // bad keymaps are expected
    if (!getenv("XDG_RUNTIME_DIR")) {
        static char dir[] = "/tmp/xwm-fuzz-XXXXXX";
        if (!mkdtemp(dir)) abort();
        setenv("XDG_RUNTIME_DIR", dir, 1);
    }
    signal(SIGPIPE, SIG_IGN);
    display          = wl_display_create();
    auto *state      = new xwm_state{};
    state->display   = display;
    state->allow_run = false;
    compositor_global_create(state);
    wl_display_init_shm(display);
    output_global_create(state);
    seat_global_create(state);
    xdg_shell_global_create(state);
    subcompositor_global_create(state);
    data_device_global_create(state);
    primary_selection_global_create(state);
    viewporter_global_create(state);
    fractional_scale_global_create(state);
    decoration_global_create(state);
    std::string name = "fuzz-" + std::to_string(getpid());
    if (!session_init(state, name.c_str())) abort();
    viewer_sock = std::string(getenv("XDG_RUNTIME_DIR")) + "/xwm-" + name + ".viewer.sock";
    return 0;
}

// Run the server's event loop until it has nothing left to do, reading
// (and dropping) whatever it sends the viewer so its queue drains.
static void pump(int fd)
{
    wl_event_loop *loop = wl_display_get_event_loop(display);
    for (int idle = 0; idle < 3;) {
        bool busy = wl_event_loop_dispatch(loop, 0) > 0;
        if (fd >= 0) {
            char buf[65536];
            while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) busy = true;
        }
        idle = busy ? 0 : idle + 1;
    }
}

static void send_all(int fd, const uint8_t *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w < 0) {
            if (errno != EAGAIN) return; // the server hung up
            pump(fd);
            continue;
        }
        p += w;
        n -= (size_t)w;
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    int         fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", viewer_sock.c_str());
    if (connect(fd, (sockaddr *)&addr, sizeof(addr)) < 0) abort();
    pump(fd);

    struct __attribute__((packed)) {
        xwm_msg_header h;
        xwm_attach_ack a;
    } ack = {{XWM_MSG_ATTACH_ACK, sizeof(xwm_attach_ack)}, {XWM_PROTOCOL_VERSION}};
    send_all(fd, (const uint8_t *)&ack, sizeof(ack));
    send_all(fd, data, size);
    pump(fd);
    close(fd);
    pump(-1);
    return 0;
}
