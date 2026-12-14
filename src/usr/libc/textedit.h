#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Single-line text editing core shared by every input surface (libapp text
// fields, the WM launcher query, the shell line editor). It owns the editing
// state over a caller-owned NUL-terminated buffer: insertion point, selection
// anchor and the first visible byte for horizontal scrolling. All positions
// are byte indices into text (the input pipeline is ASCII).
//
// The core is rendering- and clipboard-agnostic: pixel hit testing and caret
// scrolling live in libgui (gui_textedit_*), clipboard wiring in the widget
// layer. Word boundaries are shared with multi-line editors so Ctrl+arrows
// and double-click selection behave identically everywhere.
typedef struct TextEdit
{
    char *text;      // caller-owned buffer, always NUL-terminated
    size_t capacity; // buffer size including the NUL byte
    size_t len;      // cached strlen(text)
    size_t cursor;   // insertion point, 0..len
    size_t anchor;   // selection anchor; != cursor means a selection is active
    size_t view;     // first visible byte (horizontal scroll), 0..len
} TextEdit;

// Binds the buffer and adopts its current value (NUL-terminated or zeroed);
// cursor lands at the end. capacity includes the NUL byte.
void textedit_init(TextEdit *te, char *buf, size_t capacity);
// Replaces the whole value; cursor lands at the end, selection clears.
void textedit_set(TextEdit *te, const char *value);

bool textedit_selected(const TextEdit *te);
size_t textedit_sel_start(const TextEdit *te);
size_t textedit_sel_end(const TextEdit *te);
void textedit_select_all(TextEdit *te);
void textedit_collapse(TextEdit *te); // anchor = cursor

// Editing. Each returns true when the buffer or cursor changed. Insertions
// replace the selection; deletions consume it. Every mutation keeps cursor,
// anchor and view in range.
bool textedit_insert(TextEdit *te, const char *s, size_t n);
bool textedit_insert_char(TextEdit *te, char c);
bool textedit_backspace(TextEdit *te); // selection, else char before cursor
bool textedit_delete(TextEdit *te);    // selection, else char after cursor
bool textedit_delete_word_back(TextEdit *te);
bool textedit_delete_word_forward(TextEdit *te);
bool textedit_kill_to_start(TextEdit *te); // selection, else [0, cursor)
bool textedit_kill_to_end(TextEdit *te);   // selection, else [cursor, len)

// Movement. dir is -1 (left) or +1 (right). extend grows the selection from
// the anchor; without it a plain move collapses an active selection to the
// edge it moves toward (standard text-field behavior).
void textedit_move(TextEdit *te, int dir, bool extend);
void textedit_move_word(TextEdit *te, int dir, bool extend);
void textedit_move_home(TextEdit *te, bool extend);
void textedit_move_end(TextEdit *te, bool extend);

// Selection transfer. copy writes the selected bytes (no NUL needed in out,
// but one is appended when it fits) and returns the count; cut also deletes
// the selection. Both return 0 with no selection.
size_t textedit_copy(const TextEdit *te, char *out, size_t cap);
size_t textedit_cut(TextEdit *te, char *out, size_t cap);

// Word boundaries: a word is a run of [A-Za-z0-9_]; movement skips any
// non-word punctuation between words. pos is clamped to [0, len].
bool textedit_is_word_char(char c);
size_t textedit_word_start(const char *s, size_t len, size_t pos);
size_t textedit_word_end(const char *s, size_t len, size_t pos);
// Selects the word at pos (double-click). Empty space selects nothing.
void textedit_select_word(TextEdit *te, size_t pos);

// Debug self-test of the editing invariants; true on PASS.
bool textedit_self_test(void);

#ifdef __cplusplus
}
#endif
