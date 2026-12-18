#include "wm_damage.h"
#include "wm_desktop.h"
#include "wm_input.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_window.h"

// The compositor paints the dock's backdrop itself, in the frame the desktop
// it refracts changes: a drop shadow and the Glass panel, both under the
// dock's canvas, whose panel stays empty. The rendered glass no longer goes
// through shared memory to the dock, which polled for it every 16 ms and
// redrew, so every update landed one to two frames after the window change
// behind it.
//
// The backdrop is captured where a change originates (window content,
// geometry, stacking) as dirty rects of the capture area. It is composed
// once, just before the compose pass of the frame that shows it, and the
// panel joins that frame's damage.

static bool g_dock_glass_dirty = false;
static DirtyRect g_dock_glass_dirty_rects[MAX_DIRTY_RECTS];
static int g_dock_glass_dirty_count = 0;
static bool g_dock_glass_solid = false; // The panel holds the opaque body of solid mode.
static bool g_dock_canvas_seen = false; // The dock has committed a canvas; until then there is nothing to paint under.
static Surface g_dock_shadow = {};      // Shadow multipliers over the dock window, laid out like its canvas.

static bool dock_panel_rect(int x, int y, uint32_t w, uint32_t h, DirtyRect *out)
{
    if (!out || w <= 0 || h <= 0)
        return false;
    int panel_w = shell_dock_panel_w(w);
    int panel_h = shell_dock_panel_h(h);
    if (panel_w <= 0 || panel_h <= 0)
        return false;

    *out = {x + shell_dock_panel_x(w), y + shell_dock_panel_y(), panel_w, panel_h};
    return true;
}

static bool dock_panel_screen_rect(Registry *registry, DirtyRect *out)
{
    if (!registry || registry->window_count <= WM_DOCK_WINDOW)
        return false;
    const WindowEntry &dock = registry->windows[WM_DOCK_WINDOW];
    return dock_panel_rect(dock.x, dock.y, (uint32_t)dock.w, (uint32_t)dock.h, out);
}

// The lens reads the desktop from beyond the panel, so the backdrop source
// carries a margin of desktop around it.
static int glass_margin()
{
    return gui_scaled_metric(64);
}

// The panel grown by that margin and clipped to the screen.
static bool dock_glass_capture_rect(Registry *registry, DirtyRect *out)
{
    DirtyRect panel = {};
    if (!out || !dock_panel_screen_rect(registry, &panel))
        return false;
    const int margin = glass_margin();
    DirtyRect capture = {panel.x - margin, panel.y - margin, panel.w + 2 * margin, panel.h + 2 * margin};
    if (!clip_dirty_rect_to_screen(capture))
        return false;
    *out = capture;
    return true;
}

// The source is laid out for the unclipped capture rect. Where that rect runs
// off the screen (below the dock), repeat the last on-screen line so the lens
// and the frost read a plausible edge instead of stale pixels.
static void fill_glass_source_offscreen(Registry *registry)
{
    DirtyRect capture = {};
    DirtyRect panel = {};
    Surface &src = g_dock_glass_source;
    if (!src.buffer || !dock_panel_screen_rect(registry, &panel) || !dock_glass_capture_rect(registry, &capture))
        return;

    const int margin = glass_margin();
    const int x0 = capture.x - (panel.x - margin);
    const int y0 = capture.y - (panel.y - margin);
    const int x1 = x0 + capture.w;
    const int y1 = y0 + capture.h;
    const uint32_t stride = src.pitch / 4u;
    for (uint32_t y = 0; y < src.height; ++y) {
        uint32_t *row = &src.buffer[(size_t)y * stride];
        if ((int)y < y0 || (int)y >= y1) {
            const int from = (int)y < y0 ? y0 : y1 - 1;
            memcpy(row, &src.buffer[(size_t)from * stride], (size_t)src.width * 4u);
            continue;
        }
        for (uint32_t x = 0; x < src.width; ++x) {
            if ((int)x < x0)
                row[x] = row[x0];
            else if ((int)x >= x1)
                row[x] = row[x1 - 1];
        }
    }
}

static void add_glass_dirty_rect(const DirtyRect &rect)
{
    DirtyRect clip = rect;
    if (!clip_dirty_rect_to_screen(clip))
        return;
    if (g_dock_glass_dirty_count < MAX_DIRTY_RECTS) {
        g_dock_glass_dirty_rects[g_dock_glass_dirty_count++] = clip;
    } else if (g_dock_glass_dirty_count > 0) {
        g_dock_glass_dirty_rects[0] = rect_union(g_dock_glass_dirty_rects[0], clip);
    }
}

static void clear_glass_dirty_rects()
{
    g_dock_glass_dirty_count = 0;
}

static void compose_desktop_for_glass(Surface *dst, const DirtyRect &clip, int offset_x, int offset_y)
{
    DirtyRect shifted_clip = {clip.x - offset_x, clip.y - offset_y, clip.w, clip.h};
    int start_index = -1;
    bool covered = false;

    for (int i = g_window_count - 1; i >= WM_FIRST_USER_WINDOW; --i) {
        if (!g_window_visible_cache[i] || g_windows[i].transparent || !g_windows[i].buffer)
            continue;
        DirtyRect outer = window_occlusion_bounds(g_windows[i]);
        if (clip.x >= outer.x && clip.y >= outer.y && clip.x + clip.w <= outer.x + outer.w &&
            clip.y + clip.h <= outer.y + outer.h) {
            start_index = i;
            covered = true;
            break;
        }
    }

    if (!covered) {
        gui_blit_rect(dst, &g_wallpaper, shifted_clip.x, shifted_clip.y, clip.x, clip.y, clip.w, clip.h);
        wm_desktop_draw_clipped(dst, clip, offset_x, offset_y);
    }

    start_index = (start_index < WM_FIRST_USER_WINDOW) ? WM_FIRST_USER_WINDOW : start_index;

    for (int i = start_index; i < g_window_count; ++i) {
        if (!g_window_visible_cache[i] || !g_windows[i].buffer || g_windows[i].transparent ||
            !dirty_rects_intersect(clip, g_window_outer_cache[i]))
            continue;
        Window local = g_windows[i];
        local.x -= offset_x;
        local.y -= offset_y;
        draw_window_client_clipped(dst, local, shifted_clip);
    }

    for (int i = start_index; i < g_window_count; ++i) {
        if (!g_window_visible_cache[i] || !g_windows[i].buffer || !g_windows[i].transparent ||
            !dirty_rects_intersect(clip, g_window_outer_cache[i]))
            continue;
        Window local = g_windows[i];
        local.x -= offset_x;
        local.y -= offset_y;
        draw_window_client_clipped(dst, local, shifted_clip);
    }
}

static void mark_shell_glass_dirty(Registry *registry, const DirtyRect &screen_rect)
{
    if (!g_dock_glass_source.buffer)
        return;

    DirtyRect capture = {};
    DirtyRect overlap = {};
    if (!dock_glass_capture_rect(registry, &capture) || !rect_intersection(screen_rect, capture, &overlap))
        return;

    // Composed just before the frame that shows it: by then the visibility
    // cache, the window bounds and the buffers are in their final state.
    g_dock_glass_dirty = true;
    add_glass_dirty_rect(overlap);
}

void recapture_shell_glass_sources(Registry *registry)
{
    // A full recapture also invalidates every overlay field. This covers
    // wallpaper replacement even when the dock has no optical buffer.
    wm_note_backdrop_changed();
    DirtyRect capture = {};
    if (!g_dock_glass_source.buffer || !dock_glass_capture_rect(registry, &capture))
        return;

    g_dock_glass_dirty = true;
    clear_glass_dirty_rects();
    add_glass_dirty_rect(capture);
}

static uint32_t color_over(uint32_t base, uint32_t top)
{
    const int alpha = (int)((top >> 24) & 0xFFu);
    uint32_t out = 0xFF000000u;
    for (int c = 0; c < 3; ++c) {
        const int shift = 16 - 8 * c;
        const int b = (int)((base >> shift) & 0xFFu);
        const int t = (int)((top >> shift) & 0xFFu);
        out |= (uint32_t)(b + ((t - b) * alpha + (t >= b ? 127 : -127)) / 255) << shift;
    }
    return out;
}

// The dock's body colours, the same the dock paints when it has to paint for itself.
static uint32_t dock_body_color(Registry *registry)
{
    return registry->theme_mode == GUI_THEME_LIGHT ? 0xFFF6F5F4u : 0xFF26262Bu;
}

static void dock_glass_style(Registry *registry, GlassStyle &style)
{
    style = wm_shared_glass_style(
        static_cast<int>(g_dock_glass.height),
        shell_dock_panel_radius(static_cast<int>(g_dock_glass.width), static_cast<int>(g_dock_glass.height)),
        registry->transparency_level, registry->theme_mode == GUI_THEME_LIGHT);
}

bool init_shell_glass_buffers(Registry *registry, uint32_t dock_w, uint32_t dock_h)
{
    if (!registry)
        return false;
    DirtyRect panel = {};
    if (!dock_panel_rect(0, 0, dock_w, dock_h, &panel))
        return false;
    const int margin = glass_margin();

    gui_destroy_surface(&g_dock_glass);
    gui_destroy_surface(&g_dock_glass_source);
    gui_destroy_surface(&g_dock_shadow);
    g_dock_glass = gui_create_surface((uint32_t)panel.w, (uint32_t)panel.h);
    g_dock_glass_source = gui_create_surface((uint32_t)(panel.w + 2 * margin), (uint32_t)(panel.h + 2 * margin));
    g_dock_shadow = gui_create_surface(dock_w, dock_h);
    if (!g_dock_glass.buffer || !g_dock_glass_source.buffer || !g_dock_shadow.buffer) {
        gui_destroy_surface(&g_dock_glass);
        gui_destroy_surface(&g_dock_glass_source);
        gui_destroy_surface(&g_dock_shadow);
        g_dock_glass = {};
        g_dock_glass_source = {};
        g_dock_shadow = {};
        registry->dk_glass_backdrop = DOCK_BACKDROP_DOCK;
        smp_wmb();
        return false;
    }
    memset(g_dock_glass.buffer, 0, (size_t)g_dock_glass.pitch * g_dock_glass.height);
    memset(g_dock_glass_source.buffer, 0, (size_t)g_dock_glass_source.pitch * g_dock_glass_source.height);

    // The reference's smooth shadow, painted as a mask under the panel. It
    // only changes with the geometry, so it is solved once.
    GlassStyle style;
    dock_glass_style(registry, style);
    glass_shadow(&g_dock_shadow, shell_dock_panel_x(dock_w), shell_dock_panel_y(), panel.w, panel.h, style.radius,
                 (3 * style.scale_pct) / 100, (int)(0.30f * style.shadow_amount * 255.0f + 0.5f));

    g_dock_glass_solid = false;
    g_dock_canvas_seen = false;
    g_dock_glass_dirty = true;
    clear_glass_dirty_rects();
    registry->dk_glass_backdrop = DOCK_BACKDROP_COMPOSITOR;
    smp_wmb();
    return true;
}

void capture_shell_backdrop_for_rect(const DirtyRect &rect, Registry *registry)
{
    if (rect.w > 0 && rect.h > 0)
        wm_note_backdrop_changed(&rect);
    mark_shell_glass_dirty(registry, rect);
}

bool dock_glass_live_preview_bounds(DirtyRect *panel)
{
    if (!panel || !g_dock_glass.buffer)
        return false;
    const bool window_drag = g_input.pointer_down && g_input.drag_index >= WM_FIRST_USER_WINDOW;
    const bool glass_drag = g_control_center.open && g_control_center.display_dragging;
    if (!window_drag && !glass_drag)
        return false;
    Registry *registry = gui_registry();
    return registry && registry->transparency_level < 255 && dock_panel_screen_rect(registry, panel);
}

bool shell_glass_pending()
{
    return g_dock_glass_dirty;
}

void flush_shell_glass_updates(Registry *registry)
{
    if (!registry || !g_dock_glass.buffer || !g_dock_glass_source.buffer)
        return;

    DirtyRect panel = {};
    if (!dock_panel_screen_rect(registry, &panel))
        return;
    GlassStyle style;
    dock_glass_style(registry, style);

    // Solid mode refracts nothing: one opaque body through the same
    // silhouette, repainted when the theme or a recapture asks for it.
    if (registry->transparency_level >= 255) {
        if (!g_dock_glass_solid || g_dock_glass_dirty) {
            const uint32_t fill = dock_body_color(registry);
            glass_solid(&g_dock_glass, style, fill, color_over(fill, gui_window_outer_stroke_color()),
                        color_over(fill, gui_window_inner_rim_color()));
            g_dock_glass_solid = true;
            wm_note_backdrop_changed(&panel);
            enqueue_damage_rect(panel.x, panel.y, panel.w, panel.h);
        }
        g_dock_glass_dirty = false;
        clear_glass_dirty_rects();
        return;
    }

    static bool was_live_preview = false;
    DirtyRect preview = {};
    if (dock_glass_live_preview_bounds(&preview)) {
        const bool entering = !was_live_preview;
        was_live_preview = true;
        // A cold or evicted entry has not received source damage from
        // wm_note_backdrop_changed. Entering also rejects a retained preview:
        // the regular dock may have been painted since that capture.
        wm_request_optical_overlay_source(preview, entering);
        return;
    }
    if (was_live_preview) {
        was_live_preview = false;
        recapture_shell_glass_sources(registry);
    }

    // Back from solid mode: the backdrop was not tracked meanwhile.
    if (g_dock_glass_solid) {
        g_dock_glass_solid = false;
        recapture_shell_glass_sources(registry);
    }
    if (!g_dock_glass_dirty)
        return;

    DirtyRect capture = {};
    if (!dock_glass_capture_rect(registry, &capture))
        return;

    if (g_dock_glass_dirty_count > 0) {
        for (int i = 0; i < g_dock_glass_dirty_count; i++) {
            DirtyRect clipped = {};
            if (rect_intersection(g_dock_glass_dirty_rects[i], capture, &clipped))
                compose_desktop_for_glass(&g_dock_glass_source, clipped, capture.x, capture.y);
        }
        clear_glass_dirty_rects();
    } else {
        compose_desktop_for_glass(&g_dock_glass_source, capture, capture.x, capture.y);
    }
    fill_glass_source_offscreen(registry);

    g_dock_glass_dirty = false;
    if (!glass_surface(&g_dock_glass_source, &g_dock_glass, style)) {
        // Without a lens the panel must still not be a hole in the canvas.
        const uint32_t fill = dock_body_color(registry);
        glass_solid(&g_dock_glass, style, fill, fill, fill);
    }
    // The panel is composed with the rest of this frame. Tail optical fields
    // sample after shell output, so propagate the regenerated shell pixels
    // without dirtying the dock's own desktop capture again.
    wm_note_backdrop_changed(&panel);
    enqueue_damage_rect(panel.x, panel.y, panel.w, panel.h);
}

void draw_dock_glass_under(Surface *dst, const DirtyRect &clip)
{
    if (!dst || !dst->buffer || !g_dock_glass.buffer || WM_DOCK_WINDOW >= g_window_count)
        return;
    const Window &dock = g_windows[WM_DOCK_WINDOW];

    // Until the dock commits a canvas there is nothing to paint under, and
    // the backdrop alone would show an empty panel at boot.
    if (!g_dock_canvas_seen) {
        if (!dock.commit_snapshot.buffer)
            return;
        g_dock_canvas_seen = true;
    }

    const uint32_t dst_stride = dst->pitch / 4u;
    DirtyRect panel = {dock.x + shell_dock_panel_x((uint32_t)dock.w), dock.y + shell_dock_panel_y(),
                       (int)g_dock_glass.width, (int)g_dock_glass.height};
    DirtyRect area = {};
    const bool panel_in_clip = rect_intersection(clip, panel, &area);
    DirtyRect live_preview = {};
    // Never capture from an unrecomposed panel. Margin-only damage must leave
    // the previous optical field alone; actual panel draws still capture before
    // applying the shadow so the lens cannot sample its own output.
    const bool optical_live = panel_in_clip && dock_glass_live_preview_bounds(&live_preview) &&
                              wm_optical_overlay_begin(dst, panel, shell_dock_panel_radius(panel.w, panel.h),
                                                       gui_registry()->transparency_level);

    // The shadow darkens the desktop wherever this frame touches the dock window.
    if (g_dock_shadow.buffer) {
        DirtyRect area = {};
        if (rect_intersection(clip, {dock.x, dock.y, dock.w, dock.h}, &area)) {
            const uint32_t mask_stride = g_dock_shadow.pitch / 4u;
            for (int y = area.y; y < area.y + area.h; ++y)
                glass_shade_row(&dst->buffer[(size_t)y * dst_stride + (size_t)area.x],
                                &g_dock_shadow.buffer[(size_t)(y - dock.y) * mask_stride + (size_t)(area.x - dock.x)],
                                area.w);
        }
    }

    if (!panel_in_clip)
        return;
    if (optical_live) {
        wm_optical_overlay_emit_panel(dst, panel, clip);
        return;
    }
    const uint32_t glass_stride = g_dock_glass.pitch / 4u;
    for (int y = area.y; y < area.y + area.h; ++y)
        glass_over_row(&dst->buffer[(size_t)y * dst_stride + (size_t)area.x],
                       &g_dock_glass.buffer[(size_t)(y - panel.y) * glass_stride + (size_t)(area.x - panel.x)], area.w);
}

bool dock_glass_hit_test(int px, int py)
{
    // The panel is the dock's although its canvas is empty there.
    DirtyRect panel = {};
    return g_dock_glass.buffer && dock_panel_screen_rect(gui_registry(), &panel) && point_in_rect(panel, px, py);
}
