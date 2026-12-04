#include "connection.hpp"
#include "display.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "../common/wire.hpp"
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include <dirent.h>
#include <vector>

int main(int argc, char *argv[])
{
    bool                  list_sessions  = false;
    const char           *server_path    = nullptr;
    const char           *filter_pattern = nullptr;
    std::vector<uint32_t> filter_ids;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--list") == 0) {
            list_sessions = true;
            continue;
        }
        if (strcmp(argv[i], "--server") == 0 && i + 1 < argc) {
            server_path = argv[++i];
        } else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            filter_pattern = argv[++i];
        } else if (strcmp(argv[i], "--surface") == 0 && i + 1 < argc) {
            const char *arg  = argv[++i];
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
                if (strncmp(e->d_name, "xwm-", 4) == 0 && strstr(e->d_name, ".viewer.sock")) {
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

    ViewerConnection conn;
    std::cout << "xw-view: connecting to " << server_path << "\n";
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
        std::cout << "xw-view: filter pattern '" << filter_pattern << "'\n";
    }
    for (uint32_t id : filter_ids) {
        disp.impl_->filter_ids.insert(id);
        std::cout << "xw-view: filter surface id=" << id << "\n";
    }

    // Send ATTACH_ACK
    xwm_msg_header ack{XWM_MSG_ATTACH_ACK, 0};
    conn.send_raw(&ack, sizeof(ack));

    // Attach input capture (non-fatal if no seat available)
    input_init(disp.impl_, &conn);

    std::cout << "xw-view: running\n";
    disp.run(conn);
    return 0;
}
