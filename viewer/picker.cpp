#include "picker.hpp"
#include "display_impl.hpp"
#include "connection.hpp"
#include "../common/wire.hpp"

#include <gtk/gtk.h>
#include <glib-unix.h>
#include <wayland-client.h>

#include <stdio.h>
#include <algorithm>
#include <vector>
#include <string>

// ---------------------------------------------------------------------------
// Internal structs
// ---------------------------------------------------------------------------
struct RowData {
    uint32_t surface_id;
    bool     is_pending;
    Picker  *picker;
};

struct Picker {
    ViewerDisplayImpl *impl       = nullptr;
    GtkWindow         *window     = nullptr;
    GtkListBox        *list       = nullptr;
    GMainLoop         *loop       = nullptr;
    bool               refreshing = false;
};

// ---------------------------------------------------------------------------
// Switch toggle handler
// ---------------------------------------------------------------------------
static gboolean on_switch_state_set(GtkSwitch *sw, gboolean state, gpointer user_data)
{
    (void)sw;
    auto *row = static_cast<RowData *>(user_data);
    if (row->picker->refreshing) return TRUE;

    ViewerDisplayImpl *impl = row->picker->impl;

    if (row->is_pending) {
        // Turning on a pending surface promotes it immediately
        if (state) {
            auto it = impl->pending_surfaces.find(row->surface_id);
            if (it != impl->pending_surfaces.end()) {
                vs_promote_pending(impl, it->second);
                impl->pending_surfaces.erase(it);
            }
        }
    } else {
        auto it = impl->surfaces.find(row->surface_id);
        if (it != impl->surfaces.end()) {
            ViewerSurface *vs = it->second;
            if (state && vs->hidden)
                vs_show(impl, vs);
            else if (!state && !vs->hidden)
                vs_hide(impl, vs);
        }
    }

    picker_refresh(row->picker);
    return TRUE; // suppress GTK's own state update — picker_refresh redraws
}

// ---------------------------------------------------------------------------
// Public: rebuild list rows
// ---------------------------------------------------------------------------
void picker_refresh(Picker *p)
{
    if (!p || !p->list) return;

    p->refreshing = true;

    // Remove all existing rows
    while (GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(p->list)))
        gtk_list_box_remove(p->list, child);

    // Collect and sort active surfaces
    std::vector<std::pair<uint32_t, ViewerSurface *>> surfs(p->impl->surfaces.begin(),
                                                            p->impl->surfaces.end());
    std::sort(surfs.begin(), surfs.end());

    // Collect and sort pending surfaces
    std::vector<std::pair<uint32_t, const PendingSurface *>> pends;
    pends.reserve(p->impl->pending_surfaces.size());
    for (auto &[id, ps] : p->impl->pending_surfaces) pends.push_back({id, &ps});
    std::sort(pends.begin(), pends.end());

    // Helper: build one row
    auto make_row = [&](uint32_t id, const char *label, const char *dot_color, bool sw_active,
                        bool is_pending) {
        auto *row_data = new RowData{id, is_pending, p};

        GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_margin_start(hbox, 8);
        gtk_widget_set_margin_end(hbox, 8);
        gtk_widget_set_margin_top(hbox, 4);
        gtk_widget_set_margin_bottom(hbox, 4);

        // Colored dot
        GtkWidget *dot = gtk_label_new(nullptr);
        char       markup[80];
        snprintf(markup, sizeof(markup), "<span foreground='%s'>\xe2\xac\xa4</span>", dot_color);
        gtk_label_set_markup(GTK_LABEL(dot), markup);
        gtk_box_append(GTK_BOX(hbox), dot);

        // Title / fallback label
        GtkWidget *lbl = gtk_label_new(label);
        gtk_widget_set_hexpand(lbl, TRUE);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_box_append(GTK_BOX(hbox), lbl);

        // Toggle switch
        GtkWidget *sw = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(sw), sw_active);
        g_signal_connect(sw, "state-set", G_CALLBACK(on_switch_state_set), row_data);
        // Free RowData when the switch widget is destroyed
        g_object_set_data_full(G_OBJECT(sw), "row-data", row_data,
                               [](gpointer ptr) { delete static_cast<RowData *>(ptr); });
        gtk_box_append(GTK_BOX(hbox), sw);

        gtk_list_box_append(p->list, hbox);
    };

    for (auto &[id, vs] : surfs) {
        const char *label = vs->title.empty() ? vs->app_id.c_str() : vs->title.c_str();
        char        fallback[32];
        if (!*label) {
            snprintf(fallback, sizeof(fallback), "surface %u", id);
            label = fallback;
        }
        const char *dot_color = vs->hidden ? "#9E9E9E" : "#4CAF50";
        make_row(id, label, dot_color, !vs->hidden, false);
    }

    for (auto &[id, ps] : pends) {
        const char *label = ps->title.empty() ? ps->app_id.c_str() : ps->title.c_str();
        char        fallback[32];
        if (!*label) {
            snprintf(fallback, sizeof(fallback), "surface %u", id);
            label = fallback;
        }
        make_row(id, label, "#FFB300", FALSE, true);
    }

    p->refreshing = false;
}

// ---------------------------------------------------------------------------
// GLib fd sources
// ---------------------------------------------------------------------------

// Fires when data arrives from the xw-server socket
static gboolean on_server_fd(gint, GIOCondition, gpointer user_data)
{
    auto *impl = static_cast<ViewerDisplayImpl *>(user_data);

    // Read what is available without blocking (bounded per wakeup so a large
    // frame arriving slowly doesn't freeze the UI), then dispatch every
    // complete message.  Partial messages stay buffered for the next wakeup.
    bool alive = impl->conn->read_available((size_t)8 * 1024 * 1024);

    // Reject oversized payloads before buffering — prevents OOM from malformed messages
    static constexpr uint32_t MAX_PAYLOAD_SIZE = 64 * 1024 * 1024; // 64 MiB
    xwm_msg_header            hdr;
    std::vector<uint8_t>      payload;
    int                       r;
    while ((r = impl->conn->next_message(&hdr, &payload, MAX_PAYLOAD_SIZE)) > 0)
        handle_xwm_message(impl, hdr, payload);
    if (r < 0) {
        fprintf(stderr, "xw-view: payload %u exceeds limit, disconnecting\n", hdr.payload_length);
        g_main_loop_quit(impl->main_loop);
        return G_SOURCE_REMOVE;
    }

    if (!alive) {
        fprintf(stderr, "xw-view: server disconnected\n");
        g_main_loop_quit(impl->main_loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

// Fires when the real-compositor wl_display fd is readable
static gboolean on_wl_fd(gint, GIOCondition, gpointer user_data)
{
    auto *impl = static_cast<ViewerDisplayImpl *>(user_data);

    if (wl_display_prepare_read(impl->display) == 0) {
        wl_display_read_events(impl->display);
        wl_display_dispatch_pending(impl->display);
    } else {
        wl_display_dispatch_pending(impl->display);
    }
    wl_display_flush(impl->display);
    return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------------------
// Public: run the event loop (blocks until quit)
// ---------------------------------------------------------------------------
static GMainLoop *running_loop = nullptr; // picker_run's loop while it runs

static gboolean on_quit_signal(gpointer)
{
    if (running_loop) g_main_loop_quit(running_loop);
    return G_SOURCE_CONTINUE;
}

void picker_handle_signals()
{
    // GLib turns the signal into a source of the default main context,
    // dispatched once picker_run's loop runs (which it then ends).
    g_unix_signal_add(SIGTERM, on_quit_signal, nullptr);
    g_unix_signal_add(SIGINT, on_quit_signal, nullptr);
}

void picker_run(Picker *p, ViewerConnection *conn)
{
    ViewerDisplayImpl *impl = p->impl;
    impl->conn              = conn;
    display_report_output(impl); // properties arrived during display init

    p->loop         = g_main_loop_new(nullptr, FALSE);
    impl->main_loop = p->loop;

    g_unix_fd_add(conn->fd(), G_IO_IN, on_server_fd, impl);
    g_unix_fd_add(wl_display_get_fd(impl->display), G_IO_IN, on_wl_fd, impl);

    wl_display_flush(impl->display);

    // A signal that came during startup is dispatched once the loop runs,
    // and quits it.
    running_loop = p->loop;
    g_main_loop_run(p->loop);
    running_loop = nullptr;

    g_main_loop_unref(p->loop);
    p->loop         = nullptr;
    impl->main_loop = nullptr;
}

// ---------------------------------------------------------------------------
// Public: create / destroy
// ---------------------------------------------------------------------------
static gboolean on_picker_close_request(GtkWindow *, gpointer user_data)
{
    auto *p = static_cast<Picker *>(user_data);
    if (p->loop) g_main_loop_quit(p->loop);
    return FALSE; // allow the window to close
}

Picker *picker_create(ViewerDisplayImpl *impl)
{
    auto *p = new Picker{};
    p->impl = impl;

    gtk_init();

    p->window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(p->window, "xw-view \xe2\x80\x94 Windows");
    gtk_window_set_default_size(p->window, 320, 400);

    g_signal_connect(p->window, "close-request", G_CALLBACK(on_picker_close_request), p);
    // Clear p->window when GTK destroys the object so picker_destroy won't double-free
    g_signal_connect(p->window, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer ud) {
                         static_cast<Picker *>(ud)->window = nullptr;
                     }),
                     p);

    GtkWidget *scrolled = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);

    p->list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_list_box_set_selection_mode(p->list, GTK_SELECTION_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), GTK_WIDGET(p->list));
    gtk_window_set_child(p->window, scrolled);

    gtk_window_present(p->window);

    return p;
}

void picker_destroy(Picker *p)
{
    if (!p) return;
    if (p->window) {
        gtk_window_destroy(p->window);
        p->window = nullptr;
    }
    delete p;
}
