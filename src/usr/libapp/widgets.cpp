#include "widgets.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool widget_contains(Rect rect, int x, int y)
{
    return rect.w > 0 && rect.h > 0 && x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h;
}

int widget_hit_rects(const Rect *rects, int count, int x, int y)
{
    if (!rects)
        return -1;
    for (int i = 0; i < count; i++) {
        if (widget_contains(rects[i], x, y))
            return i;
    }
    return -1;
}

static bool event_left_down(const Event *ev)
{
    return ev->type == EVT_MOUSE_DOWN && ev->mouse.button == 1;
}

static bool event_left_up(const Event *ev)
{
    return ev->type == EVT_MOUSE_UP && ev->mouse.button == 1;
}

static bool event_clears_hover(const Event *ev)
{
    return ev->type == EVT_UNFOCUS || ev->type == EVT_MOUSE_LEAVE;
}

// Hover state machine shared by the rect-based widgets: UNFOCUS/MOUSE_LEAVE
// clears the flag, MOUSE_MOVE tracks containment. Returns WIDGET_CHANGED only
// when the flag actually flipped, so callers can invalidate just on change.
static int widget_hover_track(bool *hovered, Rect rect, const Event *ev)
{
    if (event_clears_hover(ev)) {
        if (!*hovered)
            return WIDGET_NONE;
        *hovered = false;
        return WIDGET_CHANGED;
    }
    if (ev->type == EVT_MOUSE_MOVE) {
        bool over = widget_contains(rect, ev->mouse.x, ev->mouse.y);
        if (over == *hovered)
            return WIDGET_NONE;
        *hovered = over;
        return WIDGET_CHANGED;
    }
    return WIDGET_NONE;
}

// --- Region list / grid --------------------------------------------------------

void widget_regions_reset(WidgetRegions *r)
{
    if (!r)
        return;
    r->hovered = -1;
    r->pressed = -1;
}

int widget_regions_event(WidgetRegions *r, const Rect *rects, int count, const Event *ev, int *out_index)
{
    if (out_index)
        *out_index = -1;
    if (!r || !ev)
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        int changed = (r->hovered >= 0 || r->pressed >= 0) ? WIDGET_CHANGED : WIDGET_NONE;
        r->hovered = -1;
        r->pressed = -1;
        return changed;
    }

    if (ev->type == EVT_MOUSE_MOVE) {
        int index = widget_hit_rects(rects, count, ev->mouse.x, ev->mouse.y);
        int changed = WIDGET_NONE;
        if (index != r->hovered) {
            r->hovered = index;
            changed = WIDGET_CHANGED;
        }
        // Moving off a held region cancels the press visually (release-to-apply).
        if (!r->fire_on_down && r->pressed >= 0 && index != r->pressed) {
            r->pressed = -1;
            changed = WIDGET_CHANGED;
        }
        return changed;
    }

    if (event_left_down(ev)) {
        int index = widget_hit_rects(rects, count, ev->mouse.x, ev->mouse.y);
        if (index < 0)
            return WIDGET_NONE;
        r->hovered = index;
        if (r->fire_on_down) {
            if (out_index)
                *out_index = index;
            return WIDGET_CHANGED | WIDGET_CLICKED;
        }
        r->pressed = index;
        return WIDGET_CHANGED;
    }

    if (event_left_up(ev) && !r->fire_on_down) {
        int pressed = r->pressed;
        r->pressed = -1;
        if (pressed < 0)
            return WIDGET_NONE;
        int index = widget_hit_rects(rects, count, ev->mouse.x, ev->mouse.y);
        if (index == pressed) {
            if (out_index)
                *out_index = pressed;
            return WIDGET_CHANGED | WIDGET_CLICKED;
        }
        return WIDGET_CHANGED;
    }

    return WIDGET_NONE;
}

// --- Button -----------------------------------------------------------------

void widget_button_reset(WidgetButton *b)
{
    if (!b)
        return;
    b->hovered = false;
    b->pressed = false;
}

int widget_button_event(WidgetButton *b, const Event *ev)
{
    if (!b || !ev || gui_rect_is_empty(b->rect))
        return WIDGET_NONE;

    int changed = widget_hover_track(&b->hovered, b->rect, ev);
    // Moving off a held button (or leaving the window) cancels the press.
    if ((ev->type == EVT_MOUSE_MOVE || event_clears_hover(ev)) && b->pressed && !b->hovered) {
        b->pressed = false;
        changed = WIDGET_CHANGED;
    }

    if (event_left_down(ev) && widget_contains(b->rect, ev->mouse.x, ev->mouse.y)) {
        b->pressed = true;
        changed = WIDGET_CHANGED;
        if (b->fire_on_down)
            changed |= WIDGET_CLICKED;
    } else if (event_left_up(ev) && b->pressed) {
        b->pressed = false;
        changed = WIDGET_CHANGED;
        // fire_on_down buttons already reported CLICKED on the press; only
        // fire-on-release buttons click again here.
        if (!b->fire_on_down && widget_contains(b->rect, ev->mouse.x, ev->mouse.y))
            changed |= WIDGET_CLICKED;
    }

    return changed;
}

void widget_button_draw(Surface *s, const WidgetButton *b, const char *label, bool primary, bool armed)
{
    if (!s || !b || gui_rect_is_empty(b->rect))
        return;
    gui_app_draw_button_ex(s, b->rect.x, b->rect.y, b->rect.w, b->rect.h, label, primary, armed, b->hovered,
                           b->pressed);
}

// --- Toggle row ---------------------------------------------------------------

void widget_toggle_reset(WidgetToggle *t)
{
    if (t)
        t->hovered = false;
}

int widget_toggle_event(WidgetToggle *t, const Event *ev)
{
    if (!t || !ev || gui_rect_is_empty(t->rect))
        return WIDGET_NONE;

    int changed = widget_hover_track(&t->hovered, t->rect, ev);
    if (event_left_down(ev) && widget_contains(t->rect, ev->mouse.x, ev->mouse.y))
        changed = WIDGET_CLICKED;
    return changed;
}

void widget_toggle_draw(Surface *s, const WidgetToggle *t, const char *label, const char *detail, bool on)
{
    if (!s || !t || gui_rect_is_empty(t->rect))
        return;
    gui_app_draw_toggle_row(s, t->rect.x, t->rect.y, t->rect.w, t->rect.h, GUI_GLYPH_NONE, label, detail, on, false,
                            t->hovered);
}

// --- Slider ------------------------------------------------------------------

void widget_slider_reset(WidgetSlider *slider)
{
    if (!slider)
        return;
    slider->hovered = false;
    slider->dragging = false;
}

// Track geometry must match what the draw path renders so drag mapping lines
// up with the visible bar (compact bars are thin and span the full width).
static Rect slider_track_rect(const WidgetSlider *s)
{
    if (s->compact)
        return gui_app_slider_compact_track_rect(s->rect.x, s->rect.y, s->rect.w, s->rect.h);
    return gui_app_slider_track_rect(s->rect.x, s->rect.y, s->rect.w, s->rect.h);
}

int widget_slider_event(WidgetSlider *slider, const Event *ev, uint32_t max_value)
{
    if (!slider || !ev || gui_rect_is_empty(slider->rect))
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        int changed = widget_hover_track(&slider->hovered, slider->rect, ev);
        slider->dragging = false;
        return changed;
    }

    if (slider->dragging) {
        if (ev->type == EVT_MOUSE_MOVE || event_left_down(ev)) {
            Rect track = slider_track_rect(slider);
            uint32_t next = gui_app_slider_value_from_x(ev->mouse.x, &track, max_value);
            if (next == slider->value)
                return WIDGET_NONE;
            slider->value = next;
            return WIDGET_CHANGED;
        }
        if (event_left_up(ev)) {
            slider->dragging = false;
            return WIDGET_CHANGED | WIDGET_CLICKED;
        }
        return WIDGET_NONE;
    }

    int changed = widget_hover_track(&slider->hovered, slider->rect, ev);
    if (event_left_down(ev) && widget_contains(slider->rect, ev->mouse.x, ev->mouse.y)) {
        slider->dragging = true;
        Rect track = slider_track_rect(slider);
        slider->value = gui_app_slider_value_from_x(ev->mouse.x, &track, max_value);
        changed = WIDGET_CHANGED;
    }
    return changed;
}

void widget_slider_draw(Surface *s, const WidgetSlider *slider, const char *label, uint32_t max_value)
{
    widget_slider_draw_ex(s, slider, label, max_value, nullptr);
}

void widget_slider_draw_ex(Surface *s, const WidgetSlider *slider, const char *label, uint32_t max_value,
                           const char *value_text)
{
    if (!s || !slider || gui_rect_is_empty(slider->rect))
        return;
    if (slider->compact) {
        gui_app_draw_slider_compact(s, slider->rect.x, slider->rect.y, slider->rect.w, slider->rect.h, slider->value,
                                    max_value, slider->hovered || slider->dragging);
        return;
    }
    gui_app_draw_slider(s, slider->rect.x, slider->rect.y, slider->rect.w, slider->rect.h, label, slider->value,
                        max_value, slider->hovered || slider->dragging, value_text);
}

// --- Segmented control ----------------------------------------------------------

void widget_segment_reset(WidgetSegment *seg)
{
    if (seg)
        seg->hovered_index = -1;
}

static int widget_segment_index_at(const WidgetSegment *seg, int count, int x, int y)
{
    if (!seg || count <= 0 || !widget_contains(seg->rect, x, y))
        return -1;
    int index = (x - seg->rect.x) * count / seg->rect.w;
    if (index < 0)
        index = 0;
    if (index >= count)
        index = count - 1;
    return index;
}

int widget_segment_event(WidgetSegment *seg, const Event *ev, int count, int *out_index)
{
    if (out_index)
        *out_index = -1;
    if (!seg || !ev || count <= 0 || gui_rect_is_empty(seg->rect))
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        if (seg->hovered_index < 0)
            return WIDGET_NONE;
        seg->hovered_index = -1;
        return WIDGET_CHANGED;
    }

    if (ev->type == EVT_MOUSE_MOVE) {
        int index = widget_segment_index_at(seg, count, ev->mouse.x, ev->mouse.y);
        if (index == seg->hovered_index)
            return WIDGET_NONE;
        seg->hovered_index = index;
        return WIDGET_CHANGED;
    }

    if (event_left_down(ev)) {
        int index = widget_segment_index_at(seg, count, ev->mouse.x, ev->mouse.y);
        if (index < 0)
            return WIDGET_NONE;
        if (out_index)
            *out_index = index;
        return WIDGET_CLICKED;
    }

    return WIDGET_NONE;
}

void widget_segment_draw(Surface *s, const WidgetSegment *seg, const char *const *labels, int count, int selected)
{
    if (!s || !seg || count <= 0 || gui_rect_is_empty(seg->rect))
        return;
    gui_app_draw_segmented_choice(s, seg->rect.x, seg->rect.y, seg->rect.w, seg->rect.h, labels, count, selected,
                                  seg->hovered_index);
}

// --- Text field -----------------------------------------------------------------

void widget_field_init(WidgetField *f, char *buf, size_t capacity)
{
    if (!f)
        return;
    memset(f, 0, sizeof(*f));
    textedit_init(&f->edit, buf, capacity);
}

void widget_field_reset(WidgetField *f)
{
    if (!f)
        return;
    free(f->undo_text);
    memset(f, 0, sizeof(*f));
}

void widget_field_set(WidgetField *f, const char *value)
{
    if (!f)
        return;
    textedit_set(&f->edit, value);
}

size_t widget_field_len(const WidgetField *f)
{
    return f ? f->edit.len : 0;
}

// Snapshot the pre-edit state for single-level undo (lazy allocation).
static void field_undo_snapshot(WidgetField *f)
{
    TextEdit *te = &f->edit;
    if (!f->undo_text) {
        f->undo_text = (char *)malloc(te->capacity);
        if (!f->undo_text)
            return;
    }
    memcpy(f->undo_text, te->text, te->len + 1);
    f->undo_len = te->len;
    f->undo_cursor = te->cursor;
    f->undo_anchor = te->anchor;
}

// Swap current <-> snapshot: Ctrl+Z undoes the last mutation, Ctrl+Y redoes it.
static bool field_undo_swap(WidgetField *f)
{
    TextEdit *te = &f->edit;
    if (!f->undo_text)
        return false;
    char *tmp = (char *)malloc(te->capacity);
    if (!tmp)
        return false;
    size_t cur_len = te->len, cur_cursor = te->cursor, cur_anchor = te->anchor;
    memcpy(tmp, te->text, cur_len + 1);
    memcpy(te->text, f->undo_text, f->undo_len + 1);
    memcpy(f->undo_text, tmp, cur_len + 1);
    te->len = f->undo_len;
    te->cursor = f->undo_cursor;
    te->anchor = f->undo_anchor;
    f->undo_len = cur_len;
    f->undo_cursor = cur_cursor;
    f->undo_anchor = cur_anchor;
    if (te->view > te->len)
        te->view = te->len;
    free(tmp);
    return true;
}

static bool field_copy_selection(WidgetField *f)
{
    char text[MENU_CLIPBOARD_CAP + 1];
    size_t n = textedit_copy(&f->edit, text, sizeof(text));
    if (n == 0)
        return false;
    return gui_clipboard_copy(text, n);
}

static bool field_cut_selection(WidgetField *f)
{
    char text[MENU_CLIPBOARD_CAP + 1];
    field_undo_snapshot(f);
    size_t n = textedit_cut(&f->edit, text, sizeof(text));
    if (n == 0)
        return false;
    return gui_clipboard_copy(text, n);
}

static bool field_paste(WidgetField *f)
{
    char text[MENU_CLIPBOARD_CAP + 1];
    size_t n = 0;
    if (!gui_clipboard_paste(text, sizeof(text), &n) || n == 0)
        return false;
    field_undo_snapshot(f);
    return textedit_insert(&f->edit, text, n);
}

// WIDGET_CHANGED when the buffer, cursor or selection moved.
static int field_changed_since(const WidgetField *f, size_t cursor, size_t anchor, bool buf_changed)
{
    if (buf_changed || f->edit.cursor != cursor || f->edit.anchor != anchor)
        return WIDGET_CHANGED;
    return WIDGET_NONE;
}

static int field_key(WidgetField *f, const Event *ev)
{
    TextEdit *te = &f->edit;
    const unsigned char c = (unsigned char)ev->key.c;
    const size_t cursor = te->cursor, anchor = te->anchor;

    if (c == '\n' || c == '\r')
        return WIDGET_FIELD_ENTER;
    if (c == 27) {
        f->focused = false;
        te->view = 0;
        return WIDGET_CHANGED | WIDGET_FIELD_BLUR;
    }

    bool buf_changed = false;
    switch (c) {
        case '\b':
        case 127:
            field_undo_snapshot(f);
            buf_changed = textedit_backspace(te);
            break;
        case KEY_DELETE:
            field_undo_snapshot(f);
            buf_changed = textedit_delete(te);
            break;
        case KEY_CTRL_BACKSPACE:
        case 23: // Ctrl+W
            field_undo_snapshot(f);
            buf_changed = textedit_delete_word_back(te);
            break;
        case KEY_CTRL_DELETE:
            field_undo_snapshot(f);
            buf_changed = textedit_delete_word_forward(te);
            break;
        case KEY_LEFT_ARROW:
            textedit_move(te, -1, false);
            break;
        case KEY_RIGHT_ARROW:
            textedit_move(te, 1, false);
            break;
        case KEY_SHIFT_LEFT:
            textedit_move(te, -1, true);
            break;
        case KEY_SHIFT_RIGHT:
            textedit_move(te, 1, true);
            break;
        case KEY_CTRL_LEFT:
            textedit_move_word(te, -1, false);
            break;
        case KEY_CTRL_RIGHT:
            textedit_move_word(te, 1, false);
            break;
        case KEY_CTRL_SHIFT_LEFT:
            textedit_move_word(te, -1, true);
            break;
        case KEY_CTRL_SHIFT_RIGHT:
            textedit_move_word(te, 1, true);
            break;
        case KEY_HOME:
            textedit_move_home(te, false);
            break;
        case KEY_END:
        case 5: // Ctrl+E
            textedit_move_end(te, false);
            break;
        case KEY_SHIFT_HOME:
            textedit_move_home(te, true);
            break;
        case KEY_SHIFT_END:
            textedit_move_end(te, true);
            break;
        case KEY_CTRL_HOME:
            textedit_move_home(te, false);
            break;
        case KEY_CTRL_END:
            textedit_move_end(te, false);
            break;
        case KEY_CTRL_INSERT:
            return field_copy_selection(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case KEY_SHIFT_INSERT:
            return field_paste(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case KEY_SHIFT_DELETE:
            return field_cut_selection(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case 1: // Ctrl+A
            textedit_select_all(te);
            break;
        case 3: // Ctrl+C
            return field_copy_selection(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case 24: // Ctrl+X
            return field_cut_selection(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case 22: // Ctrl+V
            return field_paste(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case 26: // Ctrl+Z (Ctrl+Shift+Z redoes)
        case 25: // Ctrl+Y — single-level undo toggles both ways
            return field_undo_swap(f) ? WIDGET_CHANGED : WIDGET_NONE;
        case 21: // Ctrl+U
            field_undo_snapshot(f);
            buf_changed = textedit_kill_to_start(te);
            break;
        case 11: // Ctrl+K
            field_undo_snapshot(f);
            buf_changed = textedit_kill_to_end(te);
            break;
        default:
            if (c >= 32 && c <= 126) {
                field_undo_snapshot(f);
                buf_changed = textedit_insert_char(te, (char)c);
            }
            break;
    }
    return field_changed_since(f, cursor, anchor, buf_changed);
}

int widget_field_event(WidgetField *f, Rect rect, const Event *ev)
{
    if (!f || !ev || !f->edit.text || f->edit.capacity == 0)
        return WIDGET_NONE;
    TextEdit *te = &f->edit;

    // Losing window focus blurs; the pointer merely leaving the window only
    // clears hover (keyboard focus and an active selection drag survive).
    if (ev->type == EVT_UNFOCUS) {
        int changed = widget_hover_track(&f->hovered, rect, ev);
        f->dragging = false;
        if (f->focused) {
            f->focused = false;
            te->view = 0;
            changed = WIDGET_CHANGED | WIDGET_FIELD_BLUR;
        }
        return changed;
    }
    if (ev->type == EVT_MOUSE_LEAVE)
        return widget_hover_track(&f->hovered, rect, ev);

    if (ev->type == EVT_MOUSE_MOVE) {
        int changed = gui_rect_is_empty(rect) ? WIDGET_NONE : widget_hover_track(&f->hovered, rect, ev);
        if (f->dragging) {
            // Selection extends only while the button is held. Move events carry
            // the held button, so a released-button move ends the drag even if the
            // app never forwarded the mouse-up: plain hover must not select.
            if (ev->mouse.button != 1) {
                f->dragging = false; // selection stays as-is until the next click
            } else if (f->focused && !gui_rect_is_empty(rect)) {
                int px = ev->mouse.x - (rect.x + gui_space_1());
                size_t idx = gui_textedit_index_at(gui_font_default(), te, px);
                if (idx != te->cursor) {
                    te->cursor = idx; // anchor stays at the press point
                    changed |= WIDGET_CHANGED;
                }
            }
        }
        return changed;
    }

    if (event_left_down(ev) && !gui_rect_is_empty(rect)) {
        if (widget_contains(rect, ev->mouse.x, ev->mouse.y)) {
            const bool was_focused = f->focused;
            f->focused = true;
            int px = ev->mouse.x - (rect.x + gui_space_1());
            size_t idx = gui_textedit_index_at(gui_font_default(), te, px);
            uint64_t now = get_ticks();
            if (was_focused && f->click_count >= 1 && now - f->last_click_ticks < 400)
                f->click_count++;
            else
                f->click_count = 1;
            f->last_click_ticks = now;
            if (f->click_count == 2) {
                textedit_select_word(te, idx);
            } else if (f->click_count >= 3) {
                textedit_select_all(te);
                f->click_count = 0; // next click starts a fresh sequence
            } else {
                te->cursor = idx;
                te->anchor = idx;
            }
            f->dragging = true;
            return WIDGET_CHANGED;
        }
        if (f->focused) {
            f->focused = false;
            f->dragging = false;
            te->view = 0;
            return WIDGET_CHANGED | WIDGET_FIELD_BLUR;
        }
        return WIDGET_NONE;
    }

    if (event_left_up(ev)) {
        if (f->dragging) {
            f->dragging = false;
            return WIDGET_CHANGED;
        }
        return WIDGET_NONE;
    }

    if (ev->type == EVT_KEY_DOWN && f->focused && ev->key.c != 0)
        return field_key(f, ev);

    return WIDGET_NONE;
}

void widget_field_draw(Surface *s, WidgetField *f, int x, int y, int w, int h)
{
    if (!s || !f)
        return;
    gui_draw_text_edit(s, x, y, w, h, &f->edit, f->focused, f->hovered);
}

// --- Popup menu --------------------------------------------------------------------

static uint32_t g_widget_popup_open_serial = 0;

void widget_popup_reset(WidgetPopup *p)
{
    if (!p)
        return;
    memset(p, 0, sizeof(*p));
    p->hovered = -1;
}

void widget_popup_open(WidgetPopup *p, const GuiMenuItem *items, int count, int at_x, int at_y, int canvas_w,
                       int view_y, int view_h, int min_width)
{
    if (!p)
        return;
    widget_popup_reset(p);
    if (!items || count <= 0)
        return;
    p->open_serial = ++g_widget_popup_open_serial;
    if (p->open_serial == 0)
        p->open_serial = ++g_widget_popup_open_serial;

    p->items = items;
    p->count = count;
    p->w = gui_popup_menu_width(items, count, min_width);
    p->h = gui_popup_menu_height(items, count);
    p->x = at_x;
    p->y = at_y;
    if (p->x + p->w > canvas_w)
        p->x = canvas_w - p->w - gui_space_1();
    if (p->y + p->h > view_y + view_h)
        p->y = view_y + view_h - p->h - gui_space_1();
    if (p->x < 0)
        p->x = 0;
    if (p->y < view_y)
        p->y = view_y;
    p->hovered = gui_popup_menu_hit_test(items, count, p->x, p->y, p->w, at_x, at_y);
    p->open = true;
}

void widget_popup_close(WidgetPopup *p)
{
    if (p)
        p->open = false;
}

int widget_popup_event(WidgetPopup *p, const Event *ev)
{
    if (!p || !p->open || !ev)
        return WIDGET_POPUP_NONE;

    if (event_clears_hover(ev)) {
        if (p->hovered < 0)
            return WIDGET_POPUP_NONE;
        p->hovered = -1;
        return WIDGET_POPUP_HOVERED;
    }

    if (ev->type == EVT_MOUSE_MOVE) {
        int hovered = gui_popup_menu_hit_test(p->items, p->count, p->x, p->y, p->w, ev->mouse.x, ev->mouse.y);
        if (hovered == p->hovered)
            return WIDGET_POPUP_NONE;
        p->hovered = hovered;
        return WIDGET_POPUP_HOVERED;
    }

    if (event_left_down(ev)) {
        int index = gui_popup_menu_hit_test(p->items, p->count, p->x, p->y, p->w, ev->mouse.x, ev->mouse.y);
        p->open = false;
        if (index >= 0 && p->items[index].enabled)
            return index;
        return WIDGET_POPUP_DISMISSED;
    }

    return WIDGET_POPUP_NONE;
}

void widget_popup_draw(Surface *s, const WidgetPopup *p)
{
    if (!s || !p || !p->open || !p->items || p->count <= 0)
        return;
    const Registry *registry = gui_registry();
    const uint32_t transparency = registry ? registry->transparency_level : 180;
    const int radius = gui_corner_radius(p->w, p->h, gui_radius_utility());
    const GuiGlassPanelStyle style = gui_glass_menu_style_for_ui(radius, transparency);
    gui_draw_popup_menu_material_clipped(s, p->x, p->y, p->w, p->items, p->count, p->hovered, nullptr, nullptr,
                                         GUI_POPUP_MENU_GLASS, &style, 0, 0, 0, 0);
}

// --- Modal dialog ---------------------------------------------------------------------

void widget_dialog_open(WidgetDialog *d, bool has_field, bool has_cancel, const char *prefill)
{
    if (!d)
        return;
    widget_field_reset(&d->field); // free any undo snapshot before the memset
    memset(d, 0, sizeof(*d));
    d->open = true;
    d->has_field = has_field;
    d->has_cancel = has_cancel;
    widget_field_init(&d->field, d->input, sizeof(d->input));
    if (has_field) {
        widget_field_set(&d->field, prefill);
        d->field.focused = true; // typing works immediately, no click needed
    }
}

void widget_dialog_close(WidgetDialog *d)
{
    if (d)
        d->open = false;
}

const char *widget_dialog_input(const WidgetDialog *d)
{
    return (d && d->has_field) ? d->input : "";
}

int widget_dialog_event(WidgetDialog *d, const Event *ev)
{
    if (!d || !d->open || !ev)
        return WIDGET_NONE;

    if (ev->type == EVT_KEY_DOWN && ev->key.c != 0) {
        char c = ev->key.c;
        if (c == '\n' || c == '\r')
            return WIDGET_DIALOG_CONFIRM;
        if ((uint8_t)c == 27)
            return d->has_cancel ? WIDGET_DIALOG_CANCEL : WIDGET_DIALOG_CONFIRM;
        if (d->has_field) {
            int rc = widget_field_event(&d->field, d->layout.field, ev);
            if (rc & WIDGET_FIELD_ENTER)
                return WIDGET_DIALOG_CONFIRM;
            if (rc & WIDGET_FIELD_BLUR)
                return WIDGET_DIALOG_CANCEL;
            return rc & WIDGET_CHANGED ? WIDGET_CHANGED : WIDGET_NONE;
        }
        return WIDGET_NONE;
    }

    // The layout rects only become valid on the first draw; ignore mouse input
    // until then so a queued click cannot dismiss an unrendered dialog.
    if (gui_rect_is_empty(d->layout.confirm))
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        int changed = WIDGET_NONE;
        if (d->hover != 0 || d->pressed != 0) {
            d->hover = 0;
            d->pressed = 0;
            changed = WIDGET_CHANGED;
        }
        if (d->has_field)
            changed |= widget_field_event(&d->field, d->layout.field, ev) & WIDGET_CHANGED;
        return changed;
    }

    if (ev->type == EVT_MOUSE_MOVE) {
        int hover = 0;
        if (widget_contains(d->layout.confirm, ev->mouse.x, ev->mouse.y))
            hover = 1;
        else if (d->has_cancel && widget_contains(d->layout.cancel, ev->mouse.x, ev->mouse.y))
            hover = 2;
        int changed = WIDGET_NONE;
        if (hover != d->hover) {
            d->hover = hover;
            changed = WIDGET_CHANGED;
        }
        // Field hover and selection-drag tracking.
        if (d->has_field)
            changed |= widget_field_event(&d->field, d->layout.field, ev) & WIDGET_CHANGED;
        return changed;
    }

    if (event_left_down(ev)) {
        if (widget_contains(d->layout.confirm, ev->mouse.x, ev->mouse.y)) {
            d->pressed = 1;
            return WIDGET_CHANGED;
        }
        if (d->has_cancel && widget_contains(d->layout.cancel, ev->mouse.x, ev->mouse.y)) {
            d->pressed = 2;
            return WIDGET_CHANGED;
        }
        if (d->has_field && widget_contains(d->layout.field, ev->mouse.x, ev->mouse.y))
            return widget_field_event(&d->field, d->layout.field, ev);
        d->open = false;
        return WIDGET_DIALOG_DISMISS;
    }

    if (event_left_up(ev)) {
        int changed = WIDGET_NONE;
        if (d->pressed != 0) {
            int pressed = d->pressed;
            d->pressed = 0;
            bool over_confirm = widget_contains(d->layout.confirm, ev->mouse.x, ev->mouse.y);
            bool over_cancel = d->has_cancel && widget_contains(d->layout.cancel, ev->mouse.x, ev->mouse.y);
            changed = WIDGET_CHANGED;
            if (pressed == 1 && over_confirm)
                changed |= WIDGET_DIALOG_CONFIRM;
            if (pressed == 2 && over_cancel)
                changed |= WIDGET_DIALOG_CANCEL;
        }
        if (d->has_field)
            changed |= widget_field_event(&d->field, d->layout.field, ev) & WIDGET_CHANGED;
        return changed;
    }

    return WIDGET_NONE;
}

void widget_dialog_draw(Surface *s, WidgetDialog *d, int view_w, int view_h, const char *title,
                        const char *const *lines, int line_count, const char *confirm_label, const char *cancel_label)
{
    if (!s || !d || !d->open)
        return;

    d->layout = gui_dialog_layout(view_w, view_h, lines, line_count, d->has_field);
    gui_draw_dialog(s, view_w, view_h, &d->layout, title, lines, line_count, d->has_field ? &d->field.edit : nullptr,
                    d->field.focused, confirm_label, d->hover == 1, d->pressed == 1,
                    d->has_cancel ? cancel_label : nullptr, d->hover == 2, d->pressed == 2);
}

// --- Help overlay ------------------------------------------------------------------------

bool widget_help_event(WidgetHelp *h, const Event *ev)
{
    if (!h || !h->open || !ev)
        return false;
    if (ev->type == EVT_KEY_DOWN && ((uint8_t)ev->key.c == 27 || ev->key.c == '\n' || ev->key.c == '\r')) {
        h->open = false;
        return true;
    }
    if (event_left_down(ev)) {
        h->open = false;
        return true;
    }
    return false;
}

void widget_help_draw(Surface *s, int view_w, int view_h, const char *title, const char *const *lines, int line_count)
{
    if (!s || line_count <= 0)
        return;
    GuiDialogLayout layout = gui_dialog_layout(view_w, view_h, lines, line_count, false);
    gui_draw_dialog(s, view_w, view_h, &layout, title, lines, line_count, nullptr, false, "Close", false, false,
                    nullptr, false, false);
}

// --- Scroll view -----------------------------------------------------------------------

static int scroll_clamp(int value, int max_value)
{
    if (value < 0)
        return 0;
    if (value > max_value)
        return max_value;
    return value;
}

void widget_scroll_view_reset(WidgetScrollView *sv)
{
    if (!sv)
        return;
    memset(sv, 0, sizeof(*sv));
}

void widget_scroll_view_configure(WidgetScrollView *sv, Rect viewport, int content_w, int content_h)
{
    if (!sv)
        return;
    sv->viewport = viewport;
    sv->content_w = content_w;
    sv->content_h = content_h;
    sv->scroll_x = scroll_clamp(sv->scroll_x, widget_scroll_view_max_x(sv));
    sv->scroll_y = scroll_clamp(sv->scroll_y, widget_scroll_view_max_y(sv));
}

int widget_scroll_view_max_x(const WidgetScrollView *sv)
{
    if (!sv)
        return 0;
    int max_value = sv->content_w - sv->viewport.w;
    return max_value > 0 ? max_value : 0;
}

int widget_scroll_view_max_y(const WidgetScrollView *sv)
{
    if (!sv)
        return 0;
    int max_value = sv->content_h - sv->viewport.h;
    return max_value > 0 ? max_value : 0;
}

void widget_scroll_view_reveal_y(WidgetScrollView *sv, int y, int h)
{
    if (!sv)
        return;
    if (y < sv->scroll_y)
        sv->scroll_y = scroll_clamp(y, widget_scroll_view_max_y(sv));
    else if (y + h > sv->scroll_y + sv->viewport.h)
        sv->scroll_y = scroll_clamp(y + h - sv->viewport.h, widget_scroll_view_max_y(sv));
}

// Thumb geometry for one axis (vertical selects the y axis). Returns false when
// there is nothing to scroll on that axis. cross/start/len describe the track
// (cross = the bar's fixed cross-axis coordinate, start/len = along-axis span);
// thumb_pos/thumb_len locate the thumb within the track.
static bool scroll_view_thumb(const WidgetScrollView *sv, bool vertical, int *out_cross, int *out_start, int *out_len,
                              int *out_thumb_pos, int *out_thumb_len)
{
    int max_scroll = vertical ? widget_scroll_view_max_y(sv) : widget_scroll_view_max_x(sv);
    if (max_scroll <= 0)
        return false;

    int sb_w = gui_scrollbar_w();
    int view_along = vertical ? sv->viewport.h : sv->viewport.w;
    int content_along = vertical ? sv->content_h : sv->content_w;
    int scroll = vertical ? sv->scroll_y : sv->scroll_x;

    int cross = vertical ? sv->viewport.x + sv->viewport.w - sb_w : sv->viewport.y + sv->viewport.h - sb_w;
    int start = vertical ? sv->viewport.y : sv->viewport.x;
    int len = view_along;
    if (!vertical && widget_scroll_view_max_y(sv) > 0)
        len -= sb_w; // leave the bottom-right corner to the vertical bar
    if (len <= 0)
        return false;

    int thumb_len = (int)((int64_t)len * view_along / content_along);
    if (thumb_len < gui_scrollbar_min_thumb())
        thumb_len = gui_scrollbar_min_thumb();
    if (thumb_len > len)
        thumb_len = len;

    int scrollable = len - thumb_len;
    int thumb_pos = scrollable > 0 ? (int)((int64_t)scrollable * scroll / max_scroll) : 0;

    if (out_cross)
        *out_cross = cross;
    if (out_start)
        *out_start = start;
    if (out_len)
        *out_len = len;
    if (out_thumb_pos)
        *out_thumb_pos = thumb_pos;
    if (out_thumb_len)
        *out_thumb_len = thumb_len;
    return true;
}

int widget_scroll_view_event(WidgetScrollView *sv, const Event *ev)
{
    if (!sv || !ev || gui_rect_is_empty(sv->viewport))
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        int changed = WIDGET_NONE;
        if (sv->hover_v || sv->hover_h || sv->dragging_v || sv->dragging_h)
            changed = WIDGET_CHANGED;
        sv->hover_v = sv->hover_h = false;
        sv->dragging_v = sv->dragging_h = false;
        return changed;
    }

    if (ev->type == EVT_MOUSE_SCROLL && widget_contains(sv->viewport, ev->mouse.x, ev->mouse.y)) {
        int step = sv->row_h > 0 ? sv->row_h : (sv->viewport.h / 4 > 0 ? sv->viewport.h / 4 : 1);
        int before_y = sv->scroll_y;
        int before_x = sv->scroll_x;
        // Wheel up (positive scroll_y) reveals earlier content.
        sv->scroll_y = scroll_clamp(sv->scroll_y - ev->mouse.scroll_y * step, widget_scroll_view_max_y(sv));
        if (ev->mouse.scroll_x != 0)
            sv->scroll_x = scroll_clamp(sv->scroll_x + ev->mouse.scroll_x * step, widget_scroll_view_max_x(sv));
        return (sv->scroll_y != before_y || sv->scroll_x != before_x) ? WIDGET_CHANGED : WIDGET_NONE;
    }

    // Thumb geometry for both axes, computed once per event. The track span and
    // thumb length do not depend on the scroll offset, so a drag can move the
    // offset without invalidating them.
    int v_cross, v_start, v_len, v_pos, v_thumb;
    int h_cross, h_start, h_len, h_pos, h_thumb;
    bool has_v = scroll_view_thumb(sv, true, &v_cross, &v_start, &v_len, &v_pos, &v_thumb);
    bool has_h = scroll_view_thumb(sv, false, &h_cross, &h_start, &h_len, &h_pos, &h_thumb);
    int sb_w = gui_scrollbar_w();

    if (event_left_down(ev)) {
        if (has_v && ev->mouse.x >= v_cross && ev->mouse.x < v_cross + sb_w) {
            int thumb_top = v_start + v_pos;
            if (ev->mouse.y >= thumb_top && ev->mouse.y < thumb_top + v_thumb) {
                sv->dragging_v = true;
                sv->drag_grab_v = ev->mouse.y - thumb_top;
            } else {
                // Track click: page toward the pointer.
                int page = sv->viewport.h;
                sv->scroll_y =
                    scroll_clamp(sv->scroll_y + (ev->mouse.y < thumb_top ? -page : page), widget_scroll_view_max_y(sv));
            }
            return WIDGET_CHANGED;
        }
        if (has_h && ev->mouse.y >= h_cross && ev->mouse.y < h_cross + sb_w) {
            int thumb_left = h_start + h_pos;
            if (ev->mouse.x >= thumb_left && ev->mouse.x < thumb_left + h_thumb) {
                sv->dragging_h = true;
                sv->drag_grab_h = ev->mouse.x - thumb_left;
            } else {
                int page = sv->viewport.w;
                sv->scroll_x = scroll_clamp(sv->scroll_x + (ev->mouse.x < thumb_left ? -page : page),
                                            widget_scroll_view_max_x(sv));
            }
            return WIDGET_CHANGED;
        }
        return WIDGET_NONE;
    }

    if (ev->type == EVT_MOUSE_MOVE) {
        int changed = WIDGET_NONE;

        if (sv->dragging_v && has_v) {
            int scrollable = v_len - v_thumb;
            if (scrollable > 0) {
                int top = ev->mouse.y - sv->drag_grab_v - v_start;
                int max_y = widget_scroll_view_max_y(sv);
                int next = scroll_clamp((int)((int64_t)top * max_y / scrollable), max_y);
                if (next != sv->scroll_y) {
                    sv->scroll_y = next;
                    changed = WIDGET_CHANGED;
                }
            }
        } else if (sv->dragging_h && has_h) {
            int scrollable = h_len - h_thumb;
            if (scrollable > 0) {
                int left = ev->mouse.x - sv->drag_grab_h - h_start;
                int max_x = widget_scroll_view_max_x(sv);
                int next = scroll_clamp((int)((int64_t)left * max_x / scrollable), max_x);
                if (next != sv->scroll_x) {
                    sv->scroll_x = next;
                    changed = WIDGET_CHANGED;
                }
            }
        }

        bool over_v = has_v && ev->mouse.x >= v_cross && ev->mouse.x < v_cross + sb_w && ev->mouse.y >= v_start &&
                      ev->mouse.y < v_start + v_len;
        if (over_v != sv->hover_v) {
            sv->hover_v = over_v;
            changed = WIDGET_CHANGED;
        }

        bool over_h = has_h && ev->mouse.y >= h_cross && ev->mouse.y < h_cross + sb_w && ev->mouse.x >= h_start &&
                      ev->mouse.x < h_start + h_len;
        if (over_h != sv->hover_h) {
            sv->hover_h = over_h;
            changed = WIDGET_CHANGED;
        }
        return changed;
    }

    if (event_left_up(ev)) {
        int changed = WIDGET_NONE;
        if (sv->dragging_v || sv->dragging_h)
            changed = WIDGET_CHANGED;
        sv->dragging_v = sv->dragging_h = false;
        return changed;
    }

    return WIDGET_NONE;
}

void widget_scroll_view_draw(const WidgetScrollView *sv, Surface *s)
{
    if (!sv || !s)
        return;

    int cross, start, len, pos, thumb;
    if (scroll_view_thumb(sv, true, &cross, &start, &len, &pos, &thumb))
        gui_draw_scrollbar(s, cross, start, gui_scrollbar_w(), len, pos, thumb, sv->hover_v || sv->dragging_v);
    if (scroll_view_thumb(sv, false, &cross, &start, &len, &pos, &thumb)) {
        // gui_draw_scrollbar is vertical-only; draw the horizontal bar with
        // the same track/thumb recipe.
        int sb_w = gui_scrollbar_w();
        int r = sb_w / 2;
        gui_fill_rounded_rect(s, start, cross, len, sb_w, r, g_gui_style.app_surface_alt);
        if (thumb > 0) {
            uint32_t thumb_color = (sv->hover_h || sv->dragging_h) ? g_gui_style.text_muted : g_gui_style.text_dim;
            gui_fill_rounded_rect(s, start + pos, cross, thumb, sb_w, r, thumb_color);
        }
    }
}

// --- Sidebar splitter -------------------------------------------------------------

static constexpr int WIDGET_SIDEBAR_MIN_W = 140;
static constexpr int WIDGET_SIDEBAR_MAX_W = 360;
static constexpr int WIDGET_SIDEBAR_HANDLE_W = 7;

void widget_sidebar_splitter_reset(WidgetSidebarSplitter *s)
{
    if (!s)
        return;
    s->hovered = false;
    s->dragging = false;
}

void widget_sidebar_splitter_configure(WidgetSidebarSplitter *s, int view_w, int view_h, int min_main_w)
{
    if (!s)
        return;
    if (view_w < 0)
        view_w = 0;
    if (view_h < 0)
        view_h = 0;
    if (min_main_w < 0)
        min_main_w = 0;

    int max_width = view_w - min_main_w;
    if (max_width < 0)
        max_width = 0;
    int absolute_max = gui_scaled_metric(WIDGET_SIDEBAR_MAX_W);
    if (max_width > absolute_max)
        max_width = absolute_max;
    int min_width = gui_scaled_metric(WIDGET_SIDEBAR_MIN_W);
    if (min_width > max_width)
        min_width = max_width;
    s->min_width = min_width;
    s->max_width = max_width;
    if (s->width < min_width)
        s->width = min_width;
    else if (s->width > max_width)
        s->width = max_width;

    int handle_w = gui_scaled_metric(WIDGET_SIDEBAR_HANDLE_W);
    if (handle_w < 3)
        handle_w = 3;
    s->handle = gui_rect_make(s->width - handle_w / 2, 0, handle_w, view_h);
}

int widget_sidebar_splitter_event(WidgetSidebarSplitter *s, const Event *ev)
{
    if (!s || !ev)
        return WIDGET_NONE;

    if (event_clears_hover(ev)) {
        int changed = (s->hovered || s->dragging) ? WIDGET_CHANGED : WIDGET_NONE;
        widget_sidebar_splitter_reset(s);
        return changed;
    }

    if (s->dragging) {
        if (ev->type == EVT_MOUSE_MOVE) {
            int next = s->drag_start_width + ev->mouse.x - s->drag_start_x;
            if (next < s->min_width)
                next = s->min_width;
            else if (next > s->max_width)
                next = s->max_width;
            if (next == s->width)
                return WIDGET_NONE;
            s->width = next;
            return WIDGET_CHANGED;
        }
        if (event_left_up(ev)) {
            s->dragging = false;
            s->hovered = widget_contains(s->handle, ev->mouse.x, ev->mouse.y);
            return WIDGET_CHANGED | WIDGET_CLICKED;
        }
        return WIDGET_NONE;
    }

    if (gui_rect_is_empty(s->handle))
        return WIDGET_NONE;
    int changed = widget_hover_track(&s->hovered, s->handle, ev);
    if (event_left_down(ev) && widget_contains(s->handle, ev->mouse.x, ev->mouse.y)) {
        s->dragging = true;
        s->hovered = true;
        s->drag_start_x = ev->mouse.x;
        s->drag_start_width = s->width;
        changed |= WIDGET_CHANGED;
    }
    return changed;
}

void widget_sidebar_splitter_draw(Surface *surface, const WidgetSidebarSplitter *s)
{
    if (!surface || !s || gui_rect_is_empty(s->handle))
        return;
    if (s->hovered || s->dragging) {
        gui_fill_rect_blend(surface, s->handle.x, s->handle.y, s->handle.w, s->handle.h, gui_hover_wash_color());
    }
    if (s->width > 0)
        gui_draw_separator_v(surface, s->width - 1, s->handle.y, s->handle.h, gui_hairline_color());
}
