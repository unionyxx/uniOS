#include "wm_damage.h"
#include "wm_desktop.h"
#include "wm_input.h"
#include "wm_main.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_settings.h"
#include "wm_window.h"

// Branchless integer absolute difference
static inline int wm_abs(int x)
{
    int mask = x >> 31;
    return (x ^ mask) - mask;
}
static int wm_snap_threshold()
{
    int threshold = gui_scaled_metric(WM_SNAP_THRESHOLD_BASE);
    return threshold < 6 ? 6 : threshold;
}

static int wm_snap_escape()
{
    int escape = gui_scaled_metric(WM_SNAP_ESCAPE_BASE);
    return escape < wm_snap_threshold() ? wm_snap_threshold() : escape;
}

void apply_window_move_snap(const Window &w, int *x, int *y, int width, int height)
{
    if (!x || !y || !w.entry || w.entry->state == WIN_MAXIMIZED || width <= 0 || height <= 0)
        return;

    int threshold = wm_snap_threshold();
    int min_y = wm_menubar_h();
    int left = 0;
    int right = (int)g_screen.width;
    int bottom = shell_dock_panel_top((int)g_screen.height);

    int nx = *x;
    int ny = *y;
    int edges = RESIZE_NONE;
    if (wm_abs(nx - left) <= threshold) {
        nx = left;
        edges |= RESIZE_LEFT;
    }
    if (wm_abs((nx + width) - right) <= threshold) {
        nx = right - width;
        edges |= RESIZE_RIGHT;
    }
    if (wm_abs(ny - min_y) <= threshold) {
        ny = min_y;
        edges |= RESIZE_TOP;
    }
    if (wm_abs((ny + height) - bottom) <= threshold) {
        ny = bottom - height;
        edges |= RESIZE_BOTTOM;
    }

    if (edges != RESIZE_NONE) {
        // While snapped the preview is pinned; pointer jitter inside the band
        // must not recompose the whole window every move. Only damage when the
        // preview rect or the snapped edge set actually changes.
        bool changed = edges != g_input.snap_edges || nx != g_input.snap_preview.x || ny != g_input.snap_preview.y ||
                       width != g_input.snap_preview.w || height != g_input.snap_preview.h;
        g_input.snap_edges = edges;
        g_input.snap_preview = {nx, ny, width, height};
        if (changed)
            enqueue_damage_rect(nx, ny, width, height);
    } else if (g_input.snap_edges != RESIZE_NONE) {
        int escape = wm_snap_escape();
        if (wm_abs(*x - g_input.snap_preview.x) > escape || wm_abs(*y - g_input.snap_preview.y) > escape) {
            DirtyRect old_preview = g_input.snap_preview;
            g_input.snap_edges = RESIZE_NONE;
            g_input.snap_preview = {};
            enqueue_damage_rect(old_preview.x, old_preview.y, old_preview.w, old_preview.h);
        }
    }

    *x = nx;
    *y = ny;
}

void reset_window_snap_state()
{
    if (g_input.snap_edges == RESIZE_NONE)
        return;
    DirtyRect preview = g_input.snap_preview;
    g_input.snap_edges = RESIZE_NONE;
    g_input.snap_preview = {};
    if (preview.w > 0 && preview.h > 0)
        enqueue_damage_rect(preview.x, preview.y, preview.w, preview.h);
}

static bool compositor_state_allows_fast_move()
{
    if (g_dirty_count != 0)
        return false;
    if (g_window_visibility_cache_dirty)
        return false;
    if (g_context_menu.open || g_storage_prompt.visible || g_index.active || g_control_center.open ||
        toast_overlay_active() || (g_system_flags & SYSTEM_FLAG_SHOW_DEBUG_STATS) != 0)
        return false;
    if (menubar_dropdown_bounds(gui_registry()).w > 0)
        return false;
    if (g_input.hover_frame_index >= 0 || g_input.hover_resize_edges != RESIZE_NONE || g_input.hover_button >= 0)
        return false;
    return true;
}

static bool can_fast_move_window(int moving_index, const DirtyRect &old_outer, const DirtyRect &new_outer)
{
    if (moving_index < WM_FIRST_USER_WINDOW || moving_index != g_window_count - 1)
        return false;
    if (!compositor_state_allows_fast_move())
        return false;
    if (g_scene_is_presentbuffer && (new_outer.x - old_outer.x != g_input.mouse_x - g_input.old_mouse_x ||
                                     new_outer.y - old_outer.y != g_input.mouse_y - g_input.old_mouse_y)) {
        // Identity alias has the old software cursor baked into the scene.
        // A matching window/pointer delta moves those pixels under the new
        // cursor rect, which is recomposed before the cursor is drawn again.
        // Snapping and clamping break that relationship, so use the full path.
        return false;
    }
    DirtyRect move_union = rect_union(old_outer, new_outer);
    for (int i = 0; i < g_window_count; i++) {
        if (i == moving_index || !is_window_visible(g_windows[i]) || !g_windows[i].buffer)
            continue;
        if (rect_intersection(move_union,
                              g_windows[i].transparent ? window_client_bounds(g_windows[i])
                                                       : window_outer_bounds(g_windows[i]),
                              nullptr))
            return false;
    }
    return true;
}

static void set_window_bounds_internal(Window &w, int x, int y, int width, int height, bool titlebar_drag)
{
    if (!w.entry)
        return;
    int min_width = (w.min_w > 0) ? w.min_w : wm_default_min_w();
    int min_height = (w.min_h > 0) ? w.min_h : wm_default_min_h();
    if (width < min_width)
        width = min_width;
    if (height < min_height)
        height = min_height;
    // Maximized windows fill the work area edge to edge, down to the dock
    // panel's top; every other state keeps the desktop margin gap and the
    // reserved breathing room above the dock.
    bool maximized = w.entry->state == WIN_MAXIMIZED;
    int margin = maximized ? 0 : wm_desktop_margin();
    int min_y = wm_menubar_h() + margin;
    int work_bottom =
        maximized ? shell_dock_panel_top((int)g_screen.height) : (int)g_screen.height - wm_dock_reserved_h();
    int max_width = (int)g_screen.width - margin * 2;
    int max_height = work_bottom - min_y;
    if (max_width < min_width)
        max_width = min_width;
    if (max_height < min_height)
        max_height = min_height;
    if (width > max_width)
        width = max_width;
    if (height > max_height)
        height = max_height;
    if (!titlebar_drag) {
        int max_x = (int)g_screen.width - width - margin;
        int max_y = work_bottom - height;
        if (max_x < margin)
            max_x = margin;
        if (max_y < min_y)
            max_y = min_y;
        x = x < margin ? margin : (x > max_x ? max_x : x);
        y = y < min_y ? min_y : (y > max_y ? max_y : y);
    }
    w.target_x = x;
    w.target_y = y;
    w.target_w = width;
    w.target_h = height;

    bool size_changed = (w.w != width) || (w.h != height);
    bool moved = (w.x != x) || (w.y != y);
    if (!size_changed && !moved) {
        w.entry->active = true;
        close_context_menu();
        asm volatile("sfence" ::: "memory");
        return;
    }

    if (size_changed) {
        // Synchronous resize: the configure carries the new geometry and the
        // visible bounds flip to it only when the client acks. While a
        // configure is outstanding only the target moves; apply_pending
        // publishes the newest target right after the ack lands, so the
        // client is never asked for two sizes at once.
        if (!w.resize_configure_pending && !post_window_resize_configure(w))
            apply_window_bounds_now(w, x, y, width, height, true);
        w.entry->active = true;
        close_context_menu();
        asm volatile("sfence" ::: "memory");
        return;
    }

    apply_window_bounds_now(w, x, y, width, height, true);

    w.entry->active = true;
    close_context_menu();
    asm volatile("sfence" ::: "memory");
}

void set_window_bounds(Window &w, int x, int y, int width, int height)
{
    set_window_bounds_internal(w, x, y, width, height, false);
}

void set_window_drag_bounds(Window &w, int x, int y, int width, int height)
{
    set_window_bounds_internal(w, x, y, width, height, true);
}

// Apply geometry to a window. publish=true additionally writes the registry
// entry (and issues a resize configure on a size change) — i.e. it claims the
// new size toward the client; plain moves use it directly. publish=false only
// moves the compositor-side geometry; the synchronous resize flip uses it to
// land the bounds of an acknowledged configure without touching the entry
// (which keeps carrying the drag target the client is redrawing toward).
void apply_window_bounds_now(Window &w, int x, int y, int width, int height, bool publish)
{
    bool size_changed = (w.w != width) || (w.h != height);
    bool moved = (w.x != x) || (w.y != y);
    if (moved || size_changed) {
        wm_desktop_cancel();
        Window old = w;
        w.x = x;
        w.y = y;
        w.w = width;
        w.h = height;
        if (publish) {
            w.entry->x = x;
            w.entry->y = y;
            w.entry->w = width;
            w.entry->h = height;
            w.entry->position_serial++;
            asm volatile("sfence" ::: "memory");
        }

        // Update last_rendered immediately so damage calculation uses current state
        // (not stale values from last submitted frame, which may be many frames ago during resize)
        w.last_rendered_x = x;
        w.last_rendered_y = y;
        w.last_rendered_w = width;
        w.last_rendered_h = height;

        DirtyRect old_covered = window_opaque_bounds(old);
        DirtyRect new_covered = window_opaque_bounds(w);
        capture_shell_backdrop_for_rect(old_covered, gui_registry());
        capture_shell_backdrop_for_rect(new_covered, gui_registry());

        bool moved_fast = false;
        if (moved && !size_changed && !w.transparent && g_input.pointer_down && g_input.drag_edges == RESIZE_NONE &&
            g_input.drag_index >= WM_FIRST_USER_WINDOW && g_input.drag_index < g_window_count &&
            g_windows[g_input.drag_index].entry == w.entry) {
            DirtyRect old_outer = window_outer_bounds(old);
            DirtyRect new_outer = window_outer_bounds(w);
            if (can_fast_move_window(g_input.drag_index, old_outer, new_outer))
                moved_fast = move_backbuffer_rect(old_outer, new_outer);
        }

        if (moved_fast) {
            mark_presentbuffer_slots_stale(rect_union(window_outer_bounds(old), window_outer_bounds(w)));
            mark_exposed_transition_damage(window_outer_bounds(old), window_outer_bounds(w));
            mark_window_decoration_damage(w);

            int shadow_pad = wm_frame_shadow_offset_x() > wm_frame_shadow_offset_y() ? wm_frame_shadow_offset_x()
                                                                                     : wm_frame_shadow_offset_y();
            // The copied interior still has to reach the display, but it does
            // not need another bottom-up compose. Add it after the compose
            // pass instead of forcing the whole old/new union through it.
            DirtyRect present_damage =
                rect_expand(rect_union(window_outer_bounds(old), window_outer_bounds(w)), shadow_pad);
            mark_present_only_damage(present_damage);
        } else if (size_changed) {
            int pad = (g_input.pointer_down && g_input.drag_edges != RESIZE_NONE) ? wm_window_damage_pad_interactive()
                                                                                  : wm_window_damage_pad();
            // The old footprint must carry the shadow on all four sides (same
            // as the move path): the interactive pad alone is smaller than the
            // shadow spread, so an asymmetric old rect left top/left trails.
            DirtyRect last_rendered_outer = window_last_rendered_outer_bounds(old);
            DirtyRect full_bounds = rect_expand(rect_union(last_rendered_outer, window_outer_bounds(w)), pad);
            enqueue_damage_rect(full_bounds.x, full_bounds.y, full_bounds.w, full_bounds.h);
        } else {
            mark_window_transition_damage(old, w);
        }
        invalidate_window_visibility_cache();
    }
}

void apply_pending_window_bounds()
{
    for (int i = WM_FIRST_USER_WINDOW; i < g_window_count; i++) {
        Window &w = g_windows[i];
        if (w.target_x == w.x && w.target_y == w.y && w.target_w == w.w && w.target_h == w.h)
            continue;

        if (w.target_w != w.w || w.target_h != w.h) {
            // Synchronous resize: publish the newest target only when the
            // previous configure has been acked. Between acks the window
            // holds its last committed frame — content is never scaled,
            // stale, or partially drawn, and the window follows the pointer
            // at the client's render rate like a toolkit live resize.
            if (!w.resize_configure_pending)
                post_window_resize_configure(w);
            continue;
        }

        set_window_bounds(w, w.target_x, w.target_y, w.target_w, w.target_h);
    }
}
