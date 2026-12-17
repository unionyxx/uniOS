#include "wm_input.h"
#include "wm_metrics.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_settings.h"
#include "wm_window.h"

static void gui_fill_rounded_rect_clipped(Surface *dst, int x, int y, int w, int h, int r, uint32_t color,
                                          const DirtyRect &clip)
{
    int ix, iy, iw, ih;
    if (!gui_intersect_rect(x, y, w, h, clip.x, clip.y, clip.w, clip.h, &ix, &iy, &iw, &ih))
        return;
    if (rect_contains(clip, {x, y, w, h})) {
        gui_fill_rounded_rect(dst, x, y, w, h, r, color);
        return;
    }
    if (r <= 0 || w <= r * 2 || h <= r * 2) {
        gui_fill_rect(dst, ix, iy, iw, ih, color);
        return;
    }

    auto overlaps = [](int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh) {
        return !(ax >= bx + bw || ax + aw <= bx || ay >= by + bh || ay + ah <= by);
    };

    bool touches_corner = overlaps(ix, iy, iw, ih, x, y, r, r) || overlaps(ix, iy, iw, ih, x + w - r, y, r, r) ||
                          overlaps(ix, iy, iw, ih, x, y + h - r, r, r) ||
                          overlaps(ix, iy, iw, ih, x + w - r, y + h - r, r, r);

    if (!touches_corner) {
        gui_fill_rect(dst, ix, iy, iw, ih, color);
        return;
    }

    uint8_t base_alpha = static_cast<uint8_t>(color >> 24);
    if (base_alpha == 0)
        return;
    const uint32_t pitch = dst->pitch / 4;
    const int dst_h = static_cast<int>(dst->height);
    const int dst_w = static_cast<int>(dst->width);
    bool full_opaque = base_alpha == 255;

    for (int py = iy; py < iy + ih; py++) {
        if (py < 0 || py >= dst_h)
            continue;
        uint32_t *row = &dst->buffer[static_cast<size_t>(py) * pitch];
        for (int px = ix; px < ix + iw; px++) {
            if (px < 0 || px >= dst_w)
                continue;
            int local_x = px - x;
            int local_y = py - y;
            uint8_t coverage = 255;
            if (local_x < r && local_y < r)
                coverage = gui_rounded_rect_coverage_local(local_x, local_y, w, h, r, GUI_ROUNDED_EDGE_ALL);
            else if (local_x >= w - r && local_y < r)
                coverage = gui_rounded_rect_coverage_local(local_x, local_y, w, h, r, GUI_ROUNDED_EDGE_ALL);
            else if (local_x < r && local_y >= h - r)
                coverage = gui_rounded_rect_coverage_local(local_x, local_y, w, h, r, GUI_ROUNDED_EDGE_ALL);
            else if (local_x >= w - r && local_y >= h - r)
                coverage = gui_rounded_rect_coverage_local(local_x, local_y, w, h, r, GUI_ROUNDED_EDGE_ALL);
            if (coverage == 255) {
                if (full_opaque)
                    row[px] = color;
                else
                    row[px] = blend_rgb(row[px], color, base_alpha);
            } else if (coverage > 0) {
                row[px] = blend_rgb(row[px], color, coverage);
            }
        }
    }
}

static void gui_draw_rounded_rect_clipped(Surface *dst, int x, int y, int w, int h, int r, uint32_t color,
                                          const DirtyRect &clip)
{
    int ix, iy, iw, ih;
    if (!gui_intersect_rect(x, y, w, h, clip.x, clip.y, clip.w, clip.h, &ix, &iy, &iw, &ih))
        return;
    if (rect_contains(clip, {x, y, w, h})) {
        gui_draw_rounded_rect(dst, x, y, w, h, r, color);
        return;
    }
    if (w > 2 && h > 2 && ix >= x + 1 && iy >= y + 1 && ix + iw <= x + w - 1 && iy + ih <= y + h - 1)
        return;

    uint8_t base_alpha = static_cast<uint8_t>(color >> 24);
    if (base_alpha == 0)
        return;
    if (r < 0)
        r = 0;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;

    const uint32_t pitch = dst->pitch / 4;
    const int dst_h = static_cast<int>(dst->height);
    const int dst_w = static_cast<int>(dst->width);
    for (int py = iy; py < iy + ih; py++) {
        if (py < 0 || py >= dst_h)
            continue;
        uint32_t *row = &dst->buffer[static_cast<size_t>(py) * pitch];
        for (int px = ix; px < ix + iw; px++) {
            if (px < 0 || px >= dst_w)
                continue;
            int local_x = px - x;
            int local_y = py - y;
            uint8_t outer = gui_rounded_rect_coverage_local(local_x, local_y, w, h, r, GUI_ROUNDED_EDGE_ALL);
            if (outer == 0)
                continue;
            uint8_t coverage = outer;
            if (w > 2 && h > 2) {
                uint8_t inner = gui_rounded_rect_coverage_local(local_x - 1, local_y - 1, w - 2, h - 2,
                                                                r > 0 ? r - 1 : 0, GUI_ROUNDED_EDGE_ALL);
                coverage = inner >= outer ? 0 : static_cast<uint8_t>(outer - inner);
            }
            if (coverage == 0)
                continue;
            if (coverage == 255 && base_alpha == 255)
                row[px] = color;
            else
                row[px] = blend_rgb(row[px], color, coverage);
        }
    }
}

static Surface g_icon_close = {};
static Surface g_icon_minimize = {};
static Surface g_icon_maximize = {};
static Surface g_icon_close_disabled = {};
static Surface g_icon_minimize_disabled = {};
static Surface g_icon_maximize_disabled = {};
static int g_icons_scale = -1;

static void scale_surface_alpha(Surface *s, uint8_t scale)
{
    if (!s || !s->buffer || scale == 255)
        return;

    // UOIC surfaces are premultiplied: scaling only alpha would leave RGB
    // above the new alpha and over-brighten the icon on the next blit.
    const uint32_t stride = s->pitch / 4;
    for (uint32_t y = 0; y < s->height; ++y) {
        uint32_t *row = &s->buffer[y * stride];
        for (uint32_t x = 0; x < s->width; ++x) {
            uint32_t p = row[x];
            uint8_t a = scale_alpha_u8(static_cast<uint8_t>(p >> 24), scale);
            uint8_t r = scale_alpha_u8(static_cast<uint8_t>(p >> 16), scale);
            uint8_t g = scale_alpha_u8(static_cast<uint8_t>(p >> 8), scale);
            uint8_t b = scale_alpha_u8(static_cast<uint8_t>(p), scale);
            row[x] = (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
                     (static_cast<uint32_t>(g) << 8) | b;
        }
    }
}

bool wm_decoration_self_test()
{
    constexpr uint8_t scale = 166;
    static const uint32_t source[] = {0xFFFFFFFFu, 0x807F7E7Du, 0x00000000u, 0xA6467A9Cu};
    uint32_t pixels[4] = {};
    Surface surface = {};
    surface.buffer = pixels;
    surface.width = 4;
    surface.height = 1;
    surface.pitch = sizeof(pixels);
    memcpy(pixels, source, sizeof(pixels));
    scale_surface_alpha(&surface, scale);

    for (size_t i = 0; i < 4; i++) {
        uint32_t original = source[i];
        uint32_t a = scale_alpha_u8(static_cast<uint8_t>(original >> 24), scale);
        uint32_t r = scale_alpha_u8(static_cast<uint8_t>(original >> 16), scale);
        uint32_t g = scale_alpha_u8(static_cast<uint8_t>(original >> 8), scale);
        uint32_t b = scale_alpha_u8(static_cast<uint8_t>(original), scale);
        uint32_t expected = (a << 24) | (r << 16) | (g << 8) | b;
        if (pixels[i] != expected || r > a || g > a || b > a)
            return false;
    }
    return true;
}

static void ensure_button_icons()
{
    int scale = gui_ui_scale_pct();
    if (g_icons_scale == scale && g_icon_close.buffer)
        return;

    if (g_icon_close.buffer)
        gui_destroy_surface(&g_icon_close);
    if (g_icon_minimize.buffer)
        gui_destroy_surface(&g_icon_minimize);
    if (g_icon_maximize.buffer)
        gui_destroy_surface(&g_icon_maximize);
    if (g_icon_close_disabled.buffer)
        gui_destroy_surface(&g_icon_close_disabled);
    if (g_icon_minimize_disabled.buffer)
        gui_destroy_surface(&g_icon_minimize_disabled);
    if (g_icon_maximize_disabled.buffer)
        gui_destroy_surface(&g_icon_maximize_disabled);

    gui_load_uoic("/usr/share/wm/close.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_close);
    gui_load_uoic("/usr/share/wm/minimize.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_minimize);
    gui_load_uoic("/usr/share/wm/maximize.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_maximize);
    gui_load_uoic("/usr/share/wm/close.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_close_disabled);
    gui_load_uoic("/usr/share/wm/minimize.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_minimize_disabled);
    gui_load_uoic("/usr/share/wm/maximize.uoic", static_cast<uint32_t>(BTN_SIZE), static_cast<uint32_t>(scale),
                  &g_icon_maximize_disabled);

    scale_surface_alpha(&g_icon_close, 166);
    scale_surface_alpha(&g_icon_minimize, 166);
    scale_surface_alpha(&g_icon_maximize, 166);
    scale_surface_alpha(&g_icon_close_disabled, 56);
    scale_surface_alpha(&g_icon_minimize_disabled, 56);
    scale_surface_alpha(&g_icon_maximize_disabled, 56);

    g_icons_scale = scale;
}

void invalidate_window_decoration_cache(Window &w)
{
    w.decoration_cache_theme_sig = 0;
    w.decoration_cache_w = 0;
    w.decoration_cache_h = 0;
    // Release the locked tint too: every caller invalidates because something
    // legitimately changed the content (resize, buffer remap, theme switch),
    // so the chrome must re-sample the client afterwards.
    w.decoration_bg_locked = false;
    w.decoration_bg_color = 0;
}

static uint32_t sample_window_app_background(const Window &w, bool *opaque)
{
    if (opaque)
        *opaque = false;

    // During a resize the live backing may be a freshly mmap'd buffer the
    // client hasn't written yet (zeroed pixels). Sample from the snapshot
    // instead — it holds the last committed frame the compositor presents.
    const uint32_t *src = w.buffer;
    int src_w = w.buffer_w;
    int src_h = w.buffer_h;
    if (w.resize_configure_pending && w.resize_snapshot.buffer) {
        src = w.resize_snapshot.buffer;
        src_w = static_cast<int>(w.resize_snapshot.width);
        src_h = static_cast<int>(w.resize_snapshot.height);
    }
    if (src && src_w > 0 && src_h > 0) {
        int sample_y = src_h > 4 ? 4 : 0;
        int sample_x = src_w > 10 ? 10 : 0;
        uint32_t pixel = src[(size_t)sample_y * (size_t)src_w + (size_t)sample_x];
        if ((pixel >> 24) != 0) {
            if (opaque)
                *opaque = true;
            return 0xFF000000u | (pixel & 0x00FFFFFFu);
        }
    }
    return g_gui_style.app_bg ? g_gui_style.app_bg : g_gui_style.app_surface;
}

uint32_t get_window_app_background(const Window &w)
{
    if (w.decoration_bg_locked)
        return w.decoration_bg_color;
    return sample_window_app_background(w, nullptr);
}

static void lock_window_decoration_background(Window &w)
{
    if (w.decoration_bg_locked)
        return;
    // Right after a theme switch the tint must keep following the live buffer
    // while the app redraws with the new palette; lock only once the client
    // has had time to settle.
    if (w.decoration_resample_until != 0 && get_ticks() < w.decoration_resample_until)
        return;
    w.decoration_resample_until = 0;
    bool opaque = false;
    uint32_t color = sample_window_app_background(w, &opaque);
    if (opaque) {
        w.decoration_bg_color = color;
        w.decoration_bg_locked = true;
        // The shadow only renders once the tint is locked, and the cache
        // built during the unlocked window (theme switch settle, launch)
        // has no shadow. The theme signature alone does not schedule a
        // redraw — without this damage the flat chrome stays on screen
        // until a mouse move or window event happens to re-compose.
        mark_window_frame_damage(w);
    }
}

// The soft shadow is theme-based, not tint-based, so it does not need the locked
// background color. It is suppressed only while a window is still launching
// (tint unlocked and no theme resample in flight), when the buffer is zeroed /
// progressive and a shadow would be thrown away by the next rebuild. During a
// theme switch the tint stays unlocked for the resample window, but the window
// already has content, so the shadow must render immediately instead of waiting
// for the re-lock.
static inline bool window_decoration_shadow_enabled(const Window &w)
{
    return w.decoration_bg_locked || w.decoration_resample_until != 0;
}

static uint32_t window_decoration_theme_signature(const Window &w)
{
    uint32_t sig = 2166136261u;
    auto mix = [&](uint32_t value) {
        sig ^= value;
        sig *= 16777619u;
    };
    mix(get_window_app_background(w));
    // The soft shadow follows window_decoration_shadow_enabled (see
    // draw_window_decoration_frame); toggling it must rebuild even if the
    // sampled color equals the fallback.
    mix(window_decoration_shadow_enabled(w) ? 1u : 0u);
    mix(static_cast<uint32_t>(gui_theme_is_light() ? 1u : 0u));
    mix(g_gui_style.border);
    mix(g_gui_style.border_focus);
    mix(g_gui_style.border_hover);
    mix(g_gui_chrome.frame_outline);
    mix(static_cast<uint32_t>(wm_button_size()));
    mix(static_cast<uint32_t>(wm_button_inset_x()));
    mix(static_cast<uint32_t>(wm_button_inset_y()));
    mix(static_cast<uint32_t>(wm_button_spacing()));
    mix(static_cast<uint32_t>(gui_panel_shadow_pad()));
    mix(static_cast<uint32_t>(wm_frame_border()));
    mix(static_cast<uint32_t>(wm_frame_shadow_offset_x()));
    mix(static_cast<uint32_t>(wm_frame_shadow_offset_y()));
    mix(static_cast<uint32_t>(gui_scaled_metric(1)));
    return sig;
}

static void draw_window_decoration_frame(Surface *dst, const Window &w, const DirtyRect &clip)
{
    if (w.transparent)
        return;

    // macOS-style window chrome: a single 1-px semi-transparent hairline on the
    // silhouette plus a soft symmetric shadow, identical to the edge and shadow
    // every floating panel draws. Traffic lights are overlaid on the client AFTER
    // the blit (from compose_rect_clipped). The frame is the same focused or not.
    int radius = gui_radius_xl();
    uint32_t body_color = get_window_app_background(w);

    // When rendering into the decoration cache the window is centred so the soft
    // shadow can spread equally on all four sides; when drawing straight to the
    // backbuffer (active resize) the window is already at its screen position.
    int pad = wm_frame_shadow_offset_y();
    bool dst_is_backbuffer = (dst->buffer == g_backbuffer.buffer);
    int lx = dst_is_backbuffer ? w.x : pad;
    int ly = dst_is_backbuffer ? w.y : pad;
    int sx = lx, sy = ly, sw = w.w, sh = w.h;

    // The soft shadow is the expensive part of the chrome to REBUILD in the
    // cache: skip it only while the window is still launching (tint unlocked,
    // no theme resample), when the buffer is zeroed/progressive and the shadow
    // would be thrown away by the rebuild the first opaque frame triggers. A
    // theme switch keeps the tint unlocked for the resample window but the
    // window already has content, so the shadow renders right away. The
    // direct-draw path below (active resize, no cache) re-locks the tint first,
    // so a live resize keeps its shadow.
    if (window_decoration_shadow_enabled(w))
        gui_draw_panel_shadow_clipped(dst, sx, sy, sw, sh, radius, dst_is_backbuffer ? clip.x : 0,
                                      dst_is_backbuffer ? clip.y : 0, dst_is_backbuffer ? clip.w : 0,
                                      dst_is_backbuffer ? clip.h : 0);

    // Opaque backing so the translucent hairline reads cleanly; the client blit
    // covers everything but the 1-px edge ring and the corners.
    gui_fill_rounded_rect_clipped(dst, sx, sy, sw, sh, radius, body_color, clip);

    if (sw > 2 && sh > 2)
        gui_draw_rounded_rect_clipped(dst, sx, sy, sw, sh, radius, gui_window_outer_stroke_color(), clip);
}

static void draw_window_decoration_buttons_to(Surface *dst, const Window &w, int origin_x, int origin_y,
                                              const DirtyRect *clip, bool focused, int hovered_button)
{
    if (w.transparent)
        return;

    ensure_button_icons();

    uint32_t bar_color = get_window_app_background(w);
    uint32_t button_colors[3] = {g_gui_chrome.button_close, g_gui_chrome.button_minimize, g_gui_chrome.button_maximize};
    uint32_t button_outline = focused ? 0x65000000u : 0x38000000u;
    int button_size = wm_button_size();
    int r = button_size / 2;

    Surface *icons[WM_TRAFFIC_COUNT] = {&g_icon_close, &g_icon_minimize, &g_icon_maximize};
    Surface *disabled_icons[WM_TRAFFIC_COUNT] = {&g_icon_close_disabled, &g_icon_minimize_disabled,
                                                 &g_icon_maximize_disabled};

    for (int i = 0; i < WM_TRAFFIC_COUNT; i++) {
        int cx = 0, cy = 0;
        window_button_center(w, i, &cx, &cy);
        if (clip &&
            (cx - r >= clip->x + clip->w || cx + r <= clip->x || cy - r >= clip->y + clip->h || cy + r <= clip->y)) {
            continue;
        }
        cx -= origin_x;
        cy -= origin_y;

        bool enabled = window_traffic_button_enabled(w, i);
        uint32_t button_fill = focused ? button_colors[i] : mix_rgb(button_colors[i], bar_color, 138);
        if (!enabled)
            // Keep only a faint hue in the circle itself, not just the glyph.
            button_fill = mix_rgb(button_colors[i], bar_color, 204);
        else if (hovered_button == i)
            button_fill = 0xFF000000u | (mix_rgb(button_colors[i], 0xFFFFFFFFu, focused ? 22 : 16) & 0x00FFFFFFu);

        gui_fill_circle(dst, cx, cy, r, button_fill);
        gui_draw_circle_stroke(dst, cx, cy, r, 1, enabled ? button_outline : 0x1E000000u);

        Surface *icon = enabled ? icons[i] : disabled_icons[i];
        if (icon->buffer) {
            int ix = cx - static_cast<int>(icon->width) / 2;
            int iy = cy - static_cast<int>(icon->height) / 2;
            gui_blit_alpha(dst, icon, ix, iy);
        }
    }
}

void draw_window_decoration_buttons_clipped(Surface *dst, const Window &w, const DirtyRect &clip, bool focused,
                                            int hovered_button)
{
    draw_window_decoration_buttons_to(dst, w, 0, 0, &clip, focused, hovered_button);
}

static void ensure_window_decoration_cache(Window &w)
{
    if (w.transparent)
        return;

    // Lock the tint before computing the signature: once the client has
    // committed an opaque frame the signature stops tracking the live buffer,
    // so the progressive frames an app draws while launching no longer
    // rebuild the shadow cache over and over.
    lock_window_decoration_background(w);

    DirtyRect outer = window_outer_bounds(w);
    uint32_t theme_sig = window_decoration_theme_signature(w);

    bool frame_needs_rebuild = !w.decoration_cache.buffer || w.decoration_cache_w != outer.w ||
                               w.decoration_cache_h != outer.h || w.decoration_cache_theme_sig != theme_sig;

    if (frame_needs_rebuild) {
        bool needs_alloc =
            !w.decoration_cache.buffer || outer.w > w.decoration_cache_alloc_w || outer.h > w.decoration_cache_alloc_h;
        if (needs_alloc) {
            gui_destroy_surface(&w.decoration_cache);
            int aw = (outer.w + 63) & ~63;
            int ah = (outer.h + 31) & ~31;
            w.decoration_cache = gui_create_surface(static_cast<uint32_t>(aw), static_cast<uint32_t>(ah));
            w.decoration_cache_alloc_w = aw;
            w.decoration_cache_alloc_h = ah;
        }

        w.decoration_cache_w = outer.w;
        w.decoration_cache_h = outer.h;

        if (w.decoration_cache.buffer) {
            Surface view = w.decoration_cache;
            view.width = static_cast<uint32_t>(outer.w);
            view.height = static_cast<uint32_t>(outer.h);
            gui_fill_rect(&view, 0, 0, outer.w, outer.h, 0);

            Window local = w;
            local.x = 0;
            local.y = 0;
            DirtyRect full = {0, 0, outer.w, outer.h};
            draw_window_decoration_frame(&view, local, full);

            w.decoration_cache_theme_sig = theme_sig;
        }
    }
}

void draw_window_decoration_clipped(Surface *dst, Window &w, const DirtyRect &clip)
{
    if (!dst || !dst->buffer || w.transparent)
        return;

    // Resize geometry changes only on client acknowledgement, which already
    // invalidates this cache. Reuse it between those flips instead of
    // re-evaluating the shadow distance field on every compose.
    ensure_window_decoration_cache(w);
    DirtyRect outer = window_outer_bounds(w);

    if (w.decoration_cache.buffer) {
        DirtyRect visible = {};
        if (rect_intersection(outer, clip, &visible)) {
            int src_x = visible.x - outer.x, src_y = visible.y - outer.y;
            uint32_t cache_stride = w.decoration_cache.pitch / 4;
            blit_alpha_blend_rect(&dst->buffer[static_cast<size_t>(visible.y) * (dst->pitch / 4) + visible.x],
                                  dst->pitch / 4,
                                  &w.decoration_cache.buffer[static_cast<size_t>(src_y) * cache_stride + src_x],
                                  cache_stride, visible.w, visible.h);
        }
    } else {
        // Allocation-failure fallback: draw only the requested frame region.
        draw_window_decoration_frame(dst, w, clip);
    }
    // Traffic-light buttons are drawn separately AFTER the client blit (called
    // from compose_rect_clipped) so they overlay the client content.
}
