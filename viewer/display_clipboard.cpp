#include "display.hpp"
#include "connection.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "picker.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"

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

// Write all bytes from buf[0..len) to fd, then close fd.
void write_and_close(int fd, const uint8_t *buf, uint32_t len)
{
    if (len > 0) {
        const uint8_t *p    = buf;
        uint32_t       left = len;
        while (left > 0) {
            ssize_t n = write(fd, p, left);
            if (n <= 0) break;
            p += n;
            left -= (uint32_t)n;
        }
    }
    close(fd);
}

// GLib callback: reads data from a pipe opened on an incoming offer and sends
// SEL_FETCHED back to the server.
struct PendingFetch {
    ViewerDisplayImpl   *impl;
    xwm_msg_type         reply; // SEL_FETCHED or PSEL_FETCHED
    std::string          mime;
    std::vector<uint8_t> data;
    int                  read_fd = -1;
};

static gboolean on_fetch_pipe_readable(gint, GIOCondition cond, gpointer user_data)
{
    auto *pf = (PendingFetch *)user_data;

    bool too_big = false;
    if (cond & G_IO_IN) {
        uint8_t buf[4096];
        ssize_t n;
        while ((n = read(pf->read_fd, buf, sizeof(buf))) > 0) {
            // The server takes at most XWM_MAX_SEL_DATA_BYTES (more would
            // get this viewer disconnected): send nothing instead.
            if (pf->data.size() + (size_t)n > XWM_MAX_SEL_DATA_BYTES) {
                too_big = true;
                break;
            }
            pf->data.insert(pf->data.end(), buf, buf + (size_t)n);
        }
        if (!too_big && !(cond & G_IO_HUP) && (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            return G_SOURCE_CONTINUE; // not done yet
    }
    if (too_big) {
        fprintf(stderr, "xw-view: clipboard data for '%s' exceeds %u bytes, not sent\n",
                pf->mime.c_str(), XWM_MAX_SEL_DATA_BYTES);
        std::vector<uint8_t>().swap(pf->data);
    }

    // EOF / HUP: send SEL_FETCHED to server
    close(pf->read_fd);
    pf->read_fd = -1;

    if (pf->impl->conn) {
        xwm_sel_data_hdr hdr{};
        strncpy(hdr.mime, pf->mime.c_str(), sizeof(hdr.mime) - 1);
        hdr.nbytes = (uint32_t)pf->data.size();
        std::vector<uint8_t> payload(sizeof(hdr) + pf->data.size());
        memcpy(payload.data(), &hdr, sizeof(hdr));
        if (!pf->data.empty())
            memcpy(payload.data() + sizeof(hdr), pf->data.data(), pf->data.size());
        xwm_send(pf->impl->conn->fd(), pf->reply, payload.data(), (uint32_t)payload.size());
    }

    delete pf;
    return G_SOURCE_REMOVE;
}

void start_fetch_read(ViewerDisplayImpl *impl, const std::string &mime, int read_fd,
                      xwm_msg_type reply)
{
    auto *pf    = new PendingFetch{};
    pf->impl    = impl;
    pf->reply   = reply;
    pf->mime    = mime;
    pf->read_fd = read_fd;
    g_unix_fd_add(read_fd, (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_ERR), on_fetch_pipe_readable,
                  pf);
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
                // Real compositor wants data in this MIME type.
                // Store the fd and send SEL_REQ to server; when SEL_DATA arrives we write it.
                self->sel_pending_sends.push_back({std::string(mime), fd});
                if (self->conn) {
                    xwm_sel_req req{};
                    strncpy(req.mime, mime, sizeof(req.mime) - 1);
                    xwm_send(self->conn->fd(), XWM_MSG_SEL_REQ, &req, sizeof(req));
                }
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->sel_source == src) {
                    wl_data_source_destroy(src);
                    self->sel_source = nullptr;
                    // Close any pending send fds
                    for (auto &[m, f] : self->sel_pending_sends) close(f);
                    self->sel_pending_sends.clear();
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
        for (auto &[m, f] : impl->dnd_pending_sends) close(f);
        impl->dnd_pending_sends.clear();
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
                self->dnd_pending_sends.push_back({std::string(mime), fd});
                if (self->conn) {
                    xwm_sel_req req{};
                    strncpy(req.mime, mime, sizeof(req.mime) - 1);
                    xwm_send(self->conn->fd(), XWM_MSG_DND_DATA_REQ, &req, sizeof(req));
                }
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->dnd_source == src) {
                    wl_data_source_destroy(src);
                    self->dnd_source = nullptr;
                    for (auto &[m, f] : self->dnd_pending_sends) close(f);
                    self->dnd_pending_sends.clear();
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
