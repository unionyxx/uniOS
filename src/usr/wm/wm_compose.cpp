#include "wm_damage.h"
#include "wm_desktop.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_window.h"

DirtyRect menubar_dropdown_bounds(const Registry *registry)
{
    if (!registry)
        return {};
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t sequence = registry->mb_dropdown_seq;
        if (sequence & 1u)
            continue;
        smp_rmb();
        DirtyRect body = {registry->mb_dropdown_x, registry->mb_dropdown_y, registry->mb_dropdown_w,
                          registry->mb_dropdown_h};
        smp_rmb();
        if (sequence != registry->mb_dropdown_seq || (sequence & 1u))
            continue;
        if (body.w <= 0 || body.h <= 0)
            return {};
        const int64_t right = static_cast<int64_t>(body.x) + body.w;
        const int64_t bottom = static_cast<int64_t>(body.y) + body.h;
        if (body.x < 0 || body.y < wm_menubar_h() || right > static_cast<int32_t>(g_screen.width) ||
            bottom > static_cast<int32_t>(g_screen.height) || bottom > registry->windows[0].h) {
            return {};
        }
        return body;
    }
    return {};
}

static void draw_menubar_glass_under(const DirtyRect &clip, const Registry *registry)
{
    const DirtyRect body = menubar_dropdown_bounds(registry);
    if (body.w <= 0 || body.h <= 0 || !rect_intersection(clip, wm_overlay_damage_bounds(body), nullptr))
        return;
    const int radius = gui_corner_radius(body.w, body.h, gui_radius_utility());
    const uint32_t level = g_control_center.transparency_level;
    if (wm_optical_overlay_begin(&g_backbuffer, body, radius, level)) {
        gui_draw_panel_shadow_clipped(&g_backbuffer, body.x, body.y, body.w, body.h, radius, clip.x, clip.y, clip.w,
                                      clip.h);
        wm_optical_overlay_emit_panel(&g_backbuffer, body, clip);
        return;
    }
    gui_draw_panel_shadow_clipped(&g_backbuffer, body.x, body.y, body.w, body.h, radius, clip.x, clip.y, clip.w,
                                  clip.h);
    const GuiGlassPanelStyle style = gui_glass_menu_style_for_ui(radius, level);
    gui_draw_glass_panel(&g_backbuffer, {body.x, body.y, body.w, body.h}, {clip.x, clip.y, clip.w, clip.h}, &style);
}

void compose_rect_unclipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                            const Registry *registry)
{
    (void)registry;
    int start_index = find_top_opaque_covering_window(r);
    if (start_index < 0) {
        gui_blit_rect(&g_backbuffer, &g_wallpaper, r.x, r.y, r.x, r.y, r.w, r.h);
        wm_desktop_draw_clipped(&g_backbuffer, r);
        start_index = 0;
    }

    for (int i = start_index; i < g_window_count; i++) {
        Window &w = g_windows[i];
        if (i < WM_FIRST_USER_WINDOW || !g_window_visible_cache[i] || !w.buffer)
            continue;
        if (!dirty_rects_intersect(g_window_outer_cache[i], r))
            continue;
        if (w.transparent) {
            draw_window_client_clipped(&g_backbuffer, w, r);
        } else {
            bool focused = (i == focused_index);
            int hover_btn = (i == hover_frame_index) ? hover_button : -1;
            draw_window_decoration_clipped(&g_backbuffer, w, r);
            draw_window_client_clipped(&g_backbuffer, w, r);
            draw_window_decoration_buttons_clipped(&g_backbuffer, w, r, focused, hover_btn);
        }
    }
}

void compose_shell_rect(const DirtyRect &r, const Registry *registry)
{
    for (int i = 0; i < WM_FIRST_USER_WINDOW && i < g_window_count; i++) {
        Window &w = g_windows[i];
        if (!g_window_visible_cache[i] || !w.buffer || !w.transparent)
            continue;
        DirtyRect visible = {};
        if (!rect_intersection(r, g_window_outer_cache[i], &visible))
            continue;
        if (i == WM_MENUBAR_WINDOW)
            draw_menubar_glass_under(visible, registry);
        if (i == WM_DOCK_WINDOW)
            draw_dock_glass_under(&g_backbuffer, visible);
        draw_window_client_clipped(&g_backbuffer, w, visible);
    }
}

void compose_overlays_rect(const DirtyRect &r, const Registry *registry)
{
    if (g_context_menu.open && rect_intersection(r, context_menu_bounds(), nullptr))
        draw_context_menu_overlay_clipped(r, registry);
    if (g_storage_prompt.visible)
        draw_storage_prompt_overlay_clipped(r);
    if (g_index.active)
        draw_index_overlay_clipped(r, registry);
    if (g_control_center.open)
        draw_control_center_overlay_clipped(r);
    draw_toast_overlay_clipped(r);
    draw_stats_overlay_clipped(r);
}

static bool subtract_rect_local(DirtyRect *regions, int *count, const DirtyRect &cut)
{
    int initial_count = *count;
    for (int i = 0; i < initial_count; i++) {
        DirtyRect current = regions[i];
        DirtyRect overlap = {};
        if (!rect_intersection(current, cut, &overlap)) {
            continue;
        }

        int fragments = 0;
        if (overlap.y > current.y)
            fragments++;
        if (overlap.y + overlap.h < current.y + current.h)
            fragments++;
        if (overlap.x > current.x)
            fragments++;
        if (overlap.x + overlap.w < current.x + current.w)
            fragments++;

        if (*count - 1 + fragments > MAX_VISIBLE_REGIONS) {
            return false;
        }

        regions[i] = regions[*count - 1];
        (*count)--;
        i--;
        initial_count--;

        if (overlap.y > current.y) {
            regions[*count] = {current.x, current.y, current.w, overlap.y - current.y};
            (*count)++;
        }
        if (overlap.y + overlap.h < current.y + current.h) {
            regions[*count] = {current.x, overlap.y + overlap.h, current.w,
                               (current.y + current.h) - (overlap.y + overlap.h)};
            (*count)++;
        }
        if (overlap.x > current.x) {
            regions[*count] = {current.x, overlap.y, overlap.x - current.x, overlap.h};
            (*count)++;
        }
        if (overlap.x + overlap.w < current.x + current.w) {
            regions[*count] = {overlap.x + overlap.w, overlap.y, (current.x + current.w) - (overlap.x + overlap.w),
                               overlap.h};
            (*count)++;
        }
    }
    return true;
}

bool compose_rect_clipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                          const Registry *registry)
{
    (void)registry;
    if (!g_backbuffer.buffer)
        return false;

    int start_index = find_top_opaque_covering_window(r);
    if (start_index < 0) {
        DirtyRect wallpaper_regions[MAX_VISIBLE_REGIONS];
        int count = 0;
        wallpaper_regions[count++] = r;

        for (int i = 0; i < g_window_count; i++) {
            Window &w = g_windows[i];
            if (!g_window_visible_cache[i] || !w.buffer || w.transparent)
                continue;
            if (!dirty_rects_intersect(r, g_window_outer_cache[i]))
                continue;
            for (int cr = 0; cr < g_window_cover_count[i]; cr++) {
                if (!subtract_rect_local(wallpaper_regions, &count, g_window_cover_rects[i][cr]))
                    return false;
            }
            if (count >= MAX_VISIBLE_REGIONS - 4)
                break;
        }

        for (int ri = 0; ri < count; ri++) {
            DirtyRect sub = wallpaper_regions[ri];
            gui_blit_rect(&g_backbuffer, &g_wallpaper, sub.x, sub.y, sub.x, sub.y, sub.w, sub.h);
            wm_desktop_draw_clipped(&g_backbuffer, sub);
        }
        start_index = 0;
    }

    for (int i = start_index; i < g_window_count; i++) {
        Window &w = g_windows[i];
        if (i < WM_FIRST_USER_WINDOW || !g_window_visible_cache[i] || !w.buffer)
            continue;

        if (!dirty_rects_intersect(r, g_window_outer_cache[i]))
            continue;

        if (g_window_visible_region_overflow[i])
            return false;

        int region_count = g_window_visible_region_count[i];
        if (region_count > MAX_VISIBLE_REGIONS)
            region_count = MAX_VISIBLE_REGIONS;

        bool focused = (i == focused_index);
        bool hovered_frame = (i == hover_frame_index);
        int hover_btn = hovered_frame ? hover_button : -1;

        for (int region = 0; region < region_count; region++) {
            DirtyRect visible = {};
            if (!rect_intersection(g_window_visible_regions[i][region], r, &visible))
                continue;

            if (w.transparent) {
                draw_window_client_clipped(&g_backbuffer, w, visible);
            } else {
                draw_window_decoration_clipped(&g_backbuffer, w, visible);
                if (rect_intersection(visible, g_window_client_cache[i], nullptr))
                    draw_window_client_clipped(&g_backbuffer, w, visible);
                // Traffic lights overlay the client area AFTER the blit so they
                // sit on top of the app's sidebar header, not under it.
                draw_window_decoration_buttons_clipped(&g_backbuffer, w, visible, focused, hover_btn);
            }
        }
    }

    return true;
}

bool move_backbuffer_rect(const DirtyRect &old_rect, const DirtyRect &new_rect)
{
    if (!g_backbuffer.buffer || old_rect.w != new_rect.w || old_rect.h != new_rect.h)
        return false;
    DirtyRect src = old_rect;
    DirtyRect dst = new_rect;
    if (!clip_dirty_rect_to_screen(src) || !clip_dirty_rect_to_screen(dst))
        return false;
    if (src.w <= 0 || src.h <= 0 || dst.w <= 0 || dst.h <= 0)
        return false;
    if (src.w != dst.w || src.h != dst.h)
        return false;

    size_t stride = g_backbuffer.pitch / sizeof(uint32_t);
    int start = 0, end = src.h, step = 1;
    if (dst.y > src.y) {
        start = src.h - 1;
        end = -1;
        step = -1;
    }

    size_t row_size = (size_t)src.w * sizeof(uint32_t);
    bool x_overlap = !(dst.x >= src.x + src.w || dst.x + src.w <= src.x);

    if (!x_overlap) {
        for (int row = start; row != end; row += step) {
            size_t dst_offset = (size_t)(dst.y + row) * stride + dst.x;
            size_t src_offset = (size_t)(src.y + row) * stride + src.x;
            memcpy(&g_backbuffer.buffer[dst_offset], &g_backbuffer.buffer[src_offset], row_size);
        }
    } else {
        for (int row = start; row != end; row += step) {
            size_t dst_offset = (size_t)(dst.y + row) * stride + dst.x;
            size_t src_offset = (size_t)(src.y + row) * stride + src.x;
            memmove(&g_backbuffer.buffer[dst_offset], &g_backbuffer.buffer[src_offset], row_size);
        }
    }
    return true;
}
