#pragma once
// Log verbosity for xw-server and xw-view, from XWM_LOG:
//   warn  — problems only (stderr, always printed)
//   info  — the default: connections, primary viewer, programs run, ...
//   debug — per-request detail (surfaces, configures, clicks, ...)
//
//   XWM_LOG_INFO << "session: viewer connected" << std::endl;
//   XWM_LOG_DEBUG << "compositor: create_surface" << std::endl;
//
// Messages a user needs (the socket to connect to, --list output) and
// warnings don't go through these.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <iostream>

enum class xwm_log_level { warn = 0, info = 1, debug = 2 };

inline xwm_log_level xwm_log_threshold()
{
    static const xwm_log_level level = [] {
        const char *e = getenv("XWM_LOG");
        if (!e || !*e || !strcmp(e, "info")) return xwm_log_level::info;
        if (!strcmp(e, "debug")) return xwm_log_level::debug;
        if (!strcmp(e, "warn")) return xwm_log_level::warn;
        fprintf(stderr, "ignoring unknown XWM_LOG=%s (use warn, info or debug)\n", e);
        return xwm_log_level::info;
    }();
    return level;
}

// `if ... else std::cout`: the stream expression is only evaluated when the
// level is enabled, and the macro is safe in an unbraced if/else.
#define XWM_LOG_AT(lvl)                                                                            \
    if (xwm_log_threshold() < (lvl)) {                                                             \
    } else                                                                                         \
        std::cout
#define XWM_LOG_INFO XWM_LOG_AT(xwm_log_level::info)
#define XWM_LOG_DEBUG XWM_LOG_AT(xwm_log_level::debug)
