#include "wm_damage.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_settings.h"
#include "wm_window.h"

ControlCenterState g_control_center = {false, CONTROL_ITEM_NONE, 75, true, true, true, false, true, 180, false, false};

namespace {

constexpr int CC_BASE_TILE_H = 60;
constexpr int CC_BASE_SLIDER_H = 60;
constexpr int CC_BASE_EDIT_H = 28;

struct ControlLayout
{
    int gap;
    int tile_h;
    int slider_h;
    int edit_h;
};

int cc_pad()
{
    return gui_scaled_metric(12);
}

int cc_gap()
{
    return gui_scaled_metric(12);
}

int cc_tile_h()
{
    return gui_scaled_metric(CC_BASE_TILE_H);
}

int cc_slider_h()
{
    return gui_scaled_metric(CC_BASE_SLIDER_H);
}

int cc_edit_h()
{
    return gui_scaled_metric(CC_BASE_EDIT_H);
}

int cc_media_h()
{
    return cc_tile_h() * 2 + cc_gap();
}

int cc_natural_height()
{
    return cc_tile_h() * 4 + cc_slider_h() * 2 + cc_edit_h() + cc_gap() * 6;
}

ControlLayout cc_layout(const DirtyRect &box)
{
    ControlLayout layout = {cc_gap(), cc_tile_h(), cc_slider_h(), cc_edit_h()};
    const int natural = cc_tile_h() * 4 + cc_slider_h() * 2 + cc_edit_h();
    const int available = box.h - layout.gap * 6;
    if (available < 6) {
        layout.tile_h = 0;
        layout.slider_h = 0;
        layout.edit_h = 0;
    } else if (available < natural) {
        layout.tile_h = cc_tile_h() * available / natural;
        layout.slider_h = cc_slider_h() * available / natural;
        layout.edit_h = cc_edit_h() * available / natural;
        if (layout.tile_h < 1)
            layout.tile_h = 1;
        if (layout.slider_h < 1)
            layout.slider_h = 1;
        if (layout.edit_h < 1)
            layout.edit_h = 1;
    }
    return layout;
}

int cc_display_y(const DirtyRect &box, const ControlLayout &layout)
{
    return box.y + (layout.tile_h + layout.gap) * 4;
}

int cc_sound_y(const DirtyRect &box, const ControlLayout &layout)
{
    return cc_display_y(box, layout) + layout.slider_h + layout.gap;
}

int cc_action_y(const DirtyRect &box, const ControlLayout &layout)
{
    return box.y + box.h - layout.edit_h;
}

DirtyRect control_panel_item_rect_in_box(ControlPanelItem item, const DirtyRect &box)
{
    const ControlLayout layout = cc_layout(box);
    const int column_w = (box.w - layout.gap) / 2;
    const int right_x = box.x + column_w + layout.gap;
    const int media_h = layout.tile_h * 2 + layout.gap;
    const int utility_y = box.y + (layout.tile_h + layout.gap) * 2;
    const int action_row_y = box.y + (layout.tile_h + layout.gap) * 3;

    if (item == CONTROL_ITEM_NETWORK)
        return {box.x, box.y, column_w, layout.tile_h};
    if (item == CONTROL_ITEM_ANIMATIONS)
        return {box.x, box.y + layout.tile_h + layout.gap, column_w, layout.tile_h};
    if (item == CONTROL_ITEM_TRANSPARENCY)
        return {box.x, utility_y, column_w, layout.tile_h};
    if (item == CONTROL_ITEM_MEDIA)
        return {right_x, box.y, box.x + box.w - right_x, media_h};
    if (item == CONTROL_ITEM_DESKTOP_GRID)
        return {right_x, utility_y, layout.tile_h, layout.tile_h};
    if (item == CONTROL_ITEM_CLOCK_SECONDS) {
        const int x = right_x + layout.tile_h + layout.gap;
        return {x, utility_y, layout.tile_h, layout.tile_h};
    }
    if (item == CONTROL_ITEM_STORAGE)
        return {box.x, action_row_y, layout.tile_h, layout.tile_h};
    if (item == CONTROL_ITEM_SETTINGS) {
        const int x = box.x + layout.tile_h + layout.gap;
        return {x, action_row_y, layout.tile_h, layout.tile_h};
    }
    if (item == CONTROL_ITEM_DARK_MODE)
        return {right_x, action_row_y, box.x + box.w - right_x, layout.tile_h};
    if (item == CONTROL_ITEM_DISPLAY)
        return {box.x, cc_display_y(box, layout), box.w, layout.slider_h};
    if (item == CONTROL_ITEM_VOLUME)
        return {box.x, cc_sound_y(box, layout), box.w, layout.slider_h};
    if (item == CONTROL_ITEM_EDIT_CONTROLS) {
        const int edit_w = gui_scaled_metric(110);
        return {box.x + (box.w - edit_w) / 2, cc_action_y(box, layout), edit_w, layout.edit_h};
    }
    return {0, 0, 0, 0};
}

DirtyRect control_slider_track_rect_in_box(ControlPanelItem item, const DirtyRect &box)
{
    const DirtyRect card = control_panel_item_rect_in_box(item, box);
    if (card.w <= 0 || card.h <= 0)
        return {0, 0, 0, 0};
    int track_h = gui_scaled_metric(6);
    if (track_h > card.h)
        track_h = card.h;
    const int bottom = card.h > gui_space_2() ? gui_space_2() : 0;
    const int inset = gui_scaled_metric(42);
    return {card.x + inset, card.y + card.h - bottom - track_h, card.w - inset * 2, track_h};
}

ControlPanelItem control_panel_item_at(int mouse_x, int mouse_y)
{
    const DirtyRect box = control_center_bounds();
    if (!point_in_rect(box, mouse_x, mouse_y))
        return CONTROL_ITEM_NONE;
    static const ControlPanelItem items[] = {
        CONTROL_ITEM_NETWORK,    CONTROL_ITEM_DARK_MODE,    CONTROL_ITEM_DESKTOP_GRID, CONTROL_ITEM_CLOCK_SECONDS,
        CONTROL_ITEM_ANIMATIONS, CONTROL_ITEM_TRANSPARENCY, CONTROL_ITEM_MEDIA,        CONTROL_ITEM_DISPLAY,
        CONTROL_ITEM_VOLUME,     CONTROL_ITEM_STORAGE,      CONTROL_ITEM_SETTINGS,     CONTROL_ITEM_EDIT_CONTROLS,
    };
    for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); ++i)
        if (point_in_rect(control_panel_item_rect_in_box(items[i], box), mouse_x, mouse_y))
            return items[i];
    return CONTROL_ITEM_NONE;
}

DirtyRect control_center_panel_damage_bounds()
{
    return wm_overlay_damage_bounds(control_center_bounds());
}

void damage_control_center_panel()
{
    const DirtyRect damage = control_center_panel_damage_bounds();
    enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
}

void control_text_colors(const DirtyRect &rect, uint32_t &primary, uint32_t &muted)
{
    (void)rect;
    primary = g_gui_style.text;
    muted = g_gui_style.text_muted;
}

const GuiFont *control_fit_font(const GuiFont *base, const char *text, int width)
{
    if (!base || !text || width <= 0)
        return base;
    if (gui_measure_text(base, text) <= width)
        return base;
    int minimum = base->pixel_size - 4;
    if (minimum < 8)
        minimum = 8;
    for (int size = base->pixel_size - 1; size >= minimum; --size) {
        const GuiFont *candidate = gui_font_instance(base, size, nullptr);
        if (candidate && gui_measure_text(candidate, text) <= width)
            return candidate;
    }
    return gui_font_instance(base, minimum, nullptr);
}

void control_draw_text(const GuiFont *font, int x, int y, int w, const char *text, uint32_t color, uint32_t)
{
    font = control_fit_font(font, text, w);
    const uint32_t shadow = gui_theme_is_light() ? 0x40FFFFFFu : 0x70000000u;
    gui_draw_text_clipped(&g_backbuffer, font, x, y + 1, w, text, shadow, 0);
    gui_draw_text_clipped(&g_backbuffer, font, x, y, w, text, color, 0);
}

bool g_control_optical_ready = false;

void draw_control_card_shell(const DirtyRect &rect, bool hovered, const DirtyRect &clip, int preferred_radius = -1)
{
    const int radius = preferred_radius >= 0 ? preferred_radius : rect.h / 2;
    gui_draw_panel_shadow_clipped(&g_backbuffer, rect.x, rect.y, rect.w, rect.h, radius, clip.x, clip.y, clip.w,
                                  clip.h);
    if (g_control_optical_ready) {
        wm_optical_overlay_emit_capsule(&g_backbuffer, control_center_bounds(), rect, radius, clip);
    } else {
        wm_draw_overlay_glass(&g_backbuffer, rect, clip, radius, g_control_center.transparency_level);
    }
    if (hovered)
        gui_draw_rounded_rect(&g_backbuffer, rect.x, rect.y, rect.w, rect.h, radius, g_gui_style.accent);
}

void draw_control_icon_well(int cx, int cy, int diameter, bool on, GuiGlyphKind icon, uint32_t primary)
{
    if (diameter < 8)
        return;
    const int x = cx - diameter / 2;
    const int y = cy - diameter / 2;
    gui_fill_circle(&g_backbuffer, cx, cy, diameter / 2, on ? 0xF2FFFFFFu : gui_subtle_card_wash_color());
    int glyph_size = gui_glyph_std_size();
    if (glyph_size > diameter - 4)
        glyph_size = diameter - 4;
    if (glyph_size >= 8)
        gui_draw_glyph(&g_backbuffer, x + (diameter - glyph_size) / 2, y + (diameter - glyph_size) / 2, glyph_size,
                       icon, on ? g_gui_style.accent : primary);
}

void draw_control_tile(ControlPanelItem item, GuiGlyphKind icon, const char *title, const char *status, bool on,
                       const DirtyRect &clip)
{
    const DirtyRect rect = control_panel_item_rect(item);
    if (rect.w <= 0 || rect.h <= 0)
        return;
    const bool hovered = g_control_center.hovered_item == item;
    draw_control_card_shell(rect, hovered, clip);

    uint32_t primary = 0, muted = 0;
    control_text_colors(rect, primary, muted);
    const bool circular = item == CONTROL_ITEM_DESKTOP_GRID || item == CONTROL_ITEM_CLOCK_SECONDS;
    const int diameter = rect.h > gui_scaled_metric(42) ? gui_scaled_metric(42) : rect.h - 8;
    if (circular) {
        draw_control_icon_well(rect.x + rect.w / 2, rect.y + rect.h / 2, diameter, on, icon, primary);
        return;
    }

    const int cx = rect.x + cc_pad() + diameter / 2;
    draw_control_icon_well(cx, rect.y + rect.h / 2, diameter, on, icon, primary);
    const int text_x = cx + diameter / 2 + gui_space_1();
    const int text_w = rect.x + rect.w - gui_space_1() - text_x;
    if (text_w <= 0)
        return;
    const int line_h = gui_line_height();
    if (rect.h >= line_h * 2 + 6) {
        const int title_y = rect.y + (rect.h - line_h * 2 - gui_scaled_metric(2)) / 2;
        control_draw_text(gui_font_default(), text_x, title_y, text_w, title, primary, 0);
        control_draw_text(gui_font_default(), text_x, title_y + line_h + gui_scaled_metric(2), text_w, status, muted,
                          0);
    } else if (rect.h >= line_h + 2) {
        control_draw_text(gui_font_default(), text_x, rect.y + (rect.h - line_h) / 2, text_w, title, primary, 0);
    }
}

void draw_media_card(const DirtyRect &clip)
{
    const DirtyRect rect = control_panel_item_rect(CONTROL_ITEM_MEDIA);
    if (rect.w <= 0 || rect.h <= 0)
        return;
    draw_control_card_shell(rect, g_control_center.hovered_item == CONTROL_ITEM_MEDIA, clip, gui_scaled_metric(40));
    uint32_t primary = 0, muted = 0;
    control_text_colors(rect, primary, muted);

    const int art = gui_scaled_metric(40);
    const int x = rect.x + cc_pad();
    const int y = rect.y + cc_pad();
    gui_fill_rounded_rect(&g_backbuffer, x, y, art, art, gui_radius_card(), g_gui_style.accent_soft);
    gui_draw_glyph(&g_backbuffer, x + (art - gui_glyph_std_size()) / 2, y + (art - gui_glyph_std_size()) / 2,
                   gui_glyph_std_size(), GUI_GLYPH_MUSIC, g_gui_style.accent);
    const int title_y = y + art + gui_space_0_5();
    control_draw_text(gui_font_title(), x, title_y, rect.w - cc_pad() * 2, "Music", primary, 0);
    const int subtitle_y = title_y + gui_font_line_height(gui_font_title());
    control_draw_text(gui_font_default(), x, subtitle_y, rect.w - cc_pad() * 2, "Open player", muted, 0);
    const int play_size = gui_scaled_metric(16);
    gui_draw_glyph(&g_backbuffer, rect.x + rect.w - cc_pad() - play_size, subtitle_y, play_size, GUI_GLYPH_APP,
                   primary);
}

void draw_slider_card(ControlPanelItem item, GuiGlyphKind icon, const char *title, uint32_t value, uint32_t maximum,
                      const DirtyRect &clip)
{
    const DirtyRect rect = control_panel_item_rect(item);
    if (rect.w <= 0 || rect.h <= 0)
        return;
    draw_control_card_shell(rect, g_control_center.hovered_item == item, clip);
    uint32_t primary = 0, muted = 0;
    control_text_colors(rect, primary, muted);
    (void)muted;

    const int title_x = rect.x + gui_scaled_metric(14);
    control_draw_text(gui_font_title(), title_x, rect.y + gui_space_1_5(), rect.w - gui_scaled_metric(28), title,
                      primary, 0);

    const DirtyRect track = control_slider_track_rect_in_box(item, control_center_bounds());
    if (track.w <= 0 || track.h <= 0)
        return;
    const int glyph_size = gui_glyph_std_size();
    gui_draw_glyph(&g_backbuffer, rect.x + gui_scaled_metric(14), track.y + (track.h - glyph_size) / 2, glyph_size,
                   icon, primary);
    gui_draw_glyph(&g_backbuffer, rect.x + rect.w - gui_scaled_metric(14) - glyph_size,
                   track.y + (track.h - glyph_size) / 2, glyph_size, icon, primary);
    gui_fill_rounded_rect(&g_backbuffer, track.x, track.y, track.w, track.h, track.h / 2, gui_inset_wash_color());
    int fill_w = maximum ? static_cast<int>((static_cast<uint64_t>(value) * track.w + maximum / 2u) / maximum) : 0;
    if (value > 0 && fill_w < track.h)
        fill_w = track.h;
    if (fill_w > track.w)
        fill_w = track.w;
    if (fill_w > 0)
        gui_fill_rounded_rect(&g_backbuffer, track.x, track.y, fill_w, track.h, track.h / 2, g_gui_style.accent);
    int knob_x = track.x + fill_w;
    if (knob_x < track.x + track.h / 2)
        knob_x = track.x + track.h / 2;
    if (knob_x > track.x + track.w - track.h / 2)
        knob_x = track.x + track.w - track.h / 2;
    gui_fill_circle(&g_backbuffer, knob_x, track.y + track.h / 2, track.h, 0xFFFFFFFFu);
}

void draw_control_action(ControlPanelItem item, GuiGlyphKind icon, const DirtyRect &clip)
{
    const DirtyRect rect = control_panel_item_rect(item);
    if (rect.w <= 0 || rect.h <= 0)
        return;
    draw_control_card_shell(rect, g_control_center.hovered_item == item, clip);
    uint32_t primary = 0, muted = 0;
    control_text_colors(rect, primary, muted);
    (void)muted;
    const int diameter = rect.h > gui_scaled_metric(42) ? gui_scaled_metric(42) : rect.h - 8;
    draw_control_icon_well(rect.x + rect.w / 2, rect.y + rect.h / 2, diameter, false, icon, primary);
}

void draw_control_edit(const DirtyRect &clip)
{
    const DirtyRect rect = control_panel_item_rect(CONTROL_ITEM_EDIT_CONTROLS);
    if (rect.w <= 0 || rect.h <= 0)
        return;
    draw_control_card_shell(rect, g_control_center.hovered_item == CONTROL_ITEM_EDIT_CONTROLS, clip);
    uint32_t primary = 0, muted = 0;
    control_text_colors(rect, primary, muted);
    (void)muted;
    const char *label = "Edit Controls";
    const int text_w = gui_measure_text(gui_font_default(), label);
    control_draw_text(gui_font_default(), rect.x + (rect.w - text_w) / 2,
                      gui_align_text_y(gui_font_default(), rect.y, rect.h), text_w, label, primary, 0);
}

void publish_transparency_level(Registry *registry)
{
    if (!registry) {
        persist_wm_settings();
        return;
    }
    registry->transparency_level = g_control_center.transparency_level;
    publish_settings_changed(registry);
    recapture_shell_glass_sources(registry);
}

} // namespace

DirtyRect control_center_bounds()
{
    const int screen_w = static_cast<int>(g_screen.width);
    const int screen_h = static_cast<int>(g_screen.height);
    if (screen_w <= 0 || screen_h <= 0)
        return {0, 0, 0, 0};
    int margin = gui_scaled_metric(10);
    const int margin_limit = screen_w < screen_h ? screen_w / 4 : screen_h / 4;
    if (margin > margin_limit)
        margin = margin_limit;
    int bw = cc_tile_h() * 4 + cc_gap() * 3;
    const int max_w = screen_w - margin * 2;
    if (bw > max_w)
        bw = max_w;
    if (bw <= 0)
        bw = screen_w;
    int x = screen_w - bw - margin;
    if (x < margin)
        x = margin;
    if (x < 0)
        x = 0;

    const int y = wm_menubar_h() + margin;
    const int available = screen_h - y - margin;
    if (available <= 0)
        return {x, y, bw, 0};
    int bh = cc_natural_height();
    if (bh > available)
        bh = available;
    return {x, y, bw, bh};
}

DirtyRect control_center_damage_bounds()
{
    DirtyRect damage = control_center_panel_damage_bounds();
    const DirtyRect notifications = notification_center_bounds();
    if (notifications.w > 0 && notifications.h > 0)
        damage = rect_union(damage, wm_overlay_damage_bounds(notifications));
    return damage;
}

DirtyRect control_panel_item_rect(ControlPanelItem item)
{
    return control_panel_item_rect_in_box(item, control_center_bounds());
}

int control_panel_card_h()
{
    return cc_layout(control_center_bounds()).slider_h;
}

static bool set_control_center_volume_from_x(int mouse_x)
{
    const DirtyRect track = control_slider_track_rect_in_box(CONTROL_ITEM_VOLUME, control_center_bounds());
    if (track.w <= 0)
        return false;
    Rect track_rect = gui_rect_make(track.x, track.y, track.w, track.h);
    const uint32_t next = gui_app_slider_value_from_x(mouse_x, &track_rect, 100);
    if (next == g_control_center.volume)
        return true;
    g_control_center.volume = next;
    Registry *registry = gui_registry();
    if (registry) {
        registry->volume_level = next;
        publish_settings_changed(registry);
    }
    damage_control_center_panel();
    return true;
}

static bool set_control_center_transparency_from_x(int mouse_x)
{
    const DirtyRect track = control_slider_track_rect_in_box(CONTROL_ITEM_DISPLAY, control_center_bounds());
    if (track.w <= 0)
        return false;
    Rect track_rect = gui_rect_make(track.x, track.y, track.w, track.h);
    const uint32_t next = gui_app_slider_value_from_x(mouse_x, &track_rect, 255);
    if (next == g_control_center.transparency_level)
        return true;
    g_control_center.transparency_level = next;
    publish_transparency_level(gui_registry());
    damage_control_center_panel();
    return true;
}

void sync_control_center_state_from_registry(const Registry *registry)
{
    if (!registry)
        return;
    g_control_center.dark_mode = registry->theme_mode != GUI_THEME_LIGHT;
    g_control_center.desktop_grid = (registry->system_flags & SYSTEM_FLAG_SHOW_DESKTOP_GRID) != 0;
    g_control_center.clock_seconds = (registry->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0;
    g_control_center.network_enabled = registry->ethernet_enabled;
    g_control_center.animations_enabled = registry->animations_enabled;
    g_control_center.transparency_level = registry->transparency_level > 255 ? 255 : registry->transparency_level;
    g_control_center.volume = registry->volume_level <= 100 ? registry->volume_level : 100;
}

void toggle_control_center()
{
    if (g_control_center.open) {
        close_control_center();
        return;
    }
    close_index();
    close_context_menu();
    const DirtyRect toast_damage = toast_overlay_damage_bounds();
    enqueue_damage_rect(toast_damage.x, toast_damage.y, toast_damage.w, toast_damage.h);
    sync_control_center_state_from_registry(gui_registry());
    g_control_center.open = true;
    wm_note_backdrop_changed();
    Registry *registry = gui_registry();
    if (registry) {
        registry->cp_open = true;
        asm volatile("sfence" ::: "memory");
    }
    g_control_center.hovered_item = CONTROL_ITEM_NONE;
    g_control_center.volume_dragging = false;
    g_control_center.display_dragging = false;
    const DirtyRect damage = control_center_damage_bounds();
    enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
}

void close_control_center()
{
    if (!g_control_center.open)
        return;
    const DirtyRect damage = control_center_damage_bounds();
    g_control_center.open = false;
    wm_note_backdrop_changed();
    Registry *registry = gui_registry();
    if (registry) {
        registry->cp_open = false;
        asm volatile("sfence" ::: "memory");
    }
    g_control_center.hovered_item = CONTROL_ITEM_NONE;
    g_control_center.volume_dragging = false;
    g_control_center.display_dragging = false;
    enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
    const DirtyRect toast_damage = toast_overlay_damage_bounds();
    enqueue_damage_rect(toast_damage.x, toast_damage.y, toast_damage.w, toast_damage.h);
}

static void set_theme_from_control_panel(Registry *registry, bool dark)
{
    if (!registry)
        return;
    registry->theme_mode = dark ? GUI_THEME_DARK : GUI_THEME_LIGHT;
    g_control_center.dark_mode = dark;
    publish_settings_changed(registry);
    enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
}

static void set_system_flag_from_control_panel(Registry *registry, uint32_t flag, bool enabled)
{
    if (!registry)
        return;
    if (enabled)
        registry->system_flags |= flag;
    else
        registry->system_flags &= ~flag;
    g_system_flags = registry->system_flags;
    sync_control_center_state_from_registry(registry);
    publish_settings_changed(registry);
    enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), wm_menubar_h());
    if (registry->window_count > 1)
        enqueue_damage_rect(registry->windows[1].x, registry->windows[1].y, registry->windows[1].w,
                            registry->windows[1].h);
}

static void publish_control_center_settings(Registry *registry)
{
    if (!registry) {
        persist_wm_settings();
        return;
    }
    registry->ethernet_enabled = g_control_center.network_enabled;
    registry->animations_enabled = g_control_center.animations_enabled;
    registry->transparency_level = g_control_center.transparency_level;
    registry->volume_level = g_control_center.volume;
    publish_settings_changed(registry);
}

bool handle_control_center_pointer_down(Registry *registry, int mouse_x, int mouse_y)
{
    if (!g_control_center.open)
        return false;
    const DirtyRect box = control_center_bounds();
    if (!point_in_rect(box, mouse_x, mouse_y))
        return false;

    const ControlPanelItem hit = control_panel_item_at(mouse_x, mouse_y);
    g_control_center.hovered_item = hit;
    if (hit == CONTROL_ITEM_NETWORK) {
        g_control_center.network_enabled = !g_control_center.network_enabled;
        publish_control_center_settings(registry);
    } else if (hit == CONTROL_ITEM_DARK_MODE) {
        set_theme_from_control_panel(registry, !g_control_center.dark_mode);
    } else if (hit == CONTROL_ITEM_DESKTOP_GRID) {
        set_system_flag_from_control_panel(registry, SYSTEM_FLAG_SHOW_DESKTOP_GRID, !g_control_center.desktop_grid);
    } else if (hit == CONTROL_ITEM_CLOCK_SECONDS) {
        set_system_flag_from_control_panel(registry, SYSTEM_FLAG_CLOCK_SHOW_SECONDS, !g_control_center.clock_seconds);
        persist_wm_settings();
    } else if (hit == CONTROL_ITEM_ANIMATIONS) {
        g_control_center.animations_enabled = !g_control_center.animations_enabled;
        publish_control_center_settings(registry);
    } else if (hit == CONTROL_ITEM_TRANSPARENCY) {
        g_control_center.transparency_level = (g_control_center.transparency_level > 200) ? 180 : 255;
        publish_control_center_settings(registry);
        recapture_shell_glass_sources(registry);
    } else if (hit == CONTROL_ITEM_MEDIA) {
        close_control_center();
        launch_or_focus_app(registry, "Music Player", "/bin/musicplayer.elf");
        return true;
    } else if (hit == CONTROL_ITEM_DISPLAY) {
        g_control_center.display_dragging = true;
        g_control_center.volume_dragging = false;
        set_control_center_transparency_from_x(mouse_x);
    } else if (hit == CONTROL_ITEM_VOLUME) {
        g_control_center.volume_dragging = true;
        g_control_center.display_dragging = false;
        set_control_center_volume_from_x(mouse_x);
    } else if (hit == CONTROL_ITEM_STORAGE) {
        close_control_center();
        open_storage_prompt();
        return true;
    } else if (hit == CONTROL_ITEM_SETTINGS || hit == CONTROL_ITEM_EDIT_CONTROLS) {
        close_control_center();
        launch_or_focus_app(registry, "Settings", "/bin/preferences.elf");
        return true;
    }

    damage_control_center_panel();
    return true;
}

void handle_control_center_pointer_up()
{
    if (!g_control_center.volume_dragging && !g_control_center.display_dragging)
        return;
    g_control_center.volume_dragging = false;
    g_control_center.display_dragging = false;
    persist_wm_settings();
    damage_control_center_panel();
}

void update_control_center_hover(int mouse_x, int mouse_y)
{
    if (!g_control_center.open)
        return;
    const ControlPanelItem hit = control_panel_item_at(mouse_x, mouse_y);
    if (hit == g_control_center.hovered_item)
        return;
    g_control_center.hovered_item = hit;
    damage_control_center_panel();
}

bool update_control_center_drag(int mouse_x, int mouse_y)
{
    (void)mouse_y;
    if (!g_control_center.open)
        return false;
    if (g_control_center.display_dragging)
        return set_control_center_transparency_from_x(mouse_x);
    if (g_control_center.volume_dragging)
        return set_control_center_volume_from_x(mouse_x);
    return false;
}

bool handle_control_center_scroll(Registry *registry, int mouse_x, int mouse_y, int scroll_y)
{
    if (!g_control_center.open || !point_in_rect(control_center_bounds(), mouse_x, mouse_y))
        return false;
    if (control_panel_item_at(mouse_x, mouse_y) == CONTROL_ITEM_VOLUME) {
        const int delta = scroll_y > 0 ? 5 : (scroll_y < 0 ? -5 : 0);
        int next = static_cast<int>(g_control_center.volume) + delta;
        if (next < 0)
            next = 0;
        if (next > 100)
            next = 100;
        if (static_cast<uint32_t>(next) != g_control_center.volume) {
            g_control_center.volume = static_cast<uint32_t>(next);
            publish_control_center_settings(registry);
            damage_control_center_panel();
        }
    }
    return true;
}

void draw_control_center_overlay_clipped(const DirtyRect &clip)
{
    if (!g_control_center.open || !g_backbuffer.buffer)
        return;
    const DirtyRect box = control_center_bounds();
    if (box.w > 0 && box.h > 0 && rect_intersection(clip, wm_overlay_damage_bounds(box), nullptr)) {
        g_control_optical_ready = wm_optical_overlay_begin(&g_backbuffer, box, 0, g_control_center.transparency_level);

        draw_control_tile(CONTROL_ITEM_NETWORK, GUI_GLYPH_NETWORK, "Network",
                          g_control_center.network_enabled ? "Ethernet" : "Disconnected",
                          g_control_center.network_enabled, clip);
        draw_control_tile(CONTROL_ITEM_ANIMATIONS, GUI_GLYPH_ANIMATION, "Motion",
                          g_control_center.animations_enabled ? "On" : "Off", g_control_center.animations_enabled,
                          clip);
        draw_control_tile(CONTROL_ITEM_TRANSPARENCY, GUI_GLYPH_TRANSPARENCY, "Glass",
                          g_control_center.transparency_level < 255 ? "On" : "Off",
                          g_control_center.transparency_level < 255, clip);
        draw_media_card(clip);
        draw_control_tile(CONTROL_ITEM_DARK_MODE, GUI_GLYPH_APPEARANCE, "Dark Mode",
                          g_control_center.dark_mode ? "On" : "Off", g_control_center.dark_mode, clip);
        draw_control_tile(CONTROL_ITEM_DESKTOP_GRID, GUI_GLYPH_GRID, nullptr, nullptr, g_control_center.desktop_grid,
                          clip);
        draw_control_tile(CONTROL_ITEM_CLOCK_SECONDS, GUI_GLYPH_CLOCK, nullptr, nullptr, g_control_center.clock_seconds,
                          clip);
        draw_slider_card(CONTROL_ITEM_DISPLAY, GUI_GLYPH_DISPLAY, "Display",
                         (g_control_center.transparency_level * 100u + 127u) / 255u, 100, clip);
        draw_slider_card(CONTROL_ITEM_VOLUME, GUI_GLYPH_VOLUME, "Sound", g_control_center.volume, 100, clip);
        draw_control_action(CONTROL_ITEM_STORAGE, GUI_GLYPH_STORAGE, clip);
        draw_control_action(CONTROL_ITEM_SETTINGS, GUI_GLYPH_SETTINGS, clip);
        draw_control_edit(clip);
        g_control_optical_ready = false;
    }

    // Notification-only damage (notably a stationary software cursor) must not
    // be hidden behind the Control Center panel's independent clip test.
    const DirtyRect notifications = notification_center_bounds();
    if (notifications.h > 0)
        draw_notification_center_clipped(clip, notifications.y);
}
