#include "../libgui/gui_canvas_utils.h"
#include "wm_damage.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_render.h"

struct OverlayGlassEntry
{
    Surface source;
    Surface panel;
    DirtyRect panel_rect;
    DirtyRect key_rect;
    uint64_t rendered_revision;
    uint64_t last_used;
    uint32_t key_level;
    uint32_t key_backdrop_w;
    uint32_t key_backdrop_h;
    int key_radius;
    int key_scale;
    bool key_light;
    bool key_valid;
};

// Control Center and its notification history are separate optical fields in
// the same frame. Retain all concurrently visible fields instead of letting
// two panels evict one another on every cursor-only repaint.
static constexpr int OVERLAY_GLASS_CACHE_ENTRIES = 4;
static OverlayGlassEntry g_overlay_entries[OVERLAY_GLASS_CACHE_ENTRIES] = {};
static OverlayGlassEntry *g_overlay_active = nullptr;
static uint64_t g_overlay_use_serial = 0;
static uint64_t g_backdrop_revision = 1;

static bool overlay_same_rect(const DirtyRect &a, const DirtyRect &b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static bool overlay_entry_visible(const OverlayGlassEntry &entry, const Registry *registry)
{
    if (overlay_same_rect(entry.key_rect, context_menu_panel_bounds()))
        return true;
    if (g_control_center.open && (overlay_same_rect(entry.key_rect, control_center_bounds()) ||
                                  overlay_same_rect(entry.key_rect, notification_center_bounds()))) {
        return true;
    }
    if (toast_overlay_active() && overlay_same_rect(entry.key_rect, toast_overlay_bounds()))
        return true;
    if (overlay_same_rect(entry.key_rect, menubar_dropdown_bounds(registry)))
        return true;
    DirtyRect dock = {};
    return dock_glass_live_preview_bounds(&dock) && overlay_same_rect(entry.key_rect, dock);
}

void wm_note_backdrop_changed(const DirtyRect *changed)
{
    const uint64_t previous_revision = g_backdrop_revision;
    ++g_backdrop_revision;
    if (g_backdrop_revision == 0)
        g_backdrop_revision = 1;
    const Registry *registry = gui_registry();

    for (OverlayGlassEntry &entry : g_overlay_entries) {
        if (!entry.key_valid)
            continue;
        if (!overlay_entry_visible(entry, registry)) {
            // Closed fields retain their allocations but must never cause
            // damage at their old screen positions or certify stale pixels as
            // clean. Their normal reopen damage will force a fresh capture.
            entry.rendered_revision = 0;
            continue;
        }
        const DirtyRect source = wm_optical_overlay_source_bounds(entry.key_rect);
        if (changed && !rect_intersection(source, *changed, nullptr)) {
            // Advance only an already-clean entry. A field left stale by an
            // earlier intersecting change stays stale until its queued source
            // damage has been composed and the material has been rebuilt.
            if (entry.rendered_revision == previous_revision)
                entry.rendered_revision = g_backdrop_revision;
            continue;
        }

        // The complete source is damaged, not just the panel: the base pass
        // must erase every previous overlay pixel before this field captures.
        enqueue_damage_rect(source.x, source.y, source.w, source.h);
    }
}

void wm_request_optical_overlay_source(const DirtyRect &panel, bool force_invalidation)
{
    if (panel.w <= 0 || panel.h <= 0)
        return;
    bool found = false;
    for (OverlayGlassEntry &entry : g_overlay_entries) {
        if (!entry.key_valid || !overlay_same_rect(entry.key_rect, panel))
            continue;
        found = true;
        if (force_invalidation)
            entry.rendered_revision = 0;
    }
    if (!force_invalidation && found)
        return;

    // This runs before the user-backdrop pass. A newly created entry therefore
    // captures the desktop and user windows, never the previous dock output.
    const DirtyRect source = wm_optical_overlay_source_bounds(panel);
    enqueue_damage_rect(source.x, source.y, source.w, source.h);
}

void wm_prepare_shell_optical_overlays(const Registry *registry)
{
    if (!g_backbuffer.buffer)
        return;
    const uint32_t level = g_control_center.transparency_level;
    const DirtyRect dropdown = menubar_dropdown_bounds(registry);
    if (dropdown.w > 0 && dropdown.h > 0)
        wm_optical_overlay_begin(&g_backbuffer, dropdown,
                                 gui_corner_radius(dropdown.w, dropdown.h, gui_radius_utility()), level);

    DirtyRect dock = {};
    if (dock_glass_live_preview_bounds(&dock))
        wm_optical_overlay_begin(&g_backbuffer, dock, shell_dock_panel_radius(dock.w, dock.h),
                                 registry->transparency_level);
}

void wm_prepare_overlay_glass(const Registry *registry)
{
    (void)registry;
    if (!g_backbuffer.buffer)
        return;
    const uint32_t level = g_control_center.transparency_level;

    const DirtyRect context = context_menu_panel_bounds();
    if (context.w > 0 && context.h > 0)
        wm_optical_overlay_begin(&g_backbuffer, context, gui_corner_radius(context.w, context.h, gui_radius_utility()),
                                 level);

    if (g_control_center.open) {
        const DirtyRect panel = control_center_bounds();
        if (panel.w > 0 && panel.h > 0)
            wm_optical_overlay_begin(&g_backbuffer, panel, 0, level);
        const DirtyRect notifications = notification_center_bounds();
        if (notifications.w > 0 && notifications.h > 0)
            wm_optical_overlay_begin(&g_backbuffer, notifications, 0, level);
    } else if (toast_overlay_active()) {
        const DirtyRect toast = toast_overlay_bounds();
        if (toast.w > 0 && toast.h > 0)
            wm_optical_overlay_begin(&g_backbuffer, toast, toast.h / 2, level);
    }
}

static inline int overlay_clamp(int value, int low, int high)
{
    return value < low ? low : (value > high ? high : value);
}

GlassStyle wm_shared_glass_style(int height, int radius, uint32_t transparency_level, bool light)
{
    return gui_optical_glass_style(height, radius, transparency_level, light);
}

static bool overlay_same_surface_key(const OverlayGlassEntry &entry, const DirtyRect &panel, int radius,
                                     uint32_t backdrop_w, uint32_t backdrop_h, int scale)
{
    return entry.key_valid && entry.key_rect.x == panel.x && entry.key_rect.y == panel.y &&
           entry.key_rect.w == panel.w && entry.key_rect.h == panel.h && entry.key_radius == radius &&
           entry.key_backdrop_w == backdrop_w && entry.key_backdrop_h == backdrop_h && entry.key_scale == scale;
}

static void overlay_touch(OverlayGlassEntry *entry)
{
    ++g_overlay_use_serial;
    if (g_overlay_use_serial == 0) {
        g_overlay_use_serial = 1;
        for (OverlayGlassEntry &cached : g_overlay_entries)
            cached.last_used = 0;
    }
    entry->last_used = g_overlay_use_serial;
}

bool wm_optical_overlay_begin(Surface *backdrop, const DirtyRect &panel, int radius, uint32_t transparency_level)
{
    g_overlay_active = nullptr;
    if (!backdrop || !backdrop->buffer || panel.w <= 0 || panel.h <= 0 || transparency_level >= 255)
        return false;

    const bool light = gui_theme_is_light();
    const int scale = gui_ui_scale_pct();
    for (OverlayGlassEntry &entry : g_overlay_entries) {
        if (entry.rendered_revision == g_backdrop_revision && entry.key_level == transparency_level &&
            entry.key_light == light &&
            overlay_same_surface_key(entry, panel, radius, backdrop->width, backdrop->height, scale)) {
            g_overlay_active = &entry;
            overlay_touch(&entry);
            return true;
        }
    }

    // Prefer the allocation already matching this panel. Otherwise reuse an
    // unused slot, then the least-recently-used field.
    OverlayGlassEntry *entry = nullptr;
    for (OverlayGlassEntry &candidate : g_overlay_entries) {
        if (overlay_same_surface_key(candidate, panel, radius, backdrop->width, backdrop->height, scale)) {
            entry = &candidate;
            break;
        }
    }
    if (!entry) {
        for (OverlayGlassEntry &candidate : g_overlay_entries) {
            if (!candidate.key_valid) {
                entry = &candidate;
                break;
            }
        }
    }
    if (!entry) {
        entry = &g_overlay_entries[0];
        for (OverlayGlassEntry &candidate : g_overlay_entries)
            if (candidate.last_used < entry->last_used)
                entry = &candidate;
    }

    entry->key_valid = false;
    entry->panel_rect = {};
    entry->rendered_revision = 0;
    const DirtyRect requested = wm_optical_overlay_source_bounds(panel);
    if (!ensure_surface_capacity(&entry->source, requested.w, requested.h) ||
        !ensure_surface_capacity(&entry->panel, panel.w, panel.h))
        return false;

    const int screen_w = static_cast<int>(backdrop->width);
    const int screen_h = static_cast<int>(backdrop->height);
    const uint32_t source_stride = entry->source.pitch / 4u;
    const uint32_t backdrop_stride = backdrop->pitch / 4u;
    for (int y = 0; y < requested.h; ++y) {
        const int sy = overlay_clamp(requested.y + y, 0, screen_h - 1);
        const uint32_t *input = &backdrop->buffer[static_cast<size_t>(sy) * backdrop_stride];
        uint32_t *output = &entry->source.buffer[static_cast<size_t>(y) * source_stride];
        for (int x = 0; x < requested.w; ++x) {
            const int sx = overlay_clamp(requested.x + x, 0, screen_w - 1);
            output[x] = input[sx];
        }
    }

    const GlassStyle style = wm_shared_glass_style(panel.h, radius, transparency_level, light);
    if (!glass_surface(&entry->source, &entry->panel, style))
        return false;
    entry->panel_rect = panel;
    entry->key_rect = panel;
    entry->key_radius = radius;
    entry->key_level = transparency_level;
    entry->key_backdrop_w = backdrop->width;
    entry->key_backdrop_h = backdrop->height;
    entry->key_scale = scale;
    entry->key_light = light;
    entry->rendered_revision = g_backdrop_revision;
    entry->key_valid = true;
    g_overlay_active = entry;
    overlay_touch(entry);
    return true;
}

void wm_optical_overlay_emit_panel(Surface *dst, const DirtyRect &panel, const DirtyRect &clip)
{
    const OverlayGlassEntry *entry = g_overlay_active;
    if (!dst || !dst->buffer || !entry || !entry->key_valid || !entry->panel.buffer || panel.x != entry->panel_rect.x ||
        panel.y != entry->panel_rect.y || panel.w != entry->panel_rect.w || panel.h != entry->panel_rect.h) {
        return;
    }
    DirtyRect area = {};
    if (!rect_intersection(panel, clip, &area))
        return;
    const uint32_t dst_stride = dst->pitch / 4u;
    const uint32_t panel_stride = entry->panel.pitch / 4u;
    for (int y = area.y; y < area.y + area.h; ++y) {
        glass_over_row(&dst->buffer[static_cast<size_t>(y) * dst_stride + area.x],
                       &entry->panel.buffer[static_cast<size_t>(y - panel.y) * panel_stride + area.x - panel.x],
                       area.w);
    }
}

void wm_optical_overlay_emit_capsule(Surface *dst, const DirtyRect &panel, const DirtyRect &capsule, int radius,
                                     const DirtyRect &clip)
{
    const OverlayGlassEntry *entry = g_overlay_active;
    if (!dst || !dst->buffer || !entry || !entry->key_valid || !entry->panel.buffer || panel.x != entry->panel_rect.x ||
        panel.y != entry->panel_rect.y || panel.w != entry->panel_rect.w || panel.h != entry->panel_rect.h) {
        return;
    }
    DirtyRect area = {};
    if (!rect_intersection(capsule, clip, &area) || !rect_intersection(area, panel, &area))
        return;
    radius = gui_corner_radius(capsule.w, capsule.h, radius);
    const uint16_t smoothing = gui_corner_smoothing_q15(capsule.w, capsule.h, radius, GUI_ROUNDED_EDGE_ALL);
    const uint32_t dst_stride = dst->pitch / 4u;
    const uint32_t panel_stride = entry->panel.pitch / 4u;
    for (int y = area.y; y < area.y + area.h; ++y) {
        uint32_t *output = &dst->buffer[static_cast<size_t>(y) * dst_stride];
        const uint32_t *input = &entry->panel.buffer[static_cast<size_t>(y - panel.y) * panel_stride];
        for (int x = area.x; x < area.x + area.w; ++x) {
            const uint8_t coverage = gui_rounded_rect_coverage_ex(x - capsule.x, y - capsule.y, capsule.w, capsule.h,
                                                                  radius, GUI_ROUNDED_EDGE_ALL, smoothing);
            if (!coverage)
                continue;
            const uint32_t pixel = input[x - panel.x];
            if (coverage == 255) {
                output[x] = gui_blend_premultiplied_opaque_dst(output[x], pixel);
                continue;
            }
            const uint32_t alpha = div255((pixel >> 24) * coverage);
            const uint32_t scaled = (alpha << 24) | (div255(((pixel >> 16) & 0xFFu) * coverage) << 16) |
                                    (div255(((pixel >> 8) & 0xFFu) * coverage) << 8) |
                                    div255((pixel & 0xFFu) * coverage);
            output[x] = gui_blend_premultiplied_opaque_dst(output[x], scaled);
        }
    }
}
