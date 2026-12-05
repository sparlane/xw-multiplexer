#pragma once
#include <stdint.h>

struct ViewerDisplayImpl;
class ViewerConnection;
struct Picker;

Picker *picker_create(ViewerDisplayImpl *impl);
void    picker_destroy(Picker *p);
void    picker_refresh(Picker *p);
void    picker_run(Picker *p, ViewerConnection *conn);
// Quit cleanly on SIGTERM/SIGINT (so destructors and LSan run at exit),
// even when the signal arrives during startup: call first thing.
void picker_handle_signals();
