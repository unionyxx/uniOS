#pragma once

#include "wm_types.h"

// Desktop contents are enumerated once at initialization and on explicit
// reloads. Layout is separate so theme and metric changes can reposition the
// same entries without touching the filesystem.
void wm_desktop_initialize();
void wm_desktop_reload();
void wm_desktop_layout();

// Draw in screen coordinates, clipped to both screen_clip and dst. The origin
// arguments are the screen coordinates represented by dst pixel (0, 0); they
// allow off-screen backdrop surfaces to use the same renderer.
void wm_desktop_draw_clipped(Surface *dst, const DirtyRect &screen_clip, int screen_origin_x = 0,
                             int screen_origin_y = 0);

// Pointer input returns/consumes only a desktop-owned LMB interaction. The
// caller remains responsible for window and shell hit testing before down.
bool wm_desktop_pointer_down(int x, int y);
void wm_desktop_pointer_move(int x, int y);
bool wm_desktop_pointer_up(int x, int y);
void wm_desktop_cancel();
bool wm_desktop_pointer_active();
bool wm_desktop_rubber_band_active();
