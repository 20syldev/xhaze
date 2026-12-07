#pragma once

#include <xcb/xcb.h>

xcb_pixmap_t render_blur(xcb_connection_t *conn, xcb_screen_t *screen, int timeout_ms);
