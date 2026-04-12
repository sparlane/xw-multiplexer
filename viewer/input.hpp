#pragma once

struct ViewerDisplayImpl;
class ViewerConnection;

// Attach input listeners to the Wayland seat on the real compositor.
// Captured events are sent to the server via conn.
bool input_init(ViewerDisplayImpl *impl, ViewerConnection *conn);
