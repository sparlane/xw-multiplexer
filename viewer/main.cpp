#include "connection.hpp"
#include "display.hpp"
#include "input.hpp"
#include "../common/wire.hpp"
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <vector>

int main(int argc, char *argv[])
{
    const char *server_path = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--server") == 0 && i + 1 < argc)
            server_path = argv[++i];
    }

    if (!server_path) {
        // Try default: $XDG_RUNTIME_DIR/xwm-wayland-0.viewer.sock
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt) rt = "/tmp";
        static char def[256];
        snprintf(def, sizeof(def), "%s/xwm-wayland-0.viewer.sock", rt);
        server_path = def;
    }

    std::cout << "xw-view: connecting to " << server_path << "\n";

    ViewerConnection conn;
    if (!conn.connect_unix(server_path)) {
        std::cerr << "xw-view: failed to connect to server\n";
        return 1;
    }

    ViewerDisplay disp;
    if (!disp.init()) {
        std::cerr << "xw-view: failed to initialise display\n";
        return 1;
    }

    // Send ATTACH_ACK
    xwm_msg_header ack{ XWM_MSG_ATTACH_ACK, 0 };
    conn.send_raw(&ack, sizeof(ack));

    // Attach input capture (non-fatal if no seat available)
    input_init(disp.impl_, &conn);

    std::cout << "xw-view: running\n";
    disp.run(conn);
    return 0;
}
