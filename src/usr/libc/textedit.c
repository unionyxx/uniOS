#include "textedit.h"

#include <string.h>

static size_t te_min(size_t a, size_t b)
{
    return a < b ? a : b;
}

void textedit_init(TextEdit *te, char *buf, size_t capacity)
{
    if (!te)
        return;
    te->text = buf;
    te->capacity = capacity;
    // Adopt the buffer's current value (it must be NUL-terminated or zeroed);
    // fields bind straight to app state that may already hold a value.
    size_t len = 0;
    if (buf && capacity > 0) {
        while (len + 1 < capacity && buf[len])
            len++;
        buf[len] = '\0';
    }
    te->len = len;
    te->cursor = len;
    te->anchor = len;
    te->view = 0;
}

void textedit_set(TextEdit *te, const char *value)
{
    if (!te || !te->text || te->capacity == 0)
        return;
    if (!value)
        value = "";
    size_t i = 0;
    for (; i + 1 < te->capacity && value[i]; i++)
        te->text[i] = value[i];
    te->text[i] = '\0';
    te->len = i;
    te->cursor = i;
    te->anchor = i;
    te->view = 0;
}

bool textedit_selected(const TextEdit *te)
{
    return te && te->anchor != te->cursor;
}

size_t textedit_sel_start(const TextEdit *te)
{
    return te->anchor < te->cursor ? te->anchor : te->cursor;
}

size_t textedit_sel_end(const TextEdit *te)
{
    return te->anchor > te->cursor ? te->anchor : te->cursor;
}

void textedit_select_all(TextEdit *te)
{
    if (!te)
        return;
    te->anchor = 0;
    te->cursor = te->len;
}

void textedit_collapse(TextEdit *te)
{
    if (te)
        te->anchor = te->cursor;
}

// Removes [start, end) including the shift of the trailing NUL, leaving the
// cursor at the cut point with no selection.
static void te_delete_range(TextEdit *te, size_t start, size_t end)
{
    memmove(te->text + start, te->text + end, te->len - end + 1);
    te->len -= end - start;
    te->cursor = start;
    te->anchor = start;
    if (te->view > te->len)
        te->view = te->len;
}

static bool te_delete_selection(TextEdit *te)
{
    if (!textedit_selected(te))
        return false;
    te_delete_range(te, textedit_sel_start(te), textedit_sel_end(te));
    return true;
}

bool textedit_insert(TextEdit *te, const char *s, size_t n)
{
    if (!te || !te->text || te->capacity == 0 || !s)
        return false;
    bool changed = te_delete_selection(te);
    size_t room = te->capacity - 1 - te->len;
    size_t add = te_min(n, room);
    if (add == 0)
        return changed;
    memmove(te->text + te->cursor + add, te->text + te->cursor, te->len - te->cursor + 1);
    memcpy(te->text + te->cursor, s, add);
    te->len += add;
    te->cursor += add;
    te->anchor = te->cursor;
    return true;
}

bool textedit_insert_char(TextEdit *te, char c)
{
    return textedit_insert(te, &c, 1);
}

bool textedit_backspace(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    if (te->cursor == 0)
        return false;
    te_delete_range(te, te->cursor - 1, te->cursor);
    return true;
}

bool textedit_delete(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    if (te->cursor == te->len)
        return false;
    te_delete_range(te, te->cursor, te->cursor + 1);
    return true;
}

bool textedit_is_word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

size_t textedit_word_start(const char *s, size_t len, size_t pos)
{
    if (!s)
        return 0;
    if (pos > len)
        pos = len;
    while (pos > 0 && !textedit_is_word_char(s[pos - 1]))
        pos--;
    while (pos > 0 && textedit_is_word_char(s[pos - 1]))
        pos--;
    return pos;
}

size_t textedit_word_end(const char *s, size_t len, size_t pos)
{
    if (!s)
        return 0;
    if (pos > len)
        pos = len;
    while (pos < len && !textedit_is_word_char(s[pos]))
        pos++;
    while (pos < len && textedit_is_word_char(s[pos]))
        pos++;
    return pos;
}

bool textedit_delete_word_back(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    size_t start = textedit_word_start(te->text, te->len, te->cursor);
    if (start == te->cursor)
        return false;
    te_delete_range(te, start, te->cursor);
    return true;
}

bool textedit_delete_word_forward(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    size_t end = textedit_word_end(te->text, te->len, te->cursor);
    if (end == te->cursor)
        return false;
    te_delete_range(te, te->cursor, end);
    return true;
}

bool textedit_kill_to_start(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    if (te->cursor == 0)
        return false;
    te_delete_range(te, 0, te->cursor);
    return true;
}

bool textedit_kill_to_end(TextEdit *te)
{
    if (!te || !te->text)
        return false;
    if (te_delete_selection(te))
        return true;
    if (te->cursor == te->len)
        return false;
    te_delete_range(te, te->cursor, te->len);
    return true;
}

// Shared movement: extend keeps the anchor and moves the cursor; a plain
// move collapses an active selection to the edge it travels toward, otherwise
// it lands on pos. dir only picks the collapse edge.
static void te_move_to(TextEdit *te, size_t pos, int dir, bool extend)
{
    if (extend) {
        if (!textedit_selected(te))
            te->anchor = te->cursor;
        te->cursor = pos;
        return;
    }
    if (textedit_selected(te))
        te->cursor = dir < 0 ? textedit_sel_start(te) : textedit_sel_end(te);
    else
        te->cursor = pos;
    te->anchor = te->cursor;
}

void textedit_move(TextEdit *te, int dir, bool extend)
{
    if (!te)
        return;
    size_t pos = te->cursor;
    if (dir < 0) {
        if (pos > 0)
            pos--;
    } else {
        if (pos < te->len)
            pos++;
    }
    te_move_to(te, pos, dir, extend);
}

void textedit_move_word(TextEdit *te, int dir, bool extend)
{
    if (!te || !te->text)
        return;
    size_t pos =
        dir < 0 ? textedit_word_start(te->text, te->len, te->cursor) : textedit_word_end(te->text, te->len, te->cursor);
    te_move_to(te, pos, dir, extend);
}

void textedit_move_home(TextEdit *te, bool extend)
{
    if (te)
        te_move_to(te, 0, -1, extend);
}

void textedit_move_end(TextEdit *te, bool extend)
{
    if (te)
        te_move_to(te, te->len, 1, extend);
}

size_t textedit_copy(const TextEdit *te, char *out, size_t cap)
{
    if (out && cap > 0)
        out[0] = '\0';
    if (!te || !out || cap == 0 || !textedit_selected(te))
        return 0;
    size_t start = textedit_sel_start(te);
    size_t n = te_min(textedit_sel_end(te) - start, cap - 1);
    memcpy(out, te->text + start, n);
    out[n] = '\0';
    return n;
}

size_t textedit_cut(TextEdit *te, char *out, size_t cap)
{
    size_t n = textedit_copy(te, out, cap);
    if (n > 0)
        te_delete_selection(te);
    return n;
}

void textedit_select_word(TextEdit *te, size_t pos)
{
    if (!te || !te->text)
        return;
    if (pos > te->len)
        pos = te->len;
    size_t start = pos;
    size_t end = pos;
    if (pos < te->len && textedit_is_word_char(te->text[pos])) {
        while (start > 0 && textedit_is_word_char(te->text[start - 1]))
            start--;
        while (end < te->len && textedit_is_word_char(te->text[end]))
            end++;
    } else if (pos > 0 && textedit_is_word_char(te->text[pos - 1])) {
        while (start > 0 && textedit_is_word_char(te->text[start - 1]))
            start--;
    }
    te->anchor = start;
    te->cursor = end;
}

// --- Self-test ----------------------------------------------------------------

#define TE_CHECK(cond)                                                                                                 \
    do {                                                                                                               \
        if (!(cond))                                                                                                   \
            return false;                                                                                              \
    } while (0)

bool textedit_self_test(void)
{
    char buf[64] = "";
    TextEdit te;
    textedit_init(&te, buf, sizeof(buf));

    // init adopts the bound buffer's current value
    char pre[16] = "seed";
    TextEdit tp;
    textedit_init(&tp, pre, sizeof(pre));
    TE_CHECK(tp.len == 4 && tp.cursor == 4 && strcmp(pre, "seed") == 0);

    // set / cursor-at-end / home / insert at cursor
    textedit_set(&te, "hello world");
    TE_CHECK(te.len == 11 && te.cursor == 11 && !textedit_selected(&te));
    textedit_move_home(&te, false);
    TE_CHECK(te.cursor == 0);
    TE_CHECK(textedit_insert_char(&te, 'X'));
    TE_CHECK(strcmp(buf, "Xhello world") == 0 && te.cursor == 1);
    textedit_move_end(&te, false);
    TE_CHECK(textedit_backspace(&te));
    TE_CHECK(strcmp(buf, "Xhello worl") == 0);

    // selection replaced by insertion
    textedit_set(&te, "abcdef");
    textedit_select_all(&te);
    TE_CHECK(textedit_selected(&te) && textedit_sel_start(&te) == 0 && textedit_sel_end(&te) == 6);
    TE_CHECK(textedit_insert(&te, "bye", 3));
    TE_CHECK(strcmp(buf, "bye") == 0 && te.cursor == 3 && !textedit_selected(&te));

    // word movement over space-delimited words
    textedit_set(&te, "foo bar baz");
    textedit_move_home(&te, false);
    textedit_move_word(&te, 1, false);
    TE_CHECK(te.cursor == 3);
    textedit_move_word(&te, 1, false);
    TE_CHECK(te.cursor == 7);
    textedit_move_word(&te, -1, false);
    TE_CHECK(te.cursor == 4);
    textedit_move_word(&te, -1, false);
    TE_CHECK(te.cursor == 0);

    // word movement stops at punctuation runs
    textedit_set(&te, "a.b");
    TE_CHECK(textedit_word_end(buf, 3, 0) == 1);
    TE_CHECK(textedit_word_start(buf, 3, 3) == 2);
    TE_CHECK(textedit_word_end(buf, 3, 1) == 3);

    // Ctrl+Backspace style word delete
    textedit_set(&te, "foo bar");
    textedit_move_end(&te, false);
    TE_CHECK(textedit_delete_word_back(&te));
    TE_CHECK(strcmp(buf, "foo ") == 0);
    TE_CHECK(textedit_delete_word_back(&te));
    TE_CHECK(strcmp(buf, "") == 0 && te.cursor == 0);
    TE_CHECK(!textedit_delete_word_back(&te));

    // shift-selection, copy, cut
    textedit_set(&te, "abcdef");
    textedit_move_home(&te, false);
    textedit_move(&te, 1, true);
    textedit_move(&te, 1, true);
    textedit_move(&te, 1, true);
    TE_CHECK(textedit_sel_start(&te) == 0 && textedit_sel_end(&te) == 3);
    char out[16];
    TE_CHECK(textedit_copy(&te, out, sizeof(out)) == 3 && strcmp(out, "abc") == 0);
    TE_CHECK(textedit_cut(&te, out, sizeof(out)) == 3);
    TE_CHECK(strcmp(buf, "def") == 0 && te.cursor == 0 && !textedit_selected(&te));

    // plain move collapses a selection to the travel edge
    textedit_set(&te, "abcdef");
    textedit_select_all(&te);
    textedit_move(&te, -1, false);
    TE_CHECK(te.cursor == 0 && !textedit_selected(&te));
    textedit_select_all(&te);
    textedit_move(&te, 1, false);
    TE_CHECK(te.cursor == 6 && !textedit_selected(&te));

    // backspace/delete consume the selection
    textedit_set(&te, "abcdef");
    textedit_select_all(&te);
    TE_CHECK(textedit_backspace(&te));
    TE_CHECK(te.len == 0);
    textedit_set(&te, "abcdef");
    textedit_select_all(&te);
    TE_CHECK(textedit_delete(&te));
    TE_CHECK(te.len == 0);

    // kill to start/end
    textedit_set(&te, "abcdef");
    te.cursor = te.anchor = 3;
    TE_CHECK(textedit_kill_to_start(&te));
    TE_CHECK(strcmp(buf, "def") == 0 && te.cursor == 0);
    TE_CHECK(textedit_kill_to_end(&te));
    TE_CHECK(te.len == 0);

    // capacity clamp: buffer holds capacity-1 chars
    char small[8] = "";
    TextEdit ts;
    textedit_init(&ts, small, sizeof(small));
    textedit_set(&ts, "123456789");
    TE_CHECK(ts.len == 7 && strcmp(small, "1234567") == 0);
    TE_CHECK(!textedit_insert_char(&ts, '8'));
    textedit_move_home(&ts, false);
    TE_CHECK(!textedit_insert_char(&ts, '0')); // full: insertion refused, tail intact
    TE_CHECK(strcmp(small, "1234567") == 0);
    textedit_move_end(&ts, false);
    TE_CHECK(textedit_backspace(&ts));        // one char of room...
    TE_CHECK(textedit_insert_char(&ts, '8')); // ...accepts exactly one more
    TE_CHECK(strcmp(small, "1234568") == 0 && ts.len == 7);

    // double-click word select
    textedit_set(&te, "foo bar");
    textedit_select_word(&te, 5);
    TE_CHECK(textedit_sel_start(&te) == 4 && textedit_sel_end(&te) == 7);
    textedit_select_word(&te, 3); // just past "foo": selects the word behind
    TE_CHECK(textedit_sel_start(&te) == 0 && textedit_sel_end(&te) == 3);
    textedit_set(&te, "a  b");
    textedit_select_word(&te, 2); // between two spaces: nothing selected
    TE_CHECK(!textedit_selected(&te));

    // view stays in range after shrinking edits
    textedit_set(&te, "abcdef");
    te.view = 6;
    textedit_select_all(&te);
    textedit_delete(&te);
    TE_CHECK(te.view == 0);

    return true;
}
