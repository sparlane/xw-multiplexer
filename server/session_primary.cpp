#include "session.hpp"
#include "../common/log.hpp"
#include "session_impl.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "decoration.hpp"
#include "data_device.hpp"
#include "primary_selection.hpp"
#include "output.hpp"

viewer_conn *primary_viewer(xwm_session *sess)
{
    for (auto *v : sess->viewers)
        if (!v->dead && v->is_primary) return v;
    return nullptr;
}

// Apps are offered the primary viewer's real selections: when it changes,
// the new one's (or none, with no viewer left).
static void set_incoming(xwm_state *state, xwm_sel_kind kind, const std::vector<std::string> &mimes)
{
    if (kind == XWM_SEL_PRIMARY)
        primary_selection_set_incoming(state, mimes);
    else
        data_device_set_incoming_selection(state, mimes);
}

static void apply_primary_selections(xwm_session *sess)
{
    viewer_conn   *v  = primary_viewer(sess);
    const uint64_t id = v ? v->id : 0;
    if (id == sess->sel_viewer_id) return;
    if (auto *old = viewer_by_id(sess, sess->sel_viewer_id)) cancel_viewer_transfers(old);
    sess->sel_viewer_id = id;
    xwm_state *state    = sess->state;
    for (xwm_sel_kind kind : {XWM_SEL_CLIPBOARD, XWM_SEL_PRIMARY}) {
        static const std::vector<std::string> none;
        const auto                           &mimes = v ? v->sel_mimes[kind] : none;
        const auto                           &now =
            kind == XWM_SEL_PRIMARY ? state->incoming_primary_mimes : state->incoming_mimes;
        // Different owners can supply different data in the same formats.
        // Only two absent selections are interchangeable.
        if (!mimes.empty() || !now.empty()) set_incoming(state, kind, mimes);
    }
}

// The session's output and keymap follow the primary viewer.  Called whenever
// the primary viewer changes or reports something new.  A primary viewer that
// hasn't reported anything leaves the current settings alone.
void apply_primary_env(xwm_session *sess)
{
    apply_primary_selections(sess);
    viewer_conn *v = primary_viewer(sess);
    if (!v) return;
    if (v->has_output && output_update(sess->state, v->output))
        xdg_shell_output_changed(sess->state);
    if (v->has_keymap) seat_set_keymap(sess->state, v->keymap, v->repeat_rate, v->repeat_delay);
    const bool ssd = v->version >= 22 && (v->features & XWM_VIEWER_FEATURE_SSD);
    if (ssd != sess->state->ssd_available) {
        XWM_LOG_INFO << "session: server-side decorations " << (ssd ? "available" : "unavailable")
                     << std::endl;
        sess->state->ssd_available = ssd;
        decoration_update(sess->state);
    }
}

// Restore the incoming viewer's modifiers under its own keymap. For a
// keyboard takeover, send them with the target's enter before the first key.
static void restore_modifiers(viewer_conn *v, uint32_t surface_id = 0)
{
    xwm_state *state = v->sess->state;
    if (state->mods_depressed != v->mods_depressed || state->mods_latched != v->mods_latched ||
        state->mods_locked != v->mods_locked || state->mods_group != v->mods_group)
        seat_send_modifiers(state, surface_id, v->mods_depressed, v->mods_latched, v->mods_locked,
                            v->mods_group);
}

void primary_on_attach(viewer_conn *v)
{
    xwm_session *sess = v->sess;
    if (!primary_viewer(sess)) {
        v->is_primary = true;
        apply_primary_selections(sess);
        restore_modifiers(v);
    }
}

void promote_after_disconnect(xwm_session *sess)
{
    seat_release_all(sess->state);
    for (auto *other : sess->viewers) {
        if (viewer_live(other)) {
            other->is_primary = true;
            XWM_LOG_INFO << "session: promoted fd=" << other->fd << " to primary\n";
            apply_primary_env(sess);
            restore_modifiers(other);
            xdg_shell_primary_changed(sess->state);
            break;
        }
    }
    apply_primary_selections(sess); // none left: no selections
}

// Only activity that signals intent (a key press, pointer enter, click or scroll)
// takes control. Releases and focus cleanup can arrive after a handoff.
void claim_primary(viewer_conn *v, uint32_t keyboard_surface)
{
    if (v->is_primary) return;
    xwm_session *sess = v->sess;
    XWM_LOG_INFO << "session: fd=" << v->fd << " claimed primary\n";
    for (auto *other : sess->viewers) other->is_primary = false;
    v->is_primary = true;
    seat_release_all(sess->state);
    apply_primary_env(sess);
    restore_modifiers(v, keyboard_surface);
    xdg_shell_primary_changed(sess->state);
}

void viewer_update_selection(viewer_conn *v, xwm_sel_kind kind, std::vector<std::string> mimes)
{
    v->fetches.cancel(kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_FETCHED : XWM_MSG_SEL_FETCHED);
    v->sel_mimes[kind] = std::move(mimes);
    if (v->is_primary && v->sess->sel_viewer_id == v->id)
        set_incoming(v->sess->state, kind, v->sel_mimes[kind]);
}
