#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/event.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/unistd.h"
#include "../../libgui/gui_canvas_utils.h"

static constexpr uint32_t CALC_OPERATOR_BG = 0xFFFFA14Du;

static constexpr int COLS = 4;
static constexpr int ROWS = 5;
static constexpr int MAX_DECIMAL_PLACES = 15;
static constexpr int64_t MAX_TYPED_INTEGER = 999999999999999LL; // 15 digits

// Menubar command IDs (dispatched through WindowEntry.menu_command_id).
enum
{
    CALC_MENU_COPY = 1,
    CALC_MENU_CLEAR,
    CALC_MENU_CLEAR_ALL,
    CALC_MENU_HELP = 0x80,
};

enum class CalcOp : uint8_t
{
    None,
    Add,
    Sub,
    Mul,
    Div
};

enum class BtnAction : uint8_t
{
    Digit,
    Op,
    Eq,
    Clear,
    ClearAll,
    Decimal,
    Percent,
    ToggleSign
};

struct CalcState
{
    double accumulator;
    double current;
    CalcOp pending;
    bool fresh;
    bool has_decimal;
    bool error;
    // A typed entry is an exact decimal: `entry` holds its digits and
    // `decimal_places` says how many of them are fraction digits. Results of
    // operations are plain doubles with `typed` false.
    bool typed;
    int64_t entry;
    uint8_t decimal_places;
    // Sign of the typed entry, or of the next entry when none is being typed
    // (5, +, +/-, 3 enters -3), matching standard calculator behavior.
    bool negative;
    char display[32];
};

struct ButtonDef
{
    const char *label;
    bool primary;
    BtnAction action;
    uint8_t value; // Holds either digit (0-9) or CalcOp
};

static constexpr ButtonDef k_buttons[ROWS][COLS] = {
    {{"AC", false, BtnAction::ClearAll, 0},
     {"+/-", false, BtnAction::ToggleSign, 0},
     {"%", false, BtnAction::Percent, 0},
     {"/", false, BtnAction::Op, (uint8_t)CalcOp::Div}},
    {{"7", true, BtnAction::Digit, 7},
     {"8", true, BtnAction::Digit, 8},
     {"9", true, BtnAction::Digit, 9},
     {"*", false, BtnAction::Op, (uint8_t)CalcOp::Mul}},
    {{"4", true, BtnAction::Digit, 4},
     {"5", true, BtnAction::Digit, 5},
     {"6", true, BtnAction::Digit, 6},
     {"-", false, BtnAction::Op, (uint8_t)CalcOp::Sub}},
    {{"1", true, BtnAction::Digit, 1},
     {"2", true, BtnAction::Digit, 2},
     {"3", true, BtnAction::Digit, 3},
     {"+", false, BtnAction::Op, (uint8_t)CalcOp::Add}},
    {{"0", true, BtnAction::Digit, 0},
     {".", true, BtnAction::Decimal, 0},
     {"=", false, BtnAction::Eq, 0},
     {"C", false, BtnAction::Clear, 0}},
};

struct CalcRects
{
    Rect display;
    Rect buttons[ROWS][COLS];
};

static constexpr int64_t k_pow10[] = {1LL,
                                      10LL,
                                      100LL,
                                      1000LL,
                                      10000LL,
                                      100000LL,
                                      1000000LL,
                                      10000000LL,
                                      100000000LL,
                                      1000000000LL,
                                      10000000000LL,
                                      100000000000LL,
                                      1000000000000LL,
                                      10000000000000LL,
                                      100000000000000LL,
                                      1000000000000000LL};

// General value formatting: integral values print without a fraction and
// magnitudes outside the exact int64 range use scientific notation.
static void calc_format_value(char *out, size_t out_size, double val)
{
    if (val >= 1e15 || val <= -1e15 || (val != 0.0 && val < 1e-15 && val > -1e-15)) {
        snprintf(out, out_size, "%.6e", val);
        return;
    }
    int64_t iv = (int64_t)val;
    if ((double)iv == val)
        snprintf(out, out_size, "%lld", (long long)iv);
    else
        snprintf(out, out_size, "%.10g", val);
}

static void calc_update_display(CalcState *state)
{
    if (state->error) {
        snprintf(state->display, sizeof(state->display), "Error");
        return;
    }
    if (!state->typed) {
        calc_format_value(state->display, sizeof(state->display), state->current);
        return;
    }

    const int64_t scale = k_pow10[state->decimal_places];
    const char *sign = (state->negative && state->entry != 0) ? "-" : "";
    const int64_t whole = state->entry / scale;
    if (state->has_decimal && state->decimal_places > 0) {
        snprintf(state->display, sizeof(state->display), "%s%lld.%.*lld", sign, (long long)whole,
                 (int)state->decimal_places, (long long)(state->entry % scale));
    } else if (state->has_decimal) {
        snprintf(state->display, sizeof(state->display), "%s%lld.", sign, (long long)whole);
    } else {
        snprintf(state->display, sizeof(state->display), "%s%lld", sign, (long long)whole);
    }
}

static void calc_init(CalcState *state)
{
    *state = {};
    state->fresh = true;
    calc_update_display(state);
}

// Recomputes `current` from the typed digits.
static void calc_sync_current(CalcState *state)
{
    state->current = (double)state->entry / (double)k_pow10[state->decimal_places];
    if (state->negative)
        state->current = -state->current;
}

static void calc_begin_entry(CalcState *state)
{
    state->entry = 0;
    state->decimal_places = 0;
    state->has_decimal = false;
    state->typed = true;
    state->fresh = false;
    calc_sync_current(state);
}

static void calc_input_digit(CalcState *state, uint8_t digit)
{
    if (state->fresh || !state->typed)
        calc_begin_entry(state);

    if (state->has_decimal) {
        // Fraction digits stop once the mantissa would leave the int64 range.
        if (state->decimal_places < MAX_DECIMAL_PLACES && state->entry <= (INT64_MAX - (int64_t)digit) / 10) {
            state->entry = state->entry * 10 + (int64_t)digit;
            state->decimal_places++;
        }
    } else if (state->entry <= (MAX_TYPED_INTEGER - (int64_t)digit) / 10) {
        state->entry = state->entry * 10 + (int64_t)digit;
    }
    calc_sync_current(state);
    calc_update_display(state);
}

static void calc_input_decimal(CalcState *state)
{
    if (state->fresh || !state->typed)
        calc_begin_entry(state);
    state->has_decimal = true;
    calc_update_display(state);
}

static void calc_exec_pending(CalcState *state)
{
    if (state->pending == CalcOp::None)
        return;

    switch (state->pending) {
        case CalcOp::Add:
            state->accumulator += state->current;
            break;
        case CalcOp::Sub:
            state->accumulator -= state->current;
            break;
        case CalcOp::Mul:
            state->accumulator *= state->current;
            break;
        case CalcOp::Div:
            if (state->current != 0.0) {
                state->accumulator = state->accumulator / state->current;
            } else {
                state->error = true;
            }
            break;
        default:
            break;
    }

    state->current = state->accumulator;
    state->pending = CalcOp::None;
    state->fresh = true;
    state->typed = false;
    state->entry = 0;
    state->has_decimal = false;
    state->decimal_places = 0;
    state->negative = false;
    calc_update_display(state);
}

static void calc_input_op(CalcState *state, CalcOp op)
{
    if (state->pending != CalcOp::None && !state->fresh)
        calc_exec_pending(state);
    else
        state->accumulator = state->current;

    state->pending = op;
    state->fresh = true;
    state->typed = false;
    state->has_decimal = false;
    state->decimal_places = 0;
    state->negative = false;
}

static void calc_dispatch_action(CalcState *state, const ButtonDef &btn)
{
    if (state->error) {
        // From an error state only a fresh digit or an explicit clear resumes.
        if (btn.action == BtnAction::ClearAll) {
            calc_init(state);
        } else if (btn.action == BtnAction::Digit || btn.action == BtnAction::Decimal ||
                   btn.action == BtnAction::Clear) {
            state->error = false;
            calc_init(state);
            if (btn.action == BtnAction::Digit)
                calc_input_digit(state, btn.value);
            else if (btn.action == BtnAction::Decimal)
                calc_input_decimal(state);
        }
        return;
    }
    switch (btn.action) {
        case BtnAction::Digit:
            calc_input_digit(state, btn.value);
            break;
        case BtnAction::Op:
            calc_input_op(state, static_cast<CalcOp>(btn.value));
            break;
        case BtnAction::Eq:
            calc_exec_pending(state);
            state->accumulator = state->current;
            state->fresh = true;
            state->typed = false;
            state->negative = false;
            calc_update_display(state);
            break;
        case BtnAction::Clear:
            state->current = 0.0;
            state->fresh = true;
            state->typed = false;
            state->entry = 0;
            state->has_decimal = false;
            state->decimal_places = 0;
            state->negative = false;
            calc_update_display(state);
            break;
        case BtnAction::ClearAll:
            calc_init(state);
            break;
        case BtnAction::Decimal:
            calc_input_decimal(state);
            break;
        case BtnAction::Percent:
            state->current /= 100.0;
            // A computed value, not typed input: drop the entry bookkeeping.
            state->typed = false;
            state->has_decimal = false;
            state->decimal_places = 0;
            calc_update_display(state);
            break;
        case BtnAction::ToggleSign:
            // The sign flips as a whole: `current` (what the display shows and
            // operators consume) and the sign the next typed digit keeps always
            // flip together, so 5 +/- then 4 yields -54, and 5 + +/- then 3
            // enters -3.
            state->negative = !state->negative;
            if (state->typed)
                calc_sync_current(state);
            else
                state->current = -state->current;
            calc_update_display(state);
            break;
    }
}

// Keyboard entry point: map a character to a button action where one exists.
static bool calc_dispatch_key(CalcState *state, char c)
{
    if (c >= '0' && c <= '9') {
        ButtonDef d = {"", true, BtnAction::Digit, (uint8_t)(c - '0')};
        calc_dispatch_action(state, d);
        return true;
    }
    switch (c) {
        case '.':
        case ',':
            calc_dispatch_action(state, {".", true, BtnAction::Decimal, 0});
            return true;
        case '+':
            calc_dispatch_action(state, {"+", false, BtnAction::Op, (uint8_t)CalcOp::Add});
            return true;
        case '-':
            calc_dispatch_action(state, {"-", false, BtnAction::Op, (uint8_t)CalcOp::Sub});
            return true;
        case '*':
        case 'x':
        case 'X':
            calc_dispatch_action(state, {"*", false, BtnAction::Op, (uint8_t)CalcOp::Mul});
            return true;
        case '/':
        case ':':
            calc_dispatch_action(state, {"/", false, BtnAction::Op, (uint8_t)CalcOp::Div});
            return true;
        case '=':
        case '\n':
        case '\r':
            calc_dispatch_action(state, {"=", false, BtnAction::Eq, 0});
            return true;
        case '%':
            calc_dispatch_action(state, {"%", false, BtnAction::Percent, 0});
            return true;
        case '\b':
        case 127: // backspace clears the current entry
            calc_dispatch_action(state, {"C", false, BtnAction::Clear, 0});
            return true;
        case 27: // escape clears everything
            calc_dispatch_action(state, {"AC", false, BtnAction::ClearAll, 0});
            return true;
        default:
            return false;
    }
}

// Grid position of the operator button for a pending op (for the armed highlight).
static bool calc_op_button(CalcOp op, int *row, int *col)
{
    switch (op) {
        case CalcOp::Div:
            *row = 0;
            *col = 3;
            return true;
        case CalcOp::Mul:
            *row = 1;
            *col = 3;
            return true;
        case CalcOp::Sub:
            *row = 2;
            *col = 3;
            return true;
        case CalcOp::Add:
            *row = 3;
            *col = 3;
            return true;
        default:
            return false;
    }
}

struct CalcApp
{
    CalcState state;
    CalcRects rects;
    WidgetButton buttons[ROWS][COLS];
    WidgetHelp help;
};

static void compute_layout(Surface *win, CalcRects *rects)
{
    int pad = gui_app_outer_padding();
    // Content starts below the unified headerbar band.
    int top_pad = gui_headerbar_h() + gui_space_1();
    int gap = gui_space_1();
    int display_h = gui_scaled_metric(88);
    int win_w = (int)win->width;
    int win_h = (int)win->height;

    rects->display = gui_rect_make(pad, top_pad, win_w - pad * 2, display_h);

    int grid_y = rects->display.y + rects->display.h + gap;
    int grid_h = win_h - grid_y - pad;
    int grid_w = win_w - pad * 2;

    int slot_w = (grid_w - gap * (COLS - 1)) / COLS;
    int slot_h = (grid_h - gap * (ROWS - 1)) / ROWS;
    int diameter = slot_w < slot_h ? slot_w : slot_h;
    int max_diameter = gui_scaled_metric(64);
    if (diameter > max_diameter)
        diameter = max_diameter;

    int actual_grid_w = diameter * COLS + gap * (COLS - 1);
    int actual_grid_h = diameter * ROWS + gap * (ROWS - 1);
    int base_x = pad + (grid_w - actual_grid_w) / 2;
    int grid_y_offset = (grid_h - actual_grid_h) / 2;
    int base_y = grid_y + (grid_y_offset > 0 ? grid_y_offset : 0);

    for (int row = 0; row < ROWS; row++) {
        for (int col = 0; col < COLS; col++) {
            int bx = base_x + col * (diameter + gap);
            int by = base_y + row * (diameter + gap);
            rects->buttons[row][col] = gui_rect_make(bx, by, diameter, diameter);
        }
    }
}

static void render_display(Surface *win, CalcState *state, const CalcRects *rects)
{
    // Flat display field in the shared text-field idiom: canvas-tone fill with
    // an edge-wash hairline, no framed panel (matches gui_draw_text_edit).
    int r = gui_panel_radius(rects->display.w, rects->display.h);
    gui_fill_rounded_rect(win, rects->display.x, rects->display.y, rects->display.w, rects->display.h, r,
                          g_gui_style.app_bg);
    gui_draw_rounded_rect(win, rects->display.x, rects->display.y, rects->display.w, rects->display.h, r,
                          gui_edge_wash_color());

    const GuiFont *disp_font = gui_font_instance(gui_font_default(), gui_scaled_metric(32), nullptr);
    if (!disp_font)
        disp_font = gui_font_title();
    int max_w = rects->display.w - gui_space_2() * 2;
    if (max_w < 0)
        max_w = 0;

    // Keep the right end (newest digits) visible when the value overflows.
    char shown[32];
    strncpy(shown, state->display, sizeof(shown) - 1);
    shown[sizeof(shown) - 1] = '\0';
    size_t len = strlen(shown);
    while (len > 1 && gui_measure_text_n(disp_font, shown, len) > max_w) {
        memmove(shown, shown + 1, len);
        len--;
    }

    int disp_text_w = gui_measure_text_n(disp_font, shown, len);
    int disp_x = rects->display.x + rects->display.w - gui_space_2() - disp_text_w;
    if (disp_x < rects->display.x + gui_space_2())
        disp_x = rects->display.x + gui_space_2();
    int disp_y = rects->display.y + (rects->display.h - gui_font_line_height(disp_font)) / 2;

    gui_draw_text_clipped(win, disp_font, disp_x, disp_y, rects->display.w - gui_space_4(), shown, g_gui_style.text,
                          g_gui_style.app_bg);
}

static bool calc_armed_cell(const CalcState &state, int *row, int *col)
{
    *row = -1;
    *col = -1;
    if (state.pending == CalcOp::None || state.error)
        return false;
    return calc_op_button(state.pending, row, col);
}

static void calc_draw_help(Surface *win)
{
    static const char *tips[] = {
        "Type digits and operators on the keyboard",
        "Enter or = evaluates, Backspace clears the entry",
        "Esc clears everything (AC)",
        "% divides by 100, +/- flips the sign",
        "Edit > Copy Result copies the display (Ctrl+C)",
    };
    widget_help_draw(win, (int)win->width, (int)win->height, "Calculator Help", tips, 5);
}

static void calc_draw_button(Surface *win, const WidgetButton *widget, const ButtonDef &button, bool armed)
{
    const Rect &rect = widget->rect;
    bool orange = button.action == BtnAction::Op || button.action == BtnAction::Eq;
    bool filled = orange || button.primary;
    uint32_t base = orange ? CALC_OPERATOR_BG : (button.primary ? g_gui_style.accent : g_gui_style.app_surface_alt);
    uint32_t bg = base;
    if (widget->hovered)
        bg = gui_blend_pixel(bg, COLOR_WHITE, filled ? 26 : 14);
    if (widget->pressed)
        bg = gui_blend_pixel(base, 0xFF000000u, filled ? 44 : 30);

    int radius = rect.w / 2;
    uint32_t fg = filled ? COLOR_WHITE : g_gui_style.text;
    gui_fill_rounded_rect(win, rect.x, rect.y, rect.w, rect.h, radius, bg);
    if (!filled) {
        uint32_t border = widget->hovered ? (gui_theme_is_light() ? 0x2A000000u : 0x22FFFFFFu) : gui_edge_wash_color();
        gui_draw_rounded_rect(win, rect.x, rect.y, rect.w, rect.h, radius, border);
    }
    if (armed && rect.w > 6 && rect.h > 6) {
        gui_draw_rounded_rect(win, rect.x + 2, rect.y + 2, rect.w - 4, rect.h - 4, radius - 2, COLOR_WHITE);
    }

    const char *label = button.label ? button.label : "";
    int text_y = gui_align_text_y(gui_font_default(), rect.y, rect.h) + (widget->pressed ? 1 : 0);
    int text_x = gui_align_text_x_center(gui_font_default(), rect.x + gui_space_1(), rect.w - gui_space_2(), label);
    gui_draw_text_clipped(win, gui_font_default(), text_x, text_y, rect.w - gui_space_2(), label, fg, bg);
}

static void render_full_ui(Surface *win, CalcApp *app)
{
    compute_layout(win, &app->rects);

    gui_fill_surface(win, g_gui_style.app_bg);
    render_display(win, &app->state, &app->rects);

    int armed_r, armed_c;
    bool has_armed = calc_armed_cell(app->state, &armed_r, &armed_c);
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            app->buttons[r][c].rect = app->rects.buttons[r][c];
            calc_draw_button(win, &app->buttons[r][c], k_buttons[r][c], has_armed && r == armed_r && c == armed_c);
        }
    }

    if (app->help.open)
        calc_draw_help(win);
}

static void calc_copy_result(const CalcState *state)
{
    gui_clipboard_copy(state->display, strlen(state->display));
}

static void calc_menus(App *app)
{
    (void)app;
    MenuModel model;
    gui_menu_model_reset(&model);

    int edit = gui_menu_model_add_menu(&model, "Edit");
    gui_menu_model_add_item(&model, edit, "Copy Result", CALC_MENU_COPY, 0, "Ctrl+C");
    gui_menu_model_add_separator(&model, edit);
    gui_menu_model_add_item(&model, edit, "Clear Entry", CALC_MENU_CLEAR, 0, nullptr);
    gui_menu_model_add_item(&model, edit, "Clear All", CALC_MENU_CLEAR_ALL, 0, "Esc");

    app_menus_add_help(&model, CALC_MENU_HELP);

    gui_menu_publish(&model);
}

static void calc_draw(App *app, Surface *canvas)
{
    CalcApp *calc = (CalcApp *)app_user(app);
    render_full_ui(canvas, calc);
}

static void calc_apply_action(App *app, CalcApp *calc, int r, int c)
{
    int armed_before_r, armed_before_c, armed_after_r, armed_after_c;
    calc_armed_cell(calc->state, &armed_before_r, &armed_before_c);
    calc_dispatch_action(&calc->state, k_buttons[r][c]);
    calc_armed_cell(calc->state, &armed_after_r, &armed_after_c);

    app_invalidate(app, calc->rects.display.x, calc->rects.display.y, calc->rects.display.w, calc->rects.display.h);
    // Only the armed-operator highlight spans multiple buttons; repaint
    // fully when it appears/moves, otherwise the single button suffices.
    if (armed_before_r != armed_after_r || armed_before_c != armed_after_c)
        app_invalidate_all(app);
    else
        app_invalidate(app, calc->rects.buttons[r][c].x, calc->rects.buttons[r][c].y, calc->rects.buttons[r][c].w,
                       calc->rects.buttons[r][c].h);
}

static void calc_event(App *app, const Event *ev)
{
    CalcApp *calc = (CalcApp *)app_user(app);

    switch (ev->type) {
        case EVT_KEY_DOWN: {
            if (ev->key.c == 0)
                break;
            if (calc->help.open) {
                if (widget_help_event(&calc->help, ev))
                    app_invalidate_all(app);
                break;
            }
            if ((uint8_t)ev->key.c == 3) { // Ctrl+C copies the displayed result.
                calc_copy_result(&calc->state);
                break;
            }
            if (calc_dispatch_key(&calc->state, ev->key.c))
                app_invalidate_all(app);
            break;
        }

        case EVT_MOUSE_MOVE:
        case EVT_MOUSE_DOWN:
        case EVT_MOUSE_UP: {
            if (calc->help.open) {
                if (widget_help_event(&calc->help, ev))
                    app_invalidate_all(app);
                break;
            }
            for (int r = 0; r < ROWS; r++) {
                for (int c = 0; c < COLS; c++) {
                    int rc = widget_button_event(&calc->buttons[r][c], ev);
                    if (rc & WIDGET_CHANGED) {
                        const Rect &b = calc->rects.buttons[r][c];
                        app_invalidate(app, b.x, b.y, b.w, b.h);
                    }
                    if (rc & WIDGET_CLICKED)
                        calc_apply_action(app, calc, r, c);
                }
            }
            break;
        }

        case EVT_UNFOCUS:
        case EVT_MOUSE_LEAVE: {
            for (int r = 0; r < ROWS; r++) {
                for (int c = 0; c < COLS; c++) {
                    if (widget_button_event(&calc->buttons[r][c], ev) & WIDGET_CHANGED) {
                        const Rect &b = calc->rects.buttons[r][c];
                        app_invalidate(app, b.x, b.y, b.w, b.h);
                    }
                }
            }
            break;
        }

        default:
            break;
    }
}

static void calc_menu(App *app, uint32_t cmd)
{
    CalcApp *calc = (CalcApp *)app_user(app);
    switch (cmd) {
        case CALC_MENU_COPY:
            calc_copy_result(&calc->state);
            break;
        case CALC_MENU_CLEAR:
            calc_dispatch_action(&calc->state, {"C", false, BtnAction::Clear, 0});
            app_invalidate_all(app);
            break;
        case CALC_MENU_CLEAR_ALL:
            calc_dispatch_action(&calc->state, {"AC", false, BtnAction::ClearAll, 0});
            app_invalidate_all(app);
            break;
        case CALC_MENU_HELP:
            calc->help.open = true;
            app_invalidate_all(app);
            break;
        default:
            break;
    }
}

extern "C" int main()
{
    static CalcApp calc = {};
    calc_init(&calc.state);

    AppConfig config = {};
    config.title = "Calculator";
    config.width = gui_scaled_metric(320);
    config.height = gui_scaled_metric(500);
    config.min_width = gui_scaled_metric(280);
    // Fits the headerbar, enlarged display, and five rows of 44 px circular
    // buttons with gaps and padding at the minimum size.
    config.min_height = gui_scaled_metric(440);
    config.flags = WIN_FLAG_RESIZABLE;
    config.idle_ms = 16;
    config.on_draw = calc_draw;
    config.on_event = calc_event;
    config.on_menu = calc_menu;
    config.on_menus = calc_menus;

    return app_run(&config, &calc);
}
