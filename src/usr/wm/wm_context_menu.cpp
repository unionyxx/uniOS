#include "wm_damage.h"
#include "wm_desktop.h"
#include "wm_input.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_window.h"

ContextMenuState g_context_menu = {};

static int resolve_context_menu_target_index()
{
    if (!g_context_menu.open || g_context_menu.kind != CONTEXT_MENU_WINDOW)
        return -1;
    if (g_context_menu.target_entry) {
        int idx = find_window_by_entry(g_context_menu.target_entry);
        if (idx >= WM_FIRST_USER_WINDOW && idx < g_window_count && is_window_visible(g_windows[idx]) &&
            g_windows[idx].entry == g_context_menu.target_entry) {
            g_context_menu.target_index = idx;
            return idx;
        }
        // The target entry is set but no longer resolves: its window was closed
        // and the array compacted. Do not fall through to the index fallback —
        // slot target_index now holds an unrelated window, and adopting it would
        // retarget Close/Minimize/Maximize at the wrong window.
        return -1;
    }
    if (g_context_menu.target_index >= WM_FIRST_USER_WINDOW && g_context_menu.target_index < g_window_count) {
        const Window &w = g_windows[g_context_menu.target_index];
        if (w.entry && is_window_visible(w)) {
            g_context_menu.target_entry = w.entry;
            return g_context_menu.target_index;
        }
    }
    return -1;
}

static bool context_menu_targets_window_entry(const WindowEntry *entry)
{
    return entry && g_context_menu.open && g_context_menu.kind == CONTEXT_MENU_WINDOW &&
           g_context_menu.target_entry == entry;
}

static bool ensure_context_menu_target_valid()
{
    if (!g_context_menu.open || g_context_menu.kind != CONTEXT_MENU_WINDOW)
        return true;
    if (resolve_context_menu_target_index() >= WM_FIRST_USER_WINDOW)
        return true;
    close_context_menu();
    return false;
}

int build_context_menu_items(const Registry *registry, GuiMenuItem *items, int max_items)
{
    (void)registry;
    if (!items || max_items <= 0 || !g_context_menu.open)
        return 0;
    if (g_context_menu.kind == CONTEXT_MENU_DESKTOP && max_items >= 5) {
        items[0] = {"Open Terminal", true, false};
        items[1] = {"Open Files", true, false};
        items[2] = {"Settings", true, false};
        items[3] = {"Storage Mode", true, false};
        items[4] = {"Refresh Desktop", true, false};
        return 5;
    }
    if (g_context_menu.kind == CONTEXT_MENU_WINDOW && max_items >= 5) {
        int target_index = resolve_context_menu_target_index();
        bool can_act = target_index >= WM_FIRST_USER_WINDOW && g_windows[target_index].entry;
        bool maxed = can_act && g_windows[target_index].entry->state == WIN_MAXIMIZED;
        bool can_maximize = can_act && (maxed || gui_window_can_maximize(g_windows[target_index].entry->flags));
        bool can_minimize = can_act && gui_window_can_minimize(g_windows[target_index].entry->flags);
        bool can_close = can_act && gui_window_can_close(g_windows[target_index].entry->flags);
        items[0] = {maxed ? "Restore Window" : "Maximize Window", can_maximize, false};
        items[1] = {"Minimize Window", can_minimize, false};
        items[2] = {"Close Window", can_close, false};
        items[3] = {"Settings", true, false};
        items[4] = {"Storage Mode", true, false};
        return 5;
    }
    return 0;
}

void open_context_menu(const Registry *registry, ContextMenuKind kind, int target_index, int anchor_x, int anchor_y)
{
    if (!registry || kind == CONTEXT_MENU_NONE)
        return;
    wm_desktop_cancel();
    if (g_context_menu.open) {
        DirtyRect prev = context_menu_bounds();
        enqueue_damage_rect(prev.x, prev.y, prev.w, prev.h);
    }
    clear_hover_feedback_state();

    g_context_menu = {};
    g_context_menu.open = true;
    g_context_menu.kind = kind;
    g_context_menu.target_index = target_index;
    g_context_menu.target_entry =
        (kind == CONTEXT_MENU_WINDOW && target_index >= WM_FIRST_USER_WINDOW && target_index < g_window_count)
            ? g_windows[target_index].entry
            : nullptr;

    GuiMenuItem items[8];
    int count = build_context_menu_items(registry, items, 8);
    if (count <= 0) {
        g_context_menu = {};
        return;
    }
    g_context_menu.w = gui_popup_menu_width(items, count, gui_scaled_metric(176));
    g_context_menu.h = gui_popup_menu_height(items, count);
    g_context_menu.x = anchor_x;
    g_context_menu.y = anchor_y;
    // Clamp inside the visible screen, keeping the symmetric popup shadow
    // (gui_draw_panel_shadow pad) inside the side and bottom bounds. At the
    // top only the menu itself stays below the menubar, so it never covers
    // the labels: the bar is a transparent overlay, and the menu is composed
    // above it, so its shadow is left to fade up through the bar's rows
    // instead of stopping at its lower edge.
    int shadow = gui_panel_shadow_pad();
    if (g_context_menu.x + g_context_menu.w + shadow > (int)g_screen.width)
        g_context_menu.x = g_screen.width - g_context_menu.w - shadow;
    if (g_context_menu.y + g_context_menu.h + shadow > (int)g_screen.height)
        g_context_menu.y = g_screen.height - g_context_menu.h - shadow;
    if (g_context_menu.x - shadow < 0)
        g_context_menu.x = shadow;
    if (g_context_menu.y < wm_menubar_h())
        g_context_menu.y = wm_menubar_h();
    g_context_menu.hovered_index =
        gui_popup_menu_hit_test(items, count, g_context_menu.x, g_context_menu.y, g_context_menu.w, anchor_x, anchor_y);
    wm_note_backdrop_changed();
    // Damage the full bounds (including the drop shadow), matching the close
    // and hover paths, so the shadow is composed in immediately.
    DirtyRect bounds = context_menu_bounds();
    enqueue_damage_rect(bounds.x, bounds.y, bounds.w, bounds.h);
}

void close_context_menu()
{
    if (!g_context_menu.open)
        return;
    DirtyRect bounds = context_menu_bounds();
    enqueue_damage_rect(bounds.x, bounds.y, bounds.w, bounds.h);
    wm_note_backdrop_changed();
    g_context_menu = {};
}

void update_context_menu_hover(const Registry *registry, int mx, int my)
{
    if (!g_context_menu.open)
        return;
    if (!ensure_context_menu_target_valid())
        return;
    GuiMenuItem items[8];
    int count = build_context_menu_items(registry, items, 8);
    if (count <= 0) {
        close_context_menu();
        return;
    }
    int hov = gui_popup_menu_hit_test(items, count, g_context_menu.x, g_context_menu.y, g_context_menu.w, mx, my);
    if (hov != g_context_menu.hovered_index) {
        g_context_menu.hovered_index = hov;
        DirtyRect b = context_menu_bounds();
        enqueue_damage_rect(b.x, b.y, b.w, b.h);
    }
}

bool activate_context_menu_item(Registry *registry, int index)
{
    if (!registry || !g_context_menu.open || index < 0)
        return false;
    if (g_context_menu.kind == CONTEXT_MENU_DESKTOP) {
        if (index == 0)
            launch_or_focus_app(registry, "Terminal", "/bin/terminal.elf");
        else if (index == 1)
            launch_or_focus_app(registry, "Files", "/bin/files.elf");
        else if (index == 2)
            launch_or_focus_app(registry, "Settings", "/bin/preferences.elf");
        else if (index == 3)
            open_storage_prompt();
        else if (index == 4)
            wm_desktop_reload();
        else
            return false;
        close_context_menu();
        return true;
    }
    if (g_context_menu.kind == CONTEXT_MENU_WINDOW) {
        int target_index = resolve_context_menu_target_index();
        if (target_index < WM_FIRST_USER_WINDOW) {
            close_context_menu();
            return false;
        }
        const Window &t = g_windows[target_index];
        if (!t.entry) {
            close_context_menu();
            return false;
        }
        if ((index == 0 && t.entry->state != WIN_MAXIMIZED && !gui_window_can_maximize(t.entry->flags)) ||
            (index == 1 && !gui_window_can_minimize(t.entry->flags)) ||
            (index == 2 && !gui_window_can_close(t.entry->flags))) {
            close_context_menu();
            return false;
        }
        t.entry->request_focus = true;
        if (index == 0) {
            if (t.entry->state == WIN_MAXIMIZED)
                t.entry->request_restore = true;
            else
                t.entry->request_maximize = true;
        } else if (index == 1)
            t.entry->request_minimize = true;
        else if (index == 2)
            t.entry->request_close = true;
        else if (index == 3)
            launch_or_focus_app(registry, "Settings", "/bin/preferences.elf");
        else if (index == 4)
            open_storage_prompt();
        else
            return false;
        asm volatile("sfence" ::: "memory");
        close_context_menu();
        return true;
    }
    return false;
}

DirtyRect context_menu_panel_bounds()
{
    if (!g_context_menu.open)
        return {0, 0, 0, 0};
    return {g_context_menu.x, g_context_menu.y, g_context_menu.w, g_context_menu.h};
}

DirtyRect context_menu_bounds()
{
    // Symmetric: gui_draw_panel_shadow spreads gui_panel_shadow_pad() on all
    // four sides of the popup, so the damage/menubar-bounds rect must too.
    return wm_overlay_damage_bounds(context_menu_panel_bounds());
}

void draw_context_menu_overlay(const Registry *registry)
{
    draw_context_menu_overlay_clipped({0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height)},
                                      registry);
}

void draw_context_menu_overlay_clipped(const DirtyRect &clip, const Registry *registry)
{
    if (!g_context_menu.open)
        return;
    DirtyRect bounds = context_menu_bounds();
    if (!rect_intersection(clip, bounds, nullptr))
        return;
    GuiMenuItem items[8];
    int count = build_context_menu_items(registry, items, 8);
    if (count <= 0)
        return;
    const DirtyRect body = context_menu_panel_bounds();
    const int radius = gui_corner_radius(body.w, body.h, gui_radius_utility());
    const uint32_t level = g_control_center.transparency_level;
    if (wm_optical_overlay_begin(&g_backbuffer, body, radius, level)) {
        gui_draw_panel_shadow_clipped(&g_backbuffer, body.x, body.y, body.w, body.h, radius, clip.x, clip.y, clip.w,
                                      clip.h);
        wm_optical_overlay_emit_panel(&g_backbuffer, body, clip);
        gui_draw_popup_menu_material_clipped(&g_backbuffer, body.x, body.y, body.w, items, count,
                                             g_context_menu.hovered_index, nullptr, nullptr, GUI_POPUP_MENU_CONTENTS,
                                             nullptr, clip.x, clip.y, clip.w, clip.h);
        return;
    }
    const GuiGlassPanelStyle style = gui_glass_menu_style_for_ui(radius, level);
    gui_draw_popup_menu_material_clipped(&g_backbuffer, body.x, body.y, body.w, items, count,
                                         g_context_menu.hovered_index, nullptr, nullptr, GUI_POPUP_MENU_GLASS, &style,
                                         clip.x, clip.y, clip.w, clip.h);
}
