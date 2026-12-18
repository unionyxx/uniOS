#include "wm_metrics.h"
#include "wm_window.h"

DirtyRect window_client_bounds(const Window &w)
{
    return {w.x, w.y, w.w, w.h};
}

DirtyRect window_outer_bounds(const Window &w)
{
    int eff_w = window_effective_w(w);
    int eff_h = window_effective_h(w);
    if (w.transparent)
        return {w.x, w.y, eff_w, eff_h};
    // With the unified headerbar, title_bar_h is 0 — the client IS the full
    // window. The outer bounds extend symmetrically on all four sides by the
    // shadow pad so the soft shadow can spread equally around the window.
    int pad = wm_frame_shadow_offset_y();
    return {w.x - pad, w.y - pad, eff_w + pad * 2, eff_h + pad * 2};
}

DirtyRect window_last_rendered_outer_bounds(const Window &w)
{
    if (w.transparent)
        return {w.last_rendered_x, w.last_rendered_y, w.last_rendered_w, w.last_rendered_h};
    // The footprint the shadow was actually painted over last frame. The soft
    // shadow spreads symmetrically by the shadow pad on all four sides, so the
    // old outer bounds must include it on every side. Extending only right/
    // bottom leaves the exposed top/left shadow rim undamaged, so a move or
    // resize leaves a shadow trail. Mirrors window_outer_bounds exactly.
    int pad = wm_frame_shadow_offset_y();
    return {w.last_rendered_x - pad, w.last_rendered_y - pad, w.last_rendered_w + pad * 2, w.last_rendered_h + pad * 2};
}

static inline int window_safe_side_inset()
{
    int inset = gui_scaled_metric(FRAME_OCCLUSION_INSET) + wm_frame_border() + wm_frame_shadow_offset_x();
    return inset < 2 ? 2 : inset;
}

void get_window_opaque_cover_rects(const Window &w, DirtyRect *out_rects, int *out_count)
{
    if (!out_rects || !out_count)
        return;
    *out_count = 0;
    if (w.transparent) {
        return;
    }

    int eff_w = window_effective_w(w);
    int eff_h = window_effective_h(w);

    int side_inset = window_safe_side_inset();
    int radius = gui_radius_window() - wm_frame_border();
    if (radius < side_inset)
        radius = side_inset;

    DirtyRect rects[3];
    int count = 0;

    int shadow_pad = wm_frame_shadow_offset_y();
    // With title_bar_h == 0, the opaque cover is the client minus rounded
    // corners and shadow pad.
    DirtyRect main = {w.x + side_inset, w.y + radius, eff_w - side_inset * 2, eff_h - radius - radius - shadow_pad};
    if (main.w > 0 && main.h > 0)
        rects[count++] = main;

    DirtyRect top_band = {w.x + radius, w.y + side_inset, eff_w - radius * 2, radius - side_inset};
    if (top_band.w > 0 && top_band.h > 0)
        rects[count++] = top_band;

    DirtyRect bottom_band = {w.x + radius, w.y + eff_h - radius, eff_w - radius * 2, radius - side_inset};
    if (bottom_band.w > 0 && bottom_band.h > 0)
        rects[count++] = bottom_band;

    if (count == 0) {
        DirtyRect fallback = {w.x + side_inset, w.y, eff_w - side_inset * 2, eff_h};
        DirtyRect fallback_client = {w.x, w.y, eff_w, eff_h};
        rects[count++] = (fallback.w > 0 && fallback.h > 0) ? fallback : fallback_client;
    }

    *out_count = count;
    for (int i = 0; i < count; i++)
        out_rects[i] = rects[i];
}

DirtyRect window_opaque_bounds(const Window &w)
{
    if (w.transparent)
        return {0, 0, 0, 0};
    int eff_w = window_effective_w(w);
    int eff_h = window_effective_h(w);
    int side_inset = window_safe_side_inset();
    int radius = gui_radius_window() - wm_frame_border();
    if (radius < side_inset)
        radius = side_inset;

    // With title_bar_h == 0, the opaque bounds are the client minus rounded
    // corners.
    DirtyRect main = {w.x + side_inset, w.y + radius, eff_w - side_inset * 2, eff_h - radius - radius};
    if (main.w > 0 && main.h > 0)
        return main;

    DirtyRect fallback = {w.x + side_inset, w.y, eff_w - side_inset * 2, eff_h};
    DirtyRect fallback_client = {w.x, w.y, eff_w, eff_h};
    return (fallback.w > 0 && fallback.h > 0) ? fallback : fallback_client;
}

DirtyRect window_occlusion_bounds(const Window &w)
{
    if (w.transparent)
        return {0, 0, 0, 0};
    return window_opaque_bounds(w);
}

bool is_visible_state(uint32_t state)
{
    return state != WIN_MINIMIZED && state != WIN_HIDDEN;
}

bool is_window_visible(const Window &w)
{
    return w.active && (!w.entry || is_visible_state(w.entry->state));
}

bool is_user_window(const Window &w)
{
    return w.entry && (w.entry->flags & WIN_FLAG_SYSTEM) == 0;
}

DirtyRect window_traffic_cluster_bounds(const Window &w)
{
    DirtyRect bounds = window_button_bounds(w, 0);
    for (int i = 1; i < WM_TRAFFIC_COUNT; ++i)
        bounds = rect_union(bounds, window_button_bounds(w, i));
    return rect_expand(bounds, 1);
}

bool window_traffic_button_enabled(const Window &w, int button_index)
{
    if (!w.entry || w.transparent)
        return false;
    switch (button_index) {
        case WM_TRAFFIC_CLOSE:
            return gui_window_can_close(w.entry->flags);
        case WM_TRAFFIC_MINIMIZE:
            return gui_window_can_minimize(w.entry->flags);
        case WM_TRAFFIC_MAXIMIZE:
            // A capability change must not strand an already-maximized window.
            return w.entry->state == WIN_MAXIMIZED || gui_window_can_maximize(w.entry->flags);
        default:
            return false;
    }
}
