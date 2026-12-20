#include "display_impl.hpp"
#include "connection.hpp"
#include "../common/log.hpp"
#include <cstdio>
#include <cstring>

static void handle_xwm_message(ViewerDisplayImpl *impl, const xwm_msg_header &hdr,
                               std::vector<uint8_t> &payload)
{
    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_HELLO: {
        xwm_hello h{};
        if (payload.size() >= sizeof(h)) memcpy(&h, payload.data(), sizeof(h));
        uint32_t agreed = xwm_agree_version(XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION,
                                            h.min_version, h.version);
        if (payload.size() < sizeof(xwm_hello) || !agreed) {
            fprintf(stderr, "xw-view: the server speaks protocol %u..%u, we speak %u..%u\n",
                    h.min_version, h.version, XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION);
            g_main_loop_quit(impl->main_loop);
            return;
        }
        h.session_name[sizeof(h.session_name) - 1] = '\0';
        impl->protocol_version                     = agreed;
        impl->sends.set_version(agreed);
        XWM_LOG_INFO << "xw-view: connected to session '" << h.session_name << "' (protocol "
                     << agreed << ")\n";
        display_report_features(impl);
        break;
    }
    case XWM_MSG_SEL_DATA:
    case XWM_MSG_PSEL_DATA:
    case XWM_MSG_DND_DATA:
        impl->sends.deliver((xwm_msg_type)hdr.msg_type, payload);
        break;

    // --- Clipboard: incoming (real compositor clipboard → app) ---
    case XWM_MSG_SEL_FETCH:
        handle_fetch(impl, XWM_MSG_SEL_FETCHED, payload);
        break;
    case XWM_MSG_PSEL_FETCH:
        handle_fetch(impl, XWM_MSG_PSEL_FETCHED, payload);
        break;

    default:
        display_apply_message(impl, hdr, payload);
        break;
    }
}

// Fires when data arrives from the xw-server socket
gboolean on_server_fd(gint, GIOCondition, gpointer user_data)
{
    auto *impl = static_cast<ViewerDisplayImpl *>(user_data);

    // Read what is available without blocking (bounded per wakeup so a large
    // frame arriving slowly doesn't freeze the UI), then dispatch every
    // complete message.  Partial messages stay buffered for the next wakeup.
    bool alive = impl->conn->read_available((size_t)8 * 1024 * 1024);

    // Reject oversized payloads before buffering — prevents OOM from malformed messages
    xwm_msg_header       hdr;
    std::vector<uint8_t> payload;
    int                  r;
    while ((r = impl->conn->next_message(&hdr, &payload, XWM_MAX_VIEWER_PAYLOAD)) > 0) {
        handle_xwm_message(impl, hdr, payload);
        if (!g_main_loop_is_running(impl->main_loop)) return G_SOURCE_CONTINUE;
    }
    if (r < 0) {
        fprintf(stderr, "xw-view: payload %u exceeds limit, disconnecting\n", hdr.payload_length);
        g_main_loop_quit(impl->main_loop);
    } else if (!alive) {
        fprintf(stderr, "xw-view: server disconnected\n");
        g_main_loop_quit(impl->main_loop);
    }
    // picker_run removes both read watches when the loop exits.
    return G_SOURCE_CONTINUE;
}
