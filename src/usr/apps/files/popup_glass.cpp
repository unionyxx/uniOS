#include "../../libapp/widgets.h"
#include "../../libgui/optical_glass.h"

static Surface g_popup_source;
static Surface g_popup_panel;
static uint32_t g_popup_key_open_serial = 0;
static uint64_t g_popup_key_backdrop_revision = 0;
static uint32_t g_popup_key_level = 0;
static int g_popup_key_scale = 0;
static uint32_t g_popup_key_canvas_w = 0;
static uint32_t g_popup_key_canvas_h = 0;
static uint32_t g_popup_key_canvas_pitch = 0;
static const uint32_t *g_popup_key_canvas_buffer = nullptr;
static Rect g_popup_key_rect = {};
static bool g_popup_key_light = false;
static bool g_popup_key_valid = false;

static void popup_emit(Surface *surface, const WidgetPopup *popup)
{
    const int canvas_w = static_cast<int>(surface->width);
    const int canvas_h = static_cast<int>(surface->height);
    const int radius = gui_corner_radius(popup->w, popup->h, gui_radius_utility());
    gui_draw_panel_shadow_clipped(surface, popup->x, popup->y, popup->w, popup->h, radius, 0, 0, canvas_w, canvas_h);

    const int x0 = popup->x < 0 ? 0 : popup->x;
    const int y0 = popup->y < 0 ? 0 : popup->y;
    const int64_t right = static_cast<int64_t>(popup->x) + popup->w;
    const int64_t bottom = static_cast<int64_t>(popup->y) + popup->h;
    const int x1 = right > canvas_w ? canvas_w : static_cast<int>(right);
    const int y1 = bottom > canvas_h ? canvas_h : static_cast<int>(bottom);
    if (x0 < x1 && y0 < y1) {
        const uint32_t canvas_stride = surface->pitch / 4u;
        const uint32_t panel_stride = g_popup_panel.pitch / 4u;
        for (int y = y0; y < y1; ++y) {
            glass_over_row(&surface->buffer[static_cast<size_t>(y) * canvas_stride + x0],
                           &g_popup_panel.buffer[static_cast<size_t>(y - popup->y) * panel_stride + x0 - popup->x],
                           x1 - x0);
        }
    }
    gui_draw_popup_menu_material_clipped(surface, popup->x, popup->y, popup->w, popup->items, popup->count,
                                         popup->hovered, nullptr, nullptr, GUI_POPUP_MENU_CONTENTS, nullptr, 0, 0,
                                         canvas_w, canvas_h);
}

static inline int popup_clamp(int value, int low, int high)
{
    return value < low ? low : (value > high ? high : value);
}

void widget_popup_draw_optical(Surface *surface, const WidgetPopup *popup, uint64_t backdrop_revision)
{
    if (!surface || !surface->buffer || !popup || !popup->open || !popup->items || popup->count <= 0)
        return;
    const Registry *registry = gui_registry();
    const uint32_t level = registry ? registry->transparency_level : 180;
    const int radius = gui_corner_radius(popup->w, popup->h, gui_radius_utility());
    const bool light = gui_theme_is_light();
    const int scale = gui_ui_scale_pct();
    if (level >= 255) {
        g_popup_key_valid = false;
        widget_popup_draw(surface, popup);
        return;
    }
    if (g_popup_key_valid && g_popup_key_open_serial == popup->open_serial &&
        g_popup_key_backdrop_revision == backdrop_revision && g_popup_key_level == level &&
        g_popup_key_scale == scale && g_popup_key_light == light && g_popup_key_canvas_w == surface->width &&
        g_popup_key_canvas_h == surface->height && g_popup_key_canvas_pitch == surface->pitch &&
        g_popup_key_canvas_buffer == surface->buffer && g_popup_key_rect.x == popup->x &&
        g_popup_key_rect.y == popup->y && g_popup_key_rect.w == popup->w && g_popup_key_rect.h == popup->h) {
        popup_emit(surface, popup);
        return;
    }
    g_popup_key_valid = false;

    const int margin = gui_scaled_metric(64);
    const Rect requested = {popup->x - margin, popup->y - margin, popup->w + margin * 2, popup->h + margin * 2};
    if (!ensure_surface_capacity(&g_popup_source, requested.w, requested.h) ||
        !ensure_surface_capacity(&g_popup_panel, popup->w, popup->h)) {
        widget_popup_draw(surface, popup);
        return;
    }

    const int canvas_w = static_cast<int>(surface->width);
    const int canvas_h = static_cast<int>(surface->height);
    const uint32_t source_stride = g_popup_source.pitch / 4u;
    const uint32_t canvas_stride = surface->pitch / 4u;
    for (int y = 0; y < requested.h; ++y) {
        const int sy = popup_clamp(requested.y + y, 0, canvas_h - 1);
        const uint32_t *input = &surface->buffer[static_cast<size_t>(sy) * canvas_stride];
        uint32_t *output = &g_popup_source.buffer[static_cast<size_t>(y) * source_stride];
        for (int x = 0; x < requested.w; ++x) {
            const int sx = popup_clamp(requested.x + x, 0, canvas_w - 1);
            output[x] = input[sx];
        }
    }

    const GlassStyle style = gui_optical_glass_style(popup->h, radius, level, light);
    if (!glass_surface(&g_popup_source, &g_popup_panel, style)) {
        widget_popup_draw(surface, popup);
        return;
    }

    g_popup_key_open_serial = popup->open_serial;
    g_popup_key_backdrop_revision = backdrop_revision;
    g_popup_key_level = level;
    g_popup_key_scale = scale;
    g_popup_key_canvas_w = surface->width;
    g_popup_key_canvas_h = surface->height;
    g_popup_key_canvas_pitch = surface->pitch;
    g_popup_key_canvas_buffer = surface->buffer;
    g_popup_key_rect = {popup->x, popup->y, popup->w, popup->h};
    g_popup_key_light = light;
    g_popup_key_valid = true;
    popup_emit(surface, popup);
}
