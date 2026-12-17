#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/event.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/unistd.h"
#include "../../libgui/gui_canvas_utils.h"

// The calculator keeps one fixed look in both themes: the dark theme's canvas
// color, gray keys, and orange operators. Nothing here reads the palette.
static constexpr uint32_t CALC_BG = 0xFF1E1E22u;
static constexpr uint32_t CALC_KEY_NUMBER = 0xFF333333u;
static constexpr uint32_t CALC_KEY_UTILITY = 0xFF636366u;
static constexpr uint32_t CALC_KEY_OPERATOR = 0xFFFF9F0Au;
static constexpr uint32_t CALC_TEXT = 0xFFFFFFFFu;
static constexpr uint32_t CALC_TEXT_MUTED = 0xFF8E8E93u;

static constexpr int COLS = 4;
static constexpr int ROWS = 5;
static constexpr int MAX_DECIMAL_PLACES = 15;
static constexpr int64_t MAX_TYPED_INTEGER = 999999999999999LL; // 15 digits

// The result steps down through these sizes so long values stay whole for as
// long as they fit.
static constexpr int RESULT_FONT_SIZES[] = {32, 28, 24, 20};
static constexpr int EXPRESSION_FONT_SIZE = 22;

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
    ToggleSign,
    Backspace
};

enum class KeyKind : uint8_t
{
    Number,
    Utility,
    Operator
};

struct CalcState
{
    double accumulator;
    // Value on the result line. For a typed entry it mirrors the entry digits.
    double current;
    CalcOp pending;
    bool fresh; // the next digit starts a new entry instead of appending
    bool error;
    // A typed entry is an exact decimal: `entry` holds its digits and
    // `decimal_places` says how many of them are fraction digits. Results of
    // operations are plain doubles with `typed` false.
    bool typed;
    int64_t entry;
    uint8_t decimal_places;
    bool has_decimal;
    // Sign of the typed entry, or of the next entry when none is being typed
    // (5, +, +/-, 3 enters -3), matching standard calculator behavior.
    bool negative;
    char display[32];
    char expression[96]; // the line above the result, e.g. "38,670÷50,000"
};

struct ButtonDef
{
    const char *label;
    KeyKind kind;
    BtnAction action;
    uint8_t value; // Holds either digit (0-9) or CalcOp
};

// UTF-8 labels: \xC3\xB7 is ÷, \xC3\x97 is ×, \xE2\x88\x92 is a minus sign and
// \xC2\xB1 is ±.
static constexpr ButtonDef k_buttons[ROWS][COLS] = {
    {{"", KeyKind::Utility, BtnAction::Backspace, 0},
     {"AC", KeyKind::Utility, BtnAction::ClearAll, 0},
     {"%", KeyKind::Utility, BtnAction::Percent, 0},
     {"\xC3\xB7", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Div}},
    {{"7", KeyKind::Number, BtnAction::Digit, 7},
     {"8", KeyKind::Number, BtnAction::Digit, 8},
     {"9", KeyKind::Number, BtnAction::Digit, 9},
     {"\xC3\x97", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Mul}},
    {{"4", KeyKind::Number, BtnAction::Digit, 4},
     {"5", KeyKind::Number, BtnAction::Digit, 5},
     {"6", KeyKind::Number, BtnAction::Digit, 6},
     {"\xE2\x88\x92", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Sub}},
    {{"1", KeyKind::Number, BtnAction::Digit, 1},
     {"2", KeyKind::Number, BtnAction::Digit, 2},
     {"3", KeyKind::Number, BtnAction::Digit, 3},
     {"+", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Add}},
    {{"\xC2\xB1", KeyKind::Number, BtnAction::ToggleSign, 0},
     {"0", KeyKind::Number, BtnAction::Digit, 0},
     {".", KeyKind::Number, BtnAction::Decimal, 0},
     {"=", KeyKind::Operator, BtnAction::Eq, 0}},
};

struct CalcRects
{
    Rect display;
    Rect buttons[ROWS][COLS];
    int key_size;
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

// Grid position of the operator button for a pending op (for the armed key).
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

// The operator key's own glyph doubles as the expression symbol.
static const char *calc_op_symbol(CalcOp op)
{
    int row, col;
    return calc_op_button(op, &row, &col) ? k_buttons[row][col].label : "";
}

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

// Thousands separators in the integer part only; fractions and scientific
// notation are left as formatted.
static void calc_group_digits(const char *text, char *out, size_t out_size)
{
    const char *digits = text;
    if (*digits == '-')
        digits++;
    const char *int_end = digits;
    while (*int_end >= '0' && *int_end <= '9')
        int_end++;

    size_t n = 0;
    for (const char *p = text; *p && n + 1 < out_size; p++) {
        if (p > digits && p < int_end && (int_end - p) % 3 == 0)
            out[n++] = ',';
        if (n + 1 >= out_size)
            break;
        out[n++] = *p;
    }
    out[n] = '\0';
}

static void calc_format_grouped(char *out, size_t out_size, double val)
{
    char raw[32];
    calc_format_value(raw, sizeof(raw), val);
    calc_group_digits(raw, out, out_size);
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
    // A new number after a finished expression replaces that expression.
    if (state->pending == CalcOp::None)
        state->expression[0] = '\0';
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

// Deletes the last typed digit. Results and cleared entries have nothing to
// erase, and an entry deleted down to zero loses its sign.
static void calc_backspace(CalcState *state)
{
    if (!state->typed)
        return;

    if (state->has_decimal) {
        if (state->decimal_places > 0) {
            state->entry /= 10;
            state->decimal_places--;
        } else {
            state->has_decimal = false; // "12." loses its point
        }
    } else {
        state->entry /= 10;
    }
    if (state->entry == 0 && !state->has_decimal)
        state->negative = false;
    calc_sync_current(state);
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

    char left[40];
    calc_format_grouped(left, sizeof(left), state->current);
    snprintf(state->expression, sizeof(state->expression), "%s%s", left, calc_op_symbol(op));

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
        if (btn.action == BtnAction::ClearAll || btn.action == BtnAction::Backspace) {
            calc_init(state);
        } else if (btn.action == BtnAction::Digit || btn.action == BtnAction::Decimal ||
                   btn.action == BtnAction::Clear) {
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
            if (state->pending != CalcOp::None) {
                char left[40], right[40];
                calc_format_grouped(left, sizeof(left), state->accumulator);
                calc_format_grouped(right, sizeof(right), state->current);
                snprintf(state->expression, sizeof(state->expression), "%s%s%s", left, calc_op_symbol(state->pending),
                         right);
            }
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
            if (state->pending == CalcOp::None)
                state->expression[0] = '\0';
            calc_update_display(state);
            break;
        case BtnAction::ClearAll:
            calc_init(state);
            break;
        case BtnAction::Decimal:
            calc_input_decimal(state);
            break;
        case BtnAction::Backspace:
            calc_backspace(state);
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
static bool calc_dispatch_key(CalcState *state, uint8_t c)
{
    if (c >= '0' && c <= '9') {
        ButtonDef d = {"", KeyKind::Number, BtnAction::Digit, (uint8_t)(c - '0')};
        calc_dispatch_action(state, d);
        return true;
    }
    switch (c) {
        case '.':
        case ',':
            calc_dispatch_action(state, {".", KeyKind::Number, BtnAction::Decimal, 0});
            return true;
        case '+':
            calc_dispatch_action(state, {"+", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Add});
            return true;
        case '-':
            calc_dispatch_action(state, {"-", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Sub});
            return true;
        case '*':
        case 'x':
        case 'X':
            calc_dispatch_action(state, {"*", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Mul});
            return true;
        case '/':
        case ':':
            calc_dispatch_action(state, {"/", KeyKind::Operator, BtnAction::Op, (uint8_t)CalcOp::Div});
            return true;
        case '=':
        case '\n':
        case '\r':
            calc_dispatch_action(state, {"=", KeyKind::Operator, BtnAction::Eq, 0});
            return true;
        case '%':
            calc_dispatch_action(state, {"%", KeyKind::Utility, BtnAction::Percent, 0});
            return true;
        case '\b':
        case 127: // backspace deletes the last typed digit
            calc_dispatch_action(state, {"", KeyKind::Utility, BtnAction::Backspace, 0});
            return true;
        case KEY_DELETE: // Delete clears the current entry
            calc_dispatch_action(state, {"", KeyKind::Utility, BtnAction::Clear, 0});
            return true;
        case 27: // escape clears everything
            calc_dispatch_action(state, {"AC", KeyKind::Utility, BtnAction::ClearAll, 0});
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
    // Tighter than the shared app padding: the window is a compact keypad.
    const int pad = gui_scaled_metric(12);
    const int gap = gui_scaled_metric(6);
    // Content starts below the unified headerbar band.
    const int top_pad = gui_headerbar_h() + gui_space_1();
    const int win_w = (int)win->width;
    const int win_h = (int)win->height;

    // Keys follow the window width, which only changes with the UI scale. The
    // grid is anchored to the bottom and the display takes everything between
    // it and the headerbar.
    int slot_w = (win_w - pad * 2 - gap * (COLS - 1)) / COLS;
    const int max_diameter = gui_scaled_metric(54);
    int diameter = slot_w < max_diameter ? slot_w : max_diameter;
    if (diameter < 1)
        diameter = 1;
    const int grid_w = diameter * COLS + gap * (COLS - 1);
    const int grid_h = diameter * ROWS + gap * (ROWS - 1);
    const int base_x = (win_w - grid_w) / 2;
    const int base_y = win_h - pad - grid_h;

    int display_h = base_y - gap - top_pad;
    if (display_h < 0)
        display_h = 0;
    rects->key_size = diameter;
    rects->display = gui_rect_make(pad, top_pad, win_w - pad * 2, display_h);

    for (int row = 0; row < ROWS; row++) {
        for (int col = 0; col < COLS; col++) {
            int bx = base_x + col * (diameter + gap);
            int by = base_y + row * (diameter + gap);
            rects->buttons[row][col] = gui_rect_make(bx, by, diameter, diameter);
        }
    }
}

static const GuiFont *calc_font(int base_px)
{
    return gui_font_instance(gui_font_default(), gui_scaled_metric(base_px), nullptr);
}

// Draws `text` flush with the area's right edge; text wider than the area is
// clipped by gui_draw_text_clipped.
static void calc_draw_right_aligned(Surface *win, const GuiFont *font, const Rect &area, int y, const char *text,
                                    uint32_t color)
{
    int x = area.x + area.w - gui_measure_text(font, text);
    if (x < area.x)
        x = area.x;
    gui_draw_text_clipped(win, font, x, y, area.w, text, color, 0);
}

static void render_display(Surface *win, CalcState *state, const CalcRects *rects)
{
    // No panel or outline: both lines sit directly on the canvas.
    const Rect &area = rects->display;
    if (area.w <= 0 || area.h <= 0)
        return;

    char grouped[48];
    calc_group_digits(state->display, grouped, sizeof(grouped));

    const GuiFont *result_font = calc_font(RESULT_FONT_SIZES[0]);
    for (size_t i = 1; i < sizeof(RESULT_FONT_SIZES) / sizeof(RESULT_FONT_SIZES[0]) &&
                       gui_measure_text(result_font, grouped) > area.w;
         i++)
        result_font = calc_font(RESULT_FONT_SIZES[i]);

    // The result keeps one vertical position whatever its font size.
    const int center_y = area.y + area.h - gui_space_1() - gui_font_line_height(calc_font(RESULT_FONT_SIZES[0])) / 2;
    int result_y = center_y - gui_font_line_height(result_font) / 2;
    if (result_y < area.y)
        result_y = area.y;
    calc_draw_right_aligned(win, result_font, area, result_y, grouped, CALC_TEXT);

    if (state->expression[0]) {
        const GuiFont *expr_font = calc_font(EXPRESSION_FONT_SIZE);
        int expr_y = result_y - gui_font_line_height(expr_font) - gui_space_0_5();
        if (expr_y >= area.y)
            calc_draw_right_aligned(win, expr_font, area, expr_y, state->expression, CALC_TEXT_MUTED);
    }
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
        "Type digits and operators on the keyboard",           "Enter or = evaluates, Backspace deletes the last digit",
        "Delete clears the entry, Esc clears everything (AC)", "% divides by 100, +/- flips the sign",
        "Edit > Copy Result copies the display (Ctrl+C)",
    };
    widget_help_draw(win, (int)win->width, (int)win->height, "Calculator Help", tips, 5);
}

// Anti-aliased coverage of a stroke of the given half width around a segment.
static int calc_stroke_coverage(float px, float py, const float *seg, float half_w)
{
    float dx = seg[2] - seg[0];
    float dy = seg[3] - seg[1];
    float t = ((px - seg[0]) * dx + (py - seg[1]) * dy) / (dx * dx + dy * dy);
    if (t < 0.0f)
        t = 0.0f;
    else if (t > 1.0f)
        t = 1.0f;
    float ex = px - (seg[0] + dx * t);
    float ey = py - (seg[1] + dy * t);
    float cov = half_w + 0.5f - sqrtf(ex * ex + ey * ey);
    if (cov <= 0.0f)
        return 0;
    return cov >= 1.0f ? 255 : (int)(cov * 255.0f);
}

// Backspace glyph: an outlined left-pointing tag with a cross, drawn as the
// union of round-capped strokes.
static void calc_draw_backspace_icon(Surface *win, const Rect &key, uint32_t color)
{
    const float cx = key.x + key.w * 0.5f;
    const float cy = key.y + key.h * 0.5f;
    const float w = key.w * 0.5f;
    const float h = w * 0.72f;
    const float nose = h * 0.5f;
    const float left = cx - w * 0.5f;
    const float right = cx + w * 0.5f;
    const float top = cy - h * 0.5f;
    const float bottom = cy + h * 0.5f;
    const float cross_x = (left + nose + right) * 0.5f;
    const float arm = h * 0.2f;
    const float segs[7][4] = {
        {left, cy, left + nose, top},
        {left + nose, top, right, top},
        {right, top, right, bottom},
        {right, bottom, left + nose, bottom},
        {left + nose, bottom, left, cy},
        {cross_x - arm, cy - arm, cross_x + arm, cy + arm},
        {cross_x - arm, cy + arm, cross_x + arm, cy - arm},
    };
    const float half_w = gui_scaled_metric(5) * 0.25f;

    int x0 = (int)(left - half_w - 1.0f);
    int x1 = (int)(right + half_w + 2.0f);
    int y0 = (int)(top - half_w - 1.0f);
    int y1 = (int)(bottom + half_w + 2.0f);
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int)win->width)
        x1 = (int)win->width;
    if (y1 > (int)win->height)
        y1 = (int)win->height;

    const uint32_t stride = win->pitch / 4;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = win->buffer + (size_t)py * stride;
        for (int px = x0; px < x1; px++) {
            int coverage = 0;
            for (const float *seg : segs) {
                int c = calc_stroke_coverage(px + 0.5f, py + 0.5f, seg, half_w);
                if (c > coverage)
                    coverage = c;
            }
            if (coverage)
                row[px] = gui_blend_pixel(row[px], color, (uint8_t)coverage);
        }
    }
}

// Key glyph sizes follow the key diameter, rounded to whole 4 px steps so the
// sizes the UI scales produce share a few cached font instances.
static const GuiFont *calc_key_font(int diameter, int numerator, int denominator)
{
    int px = (diameter * numerator + denominator - 1) / denominator;
    return gui_font_instance(gui_font_default(), (px + 2) & ~3, nullptr);
}

static void calc_draw_button(Surface *win, const WidgetButton *widget, const ButtonDef &button, bool armed,
                             int diameter)
{
    const Rect &rect = widget->rect;
    uint32_t bg = CALC_KEY_OPERATOR;
    if (button.kind == KeyKind::Number)
        bg = CALC_KEY_NUMBER;
    else if (button.kind == KeyKind::Utility)
        bg = CALC_KEY_UTILITY;
    uint32_t fg = CALC_TEXT;
    if (armed) { // the pending operator stays inverted until there is a result
        uint32_t swap = bg;
        bg = fg;
        fg = swap;
    }
    if (widget->hovered)
        bg = gui_blend_pixel(bg, COLOR_WHITE, 30);
    if (widget->pressed)
        bg = gui_blend_pixel(bg, 0xFF000000u, 60);
    gui_fill_rounded_rect(win, rect.x, rect.y, rect.w, rect.h, rect.w / 2, bg);

    if (button.action == BtnAction::Backspace) {
        calc_draw_backspace_icon(win, rect, fg);
        return;
    }

    int numerator = 9; // digits
    int denominator = 16;
    if (button.kind == KeyKind::Operator) {
        numerator = 5;
        denominator = 8;
    } else if (button.kind == KeyKind::Utility) {
        numerator = 15;
        denominator = 32;
    }
    const GuiFont *font = calc_key_font(diameter, numerator, denominator);
    int x = rect.x + (rect.w - gui_measure_text(font, button.label)) / 2;
    int y = gui_align_text_y(font, rect.y, rect.h);
    // Math glyphs sit above the visual center of a text line; lift them back.
    const bool math_glyph = button.kind == KeyKind::Operator || button.action == BtnAction::Percent ||
                            button.action == BtnAction::ToggleSign;
    if (math_glyph)
        y -= gui_font_line_height(font) / 13;
    if (widget->pressed)
        y++;
    gui_draw_text_clipped(win, font, x, y, rect.w, button.label, fg, 0);
}

static void render_full_ui(Surface *win, CalcApp *app)
{
    compute_layout(win, &app->rects);

    gui_fill_surface(win, CALC_BG);
    render_display(win, &app->state, &app->rects);

    int armed_r, armed_c;
    bool has_armed = calc_armed_cell(app->state, &armed_r, &armed_c);
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            app->buttons[r][c].rect = app->rects.buttons[r][c];
            calc_draw_button(win, &app->buttons[r][c], k_buttons[r][c], has_armed && r == armed_r && c == armed_c,
                             app->rects.key_size);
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
    gui_menu_model_add_item(&model, edit, "Clear Entry", CALC_MENU_CLEAR, 0, "Del");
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
            if (calc_dispatch_key(&calc->state, (uint8_t)ev->key.c))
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
            calc_dispatch_action(&calc->state, {"", KeyKind::Utility, BtnAction::Clear, 0});
            app_invalidate_all(app);
            break;
        case CALC_MENU_CLEAR_ALL:
            calc_dispatch_action(&calc->state, {"AC", KeyKind::Utility, BtnAction::ClearAll, 0});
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
    // A fixed compact keypad: not resizable, so the layout only varies with
    // the UI scale. Keep the maximize traffic light visible but inactive.
    config.flags = WIN_FLAG_NO_MAXIMIZE;
    config.width = gui_scaled_metric(260);
    config.height = gui_scaled_metric(452);
    config.idle_ms = 16;
    config.on_draw = calc_draw;
    config.on_event = calc_event;
    config.on_menu = calc_menu;
    config.on_menus = calc_menus;

    return app_run(&config, &calc);
}
