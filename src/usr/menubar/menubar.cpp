#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/fs.h>
#include <uapi/gui.h>
#include <uapi/syscalls.h>
#include <uapi/sysinfo.h>
#include <unistd.h>

#include "../libc/syscall.h"
#include "../libgui/gui.h"
#include "../libgui/gui_canvas_utils.h"

bool g_menu_open = false;

static constexpr uint32_t TRANSPARENT_BG = 0x00000000u;
static int g_logo_btn_x = 0, g_logo_btn_w = 0;
static int g_date_btn_x = 0, g_date_btn_w = 0;

static const char *get_month_name(int month)
{
    static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    return (month >= 1 && month <= 12) ? months[month - 1] : "???";
}

// Single source of truth for the clock string: the button-geometry pass and the
// draw pass must measure the exact same text, otherwise the hover/pressed rect
// is mis-sized when seconds are shown.
static bool format_menu_bar_time(const Registry *reg, char *out, size_t out_size)
{
    struct SysTime t;
    if (get_time(&t) != 0 || !out || out_size == 0) {
        if (out && out_size > 0)
            out[0] = '\0';
        return false;
    }
    const char *month_name = get_month_name(t.month);
    if (reg && (reg->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0)
        snprintf(out, out_size, "%s %d  %02d:%02d:%02d", month_name, t.day, t.hour, t.minute, t.second);
    else
        snprintf(out, out_size, "%s %d  %02d:%02d", month_name, t.day, t.hour, t.minute);
    return true;
}

static void reap_exited_children()
{
    int status = 0;
    while (waitpid_nohang(-1, &status) > 0) {
    }
}

static constexpr int LOGO_W = 56;
static constexpr int LOGO_H = 22;
static constexpr int MENU_MIN_W = 220;
static constexpr int MENUBAR_TITLE_MAX_W = 220;

static inline int menubar_h()
{
    return gui_menubar_h();
}
static inline int logo_w()
{
    return gui_scaled_metric(LOGO_W);
}
static inline int logo_h()
{
    return gui_scaled_metric(LOGO_H);
}
static inline int logo_x()
{
    return gui_space_1();
}
static inline int logo_y()
{
    return (menubar_h() - logo_h()) / 2;
}
// Horizontal padding inside menubar buttons (logo, date, app menus).
static inline int menubar_button_pad()
{
    return gui_space_1();
}
static inline int menu_x()
{
    return gui_space_1();
}
static inline int menu_gap()
{
    // Flush attachment: the dropdown hangs directly off the bar, so the
    // shadow wraps sides and bottom only — no gap, no top shadow.
    return 0;
}
static inline int menu_y()
{
    return menubar_h() + menu_gap();
}
static inline int menu_total_h()
{
    return gui_system_menubar_canvas_h();
}
static inline int menubar_title_max_w()
{
    return gui_scaled_metric(MENUBAR_TITLE_MAX_W);
}
// Uniform breathing room between strip groups (logo -> title -> app menus).
static inline int menubar_strip_gap()
{
    return gui_space_1_5();
}
// Right edge of the uniOS logo button; matches g_logo_btn_x + g_logo_btn_w
// (logo text + horizontal padding) without depending on draw-time state.
static inline int logo_button_end_x()
{
    return logo_x() + gui_measure_text(gui_font_title(), "uniOS") + menubar_button_pad() * 2;
}

// The bar is transparent, so its labels sit straight on the wallpaper and
// take their colour from it rather than from the theme. That is what keeps
// them readable over any picture: light text over a dark strip, dark text
// over a bright one.
static constexpr uint8_t MENUBAR_DARK_TEXT_MIN_LUMA = 160;
static constexpr uint32_t MENUBAR_LIGHT_TEXT_COLOR = 0xFFFFFFFFu;
static constexpr uint32_t MENUBAR_DARK_TEXT_COLOR = 0xFF1C1C1Eu;

static inline bool menubar_text_is_light(const Registry *reg)
{
    return !reg || reg->mb_backdrop_luma < MENUBAR_DARK_TEXT_MIN_LUMA;
}

// Light text carries two stacked shadows: a tight core that keeps thin
// strokes from washing out and a wide, faint bloom that settles the whole
// label against busy backgrounds. Dark text is only used over a bright
// strip, where it needs none; a light shadow there just reads as a smudge.
static constexpr int MENUBAR_SHADOW_CORE_RADIUS = 1;
static constexpr int MENUBAR_SHADOW_BLOOM_RADIUS = 5;

// How far the bloom reaches past the ink: the halo is 3 * radius pixels.
static inline int menubar_text_shadow_spread()
{
    return MENUBAR_SHADOW_BLOOM_RADIUS * 3;
}

static void draw_menubar_text_shadow(Surface *canvas, const GuiFont *font, int32_t x, int32_t y, int32_t max_width,
                                     const char *text, bool light_text)
{
    if (!light_text)
        return;

    // The shadows are limited to the bar's rows: the canvas continues
    // downward for dropdown menus, but only the bar is on screen while no
    // menu is open, and the halo fades out over the bar's last rows.
    Surface bar = *canvas;
    bar.height = static_cast<uint32_t>(menubar_h());
    const int drop = gui_scaled_metric(1);
    gui_draw_text_shadow(&bar, font, x, y + drop, max_width, text, 0x4D000000u, MENUBAR_SHADOW_BLOOM_RADIUS);
    gui_draw_text_shadow(&bar, font, x, y + drop, max_width, text, 0x73000000u, MENUBAR_SHADOW_CORE_RADIUS);
}

static void draw_menubar_text(Surface *canvas, const GuiFont *font, int32_t x, int32_t y, const char *text, uint32_t fg,
                              bool light_text)
{
    draw_menubar_text_shadow(canvas, font, x, y, 0, text, light_text);
    gui_draw_text(canvas, font, x, y, text, fg, TRANSPARENT_BG);
}

static void draw_menubar_text_clipped(Surface *canvas, const GuiFont *font, int32_t x, int32_t y, int32_t max_width,
                                      const char *text, uint32_t fg, bool light_text)
{
    draw_menubar_text_shadow(canvas, font, x, y, max_width, text, light_text);
    gui_draw_text_clipped(canvas, font, x, y, max_width, text, fg, TRANSPARENT_BG);
}

static Rect menubar_focus_dirty_rect(uint32_t screen_w)
{
    int left = logo_button_end_x() - menubar_text_shadow_spread();
    int right = (int)screen_w - gui_scaled_metric(220) - gui_scaled_metric(24) + menubar_text_shadow_spread();
    if (right < left)
        right = left;
    return {left, 0, right - left, menubar_h()};
}

struct FocusedWindowInfo
{
    int slot;
    uint32_t flags;
    uint32_t state;
    char title[64];
    bool valid;
};

struct SystemMenuModel
{
    GuiMenuItem items[9];
    char close_item[96];
    char mini_item[96];
    char max_item[96];
    int count;
    int width;
    int height;
};

static void clear_rect(Surface *canvas, const Rect &r)
{
    gui_fill_rect(canvas, r.x, r.y, r.w, r.h, 0x00000000);
}

static void submit_damage(WindowEntry &entry, const Rect &r)
{
    Rect clipped = r;
    int damage_w = entry.buffer_w > 0 ? entry.buffer_w : entry.w;
    int damage_h = entry.buffer_h > 0 ? entry.buffer_h : entry.h;
    if (!gui_clamp_rect_to_canvas(&clipped, damage_w, damage_h))
        return;
    damage_push(&entry.damage, clipped.x, clipped.y, clipped.w, clipped.h);
}

static int pointer_local_x(Registry *reg)
{
    return (int)reg->mouse_x - reg->windows[0].x;
}
static int pointer_local_y(Registry *reg)
{
    return (int)reg->mouse_y - reg->windows[0].y;
}
static int click_local_x(Registry *reg)
{
    return (int)reg->mb_click_x - reg->windows[0].x;
}
static int click_local_y(Registry *reg)
{
    return (int)reg->mb_click_y - reg->windows[0].y;
}

static bool window_entry_present(const WindowEntry *entry)
{
    if (!entry)
        return false;
    if (!entry->ready || !gui_shm_id_is_valid(entry->shm_id) || entry->owner_pid == 0)
        return false;
    return true;
}

static bool window_entry_usable(const WindowEntry *entry)
{
    return window_entry_present(entry) && entry->state != WIN_HIDDEN;
}

static bool window_entry_title_equals(const WindowEntry *entry, const char *title)
{
    return entry && gui_window_title_matches(entry->title, title);
}

static WindowEntry *window_entry_by_slot(Registry *reg, int slot, bool allow_hidden = false)
{
    if (!reg || slot < 2 || slot >= (int)reg->window_count || slot >= MAX_WINDOWS)
        return nullptr;
    WindowEntry *entry = &reg->windows[slot];
    if (allow_hidden ? !window_entry_present(entry) : !window_entry_usable(entry))
        return nullptr;
    return entry;
}

static bool snapshot_focused_window(Registry *reg, FocusedWindowInfo *out)
{
    if (!out)
        return false;
    out->slot = -1;
    out->state = 0xFFFFFFFFu;
    out->title[0] = '\0';
    out->valid = false;
    if (!reg)
        return false;

    int slot = reg->focused_window;
    WindowEntry *entry = window_entry_by_slot(reg, slot);
    if (!entry)
        return false;

    out->slot = slot;
    out->flags = entry->flags;
    out->state = entry->state;
    strncpy(out->title, entry->title, sizeof(out->title) - 1);
    out->title[sizeof(out->title) - 1] = '\0';
    out->valid = true;
    return true;
}

static SystemMenuModel build_system_menu_model(Registry *reg)
{
    SystemMenuModel model = {};
    FocusedWindowInfo focus = {};
    snapshot_focused_window(reg, &focus);

    if (focus.valid) {
        snprintf(model.close_item, sizeof(model.close_item), "Close %s", focus.title);
        snprintf(model.mini_item, sizeof(model.mini_item), "Minimize %s", focus.title);
        snprintf(model.max_item, sizeof(model.max_item), "%s %s", focus.state == WIN_MAXIMIZED ? "Restore" : "Maximize",
                 focus.title);
    } else {
        snprintf(model.close_item, sizeof(model.close_item), "No Active Window");
        snprintf(model.mini_item, sizeof(model.mini_item), "No Active Window");
        snprintf(model.max_item, sizeof(model.max_item), "No Active Window");
    }

    auto push = [&](const char *label, bool enabled, bool separator) {
        if (model.count >= (int)(sizeof(model.items) / sizeof(model.items[0])))
            return;
        model.items[model.count++] = {label, enabled, separator};
    };

    push("Settings", true, false);
    push(nullptr, false, true);
    push(model.close_item, focus.valid && gui_window_can_close(focus.flags), false);
    push(model.mini_item, focus.valid && gui_window_can_minimize(focus.flags), false);
    push(model.max_item, focus.valid && (focus.state == WIN_MAXIMIZED || gui_window_can_maximize(focus.flags)), false);
    push(nullptr, false, true);
    push("Restart", true, false);
    push("Shut Down", true, false);

    model.width = gui_popup_menu_width(model.items, model.count, gui_scaled_metric(MENU_MIN_W));
    model.height = gui_popup_menu_height(model.items, model.count);
    return model;
}

static void request_window_action(Registry *reg, int slot, int action)
{
    WindowEntry *entry = window_entry_by_slot(reg, slot, true);
    if (!entry)
        return;

    if (action == 0) {
        if (!gui_window_can_close(entry->flags))
            return;
        entry->request_close = true;
    } else if (action == 1) {
        if (!gui_window_can_minimize(entry->flags))
            return;
        entry->request_minimize = true;
    } else if (action == 2) {
        if (entry->state == WIN_MAXIMIZED) {
            entry->request_restore = true;
        } else {
            if (!gui_window_can_maximize(entry->flags))
                return;
            entry->request_maximize = true;
        }
    }
    asm volatile("sfence" ::: "memory");
}

static WindowEntry *find_window_by_title(Registry *reg, const char *title)
{
    uint32_t count = reg->window_count;
    if (count > MAX_WINDOWS)
        count = MAX_WINDOWS;

    WindowEntry *first_hidden_match = nullptr;
    for (uint32_t i = 2; i < count; i++) {
        WindowEntry *entry = &reg->windows[i];
        if (!window_entry_present(entry))
            continue;
        if (!window_entry_title_equals(entry, title))
            continue;
        if (entry->state != WIN_HIDDEN)
            return entry;
        if (!first_hidden_match)
            first_hidden_match = entry;
    }
    return first_hidden_match;
}

static void launch_about(Registry *reg)
{
    // About lives in the Settings app: focus an existing window and switch it
    // to the About section, or launch a fresh one via the open-request slot.
    WindowEntry *entry = find_window_by_title(reg, "Settings");
    if (entry) {
        if (entry->state == WIN_MINIMIZED || entry->state == WIN_HIDDEN)
            entry->request_restore = true;
        entry->request_focus = true;
        entry->menu_command_id = MENU_CMD_PREFERENCES_ABOUT;
        asm volatile("sfence" ::: "memory");
        __sync_add_and_fetch(&entry->menu_command_seq, 1u);
        return;
    }
    int pid = fork();
    if (pid == 0) {
        execl("/bin/preferences.elf", "preferences", "about", static_cast<char *>(nullptr));
        exit(127);
    }
}

static void launch_preferences(Registry *reg)
{
    WindowEntry *entry = find_window_by_title(reg, "Settings");
    if (entry) {
        if (entry->state == WIN_MINIMIZED || entry->state == WIN_HIDDEN)
            entry->request_restore = true;
        entry->request_focus = true;
        asm volatile("sfence" ::: "memory");
        return;
    }
    int pid = fork();
    if (pid == 0) {
        execl("/bin/preferences.elf", "preferences", static_cast<char *>(nullptr));
        exit(127);
    }
}

// App menus: the focused app publishes a MenuModel into the registry; the
// menubar renders it, appends the composed Window menu, and dispatches item
// commands back through the window's WindowEntry.
#define MENUBAR_WINOP_MINIMIZE 0xE001u
#define MENUBAR_WINOP_MAXRESTORE 0xE002u
#define MENUBAR_WINOP_CLOSE 0xE003u
#define MENUBAR_WINLIST_BASE 0x10000u
#define MENUBAR_WINLIST_MAX 8
#define MENUBAR_DROPDOWN_MAX_ROWS (MENU_MAX_ITEMS + 1 + MENUBAR_WINLIST_MAX)

static MenuModel g_model_snapshot = {};
static uint32_t g_model_seq = 0;
static bool g_model_valid = false;
static int g_open_app_menu = -1;
static int g_app_menu_btn_count = 0;
static int g_app_menu_btn_x[MENU_MAX_MENUS + 1];
static int g_app_menu_btn_w[MENU_MAX_MENUS + 1];

struct AppMenuDropdown
{
    char labels[MENUBAR_DROPDOWN_MAX_ROWS][MENU_LABEL_MAX];
    char accels[MENUBAR_DROPDOWN_MAX_ROWS][MENU_ACCEL_MAX];
    const char *accel_ptrs[MENUBAR_DROPDOWN_MAX_ROWS];
    GuiMenuItem items[MENUBAR_DROPDOWN_MAX_ROWS];
    bool checked[MENUBAR_DROPDOWN_MAX_ROWS];
    uint32_t cmds[MENUBAR_DROPDOWN_MAX_ROWS];
    int count;
    int width;
    int height;
};

struct ComposedAppMenus
{
    bool valid;
    int count;
    char names[MENU_MAX_MENUS + 1][8];
    AppMenuDropdown menus[MENU_MAX_MENUS + 1];
};

static ComposedAppMenus g_composed = {};

static bool update_model_snapshot(Registry *reg, uint32_t focused_pid)
{
    MenuModel *src = &reg->menu_model;
    bool valid = false;
    uint32_t seq1 = src->seq;
    if ((seq1 & 1u) == 0u && focused_pid != 0 && src->owner_pid == focused_pid) {
        memcpy(&g_model_snapshot, (const void *)src, sizeof(g_model_snapshot));
        asm volatile("sfence" ::: "memory");
        if (src->seq == seq1)
            valid = true;
    }
    bool changed = (valid != g_model_valid) || (valid && seq1 != g_model_seq);
    g_model_valid = valid;
    g_model_seq = valid ? seq1 : 0u;
    if (!valid && g_open_app_menu >= 0) {
        g_open_app_menu = -1;
        changed = true;
    }
    return changed;
}

static void dropdown_push_item(AppMenuDropdown &d, const char *label, uint32_t cmd, bool enabled, bool checked,
                               const char *accel)
{
    if (d.count >= MENUBAR_DROPDOWN_MAX_ROWS)
        return;
    int i = d.count++;
    d.labels[i][0] = '\0';
    d.accels[i][0] = '\0';
    d.accel_ptrs[i] = d.accels[i];
    if (label) {
        strncpy(d.labels[i], label, MENU_LABEL_MAX - 1);
        d.labels[i][MENU_LABEL_MAX - 1] = '\0';
    }
    if (accel) {
        strncpy(d.accels[i], accel, MENU_ACCEL_MAX - 1);
        d.accels[i][MENU_ACCEL_MAX - 1] = '\0';
    }
    d.items[i] = {d.labels[i], enabled, label == nullptr || label[0] == '\0'};
    d.checked[i] = checked;
    d.cmds[i] = cmd;
}

static void dropdown_finish(AppMenuDropdown &d)
{
    d.width = gui_popup_menu_width(d.items, d.count, gui_scaled_metric(MENU_MIN_W));
    d.height = gui_popup_menu_height(d.items, d.count);
}

static ComposedAppMenus &compose_app_menus(Registry *reg)
{
    g_composed = {};
    g_composed.valid = g_model_valid;
    if (!g_composed.valid) {
        g_app_menu_btn_count = 0;
        return g_composed;
    }

    for (uint32_t m = 0; m < g_model_snapshot.menu_count && m < MENU_MAX_MENUS; m++) {
        const MenuDef &src = g_model_snapshot.menus[m];
        strncpy(g_composed.names[g_composed.count], src.name, sizeof(g_composed.names[0]) - 1);
        g_composed.names[g_composed.count][sizeof(g_composed.names[0]) - 1] = '\0';
        AppMenuDropdown &d = g_composed.menus[g_composed.count];
        for (uint32_t it = 0; it < src.count && it < MENU_MAX_ITEMS; it++) {
            const MenuItem &mi = src.items[it];
            if (mi.label[0] == '\0' || mi.id == 0) {
                dropdown_push_item(d, nullptr, 0, false, false, nullptr);
                continue;
            }
            dropdown_push_item(d, mi.label, mi.id, (mi.flags & MENU_FLAG_DISABLED) == 0,
                               (mi.flags & MENU_FLAG_CHECKED) != 0, mi.accel);
        }
        dropdown_finish(d);
        g_composed.count++;
    }

    FocusedWindowInfo focus = {};
    snapshot_focused_window(reg, &focus);
    strncpy(g_composed.names[g_composed.count], "Window", sizeof(g_composed.names[0]) - 1);
    AppMenuDropdown &d = g_composed.menus[g_composed.count];
    dropdown_push_item(d, "Minimize", MENUBAR_WINOP_MINIMIZE, focus.valid && gui_window_can_minimize(focus.flags),
                       false, nullptr);
    dropdown_push_item(d, focus.state == WIN_MAXIMIZED ? "Restore" : "Maximize", MENUBAR_WINOP_MAXRESTORE,
                       focus.valid && (focus.state == WIN_MAXIMIZED || gui_window_can_maximize(focus.flags)), false,
                       nullptr);
    dropdown_push_item(d, "Close", MENUBAR_WINOP_CLOSE, focus.valid && gui_window_can_close(focus.flags), false,
                       nullptr);
    dropdown_push_item(d, nullptr, 0, false, false, nullptr);
    uint32_t win_count = reg->window_count;
    if (win_count > MAX_WINDOWS)
        win_count = MAX_WINDOWS;
    int listed = 0;
    for (uint32_t slot = 2; slot < win_count && listed < MENUBAR_WINLIST_MAX; slot++) {
        WindowEntry *entry = &reg->windows[slot];
        if (!window_entry_present(entry) || entry->state == WIN_HIDDEN)
            continue;
        dropdown_push_item(d, entry->title, MENUBAR_WINLIST_BASE + slot, true, (int)slot == focus.slot, nullptr);
        listed++;
    }
    dropdown_finish(d);
    g_composed.count++;

    int x = logo_button_end_x() + menubar_strip_gap();
    if (focus.valid) {
        int title_w = gui_measure_text(gui_font_title(), focus.title);
        if (title_w > menubar_title_max_w())
            title_w = menubar_title_max_w();
        x += title_w + menubar_strip_gap();
    }
    const GuiFont *menu_font = gui_font_default();
    int pad = gui_scaled_metric(10);
    for (int j = 0; j < g_composed.count; j++) {
        int text_w = gui_measure_text(menu_font, g_composed.names[j]);
        g_app_menu_btn_x[j] = x;
        g_app_menu_btn_w[j] = text_w + pad * 2;
        x += g_app_menu_btn_w[j] + gui_scaled_metric(2);
    }
    g_app_menu_btn_count = g_composed.count;
    return g_composed;
}

static void handle_app_menu_command(Registry *reg, uint32_t cmd)
{
    if (!reg || cmd == 0)
        return;
    if (cmd >= MENUBAR_WINLIST_BASE) {
        WindowEntry *entry = window_entry_by_slot(reg, (int)(cmd - MENUBAR_WINLIST_BASE), true);
        if (entry) {
            if (entry->state == WIN_MINIMIZED || entry->state == WIN_HIDDEN)
                entry->request_restore = true;
            entry->request_focus = true;
            asm volatile("sfence" ::: "memory");
        }
        return;
    }
    if (cmd == MENUBAR_WINOP_MINIMIZE || cmd == MENUBAR_WINOP_MAXRESTORE || cmd == MENUBAR_WINOP_CLOSE) {
        FocusedWindowInfo focus = {};
        snapshot_focused_window(reg, &focus);
        if (!focus.valid)
            return;
        if (cmd == MENUBAR_WINOP_MINIMIZE)
            request_window_action(reg, focus.slot, 1);
        else if (cmd == MENUBAR_WINOP_MAXRESTORE)
            request_window_action(reg, focus.slot, 2);
        else
            request_window_action(reg, focus.slot, 0);
        return;
    }
    if (cmd >= MENU_CMD_RESERVED_BASE) {
        if (cmd == MENU_CMD_ABOUT_UNIOS)
            launch_about(reg);
        return;
    }
    WindowEntry *entry = window_entry_by_slot(reg, reg->focused_window);
    if (!entry)
        return;
    entry->menu_command_id = cmd;
    asm volatile("sfence" ::: "memory");
    __sync_add_and_fetch(&entry->menu_command_seq, 1u);
}

static int app_menu_button_at(int mx, int my)
{
    if (my < logo_y() || my >= logo_y() + logo_h())
        return -1;
    for (int j = 0; j < g_app_menu_btn_count; j++) {
        if (mx >= g_app_menu_btn_x[j] && mx < g_app_menu_btn_x[j] + g_app_menu_btn_w[j])
            return j;
    }
    return -1;
}

static void request_system_power_action(Registry *reg, int syscall_number)
{
    if (reg) {
        g_menu_open = false;
        g_open_app_menu = -1;
        reg->mb_clicked = false;
        reg->mb_menu_dismiss_requested = false;
        asm volatile("sfence" ::: "memory");
    }
    syscall0(syscall_number);
}

// A dropdown's damage must cover the whole shadow rim or the partial-redraw
// clear/copy paths leave the rim stale on the shared canvas.
static Rect menubar_menu_shadow_rect(const Rect &menu_rect)
{
    int pad = gui_panel_shadow_pad();
    return Rect{menu_rect.x - pad, menu_rect.y - pad, menu_rect.w + pad * 2, menu_rect.h + pad * 2};
}

static void publish_dropdown_rect(Registry *reg, const Rect &rect)
{
    if (!reg)
        return;
    if (reg->mb_dropdown_x == rect.x && reg->mb_dropdown_y == rect.y && reg->mb_dropdown_w == rect.w &&
        reg->mb_dropdown_h == rect.h) {
        return;
    }
    reg->mb_dropdown_seq++;
    asm volatile("sfence" ::: "memory");
    reg->mb_dropdown_x = rect.x;
    reg->mb_dropdown_y = rect.y;
    reg->mb_dropdown_w = rect.w;
    reg->mb_dropdown_h = rect.h;
    asm volatile("sfence" ::: "memory");
    reg->mb_dropdown_seq++;
    asm volatile("sfence" ::: "memory");
}

static void menubar_menu_clip(int menu_y0, const Rect &dirty, int32_t *cx, int32_t *cy, int32_t *cw, int32_t *ch,
                              const Surface *canvas)
{
    *cx = 0;
    *cy = menu_y0;
    *cw = (int32_t)canvas->width;
    *ch = (int32_t)canvas->height - menu_y0;
    int32_t ix = 0, iy = 0, iw = 0, ih = 0;
    if (gui_intersect_rect(*cx, *cy, *cw, *ch, dirty.x, dirty.y, dirty.w, dirty.h, &ix, &iy, &iw, &ih)) {
        *cx = ix;
        *cy = iy;
        *cw = iw;
        *ch = ih;
    } else {
        *cw = 0;
        *ch = 0;
    }
}

void draw_menu(Surface *canvas, Registry *reg, int mx, int my, const Rect &dirty)
{
    SystemMenuModel model = build_system_menu_model(reg);
    int menu_x0 = menu_x();
    int menu_y0 = menu_y();
    publish_dropdown_rect(reg, {menu_x0, menu_y0, model.width, model.height});
    int hovered_index = gui_popup_menu_hit_test(model.items, model.count, menu_x0, menu_y0, model.width, mx, my);
    int32_t cx, cy, cw, ch;
    menubar_menu_clip(menu_y0, dirty, &cx, &cy, &cw, &ch, canvas);
    if (cw > 0 && ch > 0)
        gui_draw_popup_menu_material_clipped(canvas, menu_x0, menu_y0, model.width, model.items, model.count,
                                             hovered_index, nullptr, nullptr, GUI_POPUP_MENU_CONTENTS, nullptr, cx, cy,
                                             cw, ch);
}

void draw_menubar(Surface *canvas, Registry *reg, const Rect &dirty)
{
    int bar_h = menubar_h();
    const GuiFont *app_font = gui_font_title();
    const GuiFont *menu_font = gui_font_default();

    // The menubar is a transparent overlay: it draws only its content, so the
    // wallpaper or the focused window stays visible behind the labels. No
    // background, no rim. The dock below is the only shell surface using Glass.
    // Labels and hover washes follow the wallpaper strip, not the theme.
    bool light_text = menubar_text_is_light(reg);
    uint32_t hover_fill = light_text ? 0x22FFFFFFu : 0x1E000000u;

    int app_text_y = gui_align_text_y(app_font, 0, bar_h);
    int menu_text_y = gui_align_text_y(menu_font, 0, bar_h);
    uint32_t text_color = light_text ? MENUBAR_LIGHT_TEXT_COLOR : MENUBAR_DARK_TEXT_COLOR;

    bool logo_hot = false;
    bool date_hot = false;
    if (reg) {
        const int padding = menubar_button_pad();
        int logo_text_w = gui_measure_text(app_font, "uniOS");
        g_logo_btn_w = logo_text_w + padding * 2;
        g_logo_btn_x = logo_x();

        char time_str[64];
        int date_text_w = 0;
        if (format_menu_bar_time(reg, time_str, sizeof(time_str)))
            date_text_w = gui_measure_text(menu_font, time_str);
        g_date_btn_w = date_text_w + padding * 2;
        g_date_btn_x = (int)canvas->width - g_date_btn_w - logo_x();
        // Publish the live button rect so the WM's control-center click fast
        // path matches the drawn button edge-for-edge.
        reg->mb_cc_zone_x = g_date_btn_x;

        int mx = pointer_local_x(reg);
        int my = pointer_local_y(reg);
        logo_hot = g_menu_open || (mx >= g_logo_btn_x && mx < g_logo_btn_x + g_logo_btn_w && my >= logo_y() &&
                                   my < logo_y() + logo_h());
        date_hot = reg->cp_open || (mx >= g_date_btn_x && mx < g_date_btn_x + g_date_btn_w && my >= logo_y() &&
                                    my < logo_y() + logo_h());
    }
    if (!g_menu_open && g_open_app_menu < 0)
        publish_dropdown_rect(reg, {});
    if (logo_hot) {
        gui_fill_rounded_rect(canvas, g_logo_btn_x, logo_y(), g_logo_btn_w, logo_h(), gui_radius_sm(), hover_fill);
    }
    if (date_hot) {
        gui_fill_rounded_rect(canvas, g_date_btn_x, logo_y(), g_date_btn_w, logo_h(), gui_radius_sm(), hover_fill);
    }
    int center_x = gui_align_text_x_center(app_font, g_logo_btn_x, g_logo_btn_w, "uniOS");
    draw_menubar_text_clipped(canvas, app_font, center_x, app_text_y, g_logo_btn_w, "uniOS", text_color, light_text);

    int x = logo_button_end_x() + menubar_strip_gap();
    FocusedWindowInfo focus = {};
    if (snapshot_focused_window(reg, &focus)) {
        int title_w = gui_measure_text(app_font, focus.title);
        if (title_w > menubar_title_max_w())
            title_w = menubar_title_max_w();
        draw_menubar_text_clipped(canvas, app_font, x, app_text_y, menubar_title_max_w(), focus.title, text_color,
                                  light_text);
        x += title_w + menubar_strip_gap();
    }

    if (reg && g_model_valid) {
        ComposedAppMenus &cm = compose_app_menus(reg);
        if (cm.valid && cm.count > 0) {
            int mx = pointer_local_x(reg);
            int my = pointer_local_y(reg);
            for (int j = 0; j < cm.count; j++) {
                int bx = g_app_menu_btn_x[j];
                int bw = g_app_menu_btn_w[j];
                bool hot =
                    (g_open_app_menu == j) || (mx >= bx && mx < bx + bw && my >= logo_y() && my < logo_y() + logo_h());
                if (hot)
                    gui_fill_rounded_rect(canvas, bx, logo_y(), bw, logo_h(), gui_radius_sm(), hover_fill);
                draw_menubar_text_clipped(canvas, menu_font, gui_align_text_x_center(menu_font, bx, bw, cm.names[j]),
                                          menu_text_y, bw, cm.names[j], text_color, light_text);
            }
        }
    }
    (void)x;

    char time_str[64];
    if (format_menu_bar_time(reg, time_str, sizeof(time_str))) {
        int time_x = gui_align_text_x_center(menu_font, g_date_btn_x, g_date_btn_w, time_str);
        draw_menubar_text(canvas, menu_font, time_x, menu_text_y, time_str, text_color, light_text);
    }

    if (g_menu_open)
        draw_menu(canvas, reg, pointer_local_x(reg), pointer_local_y(reg), dirty);
    else if (g_open_app_menu >= 0) {
        ComposedAppMenus &cm = compose_app_menus(reg);
        if (cm.valid && g_open_app_menu < cm.count) {
            AppMenuDropdown &d = cm.menus[g_open_app_menu];
            int bx = g_app_menu_btn_x[g_open_app_menu];
            int hovered = gui_popup_menu_hit_test(d.items, d.count, bx, menu_y(), d.width, pointer_local_x(reg),
                                                  pointer_local_y(reg));
            publish_dropdown_rect(reg, {bx, menu_y(), d.width, d.height});
            int32_t cx, cy, cw, ch;
            menubar_menu_clip(menu_y(), dirty, &cx, &cy, &cw, &ch, canvas);
            if (cw > 0 && ch > 0)
                gui_draw_popup_menu_material_clipped(canvas, bx, menu_y(), d.width, d.items, d.count, hovered,
                                                     d.accel_ptrs, d.checked, GUI_POPUP_MENU_CONTENTS, nullptr, cx, cy,
                                                     cw, ch);
        }
    }
    if (!g_menu_open && g_open_app_menu >= 0) {
        ComposedAppMenus &cm = compose_app_menus(reg);
        if (!cm.valid || g_open_app_menu >= cm.count)
            publish_dropdown_rect(reg, {});
    }
}

int get_hovered_item(Registry *reg)
{
    int mx = pointer_local_x(reg);
    int my = pointer_local_y(reg);

    if (g_menu_open) {
        SystemMenuModel model = build_system_menu_model(reg);
        return gui_popup_menu_hit_test(model.items, model.count, menu_x(), menu_y(), model.width, mx, my);
    }
    if (g_open_app_menu >= 0) {
        ComposedAppMenus &cm = compose_app_menus(reg);
        if (cm.valid && g_open_app_menu < cm.count) {
            AppMenuDropdown &d = cm.menus[g_open_app_menu];
            return gui_popup_menu_hit_test(d.items, d.count, g_app_menu_btn_x[g_open_app_menu], menu_y(), d.width, mx,
                                           my);
        }
        return -1;
    }
    if (mx >= g_logo_btn_x && mx < g_logo_btn_x + g_logo_btn_w && my >= logo_y() && my < logo_y() + logo_h()) {
        return 99; // uniOS Logo
    }
    if (mx >= g_date_btn_x && mx < g_date_btn_x + g_date_btn_w && my >= logo_y() && my < logo_y() + logo_h()) {
        return 100; // Date/Control Panel button
    }
    int button = app_menu_button_at(mx, my);
    if (button >= 0)
        return 200 + button;
    return -1;
}

static Rect hover_item_rect(int item)
{
    if (item == 99)
        return {g_logo_btn_x, logo_y(), g_logo_btn_w, logo_h()};
    if (item == 100)
        return {g_date_btn_x, logo_y(), g_date_btn_w, logo_h()};
    if (item >= 200 && item - 200 < g_app_menu_btn_count) {
        int j = item - 200;
        return {g_app_menu_btn_x[j], logo_y(), g_app_menu_btn_w[j], logo_h()};
    }
    return {0, 0, 0, 0};
}

extern "C" int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    uint32_t info[4];
    fb_info(info);
    uint32_t screen_w = info[0];
    int canvas_h = gui_system_menubar_canvas_h();

    uint64_t reg_ptr = syscall1(SYS_SHM_MAP, 0);
    while (reg_ptr == (uint64_t)-1 || reg_ptr == 0) {
        sleep_ms(50);
        reg_ptr = syscall1(SYS_SHM_MAP, 0);
    }
    Registry *registry = (Registry *)reg_ptr;

    while (registry->magic != 0x52454749 || registry->mb_shm_id <= 0) {
        asm volatile("" ::: "memory");
        sleep_ms(50);
    }

    gui_sync_theme_from_registry();

    uint64_t canvas_map = syscall1(SYS_SHM_MAP, (uint64_t)registry->mb_shm_id);
    if (canvas_map == 0 || canvas_map == (uint64_t)-1)
        return 1;
    uint32_t *canvas_ptr = (uint32_t *)canvas_map;

    uint32_t *local_buffer = (uint32_t *)malloc((size_t)screen_w * (size_t)canvas_h * sizeof(uint32_t));
    if (!local_buffer)
        return 1;
    Surface local_canvas = {local_buffer, screen_w, (uint32_t)canvas_h, screen_w * 4, true};

    registry->windows[0].x = 0;
    registry->windows[0].y = 0;
    registry->windows[0].w = (int)screen_w;
    registry->windows[0].h = menubar_h();
    asm volatile("sfence" ::: "memory");

    memset(local_buffer, 0, (size_t)screen_w * (size_t)canvas_h * sizeof(uint32_t));
    draw_menubar(&local_canvas, registry, {0, 0, static_cast<int>(screen_w), menubar_h()});

    gui_copy_to_canvas((volatile uint32_t *)canvas_ptr, local_buffer, screen_w, (uint32_t)menubar_h());
    submit_damage(registry->windows[0], {0, 0, (int)screen_w, menubar_h()});

    int last_min = -1;
    int last_hovered = -1;
    bool last_menu_open = g_menu_open;
    int last_open_app_menu = g_open_app_menu;
    int last_focused_slot = -2;
    uint32_t last_focused_state = 0xFFFFFFFFu;
    uint32_t last_settings_generation = registry->settings_generation;
    bool last_cp_open = registry->cp_open;
    bool last_light_text = menubar_text_is_light(registry);
    char last_focused_title[64];
    memset(last_focused_title, 0, sizeof(last_focused_title));

    while (true) {
        int current_hovered = get_hovered_item(registry);
        bool hover_changed = (current_hovered != last_hovered);

        struct SysTime t;
        bool have_time = (get_time(&t) == 0);
        bool time_changed = false;
        if (have_time) {
            time_changed = ((registry->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0) ? (t.second != last_min)
                                                                                            : (t.minute != last_min);
        }
        FocusedWindowInfo focus = {};
        snapshot_focused_window(registry, &focus);
        int focused_slot = focus.valid ? focus.slot : -1;
        uint32_t focused_state = focus.valid ? focus.state : 0xFFFFFFFFu;
        bool focus_changed = (focused_slot != last_focused_slot) || (focused_state != last_focused_state) ||
                             (focus.valid && strcmp(last_focused_title, focus.title) != 0) ||
                             (!focus.valid && last_focused_title[0] != '\0');

        bool clicked = registry->mb_clicked;
        bool dismiss_requested = registry->mb_menu_dismiss_requested;
        bool model_changed = update_model_snapshot(registry, registry->focused_owner_pid);
        if (!g_model_valid && g_open_app_menu >= 0)
            g_open_app_menu = -1;
        if (dismiss_requested) {
            g_menu_open = false;
            g_open_app_menu = -1;
            registry->mb_menu_dismiss_requested = false;
            asm volatile("sfence" ::: "memory");
        }
        if (clicked) {
            int mx = click_local_x(registry);
            int my = click_local_y(registry);
            if (g_open_app_menu >= 0) {
                ComposedAppMenus &cm = compose_app_menus(registry);
                bool consumed = false;
                if (cm.valid && g_open_app_menu < cm.count) {
                    AppMenuDropdown &d = cm.menus[g_open_app_menu];
                    int item = gui_popup_menu_hit_test(d.items, d.count, g_app_menu_btn_x[g_open_app_menu], menu_y(),
                                                       d.width, mx, my);
                    if (item >= 0) {
                        handle_app_menu_command(registry, d.cmds[item]);
                        g_open_app_menu = -1;
                        consumed = true;
                    }
                }
                if (!consumed) {
                    if (mx >= g_logo_btn_x && mx < g_logo_btn_x + g_logo_btn_w && my >= logo_y() &&
                        my < logo_y() + logo_h()) {
                        g_open_app_menu = -1;
                        g_menu_open = true;
                    } else {
                        int opened = app_menu_button_at(mx, my);
                        if (opened == g_open_app_menu)
                            opened = -1;
                        if (opened >= 0)
                            g_menu_open = false;
                        g_open_app_menu = opened;
                    }
                }
            } else if (g_menu_open) {
                SystemMenuModel model = build_system_menu_model(registry);
                int item = gui_popup_menu_hit_test(model.items, model.count, menu_x(), menu_y(), model.width, mx, my);
                if (item >= 0) {
                    if (item == 0)
                        launch_preferences(registry);
                    else if (item == 2)
                        request_window_action(registry, focused_slot, 0);
                    else if (item == 3)
                        request_window_action(registry, focused_slot, 1);
                    else if (item == 4)
                        request_window_action(registry, focused_slot, 2);
                    else if (item == 6)
                        request_system_power_action(registry, SYS_REBOOT);
                    else if (item == 7)
                        request_system_power_action(registry, SYS_POWEROFF);
                    g_menu_open = false;
                } else {
                    int opened = app_menu_button_at(mx, my);
                    if (opened >= 0) {
                        g_menu_open = false;
                        g_open_app_menu = opened;
                    } else {
                        g_menu_open = false;
                    }
                }
            } else {
                if (mx >= g_logo_btn_x && mx < g_logo_btn_x + g_logo_btn_w && my >= logo_y() &&
                    my < logo_y() + logo_h()) {
                    g_menu_open = true;
                } else if (mx >= g_date_btn_x && mx < g_date_btn_x + g_date_btn_w && my >= logo_y() &&
                           my < logo_y() + logo_h()) {
                    registry->cp_toggle_requested = true;
                    asm volatile("sfence" ::: "memory");
                } else {
                    int opened = app_menu_button_at(mx, my);
                    if (opened >= 0)
                        g_open_app_menu = opened;
                }
            }
            registry->mb_clicked = false;
            asm volatile("sfence" ::: "memory");
        }

        bool theme_changed = false;
        if (registry->settings_generation != last_settings_generation) {
            last_settings_generation = registry->settings_generation;
            gui_sync_theme_from_registry();
            theme_changed = true;
            hover_changed = true;
            time_changed = true;
        }
        bool cp_state_changed = (registry->cp_open != last_cp_open);
        if (cp_state_changed) {
            last_cp_open = registry->cp_open;
        }

        bool app_menu_state_changed = (g_open_app_menu != last_open_app_menu);
        // The wallpaper strip can change under the bar (new wallpaper, or the
        // other theme variant of it) and flip the labels to the other colour.
        bool light_text = menubar_text_is_light(registry);
        bool text_polarity_changed = (light_text != last_light_text);
        if (clicked || theme_changed || text_polarity_changed || time_changed || hover_changed ||
            g_menu_open != last_menu_open || app_menu_state_changed || focus_changed || cp_state_changed ||
            model_changed) {
            int target_h = (g_menu_open || g_open_app_menu >= 0) ? menu_total_h() : menubar_h();
            if (registry->windows[0].h != target_h) {
                registry->windows[0].h = target_h;
                asm volatile("sfence" ::: "memory");
            }
            Rect dirty = {0, 0, 0, 0};
            bool has_dirty = false;
            bool menu_state_changed = (g_menu_open != last_menu_open);

            if (hover_changed) {
                Rect hover_rect;
                if (g_menu_open) {
                    SystemMenuModel model = build_system_menu_model(registry);
                    hover_rect = menubar_menu_shadow_rect(Rect{menu_x(), menu_y(), model.width, model.height});
                } else if (g_open_app_menu >= 0) {
                    hover_rect = {0, 0, (int)screen_w, menubar_h()};
                    ComposedAppMenus &cm = compose_app_menus(registry);
                    if (cm.valid && g_open_app_menu < cm.count) {
                        AppMenuDropdown &d = cm.menus[g_open_app_menu];
                        Rect dd = {g_app_menu_btn_x[g_open_app_menu], menu_y(), d.width, d.height};
                        hover_rect = gui_rect_union(hover_rect, menubar_menu_shadow_rect(dd));
                    }
                } else {
                    // Damage both the old and new hover targets; the logo and
                    // date buttons each track hover independently.
                    Rect prev = hover_item_rect(last_hovered);
                    Rect cur = hover_item_rect(current_hovered);
                    if (prev.w <= 0 || prev.h <= 0)
                        hover_rect = cur;
                    else if (cur.w <= 0 || cur.h <= 0)
                        hover_rect = prev;
                    else
                        hover_rect = gui_rect_union(prev, cur);
                    if (hover_rect.w <= 0 || hover_rect.h <= 0)
                        hover_rect = Rect{logo_x(), logo_y(), logo_w(), logo_h()};
                }
                dirty = hover_rect;
                has_dirty = true;
            }
            if (cp_state_changed) {
                // The date button mirrors the control-center open state.
                Rect date_rect = hover_item_rect(100);
                dirty = has_dirty ? gui_rect_union(dirty, date_rect) : date_rect;
                has_dirty = true;
            }
            if (clicked || menu_state_changed) {
                SystemMenuModel model = build_system_menu_model(registry);
                Rect menu_rect =
                    gui_rect_union({logo_x(), logo_y(), logo_w(), logo_h()},
                                   menubar_menu_shadow_rect({menu_x(), menu_y(), model.width, model.height}));
                dirty = has_dirty ? gui_rect_union(dirty, menu_rect) : menu_rect;
                has_dirty = true;
            }
            if (app_menu_state_changed || model_changed) {
                Rect mid = {g_logo_btn_x + g_logo_btn_w, 0, g_date_btn_x - g_logo_btn_x - g_logo_btn_w, menubar_h()};
                dirty = has_dirty ? gui_rect_union(dirty, mid) : mid;
                has_dirty = true;
                ComposedAppMenus &cm = compose_app_menus(registry);
                if (cm.valid) {
                    for (int j = 0; j < cm.count; j++) {
                        Rect dd = {g_app_menu_btn_x[j], menu_y(), cm.menus[j].width, cm.menus[j].height};
                        dirty = gui_rect_union(dirty, menubar_menu_shadow_rect(dd));
                    }
                }
            }
            if (time_changed) {
                Rect time_rect = {(int)screen_w - gui_scaled_metric(220), 0, gui_scaled_metric(220), menubar_h()};
                dirty = has_dirty ? gui_rect_union(dirty, time_rect) : time_rect;
                has_dirty = true;
            }
            if (focus_changed) {
                Rect focus_rect = menubar_focus_dirty_rect(screen_w);
                dirty = has_dirty ? gui_rect_union(dirty, focus_rect) : focus_rect;
                has_dirty = true;
                if (g_menu_open) {
                    SystemMenuModel model = build_system_menu_model(registry);
                    Rect menu_rect = {menu_x(), menu_y(), model.width, model.height};
                    dirty = gui_rect_union(dirty, menubar_menu_shadow_rect(menu_rect));
                }
                if (g_open_app_menu >= 0) {
                    ComposedAppMenus &cm = compose_app_menus(registry);
                    if (cm.valid && g_open_app_menu < cm.count) {
                        AppMenuDropdown &d = cm.menus[g_open_app_menu];
                        Rect dd = {g_app_menu_btn_x[g_open_app_menu], menu_y(), d.width, d.height};
                        dirty = gui_rect_union(dirty, menubar_menu_shadow_rect(dd));
                    }
                }
            }
            if (theme_changed || text_polarity_changed) {
                dirty = {0, 0, (int)screen_w, target_h};
                has_dirty = true;
            }
            if (menu_state_changed || app_menu_state_changed) {
                // The old dropdown may belong to a model that is no longer
                // available, so its rect cannot always be reconstructed.
                // Clear the whole canvas to keep it from surviving beside
                // the newly opened menu or reappearing on a later expand.
                dirty = {0, 0, (int)screen_w, canvas_h};
                has_dirty = true;
            }
            if (!has_dirty) {
                dirty = {0, 0, (int)screen_w, target_h};
            }
            if (!gui_clamp_rect_to_canvas(&dirty, (int)screen_w, canvas_h)) {
                dirty = {0, 0, (int)screen_w, menubar_h()};
            }

            clear_rect(&local_canvas, dirty);
            draw_menubar(&local_canvas, registry, dirty);

            gui_copy_rect_to_canvas((volatile uint32_t *)canvas_ptr, screen_w, local_buffer, screen_w, dirty);
            submit_damage(registry->windows[0], dirty);

            if (time_changed && have_time) {
                last_min = ((registry->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0) ? t.second : t.minute;
            }
            last_hovered = current_hovered;
            last_menu_open = g_menu_open;
            last_open_app_menu = g_open_app_menu;
            last_light_text = light_text;
            last_focused_slot = focused_slot;
            last_focused_state = focused_state;
            if (focus.valid) {
                strncpy(last_focused_title, focus.title, sizeof(last_focused_title) - 1);
                last_focused_title[sizeof(last_focused_title) - 1] = '\0';
            } else {
                last_focused_title[0] = '\0';
            }
        }
        reap_exited_children();
        if (g_menu_open || g_open_app_menu >= 0 || current_hovered != -1)
            sleep_ms(4);
        else
            sleep_ms(20);
    }
    return 0;
}
