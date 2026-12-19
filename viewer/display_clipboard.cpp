#include "display.hpp"
#include "connection.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "picker.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include "../primary-selection-unstable-v1-client.h"

#include <wayland-client.h>
#include <glib-unix.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <string>

// ---------------------------------------------------------------------------
// Clipboard helpers
// ---------------------------------------------------------------------------

// Parse a MIME list payload (xwm_sel_offer_hdr + null-terminated strings)
std::vector<std::string> parse_mimes(const uint8_t *payload, size_t len)
{
    if (len < sizeof(xwm_sel_offer_hdr)) return {};
    auto                    *hdr = (const xwm_sel_offer_hdr *)payload;
    const char              *p   = (const char *)(payload + sizeof(xwm_sel_offer_hdr));
    size_t                   rem = len - sizeof(xwm_sel_offer_hdr);
    std::vector<std::string> mimes;
    for (uint32_t i = 0; i < hdr->num_mimes && rem > 0; ++i) {
        size_t l = strnlen(p, rem);
        mimes.emplace_back(p, l);
        p += l + 1;
        rem -= std::min(rem, l + 1);
    }
    return mimes;
}

// The real compositor supplies a pipe for each SEL_FETCH or PSEL_FETCH.
// Keep both GLib watches and the request ID until one terminal reply.
struct PendingFetch {
    ViewerDisplayImpl   *impl;
    xwm_msg_type         reply;
    xwm_sel_request      req;
    std::vector<uint8_t> data;
    int                  fd;
    guint                watch = 0, timer = 0;
    unsigned             queued = 0;
};

static void send_fetched(ViewerDisplayImpl *impl, xwm_msg_type reply, const xwm_sel_request &req,
                         const std::vector<uint8_t> &bytes)
{
    if (!impl->conn) return;
    xwm_sel_reply hdr{};
    memcpy(hdr.mime, req.mime, sizeof(hdr.mime));
    hdr.request_id              = req.request_id;
    hdr.nbytes                  = (uint32_t)bytes.size();
    size_t               prefix = xwm_reply_size(impl->protocol_version);
    std::vector<uint8_t> payload(prefix + bytes.size());
    memcpy(payload.data(), &hdr, prefix);
    if (!bytes.empty()) memcpy(payload.data() + prefix, bytes.data(), bytes.size());
    xwm_send(impl->conn->fd(), reply, payload.data(), (uint32_t)payload.size());
}

static void start_fetch(ViewerDisplayImpl *impl, xwm_msg_type reply, const xwm_sel_request &req,
                        unsigned queued);

static void finish_fetch(PendingFetch *pf, bool success)
{
    auto *impl  = pf->impl;
    auto &reads = impl->fetches;
    reads.erase(std::find(reads.begin(), reads.end(), pf));
    if (pf->watch) g_source_remove(pf->watch);
    if (pf->timer) g_source_remove(pf->timer);
    close(pf->fd);
    if (!success) pf->data.clear();
    send_fetched(impl, pf->reply, pf->req, pf->data);
    if (pf->queued) {
        if (success)
            start_fetch(impl, pf->reply, pf->req, pf->queued - 1);
        else
            for (unsigned i = 0; i < pf->queued; ++i) send_fetched(impl, pf->reply, pf->req, {});
    }
    delete pf;
}

static gboolean on_fetch_pipe_readable(int fd, GIOCondition cond, gpointer data)
{
    auto *pf = static_cast<PendingFetch *>(data);
    bool  ok = !(unsigned(cond) & (unsigned(G_IO_ERR) | unsigned(G_IO_NVAL)));
    if (ok && !xwm_source_done(fd, pf->data, pf->impl->protocol_version)) return G_SOURCE_CONTINUE;
    pf->watch = 0;
    finish_fetch(pf, ok);
    return G_SOURCE_REMOVE;
}

static gboolean on_fetch_timeout(gpointer data)
{
    auto *pf  = static_cast<PendingFetch *>(data);
    pf->timer = 0;
    finish_fetch(pf, false);
    return G_SOURCE_REMOVE;
}

static void start_fetch(ViewerDisplayImpl *impl, xwm_msg_type reply, const xwm_sel_request &req,
                        unsigned queued)
{
    const bool primary = reply == XWM_MSG_PSEL_FETCHED;
    int        fds[2];
    if ((primary ? !impl->psel_offer : !impl->incoming_offer) || impl->fetches.size() >= 16 ||
        pipe2(fds, O_CLOEXEC) < 0) {
        for (unsigned i = 0; i <= queued; ++i) send_fetched(impl, reply, req, {});
        return;
    }
    auto *pf   = new PendingFetch{impl, reply, req, {}, fds[0]};
    pf->queued = queued;
    impl->fetches.push_back(pf);
    pf->watch = g_unix_fd_add(pf->fd, G_IO_IN, on_fetch_pipe_readable, pf);
    pf->timer = g_timeout_add(XWM_SOURCE_TIMEOUT_MS, on_fetch_timeout, pf);
    if (!pf->watch || !pf->timer || fcntl(pf->fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fds[1]);
        finish_fetch(pf, false);
        return;
    }
    if (primary)
        zwp_primary_selection_offer_v1_receive(impl->psel_offer, req.mime, fds[1]);
    else
        wl_data_offer_receive(impl->incoming_offer, req.mime, fds[1]);
    close(fds[1]);
    wl_display_flush(impl->display);
}

void handle_fetch(ViewerDisplayImpl *impl, xwm_msg_type reply, const std::vector<uint8_t> &payload)
{
    xwm_sel_request req{};
    if (!xwm_read_request(impl->protocol_version, payload.data(), payload.size(), req)) return;
    if (!req.request_id) {
        for (auto *pf : impl->fetches) {
            if (pf->reply == reply && !strcmp(pf->req.mime, req.mime)) {
                if (++pf->queued >= 64) finish_fetch(pf, false);
                return;
            }
        }
    }
    start_fetch(impl, reply, req, 0);
}

void cancel_fetches(ViewerDisplayImpl *impl, xwm_msg_type reply)
{
    auto &reads = impl->fetches;
    for (size_t i = reads.size(); i > 0; --i)
        if (reads[i - 1]->reply == reply) finish_fetch(reads[i - 1], false);
}

// Create our data source on the real compositor and set_selection.
void vs_set_selection(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes)
{
    if (!impl->data_device_manager || !impl->data_device) return;
    // Compositors check the serial: the latest key or button press, else the
    // keyboard enter (accepted by most while the window has focus).
    const uint32_t serial =
        impl->last_input_serial ? impl->last_input_serial : impl->keyboard_serial;

    // Destroy any previous source
    if (impl->sel_source) {
        wl_data_source_destroy(impl->sel_source);
        impl->sel_source = nullptr;
        impl->sends.cancel(XWM_MSG_SEL_DATA);
    }
    if (mimes.empty()) {
        wl_data_device_set_selection(impl->data_device, nullptr, serial);
        wl_display_flush(impl->display);
        return;
    }

    impl->sel_source = wl_data_device_manager_create_data_source(impl->data_device_manager);
    if (!impl->sel_source) return;

    // Add MIME types and a source listener (to handle send events from compositor)
    for (auto &m : mimes) wl_data_source_offer(impl->sel_source, m.c_str());

    static const struct wl_data_source_listener sel_source_listener = {
        .target = [](void *, struct wl_data_source *, const char *) {},
        .send =
            [](void *data, struct wl_data_source *, const char *mime, int32_t fd) {
                auto *self = (ViewerDisplayImpl *)data;
                self->sends.request(self->conn ? self->conn->fd() : -1, XWM_MSG_SEL_DATA, mime, fd);
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->sel_source == src) {
                    wl_data_source_destroy(src);
                    self->sel_source = nullptr;
                    self->sends.cancel(XWM_MSG_SEL_DATA);
                }
            },
        .dnd_drop_performed = [](void *, struct wl_data_source *) {},
        .dnd_finished       = [](void *, struct wl_data_source *) {},
        .action             = [](void *, struct wl_data_source *, uint32_t) {},
    };
    wl_data_source_add_listener(impl->sel_source, &sel_source_listener, impl);

    wl_data_device_set_selection(impl->data_device, impl->sel_source, serial);
    wl_display_flush(impl->display);
}

// Initiate DnD on the real compositor using our saved button serial.
void vs_start_dnd(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes, uint32_t actions)
{
    if (!impl->data_device_manager || !impl->data_device) return;
    if (impl->last_button_serial == 0) return;

    // Destroy previous DnD source if any
    if (impl->dnd_source) {
        wl_data_source_destroy(impl->dnd_source);
        impl->dnd_source = nullptr;
        impl->sends.cancel(XWM_MSG_DND_DATA);
    }

    impl->dnd_source = wl_data_device_manager_create_data_source(impl->data_device_manager);
    if (!impl->dnd_source) return;

    for (auto &m : mimes) wl_data_source_offer(impl->dnd_source, m.c_str());
    if (wl_data_source_get_version(impl->dnd_source) >= 3)
        wl_data_source_set_actions(impl->dnd_source, actions);

    static const struct wl_data_source_listener dnd_source_listener = {
        .target = [](void *, struct wl_data_source *, const char *) {},
        .send =
            [](void *data, struct wl_data_source *, const char *mime, int32_t fd) {
                auto *self = (ViewerDisplayImpl *)data;
                self->sends.request(self->conn ? self->conn->fd() : -1, XWM_MSG_DND_DATA, mime, fd);
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->dnd_source == src) {
                    wl_data_source_destroy(src);
                    self->dnd_source = nullptr;
                    self->sends.cancel(XWM_MSG_DND_DATA);
                    // Notify server
                    if (self->conn) xwm_send(self->conn->fd(), XWM_MSG_DND_CANCEL, nullptr, 0);
                }
            },
        .dnd_drop_performed = [](void *, struct wl_data_source *) {},
        .dnd_finished       = [](void *, struct wl_data_source *) {},
        .action             = [](void *, struct wl_data_source *, uint32_t) {},
    };
    wl_data_source_add_listener(impl->dnd_source, &dnd_source_listener, impl);

    // Start the drag. Use no icon surface (nullptr) for simplicity.
    // We need a valid origin surface — use the focused surface if available.
    struct wl_surface *origin = nullptr;
    if (!impl->surfaces.empty()) origin = impl->surfaces.begin()->second->wl_surf;

    wl_data_device_start_drag(impl->data_device, impl->dnd_source, origin, nullptr,
                              impl->last_button_serial);
    wl_display_flush(impl->display);
}
