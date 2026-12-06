// Primary selection (middle-click paste) between the server and the real
// compositor, over zwp_primary_selection_v1: the same flow as the clipboard
// (display_clipboard.cpp) with the PSEL_* messages.
#include "connection.hpp"
#include "display_impl.hpp"
#include "../common/wire.hpp"
#include "../primary-selection-unstable-v1-client.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <vector>

// MIME types of an offer, gathered as its offer events arrive.
struct PrimaryOfferCtx {
    std::vector<std::string> mimes;
};

static void offer_mime(void *data, zwp_primary_selection_offer_v1 *, const char *mime)
{
    ((PrimaryOfferCtx *)data)->mimes.emplace_back(mime);
}
static const zwp_primary_selection_offer_v1_listener offer_listener = {offer_mime};

static void drop_incoming(ViewerDisplayImpl *impl)
{
    if (!impl->psel_offer) return;
    delete (PrimaryOfferCtx *)zwp_primary_selection_offer_v1_get_user_data(impl->psel_offer);
    zwp_primary_selection_offer_v1_destroy(impl->psel_offer);
    impl->psel_offer = nullptr;
}

static void device_data_offer(void *, zwp_primary_selection_device_v1 *,
                              zwp_primary_selection_offer_v1 *offer)
{
    zwp_primary_selection_offer_v1_add_listener(offer, &offer_listener, new PrimaryOfferCtx{});
}

// The real compositor's selection changed: tell the server its MIME types.
static void device_selection(void *data, zwp_primary_selection_device_v1 *,
                             zwp_primary_selection_offer_v1 *offer)
{
    auto *impl = (ViewerDisplayImpl *)data;
    drop_incoming(impl);
    impl->psel_offer = offer;

    std::vector<uint8_t> payload(sizeof(xwm_sel_offer_hdr), 0);
    if (offer) {
        auto    *ctx   = (PrimaryOfferCtx *)zwp_primary_selection_offer_v1_get_user_data(offer);
        uint32_t count = 0;
        for (auto &m : ctx->mimes) {
            if (m.size() >= sizeof(xwm_sel_req::mime)) continue; // can't be asked for
            payload.insert(payload.end(), m.begin(), m.end());
            payload.push_back(0);
            ++count;
        }
        memcpy(payload.data(), &count, sizeof(count));
    }
    if (impl->conn)
        xwm_send(impl->conn->fd(), XWM_MSG_PSEL_INCOMING, payload.data(), (uint32_t)payload.size());
}

static const zwp_primary_selection_device_v1_listener device_listener = {device_data_offer,
                                                                         device_selection};

void primary_selection_init(ViewerDisplayImpl *impl, struct wl_seat *seat)
{
    if (!impl->psel_manager || !seat || impl->psel_device) return;
    impl->psel_device =
        zwp_primary_selection_device_manager_v1_get_device(impl->psel_manager, seat);
    zwp_primary_selection_device_v1_add_listener(impl->psel_device, &device_listener, impl);
}

static void close_pending_sends(ViewerDisplayImpl *impl)
{
    for (auto &[m, fd] : impl->psel_pending_sends) close(fd);
    impl->psel_pending_sends.clear();
}

static void drop_source(ViewerDisplayImpl *impl)
{
    if (!impl->psel_source) return;
    zwp_primary_selection_source_v1_destroy(impl->psel_source);
    impl->psel_source = nullptr;
    close_pending_sends(impl);
}

// The real compositor wants our (the app's) selection in a MIME type: ask
// the server, and write its PSEL_DATA into fd.
static void source_send(void *data, zwp_primary_selection_source_v1 *, const char *mime, int32_t fd)
{
    auto *impl = (ViewerDisplayImpl *)data;
    if (!impl->conn) {
        close(fd);
        return;
    }
    impl->psel_pending_sends.emplace_back(mime, fd);
    xwm_sel_req req{};
    strncpy(req.mime, mime, sizeof(req.mime) - 1);
    xwm_send(impl->conn->fd(), XWM_MSG_PSEL_REQ, &req, sizeof(req));
}

static void source_cancelled(void *data, zwp_primary_selection_source_v1 *src)
{
    auto *impl = (ViewerDisplayImpl *)data;
    if (impl->psel_source == src) drop_source(impl);
}

static const zwp_primary_selection_source_v1_listener source_listener = {source_send,
                                                                         source_cancelled};

// Set (non-empty mimes) or clear the real primary selection for the app.
static void set_selection(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes)
{
    if (!impl->psel_device) return;
    drop_source(impl);
    // As for the clipboard: the latest key or button press, else the
    // keyboard enter.
    const uint32_t serial =
        impl->last_input_serial ? impl->last_input_serial : impl->keyboard_serial;
    if (!mimes.empty()) {
        impl->psel_source =
            zwp_primary_selection_device_manager_v1_create_source(impl->psel_manager);
        for (auto &m : mimes) zwp_primary_selection_source_v1_offer(impl->psel_source, m.c_str());
        zwp_primary_selection_source_v1_add_listener(impl->psel_source, &source_listener, impl);
    }
    zwp_primary_selection_device_v1_set_selection(impl->psel_device, impl->psel_source, serial);
    wl_display_flush(impl->display);
}

bool primary_selection_handle(ViewerDisplayImpl *impl, uint32_t type,
                              const std::vector<uint8_t> &payload)
{
    switch (type) {
    case XWM_MSG_PSEL_OFFER:
        set_selection(impl, parse_mimes(payload.data(), payload.size()));
        return true;
    case XWM_MSG_PSEL_CLEAR:
        set_selection(impl, {});
        return true;
    case XWM_MSG_PSEL_DATA: {
        if (payload.size() < sizeof(xwm_sel_data_hdr)) return true;
        xwm_sel_data_hdr hdr;
        memcpy(&hdr, payload.data(), sizeof(hdr));
        hdr.mime[sizeof(hdr.mime) - 1] = '\0';
        uint32_t n       = std::min(hdr.nbytes, (uint32_t)(payload.size() - sizeof(hdr)));
        auto    &pending = impl->psel_pending_sends;
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->first == hdr.mime) {
                write_and_close(it->second, payload.data() + sizeof(hdr), n);
                pending.erase(it);
                break;
            }
        }
        return true;
    }
    case XWM_MSG_PSEL_FETCH: {
        // The server wants the real compositor's selection in a MIME type;
        // the answer is always one PSEL_FETCHED.
        if (payload.size() < sizeof(xwm_sel_req) || !impl->conn) return true;
        xwm_sel_req req;
        memcpy(&req, payload.data(), sizeof(req));
        req.mime[sizeof(req.mime) - 1] = '\0';
        int pipefd[2];
        if (!impl->psel_offer || pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) {
            xwm_sel_data_hdr hdr{};
            memcpy(hdr.mime, req.mime, sizeof(hdr.mime));
            xwm_send(impl->conn->fd(), XWM_MSG_PSEL_FETCHED, &hdr, sizeof(hdr));
            return true;
        }
        // The compositor's end blocks; ours doesn't.
        int fl = fcntl(pipefd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pipefd[1], F_SETFL, fl & ~O_NONBLOCK);
        zwp_primary_selection_offer_v1_receive(impl->psel_offer, req.mime, pipefd[1]);
        close(pipefd[1]);
        wl_display_flush(impl->display);
        start_fetch_read(impl, req.mime, pipefd[0], XWM_MSG_PSEL_FETCHED);
        return true;
    }
    default:
        return false;
    }
}

void primary_selection_cleanup(ViewerDisplayImpl *impl)
{
    drop_source(impl);
    drop_incoming(impl);
    if (impl->psel_device) zwp_primary_selection_device_v1_destroy(impl->psel_device);
    impl->psel_device = nullptr;
    if (impl->psel_manager) zwp_primary_selection_device_manager_v1_destroy(impl->psel_manager);
    impl->psel_manager = nullptr;
}
