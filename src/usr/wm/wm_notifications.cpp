#include "wm_damage.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"

NotificationCenterState g_notifications = {};

namespace {

int notification_natural_height(int count)
{
    if (count <= 0)
        return 0;
    const int gap = gui_space_1();
    return gui_card_header_h() + gap + count * notification_pill_h() + (count - 1) * gap;
}

int notification_available_height()
{
    const DirtyRect cc = control_center_bounds();
    const int start_y = cc.y + cc.h + gui_space_1();
    return static_cast<int>(g_screen.height) - gui_scaled_metric(10) - start_y;
}

int notification_visible_count()
{
    if (g_notifications.count <= 0)
        return 0;
    const DirtyRect cc = control_center_bounds();
    if (cc.w < gui_space_1_5() * 2 + gui_scaled_metric(64))
        return 0;
    const int available = notification_available_height();
    int count = g_notifications.count < 3 ? g_notifications.count : 3;
    while (count > 0 && notification_natural_height(count) > available)
        --count;
    return count;
}

uint32_t notification_backdrop_at(int x, int y, int w, int h)
{
    int px = x + w / 2;
    int py = y + h / 2;
    if (px < 0)
        px = 0;
    if (py < 0)
        py = 0;
    if (px >= static_cast<int>(g_backbuffer.width))
        px = static_cast<int>(g_backbuffer.width) - 1;
    if (py >= static_cast<int>(g_backbuffer.height))
        py = static_cast<int>(g_backbuffer.height) - 1;
    if (px < 0 || py < 0)
        return g_gui_style.app_surface;
    return g_backbuffer.buffer[static_cast<size_t>(py) * (g_backbuffer.pitch / 4u) + static_cast<size_t>(px)];
}

// Shared notification card content, used identically by the live toast and the
// notification-center rows.
void draw_notification_card_content(int x, int y, int w, int h, const char *title, const char *message,
                                    const char *trailing)
{
    const uint32_t backdrop = notification_backdrop_at(x, y, w, h);
    const uint32_t primary = gui_glass_text_color(backdrop, false);
    const uint32_t muted = gui_glass_text_color(backdrop, true);
    int icon_size = gui_glyph_std_size() + gui_scaled_metric(4);
    if (icon_size > h - 4)
        icon_size = h - 4;
    if (icon_size < 8)
        return;
    const int icon_x = x + gui_space_1_5();
    const int icon_y = y + (h - icon_size) / 2;
    gui_fill_circle(&g_backbuffer, icon_x + icon_size / 2, icon_y + icon_size / 2, icon_size / 2,
                    g_gui_style.accent_soft);
    int glyph_size = gui_glyph_std_size();
    if (glyph_size > icon_size)
        glyph_size = icon_size;
    gui_draw_glyph(&g_backbuffer, icon_x + (icon_size - glyph_size) / 2, icon_y + (icon_size - glyph_size) / 2,
                   glyph_size, GUI_GLYPH_INFO, g_gui_style.accent);

    const int text_x = icon_x + icon_size + gui_space_1_5();
    const int right_pad = gui_space_1_5();
    const int trailing_w = (trailing && trailing[0]) ? gui_measure_text(gui_font_default(), trailing) : 0;
    const int trailing_gap = trailing_w > 0 ? gui_space_1() : 0;
    int text_w = x + w - right_pad - trailing_w - trailing_gap - text_x;
    if (text_w < 0)
        text_w = 0;
    int message_w = x + w - right_pad - text_x;
    if (message_w < 0)
        message_w = 0;

    const int title_line = gui_font_line_height(gui_font_title());
    const int row_gap = gui_space_0_5();
    const int block_h = title_line + row_gap + gui_line_height();
    const int title_y = y + (h - block_h) / 2;
    if (h >= block_h) {
        gui_draw_text_clipped(&g_backbuffer, gui_font_title(), text_x, title_y, text_w, title, primary, 0);
        gui_draw_text_clipped(&g_backbuffer, gui_font_default(), text_x, title_y + title_line + row_gap, message_w,
                              message, muted, 0);
        if (trailing_w > 0)
            gui_draw_text_clipped(&g_backbuffer, gui_font_default(), x + w - right_pad - trailing_w, title_y,
                                  trailing_w, trailing, muted, 0);
    } else if (h >= title_line) {
        gui_draw_text_clipped(&g_backbuffer, gui_font_title(), text_x, y + (h - title_line) / 2, text_w, title, primary,
                              0);
    }
}

} // namespace

int notification_pill_h(void)
{
    return gui_scaled_metric(60);
}

int notification_center_panel_h(void)
{
    return notification_natural_height(notification_visible_count());
}

DirtyRect notification_center_bounds()
{
    const DirtyRect cc = control_center_bounds();
    return {cc.x, cc.y + cc.h + gui_space_1(), cc.w, notification_center_panel_h()};
}

DirtyRect toast_overlay_bounds()
{
    const int screen_w = static_cast<int>(g_screen.width);
    const int screen_h = static_cast<int>(g_screen.height);
    const int margin = gui_space_2();
    int w = gui_scaled_metric(320);
    const int max_w = screen_w - margin * 2;
    if (w > max_w)
        w = max_w;
    if (w <= 0)
        return {0, 0, 0, 0};
    int h = notification_pill_h();
    const int y = wm_menubar_h() + margin;
    const int available = screen_h - y - margin;
    if (available <= 0)
        return {0, 0, 0, 0};
    if (h > available)
        h = available;
    return {screen_w - w - margin, y, w, h};
}

DirtyRect toast_overlay_damage_bounds()
{
    return wm_overlay_damage_bounds(toast_overlay_bounds());
}

void wm_push_notification(const char *title, const char *message)
{
    const int index = g_notifications.head;
    Notification &notif = g_notifications.history[index];
    strncpy(notif.title, title, sizeof(notif.title) - 1);
    notif.title[sizeof(notif.title) - 1] = '\0';
    strncpy(notif.message, message, sizeof(notif.message) - 1);
    notif.message[sizeof(notif.message) - 1] = '\0';
    notif.timestamp_ticks = get_ticks();
    notif.read = false;
    notif.active_toast = true;

    g_notifications.head = (g_notifications.head + 1) % MAX_NOTIFICATIONS;
    if (g_notifications.count < MAX_NOTIFICATIONS)
        ++g_notifications.count;
    wm_note_backdrop_changed();

    if (g_control_center.open) {
        const DirtyRect damage = control_center_damage_bounds();
        enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
        return;
    }
    const DirtyRect damage = toast_overlay_damage_bounds();
    enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
}

void wm_pump_notification_expiry(void)
{
    if (g_notifications.count == 0 || !g_backbuffer.buffer)
        return;
    const uint64_t now = get_ticks();
    bool expired = false;
    int index = (g_notifications.head - 1 + MAX_NOTIFICATIONS) % MAX_NOTIFICATIONS;
    for (int i = 0; i < g_notifications.count; ++i) {
        Notification &notif = g_notifications.history[index];
        if (notif.active_toast && now - notif.timestamp_ticks > TOAST_DURATION_TICKS) {
            notif.active_toast = false;
            expired = true;
        }
        index = (index - 1 + MAX_NOTIFICATIONS) % MAX_NOTIFICATIONS;
    }
    if (!expired)
        return;
    wm_note_backdrop_changed();
    const DirtyRect damage = g_control_center.open ? control_center_damage_bounds() : toast_overlay_damage_bounds();
    enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
}

bool toast_overlay_active()
{
    if (g_control_center.open)
        return false;
    for (int i = 0; i < g_notifications.count; ++i)
        if (g_notifications.history[i].active_toast)
            return true;
    return false;
}

void draw_toast_overlay_clipped(const DirtyRect &clip)
{
    if (!g_backbuffer.buffer || g_notifications.count == 0 || g_control_center.open)
        return;

    const DirtyRect box = toast_overlay_bounds();
    const DirtyRect damage = wm_overlay_damage_bounds(box);
    if (box.w <= 0 || box.h <= 0 || !rect_intersection(clip, damage, nullptr))
        return;

    const uint64_t now = get_ticks();
    Notification *active_toast = nullptr;
    int index = g_notifications.head - 1;
    if (index < 0)
        index = MAX_NOTIFICATIONS - 1;
    for (int i = 0; i < g_notifications.count; ++i) {
        Notification &notif = g_notifications.history[index];
        if (notif.active_toast) {
            if (now - notif.timestamp_ticks > TOAST_DURATION_TICKS) {
                notif.active_toast = false;
                enqueue_damage_rect(damage.x, damage.y, damage.w, damage.h);
            } else {
                active_toast = &notif;
                break;
            }
        }
        index = (index - 1 + MAX_NOTIFICATIONS) % MAX_NOTIFICATIONS;
    }
    if (!active_toast)
        return;

    const int radius = box.h / 2;
    const uint32_t level = g_control_center.transparency_level;
    if (wm_optical_overlay_begin(&g_backbuffer, box, radius, level)) {
        gui_draw_panel_shadow_clipped(&g_backbuffer, box.x, box.y, box.w, box.h, radius, clip.x, clip.y, clip.w,
                                      clip.h);
        wm_optical_overlay_emit_panel(&g_backbuffer, box, clip);
    } else {
        gui_draw_panel_shadow_clipped(&g_backbuffer, box.x, box.y, box.w, box.h, radius, clip.x, clip.y, clip.w,
                                      clip.h);
        wm_draw_overlay_glass(&g_backbuffer, box, clip, radius, level);
    }
    draw_notification_card_content(box.x, box.y, box.w, box.h, active_toast->title, active_toast->message, nullptr);
}

void draw_notification_center_clipped(const DirtyRect &clip, int start_y)
{
    (void)start_y;
    const int shown = notification_visible_count();
    if (shown <= 0)
        return;
    const DirtyRect box = notification_center_bounds();
    const DirtyRect damage = wm_overlay_damage_bounds(box);
    if (box.w <= 0 || box.h <= 0 || !rect_intersection(clip, damage, nullptr))
        return;

    const uint32_t level = g_control_center.transparency_level;
    const bool optical = wm_optical_overlay_begin(&g_backbuffer, box, 0, level);

    const int header_h = gui_card_header_h();
    const uint32_t header_primary =
        gui_glass_text_color(notification_backdrop_at(box.x, box.y, box.w, header_h), false);
    const uint32_t header_muted = gui_glass_text_color(notification_backdrop_at(box.x, box.y, box.w, header_h), true);
    const int title_y = gui_align_text_y(gui_font_title(), box.y, header_h);
    gui_draw_text_clipped(&g_backbuffer, gui_font_title(), box.x + gui_space_1(), title_y, box.w - gui_space_2(),
                          "Notifications", header_primary, 0);
    const char *recent = "Recent";
    const int recent_w = gui_measure_text(gui_font_default(), recent);
    const int recent_x = box.x + box.w - gui_space_1() - recent_w;
    gui_draw_text_clipped(&g_backbuffer, gui_font_default(), recent_x,
                          gui_align_text_y(gui_font_default(), box.y, header_h), recent_w, recent, header_muted, 0);

    const int card_gap = gui_space_1();
    const int card_h = notification_pill_h();
    int item_y = box.y + header_h + card_gap;
    int index = g_notifications.head - 1;
    if (index < 0)
        index = MAX_NOTIFICATIONS - 1;

    const uint64_t now = get_ticks();
    for (int i = 0; i < shown; ++i) {
        Notification &notif = g_notifications.history[index];
        const DirtyRect card = {box.x, item_y, box.w, card_h};
        const int card_radius = card_h / 2;
        gui_draw_panel_shadow_clipped(&g_backbuffer, card.x, card.y, card.w, card.h, card_radius, clip.x, clip.y,
                                      clip.w, clip.h);
        if (optical) {
            wm_optical_overlay_emit_capsule(&g_backbuffer, box, card, card_radius, clip);
        } else {
            wm_draw_overlay_glass(&g_backbuffer, card, clip, card_radius, level);
        }

        const uint64_t diff = now - notif.timestamp_ticks;
        char time_str[32];
        if (diff < 60000)
            snprintf(time_str, sizeof(time_str), "Now");
        else
            snprintf(time_str, sizeof(time_str), "%u min ago", static_cast<unsigned>(diff / 60000));
        draw_notification_card_content(card.x, card.y, card.w, card.h, notif.title, notif.message, time_str);

        item_y += card_h + card_gap;
        index = (index - 1 + MAX_NOTIFICATIONS) % MAX_NOTIFICATIONS;
    }
}
