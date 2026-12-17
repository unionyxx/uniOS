// Shared text-field editing on the TextEdit core: pixel hit testing, caret
// scrolling and the field renderer (selection wash + positioned caret).
// Split out of gui.cpp so every input surface links one implementation.
#include <string.h>

#include "font_internal.h"
#include "gui.h"

uint32_t gui_text_selection_color()
{
    return 0x55000000u | (g_gui_style.accent & 0x00FFFFFFu);
}

size_t gui_textedit_index_at(const GuiFont *font, const TextEdit *te, int px)
{
    if (!te || !te->text)
        return 0;
    size_t view = te->view > te->len ? te->len : te->view;
    if (px <= 0)
        return view;
    if (!font) {
        size_t idx = view + (size_t)(px / 8);
        return idx > te->len ? te->len : idx;
    }

    // Walk glyphs from the view origin; the click lands before the first glyph
    // whose midpoint is past the pointer, else after the last glyph.
    GuiTextWalk walk;
    gui_text_walk_init(&walk, font, te->text + view, te->len - view);
    uint32_t cp = 0;
    int32_t pos26 = 0;
    size_t consumed = 0;
    size_t idx = view;
    const int32_t target = (int32_t)px * 64;
    const GuiGlyph *glyph;
    while ((glyph = gui_text_walk_next(&walk, &cp, &pos26, &consumed)) != nullptr) {
        if (target < pos26 + glyph->advance_x26 / 2)
            return idx;
        idx += consumed;
    }
    return idx;
}

void gui_textedit_scroll_to_cursor(const GuiFont *font, TextEdit *te, int budget_px)
{
    if (!te || !te->text)
        return;
    if (te->view > te->len)
        te->view = te->len;
    if (te->view > te->cursor) {
        // Caret left of the view (jump/home/selection): snap it into view.
        te->view = te->cursor;
        return;
    }
    if (budget_px < 0)
        budget_px = 0;
    int total = gui_measure_text_n(font, te->text + te->view, te->cursor - te->view);
    if (total <= budget_px)
        return;

    if (!font) {
        size_t keep = (size_t)(budget_px / 8);
        te->view = te->cursor > keep ? te->cursor - keep : 0;
        return;
    }

    // Advance the view until the remaining pen to the caret fits the budget:
    // skip glyphs while their accumulated advance is below total - budget.
    const int need = total - budget_px;
    GuiTextWalk walk;
    gui_text_walk_init(&walk, font, te->text + te->view, te->cursor - te->view);
    uint32_t cp = 0;
    int32_t pos26 = 0;
    size_t consumed = 0;
    size_t off = 0;
    while (gui_text_walk_next(&walk, &cp, &pos26, &consumed) != nullptr) {
        off += consumed;
        if ((int)(((uint32_t)walk.pen26 + 32u) >> 6) >= need)
            break;
    }
    te->view += off;
    if (te->view > te->cursor)
        te->view = te->cursor;
}

void gui_draw_text_edit(Surface *s, int x, int y, int w, int h, TextEdit *te, bool focused, bool hovered)
{
    if (!s || !te || !te->text || w <= 0 || h <= 0)
        return;
    const int space_1 = gui_space_1();
    const int space_2 = gui_space_2();
    const uint32_t bg = g_gui_style.app_bg;
    int r = gui_corner_radius(w, h, gui_radius_field());

    gui_fill_rounded_rect(s, x, y, w, h, r, bg);
    if (focused) {
        gui_draw_rounded_rect(s, x, y, w, h, r, g_gui_style.accent);
    } else {
        uint32_t border = gui_edge_wash_color();
        if (hovered)
            border = gui_theme_is_light() ? 0x2A000000u : 0x22FFFFFFu;
        gui_draw_rounded_rect(s, x, y, w, h, r, border);
    }

    const GuiFont *font = gui_font_default();
    int text_y = gui_align_text_y(font, y, h);
    int caret_w = gui_scaled_metric(1);
    if (caret_w < 1)
        caret_w = 1;
    int caret_h = h - space_1 * 2;
    if (caret_h < 4)
        caret_h = 4;
    int caret_y = y + (h - caret_h) / 2;
    int content_x = x + space_1;
    int max_text_w = w - space_2 - space_1;
    if (max_text_w < 0)
        max_text_w = 0;

    if (focused)
        gui_textedit_scroll_to_cursor(font, te, max_text_w - caret_w - 2);
    size_t view = focused ? te->view : 0;
    if (view > te->len)
        view = te->len;
    const char *shown = te->text + view;
    size_t shown_len = te->len - view;

    // Selection wash under the text, clipped to the content area.
    if (focused && textedit_selected(te)) {
        size_t ss = textedit_sel_start(te);
        size_t se = textedit_sel_end(te);
        if (se > view) {
            if (ss < view)
                ss = view;
            int sx = gui_measure_text_n(font, te->text + view, ss - view);
            int sw = gui_measure_text_n(font, te->text + ss, se - ss);
            int left = content_x + sx;
            int right = left + sw;
            if (left < content_x)
                left = content_x;
            if (right > content_x + max_text_w)
                right = content_x + max_text_w;
            if (right > left)
                gui_fill_rect_blend(s, left, caret_y, right - left, caret_h, gui_text_selection_color());
        }
    }

    // Text: hard-clipped to the content rect (no ellipsis while editing); the
    // view offset already keeps the caret visible. bg 0 keeps the wash visible.
    if (font) {
        int shown_w = gui_measure_text_n(font, shown, shown_len);
        gui_draw_text_rect_clipped(s, font, content_x, text_y, shown_w, content_x, y, max_text_w, h, shown,
                                   g_gui_style.text, 0);
    } else {
        gui_draw_text_clipped(s, nullptr, content_x, text_y, max_text_w, shown, g_gui_style.text, bg);
    }

    if (focused) {
        int cx = gui_measure_text_n(font, te->text + view, te->cursor - view);
        if (cx < 0)
            cx = 0;
        if (cx > max_text_w - caret_w)
            cx = max_text_w - caret_w;
        gui_fill_rect(s, content_x + cx + 1, caret_y, caret_w, caret_h, g_gui_style.accent);
    }
}
