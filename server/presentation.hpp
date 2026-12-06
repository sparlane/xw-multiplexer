#pragma once
// wp_presentation (presentation-time): tells apps when their content was
// shown, so video players and games can pace themselves.
//
// There is no display: a commit's content counts as presented at the next
// frame tick (when its frame callbacks fire), with that tick's time, the
// tick interval as the refresh period (0 while frame callbacks are
// throttled for want of a viewer: no fixed rate then) and a sequence
// number that counts ticks.  Feedback for content a later commit replaced
// before the tick, or for a surface destroyed first, is discarded.
#include <time.h>
#include <wayland-server-core.h>

struct xwm_state;
struct xwm_surface_data;

void presentation_global_create(struct xwm_state *state);

// wp_presentation.feedback lists live in xwm_surface_pending
// (presentation_feedback).  On commit, before pending becomes current:
// `new_content` (a buffer was attached) discards the feedback still
// waiting in `current`, then pending's joins it.
void presentation_commit(struct wl_list *pending, struct wl_list *current, bool new_content);

// Present everything in `list` (the tick: `now`, refresh_ns, seq).
void presentation_present(struct wl_list *list, const struct timespec &now, uint32_t refresh_ns,
                          uint64_t seq);

// Discard everything in `list` (surface destroyed).
void presentation_discard(struct wl_list *list);
