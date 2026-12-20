#pragma once
// Internal to the session module (session*.cpp): viewer connections, their
// outbound queues and the FRAME pipeline.  Not for other server modules.
#include "../common/wire.hpp"
#include "../common/clipboard_requests.hpp"
#include "../common/frame_codec.hpp"
#include <wayland-server.h>
#include <pixman.h>

#include <stdint.h>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "state.hpp" // xwm_output_info

struct xwm_state;
struct xwm_surface_data;

// Default cap on bytes queued for a single viewer.  A viewer whose backlog
// exceeds this (with more than one message queued) is disconnected.
// Override with XWM_VIEWER_QUEUE_LIMIT=<bytes>.
static constexpr size_t DEFAULT_OUTBOUND_LIMIT = (size_t)128 * 1024 * 1024; // 128 MiB

// ---------------------------------------------------------------------------
// Per-viewer connection
//
// All viewer sockets are non-blocking.  Outbound messages go through a
// per-viewer queue drained on WL_EVENT_WRITABLE, so a slow viewer never
// blocks the compositor.  Inbound bytes are accumulated and only complete
// messages are dispatched.
//
// Frames are not encoded when a surface commits.  Each viewer accumulates the
// damage per surface and holds at most one placeholder queue entry per
// surface; the FRAME is encoded from the latest snapshot when that entry
// reaches the front of the queue. Large frames enqueue their next strip
// at the back while the current strip is encoded or written. Accumulated
// damage follows the last strip.  CURSOR messages coalesce: an unsent one is replaced
// by a newer one.
// ---------------------------------------------------------------------------
struct xwm_session;

// A FRAME compressed on the worker thread (updates bigger than
// XWM_FRAME_COMPRESS_MAX): the worker owns a copy of the pixels, so the
// snapshot can change meanwhile.  Viewers whose queue is at this update
// wait for it; viewers needing the same update share the job.
struct frame_job {
    // Input, written before the job is queued
    uint32_t              surface_id = 0, w = 0, h = 0, fmt = 0, scale = 1;
    uint64_t              snapshot_gen = 0;
    std::vector<uint8_t>  pixels;
    std::vector<xwm_rect> rects;
    xwm_encode_options    opts;
    // Output, written by the worker before it hands the job back
    std::shared_ptr<std::vector<uint8_t>> msg; // header + payload; null on error
    // Main thread only
    bool                  finished = false;
    std::vector<uint64_t> waiters; // viewer ids to flush when it's done
};

struct out_msg {
    std::shared_ptr<const std::vector<uint8_t>> buf;              // header + payload
    size_t                                      off          = 0; // bytes already written
    uint64_t                                    coalesce_key = 0; // 0 = never coalesce
    uint32_t frame_surface = 0;     // !buf: FRAME for this surface, encoded when at the front
    std::shared_ptr<frame_job> job; // !buf: being compressed; the queue waits for it
};

// What one viewer has of one surface.
struct viewer_surface {
    pixman_region32_t dirty;            // changed since the last FRAME was encoded
    bool              full     = true;  // next FRAME must be a full frame
    uint32_t          next_row = 0;     // next full-width band, zero outside a transfer
    bool              queued   = false; // a placeholder FRAME entry is in outq
    uint32_t          width = 0, height = 0, format = 0, scale = 0; // as last sent

    viewer_surface() { pixman_region32_init(&dirty); }
    ~viewer_surface() { pixman_region32_fini(&dirty); }
    viewer_surface(const viewer_surface &)            = delete;
    viewer_surface &operator=(const viewer_surface &) = delete;
};

struct viewer_conn {
    xwm_session *sess       = nullptr;
    uint64_t     id         = 0; // stable id (fds get reused)
    int          fd         = -1;
    bool         dead       = false;
    bool         is_primary = false; // owns input
    // Protocol version agreed with this viewer (its oldest until ATTACH_ACK)
    uint32_t version = XWM_PROTOCOL_MIN_VERSION;
    // ATTACH_ACK received: only then does it get the session's state and
    // broadcasts, count as a viewer, and become primary.  A connection that
    // never sends it (xw-view --run) only gets HELLO and its RUN_RESULT.
    bool                    attached   = false;
    bool                    want_write = false; // WL_EVENT_WRITABLE armed
    struct wl_event_source *source     = nullptr;

    std::vector<uint8_t> inbuf; // partial inbound data
    std::deque<out_msg>  outq;
    size_t               out_bytes = 0; // unsent bytes of encoded messages in outq

    std::map<uint32_t, viewer_surface> surfaces; // by surface id

    // Modifier reports can precede the first key press that claims primary.
    uint32_t mods_depressed = 0, mods_latched = 0, mods_locked = 0, mods_group = 0;

    // Where this viewer's pointer is (from its enter/motion/leave, tracked
    // even while it isn't primary), so a click that claims primary can
    // first enter the surface at the right spot: buttons carry no position.
    bool       ptr_inside  = false;
    uint32_t   ptr_surface = 0;
    wl_fixed_t ptr_x = 0, ptr_y = 0;

    // What this viewer reported about its real display; applied to the
    // session while it is the primary viewer.
    bool              has_output = false;
    xwm_output_info   output;
    bool              has_keymap = false;
    std::string       keymap;       // normalised (compiled and re-serialised)
    uint32_t          features = 0; // VIEWER_FEATURES (xwm_viewer_feature bits)
    ClipboardRequests fetches;
    wl_event_source  *fetch_timer = nullptr;

    // Its real compositor's clipboard and primary selection (SEL_INCOMING /
    // PSEL_INCOMING; indexed by xwm_sel_kind; empty: none)
    std::vector<std::string> sel_mimes[2];
    int32_t                  repeat_rate  = 0;
    int32_t                  repeat_delay = 0;

    // Keymap rate limiting (see KEYMAP_MIN_INTERVAL_MS)
    std::string             keymap_raw;     // last text received, as sent
    std::string             keymap_pending; // received while rate-limited
    int32_t                 pending_rate = 0, pending_delay = 0;
    bool                    has_pending_keymap     = false;
    long                    last_keymap_compile_ms = -100000;
    struct wl_event_source *keymap_timer           = nullptr;
};

// Connected and attached: gets broadcasts and the session's state.
static inline bool viewer_live(const viewer_conn *v) { return !v->dead && v->attached; }

// Last FRAME encoded for a surface, reused when another viewer needs exactly
// the same update (same snapshot, same rects).  Held weakly: the memory goes
// away as soon as no viewer queue still holds that frame.
struct frame_cache {
    uint64_t                                  snapshot_gen = 0;
    bool                                      band = false; // protocol 27 band vs legacy damage
    bool                                      zstd = false; // its encoding
    std::vector<xwm_rect>                     rects;
    std::weak_ptr<const std::vector<uint8_t>> buf;
};

struct pending_read; // session_clipboard.cpp

// ---------------------------------------------------------------------------
// Session state (embedded into xwm_state via xwm_session pointer)
// ---------------------------------------------------------------------------
struct xwm_session {
    int                         listen_fd      = -1; // Unix domain socket
    char                        sock_path[108] = {};
    struct wl_event_source     *accept_source  = nullptr;
    std::vector<viewer_conn *>  viewers; // heap-allocated: stable pointers
    uint64_t                    next_viewer_id = 1;
    size_t                      outbound_limit = DEFAULT_OUTBOUND_LIMIT;
    std::string                 name;
    xwm_state                  *state;
    std::vector<pending_read *> pending_reads;     // outstanding data-pipe reads
    uint64_t                    sel_viewer_id = 0; // whose selections apps are offered (0: none)

    xwm_encode_options                        frame_opts;  // .zstd is chosen per viewer
    bool                                      zstd = true; // for viewers at protocol 12+
    std::unordered_map<uint32_t, frame_cache> frame_cache_by_surface;

    // Compression worker (null: disabled, big updates go raw)
    struct frame_worker                    *worker = nullptr;
    std::vector<std::shared_ptr<frame_job>> jobs_in_flight; // main thread
};

// One thread compressing big FRAMEs.  Finished jobs are handed back through
// `done` and an eventfd that wakes the event loop.
struct frame_worker {
    std::thread                            thread;
    std::mutex                             mu;
    std::condition_variable                cv;
    std::deque<std::shared_ptr<frame_job>> todo; // guarded by mu
    std::deque<std::shared_ptr<frame_job>> done; // guarded by mu
    bool                                   stop   = false;
    int                                    efd    = -1;
    struct wl_event_source                *source = nullptr;
};

using msg_buf = std::shared_ptr<const std::vector<uint8_t>>;

// CURSOR messages coalesce under this key.
static constexpr uint64_t CURSOR_KEY = (uint64_t)XWM_MSG_CURSOR << 32;

// --- session_primary.cpp: primary viewer and its environment ---
viewer_conn *primary_viewer(xwm_session *sess);
void         primary_on_attach(viewer_conn *v);
void         claim_primary(viewer_conn *v, uint32_t keyboard_surface = 0);
// Called after the old primary is marked dead and its transfers are cancelled.
void promote_after_disconnect(xwm_session *sess);
void apply_primary_env(xwm_session *sess);
void viewer_update_selection(viewer_conn *v, xwm_sel_kind kind, std::vector<std::string> mimes);

// --- session.cpp: viewer lifetime and surface state ---
viewer_conn      *viewer_by_id(xwm_session *sess, uint64_t id);
xwm_surface_data *find_surface(xwm_state *state, uint32_t id);
// Closes the socket; the object is freed later by reap_dead_viewers().
void viewer_disconnect(viewer_conn *v);
// Frees disconnected viewers: only where no viewer callback is on the stack.
void                 reap_dead_viewers(xwm_session *sess);
std::vector<uint8_t> input_region_payload(const xwm_surface_data *surf);

// --- session_queue.cpp: nonblocking outbound messages ---
// Write as much of the queue as the socket accepts without blocking.
void    viewer_flush(viewer_conn *v);
msg_buf build_msg(xwm_msg_type type, const void *payload, uint32_t len);
// A message whose payload is `head` followed by `tail` (null on error).
msg_buf build_msg2(xwm_msg_type type, const void *head, size_t head_len, const void *tail,
                   size_t tail_len);
// Queue a message for a viewer and try to send it right away.  An unsent
// older message with the same nonzero coalesce_key is dropped.
void viewer_enqueue(viewer_conn *v, msg_buf buf, uint64_t coalesce_key = 0);
void viewer_send(viewer_conn *v, xwm_msg_type type, const void *payload, uint32_t len);
void viewers_broadcast(xwm_session *sess, const msg_buf &buf, uint64_t coalesce_key = 0);
void send_to_primary(xwm_session *sess, xwm_msg_type type, const void *payload, uint32_t len);

// --- session_frames.cpp: per-viewer damage, FRAME encoding, worker ---
// Record damage to `surface_id` for viewer v (nullptr = whole surface) and
// make sure a FRAME for it is queued.
void viewer_mark_frame(viewer_conn *v, uint32_t surface_id, const pixman_region32_t *damage);
// Drop what v had queued for a surface; it starts again from a full frame.
void viewer_forget_surface(viewer_conn *v, uint32_t surface_id);
// SURFACE_STACK for `surf` (empty if it was never restacked).
msg_buf surface_stack_msg(const struct xwm_surface_data *surf);
// Encode the FRAME v needs for surface_id.  Returns it, or null with *job
// set when the worker compresses it, or null with no job when there's
// nothing to send.
msg_buf encode_frame_for_viewer(viewer_conn *v, uint32_t surface_id,
                                std::shared_ptr<frame_job> *job);
// Start the compression worker (on failure big updates go raw).
void frame_worker_start(xwm_session *sess);
void frame_worker_stop(xwm_session *sess);

// --- session_clipboard.cpp: app clipboard / DnD data to viewers ---
// Each request gets one reply, empty on refusal, cancellation or timeout.
enum xwm_source_kind : uint8_t {
    XWM_SOURCE_SELECTION, // wl_data_source of the clipboard: answered with SEL_DATA
    XWM_SOURCE_PRIMARY,   // zwp_primary_selection_source_v1: PSEL_DATA
    XWM_SOURCE_DND,       // wl_data_source of a drag: DND_DATA
};
void begin_source_read(viewer_conn *v, xwm_source_kind kind, const xwm_sel_request &req);
void cancel_source_reads(viewer_conn *v, xwm_source_kind kind);
void cancel_viewer_transfers(viewer_conn *v);
void receive_fetch(viewer_conn *v, xwm_sel_kind kind, const uint8_t *data, size_t size);
