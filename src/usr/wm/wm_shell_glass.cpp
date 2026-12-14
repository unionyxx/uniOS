#include "wm_damage.h"
#include "wm_input.h"
#include "wm_metrics.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_window.h"

static bool g_dock_glass_dirty = false;
static DirtyRect g_dock_glass_dirty_rects[MAX_DIRTY_RECTS];
static int g_dock_glass_dirty_count = 0;

static bool dock_panel_screen_rect(Registry *registry, DirtyRect *out)
{
    if (!registry || !out || registry->window_count <= 1)
        return false;
    const WindowEntry &dock = registry->windows[1];
    if (dock.w <= 0 || dock.h <= 0)
        return false;

    int panel_w = shell_dock_panel_w(static_cast<uint32_t>(dock.w));
    int panel_h = shell_dock_panel_h(static_cast<uint32_t>(dock.h));
    if (panel_w <= 0 || panel_h <= 0)
        return false;

    *out = {dock.x + shell_dock_panel_x(static_cast<uint32_t>(dock.w)), dock.y + shell_dock_panel_y(), panel_w,
            panel_h};
    return true;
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

    if (!covered)
        gui_blit_rect(dst, &g_wallpaper, shifted_clip.x, shifted_clip.y, clip.x, clip.y, clip.w, clip.h);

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
    if (!registry || !g_backbuffer.buffer || !g_dock_glass_source.buffer)
        return;

    DirtyRect panel = {};
    DirtyRect overlap = {};
    if (!dock_panel_screen_rect(registry, &panel) || !rect_intersection(screen_rect, panel, &overlap))
        return;

    compose_desktop_for_glass(&g_dock_glass_source, overlap, panel.x, panel.y);
    g_dock_glass_dirty = true;
    add_glass_dirty_rect(overlap);
}

void recapture_shell_glass_sources(Registry *registry)
{
    if (!registry || !g_backbuffer.buffer || !g_dock_glass_source.buffer)
        return;

    DirtyRect panel = {};
    if (!dock_panel_screen_rect(registry, &panel))
        return;

    compose_desktop_for_glass(&g_dock_glass_source, panel, panel.x, panel.y);
    g_dock_glass_dirty = true;
    clear_glass_dirty_rects();
}

bool init_shell_glass_buffers(Registry *registry, uint32_t dock_w, uint32_t dock_h)
{
    if (!registry || !gui_shm_id_is_valid(registry->dk_glass_shm_id))
        return false;

    int panel_w = shell_dock_panel_w(dock_w);
    int panel_h = shell_dock_panel_h(dock_h);
    if (panel_w <= 0 || panel_h <= 0)
        return false;

    uint64_t required_bytes = (uint64_t)panel_w * (uint64_t)panel_h * 4u;
    uint64_t shm_bytes = syscall1(SYS_SHM_INFO, static_cast<uint64_t>(registry->dk_glass_shm_id));
    if (shm_bytes == static_cast<uint64_t>(-1) || shm_bytes < required_bytes)
        return false;

    uint64_t dk_map = syscall1(SYS_SHM_MAP, static_cast<uint64_t>(registry->dk_glass_shm_id));
    if (dk_map == 0 || dk_map == static_cast<uint64_t>(-1))
        return false;

    gui_destroy_surface(&g_dock_glass_source);
    g_dock_glass_source = gui_create_surface(static_cast<uint32_t>(panel_w), static_cast<uint32_t>(panel_h));
    if (!g_dock_glass_source.buffer) {
        syscall1(SYS_SHM_UNMAP, static_cast<uint64_t>(registry->dk_glass_shm_id));
        g_dock_glass = {};
        return false;
    }

    g_dock_glass.buffer = reinterpret_cast<uint32_t *>(dk_map);
    g_dock_glass.width = static_cast<uint32_t>(panel_w);
    g_dock_glass.height = static_cast<uint32_t>(panel_h);
    g_dock_glass.pitch = static_cast<uint32_t>(panel_w) * 4u;
    g_dock_glass.owns_buffer = false;

    memset(g_dock_glass.buffer, 0, static_cast<size_t>(g_dock_glass.pitch) * g_dock_glass.height);
    memset(g_dock_glass_source.buffer, 0, static_cast<size_t>(g_dock_glass_source.pitch) * g_dock_glass_source.height);

    g_dock_glass_dirty = true;
    clear_glass_dirty_rects();
    return true;
}

void capture_shell_backdrop_for_rect(const DirtyRect &rect, Registry *registry)
{
    mark_shell_glass_dirty(registry, rect);
}

static inline bool rect_touch_or_overlap(const DirtyRect &a, const DirtyRect &b)
{
    if (a.w <= 0 || a.h <= 0 || b.w <= 0 || b.h <= 0)
        return false;
    return a.x <= b.x + b.w && a.x + a.w >= b.x && a.y <= b.y + b.h && a.y + a.h >= b.y;
}

void flush_shell_glass_updates(Registry *registry)
{
    if (!registry)
        return;

    if (registry->transparency_level >= 255) {
        registry->dk_glass_generation = 0;
        g_dock_glass_dirty = false;
        clear_glass_dirty_rects();
        smp_wmb();
        return;
    }

    bool active_drag = g_input.pointer_down && g_input.drag_index >= 2;
    bool hover_resize = g_input.hover_resize_edges != RESIZE_NONE;

    static bool s_was_dragging = false;
    if (active_drag || hover_resize) {
        s_was_dragging = true;
        return;
    }
    if (s_was_dragging) {
        s_was_dragging = false;

        DirtyRect panel = {};
        if (g_dock_glass_source.buffer && dock_panel_screen_rect(registry, &panel)) {
            bool intersects = false;
            for (int i = WM_FIRST_USER_WINDOW; i < g_window_count; i++) {
                if (!is_window_visible(g_windows[i]))
                    continue;
                if (rect_touch_or_overlap(window_outer_bounds(g_windows[i]), panel)) {
                    intersects = true;
                    break;
                }
            }
            if (intersects) {
                g_dock_glass_dirty = true;
                add_glass_dirty_rect(panel);
            }
        }
    }

    if (!g_dock_glass_dirty || !g_dock_glass.buffer || !g_dock_glass_source.buffer)
        return;

    DirtyRect panel = {};
    if (!dock_panel_screen_rect(registry, &panel))
        return;

    if (g_dock_glass_dirty_count > 0) {
        for (int i = 0; i < g_dock_glass_dirty_count; i++) {
            DirtyRect clipped = {};
            if (rect_intersection(g_dock_glass_dirty_rects[i], panel, &clipped))
                compose_desktop_for_glass(&g_dock_glass_source, clipped, panel.x, panel.y);
        }
        clear_glass_dirty_rects();
    } else {
        compose_desktop_for_glass(&g_dock_glass_source, panel, panel.x, panel.y);
    }

    bool is_light = registry->theme_mode == GUI_THEME_LIGHT;
    GlassStyle style = {};
    style.radius = shell_dock_panel_radius(panel.w, panel.h);
    style.scale_pct = gui_ui_scale_pct();
    style.saturation_pct = is_light ? 106 : 102;
    style.tint_color = is_light ? 0xF4F8FF : 0xE6EFF9;
    style.tint_amount = is_light ? 30 : 24;
    style.rim = 240;

    if (!glass_surface(&g_dock_glass_source, &g_dock_glass, style)) {
        registry->dk_glass_generation = 0;
    } else {
        asm volatile("" ::: "memory");
        __sync_add_and_fetch(&registry->dk_glass_generation, 1u);
    }
    g_dock_glass_dirty = false;
    smp_wmb();
}
