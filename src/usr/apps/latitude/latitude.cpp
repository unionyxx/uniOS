#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/event.h>
#include <uapi/fs.h>
#include <uapi/syscalls.h>
#include <unistd.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/config_utils.h"
#include "../../libc/syscall.h"
#include "../../libc/vec.h"
#include "../../libgui/gui.h"

static constexpr int MAX_LINES = 2048;
static constexpr int MAX_LINE_LEN = 512;
// Safety bounds so a huge directory or outline cannot exhaust memory;
// ordinary projects are far smaller.
static constexpr int MAX_PROJECT_ROWS = 100000;
static constexpr int MAX_OUTLINE_ROWS = 100000;
static constexpr int MAX_STATUS_LEN = 160;
static constexpr int DEFAULT_TAB_SPACES = 4;
static constexpr uint64_t MAX_OPEN_TEXT_BYTES = 512ull * 1024ull;
static constexpr int TEXT_SNIFF_BYTES = 1024;

// Special-key codes (KEY_UP_ARROW, KEY_SHIFT_LEFT, ...) come from uapi/event.h.

static constexpr int MAX_UNDO_ENTRIES = 96;
static constexpr int MAX_UNDO_LINES_PER_ENTRY = 512;
static constexpr uint64_t TYPE_COALESCE_TICKS = 800;

enum Language
{
    LANG_TEXT = 0,
    LANG_CPP,
    LANG_JS,
    LANG_PYTHON,
    LANG_RUST,
    LANG_HTML,
    LANG_CSS,
    LANG_JSON,
    LANG_MARKDOWN,
    LANG_SHELL,
};

enum FocusPane
{
    FOCUS_EDITOR = 0,
    FOCUS_PROJECT,
    FOCUS_PATH,
    FOCUS_SEARCH,
};

enum HoverTarget
{
    HOVER_NONE = 0,
    HOVER_PROJECT_ROW,
    HOVER_OUTLINE_ROW,
    HOVER_NEW_FILE,
    HOVER_SAVE,
    HOVER_RELOAD,
    HOVER_PATH,
    HOVER_SEARCH,
    HOVER_EDITOR,
};

enum FileKind
{
    FILE_KIND_TEXT = 0,
    FILE_KIND_CODE,
    FILE_KIND_CONFIG,
    FILE_KIND_BINARY,
    FILE_KIND_EXECUTABLE,
    FILE_KIND_DISK_IMAGE,
    FILE_KIND_IMAGE,
    FILE_KIND_ARCHIVE,
    FILE_KIND_LARGE,
    FILE_KIND_UNKNOWN,
};

struct TextLine
{
    uint16_t len;
    char text[MAX_LINE_LEN];
};

struct TextBuffer
{
    TextLine lines[MAX_LINES];
    int line_count;
    char path[512];
    char title[128];
    Language language;
    bool modified;
    bool truncated;
};

struct ProjectRow
{
    char name[128];
    char path[512];
    FileKind kind;
    bool is_dir;
    bool parent;
};

struct OutlineRow
{
    char label[96];
    char badge[12];
    int line;
};

// Undo/redo entry: the edit replaced lines [start_line, start_line+new_count)
// with the old_count saved lines; undo swaps them back.
struct UndoEntry
{
    int start_line;
    int old_count;
    int new_count;
    int cursor_line;
    int cursor_col;
    TextLine *lines;
};

struct LatitudeRects
{
    Vec<Rect> project_rows;
    Vec<Rect> outline_rows;
    Rect new_button;
    Rect save_button;
    Rect reload_button;
    Rect path_field;
    Rect search_field;
    Rect editor_rect;
    Rect sidebar_rect;
    Rect editor_panel;
};

namespace {
struct AppState
{
    TextBuffer *buffer;
    Vec<ProjectRow> project_rows;
    int project_selected;
    int project_hovered;
    int project_first_row;
    int project_visible_rows;
    char project_path[512];
    WidgetScrollView project_scroll;

    Vec<OutlineRow> outline_rows;
    int outline_hovered;
    int outline_first_row;
    WidgetScrollView outline_scroll;

    int cursor_line;
    int cursor_col;
    int desired_col;
    int first_line;
    int first_col;
    int visible_lines;
    int visible_cols;
    // Word wrap: the number of segments of first_line scrolled off the top.
    int first_seg;
    bool wrap_enabled;
    bool gutter_enabled;
    bool highlight_enabled;

    int anchor_line;
    int anchor_col;
    bool selecting;
    WidgetHelp help;

    UndoEntry undo_stack[MAX_UNDO_ENTRIES];
    int undo_count;
    UndoEntry redo_stack[MAX_UNDO_ENTRIES];
    int redo_count;
    uint64_t last_edit_ticks;
    bool last_edit_was_typing;
    int last_edit_line;

    FocusPane focus;
    HoverTarget hovered;
    char path_input[512];
    char search[96];
    WidgetField path_field;   // bound to path_input
    WidgetField search_field; // bound to search

    AppDoubleClick project_click;
    // Editor multi-click tracking: double-click selects the word, triple the line.
    uint64_t editor_click_ticks;
    int editor_click_line;
    int editor_click_count;

    // Transient interaction state: brief pressed flash for the toolbar
    // buttons and a two-step confirm before discarding unsaved changes.
    int button_pressed; // 0 none, 1 new, 2 save, 3 reload
    uint64_t button_pressed_ticks;
    int pending_confirm; // 0 none, 1 new, 2 reload
    uint64_t pending_confirm_ticks;

    char status[MAX_STATUS_LEN];
    uint32_t last_settings_generation;
    // Runtime handle so state code can signal damage directly (app_invalidate)
    // instead of keeping a private redraw flag. Set on the first draw.
    App *app;
};
} // namespace

static int project_count_of(const AppState *state)
{
    return state ? (int)state->project_rows.size() : 0;
}

static int outline_count_of(const AppState *state)
{
    return state ? (int)state->outline_rows.size() : 0;
}

static int clamp_int(int value, int lo, int hi)
{
    if (value < lo)
        return lo;
    if (value > hi)
        return hi;
    return value;
}

static int min_int(int a, int b)
{
    return a < b ? a : b;
}

static int max_int(int a, int b)
{
    return a > b ? a : b;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool is_ident(char c)
{
    return is_alpha(c) || is_digit(c);
}

static bool starts_with(const char *s, const char *prefix)
{
    if (!s || !prefix)
        return false;
    while (*prefix) {
        if (*s++ != *prefix++)
            return false;
    }
    return true;
}

static bool ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return false;
    size_t s_len = strlen(s);
    size_t suffix_len = strlen(suffix);
    if (suffix_len > s_len)
        return false;
    return strcmp(s + s_len - suffix_len, suffix) == 0;
}

static const char *path_basename(const char *path)
{
    if (!path || !path[0])
        return "untitled";
    const char *slash = strrchr(path, '/');
    if (!slash)
        return path;
    return slash[1] ? slash + 1 : slash;
}

static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;

    const char *safe_src = src ? src : "";
    size_t i = 0;
    while (i + 1 < dst_size && safe_src[i]) {
        dst[i] = safe_src[i];
        i++;
    }
    dst[i] = '\0';
}

static void join_path(const char *base, const char *name, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (!base || !base[0]) {
        copy_cstr(out, out_size, name);
        return;
    }
    copy_cstr(out, out_size, base);
    size_t len = strlen(out);
    if (len > 1 && out[len - 1] == '/')
        out[len - 1] = '\0';
    if (strcmp(out, "/") != 0)
        strncat(out, "/", out_size - strlen(out) - 1);
    strncat(out, name ? name : "", out_size - strlen(out) - 1);
}

static void parent_path(const char *path, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    if (!path || !path[0] || strcmp(path, "/") == 0) {
        copy_cstr(out, out_size, "/");
        return;
    }
    copy_cstr(out, out_size, path);
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') {
        out[len - 1] = '\0';
        len--;
    }
    char *slash = strrchr(out, '/');
    if (!slash || slash == out) {
        copy_cstr(out, out_size, "/");
        return;
    }
    *slash = '\0';
}

static const char *file_ext(const char *path)
{
    const char *name = path_basename(path);
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name)
        return "";
    return dot + 1;
}

static char ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static bool str_equals_ci(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    while (*a && *b) {
        if (ascii_lower(*a) != ascii_lower(*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ext_equals(const char *path, const char *ext)
{
    return str_equals_ci(file_ext(path), ext);
}

static bool path_has_prefix(const char *path, const char *prefix)
{
    if (!path || !prefix)
        return false;
    size_t prefix_len = strlen(prefix);
    return strncmp(path, prefix, prefix_len) == 0;
}

static bool path_is_storage_path(const char *path)
{
    if (!path || !path[0])
        return false;
    return strcmp(path, "/data") == 0 || path_has_prefix(path, "/data/") || path_has_prefix(path, "/vol/");
}

static bool storage_path_is_read_only(const char *path)
{
    return path_is_storage_path(path) && get_storage_mode() != STORAGE_MODE_WRITABLE;
}

static bool parent_directory_is_available(const char *path, char *parent, size_t parent_size)
{
    if (!path || !path[0] || !parent || parent_size == 0)
        return false;
    parent_path(path, parent, parent_size);
    VNodeStat st = {};
    return stat(parent, &st) == 0 && st.is_dir;
}

static int open_file_for_save(const char *path)
{
    if (!path || !path[0])
        return -1;

    return open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

static Language detect_language(const char *path)
{
    const char *name = path_basename(path);
    if (ext_equals(path, "c") || ext_equals(path, "h") || ext_equals(path, "cpp") || ext_equals(path, "hpp") ||
        ext_equals(path, "cc") || ext_equals(path, "hh"))
        return LANG_CPP;
    if (ext_equals(path, "js") || ext_equals(path, "jsx") || ext_equals(path, "ts") || ext_equals(path, "tsx"))
        return LANG_JS;
    if (ext_equals(path, "py"))
        return LANG_PYTHON;
    if (ext_equals(path, "rs"))
        return LANG_RUST;
    if (ext_equals(path, "html") || ext_equals(path, "htm") || ext_equals(path, "xml"))
        return LANG_HTML;
    if (ext_equals(path, "css"))
        return LANG_CSS;
    if (ext_equals(path, "json"))
        return LANG_JSON;
    if (ext_equals(path, "md") || ext_equals(path, "markdown"))
        return LANG_MARKDOWN;
    if (ext_equals(path, "sh") || str_equals_ci(name, "meson.build") || str_equals_ci(name, "Makefile") ||
        str_equals_ci(name, "Dockerfile"))
        return LANG_SHELL;
    return LANG_TEXT;
}

static const char *language_label(Language language)
{
    switch (language) {
        case LANG_CPP:
            return "C++";
        case LANG_JS:
            return "JS/TS";
        case LANG_PYTHON:
            return "Python";
        case LANG_RUST:
            return "Rust";
        case LANG_HTML:
            return "HTML";
        case LANG_CSS:
            return "CSS";
        case LANG_JSON:
            return "JSON";
        case LANG_MARKDOWN:
            return "Markdown";
        case LANG_SHELL:
            return "Shell";
        case LANG_TEXT:
        default:
            return "Text";
    }
}

static bool extension_is_text_like(const char *path)
{
    return ext_equals(path, "txt") || ext_equals(path, "log") || ext_equals(path, "md") ||
           ext_equals(path, "markdown") || ext_equals(path, "json") || ext_equals(path, "xml") ||
           ext_equals(path, "html") || ext_equals(path, "htm") || ext_equals(path, "css") || ext_equals(path, "js") ||
           ext_equals(path, "jsx") || ext_equals(path, "ts") || ext_equals(path, "tsx") || ext_equals(path, "py") ||
           ext_equals(path, "rs") || ext_equals(path, "c") || ext_equals(path, "h") || ext_equals(path, "cpp") ||
           ext_equals(path, "hpp") || ext_equals(path, "cc") || ext_equals(path, "hh") || ext_equals(path, "sh") ||
           ext_equals(path, "ini") || ext_equals(path, "cfg") || ext_equals(path, "conf") || ext_equals(path, "toml") ||
           ext_equals(path, "yaml") || ext_equals(path, "yml") || ext_equals(path, "csv") || ext_equals(path, "s") ||
           ext_equals(path, "asm");
}

static FileKind classify_file(const char *path, bool is_dir, uint64_t size)
{
    if (is_dir)
        return FILE_KIND_UNKNOWN;
    if (ext_equals(path, "elf") || ext_equals(path, "efi") || ext_equals(path, "exe"))
        return FILE_KIND_EXECUTABLE;
    if (ext_equals(path, "img") || ext_equals(path, "iso") || ext_equals(path, "dmg"))
        return FILE_KIND_DISK_IMAGE;
    if (ext_equals(path, "bin") || ext_equals(path, "o") || ext_equals(path, "a") || ext_equals(path, "so") ||
        ext_equals(path, "uoic") || ext_equals(path, "uowp") || ext_equals(path, "uof") || ext_equals(path, "ttf") ||
        ext_equals(path, "otf") || ext_equals(path, "dat"))
        return FILE_KIND_BINARY;
    if (ext_equals(path, "png") || ext_equals(path, "jpg") || ext_equals(path, "jpeg") || ext_equals(path, "gif") ||
        ext_equals(path, "bmp") || ext_equals(path, "webp"))
        return FILE_KIND_IMAGE;
    if (ext_equals(path, "zip") || ext_equals(path, "tar") || ext_equals(path, "gz") || ext_equals(path, "7z"))
        return FILE_KIND_ARCHIVE;
    if (size > MAX_OPEN_TEXT_BYTES)
        return FILE_KIND_LARGE;
    if (ext_equals(path, "cfg") || ext_equals(path, "conf") || ext_equals(path, "ini") || ext_equals(path, "toml") ||
        ext_equals(path, "yaml") || ext_equals(path, "yml"))
        return FILE_KIND_CONFIG;
    if (detect_language(path) != LANG_TEXT)
        return FILE_KIND_CODE;
    if (extension_is_text_like(path))
        return FILE_KIND_TEXT;
    return FILE_KIND_UNKNOWN;
}

static bool file_kind_opens_as_text(FileKind kind)
{
    return kind == FILE_KIND_TEXT || kind == FILE_KIND_CODE || kind == FILE_KIND_CONFIG || kind == FILE_KIND_UNKNOWN;
}

static GuiGlyphKind file_kind_glyph(FileKind kind)
{
    switch (kind) {
        case FILE_KIND_CODE:
            return GUI_GLYPH_FILE_CODE;
        case FILE_KIND_CONFIG:
            return GUI_GLYPH_FILE_CONFIG;
        case FILE_KIND_EXECUTABLE:
            return GUI_GLYPH_APP;
        case FILE_KIND_DISK_IMAGE:
            return GUI_GLYPH_DRIVE;
        case FILE_KIND_IMAGE:
            return GUI_GLYPH_FILE_IMAGE;
        case FILE_KIND_ARCHIVE:
            return GUI_GLYPH_FILE_ARCHIVE;
        case FILE_KIND_LARGE:
            return GUI_GLYPH_FILE_BINARY;
        case FILE_KIND_BINARY:
            return GUI_GLYPH_FILE_BINARY;
        case FILE_KIND_TEXT:
            return GUI_GLYPH_FILE_TEXT;
        case FILE_KIND_UNKNOWN:
        default:
            return GUI_GLYPH_FILE;
    }
}

static const char *file_kind_label(const char *path, FileKind kind)
{
    switch (kind) {
        case FILE_KIND_CODE:
            return language_label(detect_language(path));
        case FILE_KIND_CONFIG:
            return "Config";
        case FILE_KIND_EXECUTABLE:
            return "Executable";
        case FILE_KIND_DISK_IMAGE:
            return "Disk Image";
        case FILE_KIND_IMAGE:
            return "Image";
        case FILE_KIND_ARCHIVE:
            return "Archive";
        case FILE_KIND_LARGE:
            return "Large File";
        case FILE_KIND_BINARY:
            return "Binary";
        case FILE_KIND_TEXT:
            return "Text";
        case FILE_KIND_UNKNOWN:
        default:
            return "File";
    }
}

static void set_status(AppState *state, const char *status)
{
    if (!state)
        return;
    copy_cstr(state->status, sizeof(state->status), status);
}

static void sync_path_input(AppState *state)
{
    if (!state || !state->buffer)
        return;
    widget_field_set(&state->path_field, state->buffer->path);
}

static void clear_field_focus(AppState *state)
{
    if (!state)
        return;
    state->path_field.focused = false;
    state->search_field.focused = false;
}

static bool ensure_writable_storage(AppState *state, const char *path)
{
    if (!path_is_storage_path(path))
        return true;
    if (get_storage_mode() == STORAGE_MODE_WRITABLE)
        return true;

    gui_request_storage_mode(gui_registry(), STORAGE_MODE_WRITABLE);
    for (int i = 0; i < 12; i++) {
        sleep_ms(20);
        if (get_storage_mode() == STORAGE_MODE_WRITABLE)
            return true;
    }

    int mode = get_storage_mode();
    if (mode == STORAGE_MODE_OFF)
        set_status(state, "Storage is off; switch Storage Mode to Writable");
    else
        set_status(state, "Writable storage requested; press Save again after it switches");
    return false;
}

static bool resolve_input_path(AppState *state, const char *input, char *out, size_t out_size)
{
    if (!state || !input || !out || out_size == 0)
        return false;
    out[0] = '\0';
    while (is_space(*input))
        input++;
    size_t len = strlen(input);
    while (len > 0 && is_space(input[len - 1]))
        len--;
    if (len == 0)
        return false;

    char trimmed[512];
    size_t copy_len = len < sizeof(trimmed) - 1 ? len : sizeof(trimmed) - 1;
    memcpy(trimmed, input, copy_len);
    trimmed[copy_len] = '\0';

    if (trimmed[0] == '/') {
        copy_cstr(out, out_size, trimmed);
    } else {
        const char *base = state->project_path[0] ? state->project_path : "/data";
        join_path(base, trimmed, out, out_size);
    }
    return out[0] != '\0';
}

static void set_buffer_path(AppState *state, const char *path, bool mark_dirty)
{
    if (!state || !state->buffer || !path || !path[0])
        return;
    bool changed = strcmp(state->buffer->path, path) != 0;
    copy_cstr(state->buffer->path, sizeof(state->buffer->path), path);
    copy_cstr(state->buffer->title, sizeof(state->buffer->title), path_basename(state->buffer->path));
    state->buffer->language = detect_language(state->buffer->path);
    sync_path_input(state);
    if (mark_dirty && changed)
        state->buffer->modified = true;
}

static bool set_buffer_path_from_input(AppState *state, bool mark_dirty)
{
    char resolved[512];
    if (!resolve_input_path(state, state ? state->path_input : nullptr, resolved, sizeof(resolved))) {
        set_status(state, "Enter a file path");
        if (state)
            app_invalidate_all(state->app);
        return false;
    }

    VNodeStat st = {};
    if (stat(resolved, &st) == 0 && st.is_dir) {
        set_status(state, "That path is a folder");
        if (state)
            app_invalidate_all(state->app);
        return false;
    } else if (stat(resolved, &st) == 0) {
        FileKind kind = classify_file(resolved, false, st.size);
        if (!file_kind_opens_as_text(kind)) {
            set_status(state, "Refusing to overwrite a non-text file");
            if (state)
                app_invalidate_all(state->app);
            return false;
        }
    }

    set_buffer_path(state, resolved, mark_dirty);
    return true;
}

static void reset_buffer(TextBuffer *buffer, const char *path)
{
    if (!buffer)
        return;
    memset(buffer, 0, sizeof(TextBuffer));
    buffer->line_count = 1;
    buffer->lines[0].len = 0;
    buffer->lines[0].text[0] = '\0';
    copy_cstr(buffer->path, sizeof(buffer->path), path);
    copy_cstr(buffer->title, sizeof(buffer->title), path_basename(buffer->path));
    buffer->language = detect_language(buffer->path);
    buffer->modified = false;
    buffer->truncated = false;
}

static void build_outline(AppState *state);
static void load_project(AppState *state, const char *path);

static void mark_modified(AppState *state)
{
    if (!state || !state->buffer)
        return;
    state->buffer->modified = true;
    app_invalidate_all(state->app);
}

static TextLine *current_line(AppState *state)
{
    if (!state || !state->buffer || state->cursor_line < 0 || state->cursor_line >= state->buffer->line_count)
        return nullptr;
    return &state->buffer->lines[state->cursor_line];
}

static void clamp_cursor(AppState *state)
{
    if (!state || !state->buffer)
        return;
    if (state->buffer->line_count < 1)
        state->buffer->line_count = 1;
    state->cursor_line = clamp_int(state->cursor_line, 0, state->buffer->line_count - 1);
    TextLine &line = state->buffer->lines[state->cursor_line];
    state->cursor_col = clamp_int(state->cursor_col, 0, line.len);
}

static int latitude_gutter_w(const AppState *state)
{
    if (!state || !state->gutter_enabled)
        return 0;
    return gui_scaled_metric(40);
}

// Number of visual rows a buffer line occupies when word wrap is enabled.
static int wrap_segments_for(const AppState *state, int line_index)
{
    if (!state || !state->wrap_enabled || !state->buffer || state->visible_cols <= 0)
        return 1;
    if (line_index < 0 || line_index >= state->buffer->line_count)
        return 1;
    int len = state->buffer->lines[line_index].len;
    if (len <= 0)
        return 1;
    return (len + state->visible_cols - 1) / state->visible_cols;
}

static void ensure_cursor_visible(AppState *state)
{
    if (!state || !state->buffer)
        return;
    if (state->visible_lines <= 0)
        state->visible_lines = 1;
    if (state->visible_cols <= 0)
        state->visible_cols = 1;

    if (state->wrap_enabled) {
        // Wrap scrolls vertically in visual rows; there is no horizontal pan.
        state->first_col = 0;
        if (state->first_line < 0 || state->first_line >= state->buffer->line_count) {
            state->first_line = 0;
            state->first_seg = 0;
        }
        if (state->first_seg >= wrap_segments_for(state, state->first_line))
            state->first_seg = 0;
        if (state->cursor_line < state->first_line) {
            state->first_line = state->cursor_line;
            state->first_seg = 0;
        }
        auto cursor_visual = [&]() {
            int v = -state->first_seg;
            for (int l = state->first_line; l < state->cursor_line; l++)
                v += wrap_segments_for(state, l);
            int seg = state->cursor_col / state->visible_cols;
            int segs = wrap_segments_for(state, state->cursor_line);
            if (seg >= segs)
                seg = segs - 1;
            return v + seg;
        };
        int guard = 0;
        while (cursor_visual() >= state->visible_lines && guard++ < 4096) {
            int segs_first = wrap_segments_for(state, state->first_line);
            if (state->first_seg + 1 < segs_first) {
                state->first_seg++;
            } else if (state->first_line < state->buffer->line_count - 1) {
                state->first_line++;
                state->first_seg = 0;
            } else {
                break;
            }
        }
        guard = 0;
        while (cursor_visual() < 0 && guard++ < 4096) {
            if (state->first_seg > 0) {
                state->first_seg--;
            } else if (state->first_line > 0) {
                state->first_line--;
                state->first_seg = wrap_segments_for(state, state->first_line) - 1;
            } else {
                break;
            }
        }
        if (state->first_line < 0) {
            state->first_line = 0;
            state->first_seg = 0;
        }
        return;
    }

    if (state->cursor_line < state->first_line)
        state->first_line = state->cursor_line;
    if (state->cursor_line >= state->first_line + state->visible_lines)
        state->first_line = state->cursor_line - state->visible_lines + 1;
    if (state->first_line < 0)
        state->first_line = 0;

    if (state->cursor_col < state->first_col)
        state->first_col = state->cursor_col;
    if (state->cursor_col >= state->first_col + state->visible_cols)
        state->first_col = state->cursor_col - state->visible_cols + 1;
    if (state->first_col < 0)
        state->first_col = 0;
}

static bool line_insert_chars(TextLine *line, int col, const char *text, int count)
{
    if (!line || !text || count <= 0)
        return false;
    col = clamp_int(col, 0, line->len);
    if (line->len + count >= MAX_LINE_LEN)
        return false;
    memmove(line->text + col + count, line->text + col, (size_t)(line->len - col + 1));
    memcpy(line->text + col, text, (size_t)count);
    line->len = (uint16_t)(line->len + count);
    return true;
}

static bool line_delete_range(TextLine *line, int col, int count)
{
    if (!line || count <= 0)
        return false;
    if (col < 0 || col >= line->len)
        return false;
    if (col + count > line->len)
        count = line->len - col;
    memmove(line->text + col, line->text + col + count, (size_t)(line->len - col - count + 1));
    line->len = (uint16_t)(line->len - count);
    return true;
}

static bool insert_line(AppState *state, int index)
{
    if (!state || !state->buffer)
        return false;
    TextBuffer *buffer = state->buffer;
    if (buffer->line_count >= MAX_LINES)
        return false;
    index = clamp_int(index, 0, buffer->line_count);
    memmove(&buffer->lines[index + 1], &buffer->lines[index], sizeof(TextLine) * (size_t)(buffer->line_count - index));
    memset(&buffer->lines[index], 0, sizeof(TextLine));
    buffer->line_count++;
    return true;
}

static bool delete_line(AppState *state, int index)
{
    if (!state || !state->buffer || state->buffer->line_count <= 1)
        return false;
    TextBuffer *buffer = state->buffer;
    if (index < 0 || index >= buffer->line_count)
        return false;
    memmove(&buffer->lines[index], &buffer->lines[index + 1],
            sizeof(TextLine) * (size_t)(buffer->line_count - index - 1));
    buffer->line_count--;
    return true;
}

static char matching_close(char c)
{
    if (c == '(')
        return ')';
    if (c == '[')
        return ']';
    if (c == '{')
        return '}';
    if (c == '"')
        return '"';
    if (c == '\'')
        return '\'';
    return 0;
}

static char matching_open(char c)
{
    if (c == ')')
        return '(';
    if (c == ']')
        return '[';
    if (c == '}')
        return '{';
    if (c == '"')
        return '"';
    if (c == '\'')
        return '\'';
    return 0;
}

static bool is_closing_char(char c)
{
    return c == ')' || c == ']' || c == '}' || c == '"' || c == '\'';
}

static int leading_indent(const TextLine &line)
{
    int count = 0;
    while (count < line.len && (line.text[count] == ' ' || line.text[count] == '\t'))
        count++;
    return count;
}

static UndoEntry *record_edit_begin(AppState *state, int start_line, int end_line, bool is_typing);
static void record_edit_end(AppState *state, UndoEntry *e, int new_count);
static void collapse_selection(AppState *state);
static bool selection_active(const AppState *state);
static void delete_selection(AppState *state);
static void paste_clipboard(AppState *state);
static bool selection_to_clipboard(AppState *state, bool cut);
static void select_all(AppState *state);
static void perform_undo(AppState *state);
static void perform_redo(AppState *state);

static void insert_text_char(AppState *state, char c)
{
    TextLine *line = current_line(state);
    if (!line)
        return;

    if (is_closing_char(c) && state->cursor_col < line->len && line->text[state->cursor_col] == c) {
        state->cursor_col++;
        state->desired_col = state->cursor_col;
        collapse_selection(state);
        ensure_cursor_visible(state);
        app_invalidate_all(state->app);
        return;
    }

    UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, true);
    char close = matching_close(c);
    if (close != 0) {
        char pair[2] = {c, close};
        if (line_insert_chars(line, state->cursor_col, pair, 2)) {
            state->cursor_col++;
            state->desired_col = state->cursor_col;
            collapse_selection(state);
            mark_modified(state);
            ensure_cursor_visible(state);
        }
        record_edit_end(state, edit, 1);
        return;
    }

    if (line_insert_chars(line, state->cursor_col, &c, 1)) {
        state->cursor_col++;
        state->desired_col = state->cursor_col;
        collapse_selection(state);
        mark_modified(state);
        ensure_cursor_visible(state);
    }
    record_edit_end(state, edit, 1);
}

static void insert_spaces(AppState *state, int count)
{
    for (int i = 0; i < count; i++)
        insert_text_char(state, ' ');
}

static void insert_newline(AppState *state)
{
    if (!state || !state->buffer)
        return;
    TextBuffer *buffer = state->buffer;
    TextLine *cur = current_line(state);
    if (!cur)
        return;
    TextLine &line = *cur;
    int indent = leading_indent(line);
    bool opener_before = state->cursor_col > 0 && matching_close(line.text[state->cursor_col - 1]) != 0;
    bool closer_after = state->cursor_col < line.len && matching_open(line.text[state->cursor_col]) != 0;
    int new_indent = indent + (opener_before ? DEFAULT_TAB_SPACES : 0);

    UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, false);

    char after[MAX_LINE_LEN];
    int after_len = line.len - state->cursor_col;
    if (after_len < 0)
        after_len = 0;
    memcpy(after, line.text + state->cursor_col, (size_t)after_len);
    after[after_len] = '\0';
    line.len = (uint16_t)state->cursor_col;
    line.text[line.len] = '\0';

    if (closer_after && opener_before && buffer->line_count + 2 <= MAX_LINES) {
        if (!insert_line(state, state->cursor_line + 1)) {
            record_edit_end(state, edit, 1);
            return;
        }
        TextLine &middle = buffer->lines[state->cursor_line + 1];
        int middle_indent = min_int(new_indent, MAX_LINE_LEN - 1);
        for (int i = 0; i < middle_indent; i++)
            middle.text[i] = ' ';
        middle.text[middle_indent] = '\0';
        middle.len = (uint16_t)middle_indent;

        if (!insert_line(state, state->cursor_line + 2)) {
            record_edit_end(state, edit, 2);
            return;
        }
        TextLine &closing = buffer->lines[state->cursor_line + 2];
        int close_indent = min_int(indent, MAX_LINE_LEN - 1);
        for (int i = 0; i < close_indent; i++)
            closing.text[i] = ' ';
        int copy_len = min_int(after_len, MAX_LINE_LEN - close_indent - 1);
        memcpy(closing.text + close_indent, after, (size_t)copy_len);
        closing.len = (uint16_t)(close_indent + copy_len);
        closing.text[closing.len] = '\0';

        state->cursor_line++;
        state->cursor_col = middle_indent;
        record_edit_end(state, edit, 3);
    } else {
        if (!insert_line(state, state->cursor_line + 1)) {
            record_edit_end(state, edit, 1);
            return;
        }
        TextLine &next = buffer->lines[state->cursor_line + 1];
        int use_indent = min_int(new_indent, MAX_LINE_LEN - 1);
        for (int i = 0; i < use_indent; i++)
            next.text[i] = ' ';
        int copy_len = min_int(after_len, MAX_LINE_LEN - use_indent - 1);
        memcpy(next.text + use_indent, after, (size_t)copy_len);
        next.len = (uint16_t)(use_indent + copy_len);
        next.text[next.len] = '\0';
        state->cursor_line++;
        state->cursor_col = use_indent;
        record_edit_end(state, edit, 2);
    }

    state->desired_col = state->cursor_col;
    collapse_selection(state);
    mark_modified(state);
    build_outline(state);
    ensure_cursor_visible(state);
}

static void backspace(AppState *state)
{
    if (!state || !state->buffer)
        return;
    TextLine *line = current_line(state);
    if (!line)
        return;
    if (state->cursor_col > 0) {
        char before = line->text[state->cursor_col - 1];
        char after = state->cursor_col < line->len ? line->text[state->cursor_col] : 0;
        char close = matching_close(before);
        UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, false);
        if (close != 0 && close == after) {
            line_delete_range(line, state->cursor_col - 1, 2);
            state->cursor_col--;
        } else {
            line_delete_range(line, state->cursor_col - 1, 1);
            state->cursor_col--;
        }
        record_edit_end(state, edit, 1);
        state->desired_col = state->cursor_col;
        collapse_selection(state);
        mark_modified(state);
        build_outline(state);
        ensure_cursor_visible(state);
        return;
    }

    if (state->cursor_line > 0) {
        TextLine &prev = state->buffer->lines[state->cursor_line - 1];
        if ((int)prev.len + (int)line->len > MAX_LINE_LEN - 1)
            return;
        UndoEntry *edit = record_edit_begin(state, state->cursor_line - 1, state->cursor_line, false);
        int old_len = prev.len;
        memcpy(prev.text + prev.len, line->text, (size_t)line->len + 1);
        prev.len = (uint16_t)(prev.len + line->len);
        delete_line(state, state->cursor_line);
        record_edit_end(state, edit, 1);
        state->cursor_line--;
        state->cursor_col = old_len;
        state->desired_col = state->cursor_col;
        collapse_selection(state);
        mark_modified(state);
        build_outline(state);
        ensure_cursor_visible(state);
    }
}

static void delete_forward(AppState *state)
{
    if (!state || !state->buffer)
        return;
    TextLine *line = current_line(state);
    if (!line)
        return;
    if (state->cursor_col < line->len) {
        UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, false);
        line_delete_range(line, state->cursor_col, 1);
        record_edit_end(state, edit, 1);
        collapse_selection(state);
        mark_modified(state);
        build_outline(state);
        ensure_cursor_visible(state);
        return;
    }
    if (state->cursor_line + 1 < state->buffer->line_count) {
        TextLine &next = state->buffer->lines[state->cursor_line + 1];
        if ((int)line->len + (int)next.len > MAX_LINE_LEN - 1)
            return;
        UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line + 1, false);
        memcpy(line->text + line->len, next.text, (size_t)next.len + 1);
        line->len = (uint16_t)(line->len + next.len);
        delete_line(state, state->cursor_line + 1);
        record_edit_end(state, edit, 1);
        collapse_selection(state);
        mark_modified(state);
        build_outline(state);
        ensure_cursor_visible(state);
    }
}

static void move_cursor(AppState *state, int line_delta, int col_delta, bool preserve_desired)
{
    if (!state || !state->buffer)
        return;
    if (!preserve_desired)
        state->desired_col = state->cursor_col;
    if (line_delta != 0) {
        state->cursor_line = clamp_int(state->cursor_line + line_delta, 0, state->buffer->line_count - 1);
        int desired = preserve_desired ? state->desired_col : state->cursor_col;
        state->cursor_col = clamp_int(desired, 0, state->buffer->lines[state->cursor_line].len);
    }
    if (col_delta != 0) {
        state->cursor_col += col_delta;
        while (state->cursor_col < 0 && state->cursor_line > 0) {
            state->cursor_line--;
            state->cursor_col += state->buffer->lines[state->cursor_line].len + 1;
        }
        while (state->cursor_line < state->buffer->line_count &&
               state->cursor_col > state->buffer->lines[state->cursor_line].len) {
            if (state->cursor_line + 1 >= state->buffer->line_count) {
                state->cursor_col = state->buffer->lines[state->cursor_line].len;
                break;
            }
            state->cursor_col -= state->buffer->lines[state->cursor_line].len + 1;
            state->cursor_line++;
        }
        clamp_cursor(state);
        state->desired_col = state->cursor_col;
    }
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

// Ctrl+arrow word movement, sharing the TextEdit word-boundary definition with
// every single-line field. At a line edge it crosses into the neighbor line.
static void move_cursor_word(AppState *state, int dir, bool extend)
{
    if (!state || !state->buffer)
        return;
    TextLine *line = current_line(state);
    if (!line)
        return;
    if (extend && !selection_active(state)) {
        state->anchor_line = state->cursor_line;
        state->anchor_col = state->cursor_col;
    }
    int col = state->cursor_col;
    if (dir < 0) {
        if (col == 0) {
            if (state->cursor_line > 0) {
                state->cursor_line--;
                col = state->buffer->lines[state->cursor_line].len;
            }
        } else {
            col = (int)textedit_word_start(line->text, line->len, (size_t)col);
        }
    } else {
        if (col >= line->len) {
            if (state->cursor_line + 1 < state->buffer->line_count) {
                state->cursor_line++;
                col = 0;
            }
        } else {
            col = (int)textedit_word_end(line->text, line->len, (size_t)col);
        }
    }
    state->cursor_col = col;
    state->desired_col = col;
    if (!extend)
        collapse_selection(state);
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

// Ctrl+Backspace / Ctrl+Delete word delete; at a line edge it joins lines like
// the plain backspace/delete does.
static void delete_word(AppState *state, int dir)
{
    if (!state || !state->buffer)
        return;
    if (selection_active(state)) {
        delete_selection(state);
        return;
    }
    TextLine *line = current_line(state);
    if (!line)
        return;
    if (dir < 0) {
        if (state->cursor_col == 0) {
            backspace(state);
            return;
        }
        size_t start = textedit_word_start(line->text, line->len, (size_t)state->cursor_col);
        UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, false);
        line_delete_range(line, (int)start, state->cursor_col - (int)start);
        record_edit_end(state, edit, 1);
        state->cursor_col = (int)start;
    } else {
        if (state->cursor_col >= line->len) {
            delete_forward(state);
            return;
        }
        size_t end = textedit_word_end(line->text, line->len, (size_t)state->cursor_col);
        UndoEntry *edit = record_edit_begin(state, state->cursor_line, state->cursor_line, false);
        line_delete_range(line, state->cursor_col, (int)end - state->cursor_col);
        record_edit_end(state, edit, 1);
    }
    state->desired_col = state->cursor_col;
    collapse_selection(state);
    mark_modified(state);
    build_outline(state);
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static void undo_free_entry(UndoEntry *e)
{
    if (e && e->lines) {
        free(e->lines);
        e->lines = nullptr;
    }
    if (e)
        memset(e, 0, sizeof(*e));
}

static void undo_clear_stack(UndoEntry *stack, int *count)
{
    if (!stack || !count)
        return;
    for (int i = 0; i < *count; i++)
        undo_free_entry(&stack[i]);
    *count = 0;
}

static void undo_evict_oldest(UndoEntry *stack, int *count)
{
    if (*count <= 0)
        return;
    undo_free_entry(&stack[0]);
    memmove(&stack[0], &stack[1], sizeof(UndoEntry) * (size_t)(*count - 1));
    (*count)--;
}

// Capture lines [start_line, end_line] before an edit. Returns the entry to
// finish (with new_count + cursor after the edit) or NULL when the edit is
// coalesced into the previous typing burst or cannot be recorded.
static UndoEntry *record_edit_begin(AppState *state, int start_line, int end_line, bool is_typing)
{
    if (!state || !state->buffer)
        return nullptr;
    TextBuffer *b = state->buffer;
    undo_clear_stack(state->redo_stack, &state->redo_count);

    uint64_t now = get_ticks();
    if (is_typing && state->last_edit_was_typing && state->undo_count > 0 &&
        now - state->last_edit_ticks < TYPE_COALESCE_TICKS) {
        UndoEntry *top = &state->undo_stack[state->undo_count - 1];
        if (top->old_count == 1 && top->start_line == start_line && start_line == end_line &&
            state->last_edit_line == start_line) {
            state->last_edit_ticks = now;
            return nullptr;
        }
    }

    start_line = clamp_int(start_line, 0, b->line_count - 1);
    end_line = clamp_int(end_line, start_line, b->line_count - 1);
    int count = end_line - start_line + 1;
    if (count > MAX_UNDO_LINES_PER_ENTRY) {
        state->last_edit_was_typing = false;
        return nullptr;
    }
    if (state->undo_count >= MAX_UNDO_ENTRIES)
        undo_evict_oldest(state->undo_stack, &state->undo_count);

    UndoEntry *e = &state->undo_stack[state->undo_count];
    memset(e, 0, sizeof(*e));
    e->lines = static_cast<TextLine *>(malloc(sizeof(TextLine) * (size_t)count));
    if (!e->lines) {
        state->last_edit_was_typing = false;
        return nullptr;
    }
    memcpy(e->lines, &b->lines[start_line], sizeof(TextLine) * (size_t)count);
    e->start_line = start_line;
    e->old_count = count;
    e->new_count = count;
    e->cursor_line = state->cursor_line;
    e->cursor_col = state->cursor_col;
    state->undo_count++;

    state->last_edit_ticks = now;
    state->last_edit_was_typing = is_typing;
    state->last_edit_line = start_line;
    return e;
}

static void record_edit_end(AppState *state, UndoEntry *e, int new_count)
{
    if (!state)
        return;
    if (e) {
        e->new_count = new_count;
    } else if (state->undo_count > 0) {
        // Coalesced typing burst: keep restoring to the burst's original
        // pre-edit cursor position.
        state->last_edit_ticks = get_ticks();
    }
}

static bool buffer_replace_lines(TextBuffer *b, int start, int remove_count, const TextLine *src, int src_count)
{
    if (!b || start < 0 || start > b->line_count || remove_count < 0 || start + remove_count > b->line_count ||
        src_count < 0)
        return false;
    int new_total = b->line_count - remove_count + src_count;
    if (new_total > MAX_LINES || new_total < 1)
        return false;
    if (src_count == 0 && new_total == 0)
        return false;
    memmove(&b->lines[start + src_count], &b->lines[start + remove_count],
            sizeof(TextLine) * (size_t)(b->line_count - start - remove_count));
    if (src_count > 0)
        memcpy(&b->lines[start], src, sizeof(TextLine) * (size_t)src_count);
    b->line_count = new_total;
    return true;
}

static void apply_top_entry(AppState *state, UndoEntry *from_stack, int *from_count, UndoEntry *to_stack, int *to_count)
{
    if (!state || !state->buffer || !from_count || *from_count <= 0)
        return;
    TextBuffer *b = state->buffer;
    UndoEntry *e = &from_stack[*from_count - 1];
    int start = clamp_int(e->start_line, 0, b->line_count - 1);
    int remove_count = clamp_int(e->new_count, 0, b->line_count - start);

    if (*to_count >= MAX_UNDO_ENTRIES)
        undo_evict_oldest(to_stack, to_count);
    UndoEntry *r = &to_stack[*to_count];
    memset(r, 0, sizeof(*r));
    bool recorded = false;
    if (remove_count > 0 && remove_count <= MAX_UNDO_LINES_PER_ENTRY) {
        r->lines = static_cast<TextLine *>(malloc(sizeof(TextLine) * (size_t)remove_count));
        if (r->lines) {
            memcpy(r->lines, &b->lines[start], sizeof(TextLine) * (size_t)remove_count);
            r->start_line = start;
            r->old_count = remove_count;
            r->new_count = e->old_count;
            r->cursor_line = state->cursor_line;
            r->cursor_col = state->cursor_col;
            recorded = true;
        }
    }

    if (!buffer_replace_lines(b, start, remove_count, e->lines, e->old_count)) {
        if (recorded)
            undo_free_entry(r);
        return;
    }
    if (recorded)
        (*to_count)++;

    state->cursor_line = clamp_int(e->cursor_line, 0, b->line_count - 1);
    state->cursor_col = clamp_int(e->cursor_col, 0, b->lines[state->cursor_line].len);
    state->anchor_line = state->cursor_line;
    state->anchor_col = state->cursor_col;
    state->desired_col = state->cursor_col;
    undo_free_entry(e);
    (*from_count)--;

    state->last_edit_was_typing = false;
    state->buffer->modified = true;
    build_outline(state);
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static void perform_undo(AppState *state)
{
    apply_top_entry(state, state->undo_stack, &state->undo_count, state->redo_stack, &state->redo_count);
}

static void perform_redo(AppState *state)
{
    apply_top_entry(state, state->redo_stack, &state->redo_count, state->undo_stack, &state->undo_count);
}

static bool selection_active(const AppState *state)
{
    return state && (state->anchor_line != state->cursor_line || state->anchor_col != state->cursor_col);
}

static void collapse_selection(AppState *state)
{
    if (!state)
        return;
    state->anchor_line = state->cursor_line;
    state->anchor_col = state->cursor_col;
}

static void selection_ordered(const AppState *state, int *sl, int *sc, int *el, int *ec)
{
    bool anchor_first = state->anchor_line < state->cursor_line ||
                        (state->anchor_line == state->cursor_line && state->anchor_col <= state->cursor_col);
    if (anchor_first) {
        *sl = state->anchor_line;
        *sc = state->anchor_col;
        *el = state->cursor_line;
        *ec = state->cursor_col;
    } else {
        *sl = state->cursor_line;
        *sc = state->cursor_col;
        *el = state->anchor_line;
        *ec = state->anchor_col;
    }
}

static void select_all(AppState *state)
{
    if (!state || !state->buffer || state->buffer->line_count < 1)
        return;
    state->anchor_line = 0;
    state->anchor_col = 0;
    state->cursor_line = state->buffer->line_count - 1;
    state->cursor_col = state->buffer->lines[state->cursor_line].len;
    state->desired_col = state->cursor_col;
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static void delete_selection(AppState *state)
{
    if (!state || !state->buffer || !selection_active(state))
        return;
    TextBuffer *b = state->buffer;
    int sl, sc, el, ec;
    selection_ordered(state, &sl, &sc, &el, &ec);
    UndoEntry *e = record_edit_begin(state, sl, el, false);

    if (sl == el) {
        line_delete_range(&b->lines[sl], sc, ec - sc);
    } else {
        TextLine &first = b->lines[sl];
        TextLine &last = b->lines[el];
        int merged_len = sc + (last.len - ec);
        if (merged_len > MAX_LINE_LEN - 1)
            merged_len = MAX_LINE_LEN - 1;
        char merged[MAX_LINE_LEN];
        int keep_head = min_int(sc, merged_len);
        memcpy(merged, first.text, (size_t)keep_head);
        int keep_tail = merged_len - keep_head;
        if (keep_tail > 0)
            memcpy(merged + keep_head, last.text + ec, (size_t)keep_tail);
        merged[merged_len] = '\0';
        memcpy(first.text, merged, (size_t)merged_len + 1);
        first.len = (uint16_t)merged_len;
        while (el > sl && b->line_count > 1) {
            if (!delete_line(state, sl + 1))
                break;
            el--;
        }
    }
    record_edit_end(state, e, 1);
    state->cursor_line = sl;
    state->cursor_col = sc;
    state->desired_col = sc;
    collapse_selection(state);
    clamp_cursor(state);
    mark_modified(state);
    build_outline(state);
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static bool selection_to_clipboard(AppState *state, bool cut)
{
    if (!state || !state->buffer || !selection_active(state))
        return false;
    TextBuffer *b = state->buffer;
    int sl, sc, el, ec;
    selection_ordered(state, &sl, &sc, &el, &ec);

    size_t total = 0;
    if (sl == el) {
        total = (size_t)(ec - sc);
    } else {
        total = (size_t)(b->lines[sl].len - sc) + (size_t)ec;
        for (int i = sl + 1; i < el; i++)
            total += (size_t)b->lines[i].len + 1;
        total += 1;
    }
    if (total > MENU_CLIPBOARD_CAP) {
        set_status(state, "Selection too large for the clipboard");
        return false;
    }

    char out[MENU_CLIPBOARD_CAP + 1];
    size_t pos = 0;
    if (sl == el) {
        memcpy(out, b->lines[sl].text + sc, (size_t)(ec - sc));
        pos = (size_t)(ec - sc);
    } else {
        int head = b->lines[sl].len - sc;
        memcpy(out, b->lines[sl].text + sc, (size_t)head);
        pos = (size_t)head;
        for (int i = sl + 1; i < el; i++) {
            out[pos++] = '\n';
            memcpy(out + pos, b->lines[i].text, b->lines[i].len);
            pos += b->lines[i].len;
        }
        out[pos++] = '\n';
        memcpy(out + pos, b->lines[el].text, (size_t)ec);
        pos += (size_t)ec;
    }
    out[pos] = '\0';
    if (!gui_clipboard_copy(out, pos)) {
        set_status(state, "Clipboard unavailable");
        return false;
    }
    if (cut) {
        delete_selection(state);
        set_status(state, "Cut selection");
    } else {
        set_status(state, "Copied selection");
    }
    return true;
}

static void paste_clipboard(AppState *state)
{
    if (!state || !state->buffer)
        return;
    TextBuffer *b = state->buffer;
    char text[MENU_CLIPBOARD_CAP + 1];
    size_t len = 0;
    if (!gui_clipboard_paste(text, sizeof(text), &len) || len == 0) {
        set_status(state, "Clipboard is empty");
        app_invalidate_all(state->app);
        return;
    }

    // Segment scan ('\n'-split chunks), validated before any mutation. The
    // scan stays index-free on purpose: a full segment table would need
    // ~48 KB, far past the 32 KB user stack.
    int nseg = 0;
    int first_len = 0, last_len = 0, max_seg = 0;
    {
        size_t i = 0;
        while (i <= len) {
            size_t start = i;
            while (i < len && text[i] != '\n')
                i++;
            size_t slen = i - start;
            if (nseg == 0)
                first_len = (int)slen;
            last_len = (int)slen;
            if ((int)slen > max_seg)
                max_seg = (int)slen;
            nseg++;
            if (i >= len)
                break;
            i++; // skip '\n'
        }
    }
    if (nseg <= 0)
        return;

    if (selection_active(state))
        delete_selection(state);

    int line = state->cursor_line;
    int col = state->cursor_col;
    TextLine &cur = b->lines[line];
    int tail_len = cur.len - col;
    // Exact post-paste lengths: the first line gains the first segment (plus the
    // tail when it is a single-line paste), and the last line is the final
    // segment plus the tail. The old max_segment + max(col, tail) heuristic
    // under-estimated the single-line case and silently dropped the tail.
    int first_line_len = col + first_len + (nseg == 1 ? tail_len : 0);
    int last_line_len = (nseg > 1) ? last_len + tail_len : 0;
    if (first_line_len > MAX_LINE_LEN - 1 || last_line_len > MAX_LINE_LEN - 1 || max_seg > MAX_LINE_LEN - 1 ||
        b->line_count + (nseg - 1) > MAX_LINES) {
        set_status(state, "Clipboard too large to paste");
        app_invalidate_all(state->app);
        return;
    }

    UndoEntry *e = record_edit_begin(state, line, line, false);

    char tail[MAX_LINE_LEN];
    memcpy(tail, cur.text + col, (size_t)tail_len);
    cur.len = (uint16_t)col;
    cur.text[col] = '\0';

    if (nseg == 1) {
        line_insert_chars(&cur, col, text, first_len);
        line_insert_chars(&cur, col + first_len, tail, tail_len);
        state->cursor_col = col + first_len;
    } else {
        line_insert_chars(&cur, col, text, first_len);
        // Walk segments 1..nseg-1 in order: they start right after the first
        // segment's newline.
        const char *p = text + first_len + 1;
        const char *end = text + len;
        for (int s = 1; s < nseg; s++) {
            const char *seg = p;
            while (p < end && *p != '\n')
                p++;
            int slen = (int)(p - seg);
            if (!insert_line(state, line + s))
                break;
            TextLine &added = b->lines[line + s];
            memcpy(added.text, seg, (size_t)slen);
            int at = slen;
            if (s == nseg - 1 && tail_len > 0) {
                memcpy(added.text + at, tail, (size_t)tail_len);
                at += tail_len;
            }
            added.text[at] = '\0';
            added.len = (uint16_t)at;
            if (p < end)
                p++; // skip '\n'
        }
        state->cursor_line = line + nseg - 1;
        state->cursor_col = last_len;
    }

    record_edit_end(state, e, nseg);
    state->desired_col = state->cursor_col;
    collapse_selection(state);
    clamp_cursor(state);
    mark_modified(state);
    build_outline(state);
    ensure_cursor_visible(state);
    set_status(state, "Pasted clipboard");
    app_invalidate_all(state->app);
}

static void reset_edit_history(AppState *state)
{
    if (!state)
        return;
    undo_clear_stack(state->undo_stack, &state->undo_count);
    undo_clear_stack(state->redo_stack, &state->redo_count);
    state->last_edit_was_typing = false;
    state->anchor_line = state->cursor_line;
    state->anchor_col = state->cursor_col;
    state->selecting = false;
}

static bool write_all(int fd, const char *data, size_t len)
{
    size_t written = 0;
    while (written < len) {
        int n = write(fd, data + written, len - written);
        if (n <= 0)
            return false;
        written += (size_t)n;
    }
    return true;
}

static bool save_file(AppState *state)
{
    if (!state || !state->buffer)
        return false;
    if (state->path_field.focused && !set_buffer_path_from_input(state, false))
        return false;
    if (!state->buffer->path[0]) {
        char default_path[512];
        const char *base =
            state->project_path[0] && strcmp(state->project_path, "/") != 0 ? state->project_path : "/data";
        join_path(base, "untitled.txt", default_path, sizeof(default_path));
        set_buffer_path(state, default_path, false);
    }

    if (!ensure_writable_storage(state, state->buffer->path)) {
        app_invalidate_all(state->app);
        return false;
    }

    VNodeStat existing = {};
    if (stat(state->buffer->path, &existing) == 0 && existing.is_dir) {
        set_status(state, "Save failed: path is a folder");
        app_invalidate_all(state->app);
        return false;
    }

    char parent[512];
    if (!parent_directory_is_available(state->buffer->path, parent, sizeof(parent))) {
        set_status(state, "Save failed: folder does not exist");
        app_invalidate_all(state->app);
        return false;
    }

    int fd = open_file_for_save(state->buffer->path);
    if (fd < 0) {
        if (storage_path_is_read_only(state->buffer->path))
            set_status(state, "Save failed: storage is read-only");
        else
            set_status(state, "Save failed: path is not writable");
        app_invalidate_all(state->app);
        return false;
    }

    bool ok = true;
    for (int i = 0; i < state->buffer->line_count; i++) {
        TextLine &line = state->buffer->lines[i];
        if (!write_all(fd, line.text, line.len)) {
            ok = false;
            break;
        }
        if (i + 1 < state->buffer->line_count && !write_all(fd, "\n", 1)) {
            ok = false;
            break;
        }
    }
    close(fd);
    if (!ok) {
        set_status(state, "Save failed while writing");
        app_invalidate_all(state->app);
        return false;
    }

    state->buffer->modified = false;
    copy_cstr(state->buffer->title, sizeof(state->buffer->title), path_basename(state->buffer->path));
    char status[160];
    snprintf(status, sizeof(status), "Saved %s", state->buffer->title);
    set_status(state, status);
    gui_notify("Latitude", status);
    sync_path_input(state);
    char folder[512];
    parent_path(state->buffer->path, folder, sizeof(folder));
    if (strcmp(folder, state->project_path) == 0)
        load_project(state, state->project_path);
    app_invalidate_all(state->app);
    return true;
}

static void new_file(AppState *state)
{
    if (!state || !state->buffer)
        return;
    char path[512];
    const char *base = state->project_path[0] && strcmp(state->project_path, "/") != 0 ? state->project_path : "/data";
    join_path(base, "untitled.txt", path, sizeof(path));
    reset_buffer(state->buffer, path);
    sync_path_input(state);
    clear_field_focus(state);
    state->cursor_line = 0;
    state->cursor_col = 0;
    state->desired_col = 0;
    state->first_line = 0;
    state->first_col = 0;
    reset_edit_history(state);
    build_outline(state);
    set_status(state, "New file");
    app_invalidate_all(state->app);
}

static bool append_loaded_char(TextBuffer *buffer, char c)
{
    if (!buffer)
        return false;
    if (buffer->line_count <= 0)
        buffer->line_count = 1;
    TextLine &line = buffer->lines[buffer->line_count - 1];
    if (c == '\r')
        return true;
    if (c == '\n') {
        if (buffer->line_count >= MAX_LINES) {
            buffer->truncated = true;
            return false;
        }
        buffer->line_count++;
        buffer->lines[buffer->line_count - 1].len = 0;
        buffer->lines[buffer->line_count - 1].text[0] = '\0';
        return true;
    }
    if (line.len + 1 >= MAX_LINE_LEN) {
        buffer->truncated = true;
        return true;
    }
    line.text[line.len++] = c;
    line.text[line.len] = '\0';
    return true;
}

static bool byte_is_textish(uint8_t c)
{
    if (c == '\t' || c == '\n' || c == '\r')
        return true;
    if (c >= 32)
        return true;
    return false;
}

static bool load_file(AppState *state, const char *path)
{
    if (!state || !state->buffer || !path || !path[0])
        return false;

    // Open first, then classify: a stat() check followed by open() on the
    // same path is a classic TOCTOU race, so the fd is the single handle
    // used for every step that follows.
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_status(state, "Open failed");
        app_invalidate_all(state->app);
        return false;
    }

    // open() succeeds for directories too, so the directory check runs after
    // the open (never before it) and dispatches to load_project.
    VNodeStat st = {};
    if (stat(path, &st) == 0 && st.is_dir) {
        close(fd);
        load_project(state, path);
        return true;
    }

    int64_t file_size = fsize(fd);
    if (file_size < 0)
        file_size = 0;
    FileKind kind = classify_file(path, false, (uint64_t)file_size);
    if (!file_kind_opens_as_text(kind)) {
        close(fd);
        char status[160];
        snprintf(status, sizeof(status), "%s not opened as text", file_kind_label(path, kind));
        set_status(state, status);
        app_invalidate_all(state->app);
        return false;
    }

    // Sniff the leading bytes through the same fd, then rewind so the full
    // read resumes from the start. A NUL or non-text byte means binary.
    uint8_t sniff[TEXT_SNIFF_BYTES];
    int sniff_n = read(fd, sniff, sizeof(sniff));
    if (sniff_n < 0)
        sniff_n = 0;
    bool binary = false;
    for (int i = 0; i < sniff_n; i++) {
        if (sniff[i] == 0 || !byte_is_textish(sniff[i])) {
            binary = true;
            break;
        }
    }
    if (binary) {
        close(fd);
        set_status(state, "Binary file not opened");
        app_invalidate_all(state->app);
        return false;
    }
    lseek(fd, 0, SEEK_SET);

    reset_buffer(state->buffer, path);
    state->buffer->line_count = 1;
    char chunk[1024];
    int n = 0;
    bool keep_reading = true;
    uint64_t loaded_bytes = 0;
    while (keep_reading && (n = read(fd, chunk, sizeof(chunk))) > 0) {
        for (int i = 0; i < n; i++) {
            if (loaded_bytes++ >= MAX_OPEN_TEXT_BYTES) {
                state->buffer->truncated = true;
                keep_reading = false;
                break;
            }
            if (!append_loaded_char(state->buffer, chunk[i])) {
                keep_reading = false;
                break;
            }
        }
    }
    close(fd);

    // The loop also ends on a read error (n < 0); surface it as a partial load
    // instead of silently keeping whatever was read so far.
    if (n < 0)
        state->buffer->truncated = true;

    state->buffer->modified = false;
    state->buffer->language = detect_language(path);
    copy_cstr(state->buffer->title, sizeof(state->buffer->title), path_basename(path));
    state->cursor_line = 0;
    state->cursor_col = 0;
    state->desired_col = 0;
    state->first_line = 0;
    state->first_col = 0;
    reset_edit_history(state);
    build_outline(state);

    char status[160];
    snprintf(status, sizeof(status), state->buffer->truncated ? "Opened %s (truncated)" : "Opened %s",
             state->buffer->title);
    set_status(state, status);
    state->focus = FOCUS_EDITOR;
    clear_field_focus(state);
    sync_path_input(state);
    app_invalidate_all(state->app);
    return true;
}

static int compare_project_rows(const ProjectRow &a, const ProjectRow &b)
{
    if (a.parent != b.parent)
        return a.parent ? -1 : 1;
    if (a.is_dir != b.is_dir)
        return a.is_dir ? -1 : 1;
    return strcmp(a.name, b.name);
}

static void sort_project_rows(AppState *state)
{
    if (!state)
        return;
    int count = project_count_of(state);
    int first_sortable = count > 0 && state->project_rows[0].parent ? 1 : 0;
    for (int i = first_sortable + 1; i < count; i++) {
        ProjectRow row = state->project_rows[i];
        int j = i - 1;
        while (j >= first_sortable && compare_project_rows(state->project_rows[j], row) > 0) {
            state->project_rows[j + 1] = state->project_rows[j];
            j--;
        }
        state->project_rows[j + 1] = row;
    }
}

static void load_project(AppState *state, const char *path)
{
    if (!state)
        return;
    VNodeStat st = {};
    const char *target = path && path[0] ? path : "/data";
    if (stat(target, &st) != 0 || !st.is_dir)
        target = "/";

    copy_cstr(state->project_path, sizeof(state->project_path), target);
    state->project_rows.clear();
    state->project_selected = -1;
    state->project_hovered = -1;
    state->project_first_row = 0;

    if (strcmp(state->project_path, "/") != 0 && project_count_of(state) < MAX_PROJECT_ROWS) {
        ProjectRow row = {};
        copy_cstr(row.name, sizeof(row.name), "..");
        parent_path(state->project_path, row.path, sizeof(row.path));
        row.kind = FILE_KIND_UNKNOWN;
        row.is_dir = true;
        row.parent = true;
        state->project_rows.push(row);
    }

    int fd = open(state->project_path, O_RDONLY);
    if (fd < 0) {
        set_status(state, "Project folder unavailable");
        app_invalidate_all(state->app);
        return;
    }

    char name[256];
    while (project_count_of(state) < MAX_PROJECT_ROWS && syscall3(SYS_GETDENTS, (uint64_t)fd, (uint64_t)name, 0) == 0) {
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        ProjectRow row = {};
        copy_cstr(row.name, sizeof(row.name), name);
        join_path(state->project_path, name, row.path, sizeof(row.path));
        VNodeStat row_stat = {};
        bool has_stat = stat(row.path, &row_stat) == 0;
        row.is_dir = has_stat && row_stat.is_dir;
        row.kind = classify_file(row.path, row.is_dir, has_stat ? row_stat.size : 0);
        row.parent = false;
        if (!state->project_rows.push(row))
            break;
    }
    close(fd);
    sort_project_rows(state);
    if (state->buffer && state->buffer->path[0]) {
        for (int i = 0; i < project_count_of(state); i++) {
            if (strcmp(state->project_rows[i].path, state->buffer->path) == 0) {
                state->project_selected = i;
                break;
            }
        }
    }
    app_invalidate_all(state->app);
}

static void open_project_row(AppState *state, int index)
{
    if (!state || index < 0 || index >= project_count_of(state))
        return;
    ProjectRow &row = state->project_rows[index];
    state->project_selected = index;
    if (row.is_dir) {
        load_project(state, row.path);
    } else {
        load_file(state, row.path);
    }
}

static bool keyword_match(const char *word, int len, const char *kw)
{
    return (int)strlen(kw) == len && strncmp(word, kw, (size_t)len) == 0;
}

static bool is_keyword(Language language, const char *word, int len)
{
    static const char *cpp_keywords[] = {"auto",     "bool",    "break",  "case",      "class",  "const",   "constexpr",
                                         "continue", "delete",  "do",     "else",      "enum",   "extern",  "false",
                                         "for",      "if",      "inline", "namespace", "new",    "nullptr", "private",
                                         "public",   "return",  "sizeof", "static",    "struct", "switch",  "template",
                                         "true",     "typedef", "using",  "void",      "while"};
    static const char *js_keywords[] = {"async", "await",  "break", "case",     "class", "const",  "else", "export",
                                        "false", "for",    "from",  "function", "if",    "import", "let",  "new",
                                        "null",  "return", "true",  "type",     "var",   "while"};
    static const char *py_keywords[] = {"and",  "as",     "break", "class",  "def",   "elif", "else", "False",
                                        "for",  "from",   "if",    "import", "in",    "None", "not",  "or",
                                        "pass", "return", "self",  "True",   "while", "with", "yield"};
    static const char *rust_keywords[] = {"as",    "async", "await", "break", "const",  "crate", "else",
                                          "enum",  "false", "fn",    "for",   "if",     "impl",  "let",
                                          "match", "mod",   "mut",   "pub",   "return", "self",  "struct",
                                          "trait", "true",  "use",   "where", "while"};
    static const char *css_keywords[] = {"align-items", "background", "border", "color",   "display",  "flex", "font",
                                         "grid",        "height",     "margin", "padding", "position", "width"};
    const char **list = nullptr;
    int count = 0;
    if (language == LANG_CPP) {
        list = cpp_keywords;
        count = (int)(sizeof(cpp_keywords) / sizeof(cpp_keywords[0]));
    } else if (language == LANG_JS) {
        list = js_keywords;
        count = (int)(sizeof(js_keywords) / sizeof(js_keywords[0]));
    } else if (language == LANG_PYTHON) {
        list = py_keywords;
        count = (int)(sizeof(py_keywords) / sizeof(py_keywords[0]));
    } else if (language == LANG_RUST) {
        list = rust_keywords;
        count = (int)(sizeof(rust_keywords) / sizeof(rust_keywords[0]));
    } else if (language == LANG_CSS) {
        list = css_keywords;
        count = (int)(sizeof(css_keywords) / sizeof(css_keywords[0]));
    }
    for (int i = 0; i < count; i++) {
        if (keyword_match(word, len, list[i]))
            return true;
    }
    return false;
}

static uint32_t syntax_text()
{
    return g_gui_style.text;
}
static uint32_t syntax_dim()
{
    return g_gui_style.text_dim;
}
static uint32_t syntax_muted()
{
    return g_gui_style.text_muted;
}
// Palette pairs: pastel on the dark editor well (#1A1A1E), deeper GitHub-light
// tones on the white light-mode editor. Both stay in the same hue family so
// syntax identity reads the same in either theme.
static uint32_t syntax_keyword()
{
    return gui_theme_is_light() ? 0xFF0550AEu : 0xFF7FB7FFu;
}
static uint32_t syntax_string()
{
    return gui_theme_is_light() ? 0xFF116629u : 0xFF7AD99Au;
}
static uint32_t syntax_number()
{
    return gui_theme_is_light() ? 0xFFA15000u : 0xFFFFB86Cu;
}
static uint32_t syntax_comment()
{
    return gui_theme_is_light() ? 0xFF6E7781u : 0xFF6E8797u;
}
static uint32_t syntax_function()
{
    return gui_theme_is_light() ? 0xFF8250DFu : 0xFFD7A8FFu;
}
static uint32_t syntax_punct()
{
    return gui_theme_is_light() ? 0xFF57606Au : 0xFF99A4B3u;
}
static uint32_t syntax_tag()
{
    return gui_theme_is_light() ? 0xFFCF222Eu : 0xFFFF8A8Au;
}

static bool search_covers_col(const AppState *state, const TextLine &line, int col)
{
    if (!state || !state->search[0] || col < 0 || col >= line.len)
        return false;
    int needle_len = (int)strlen(state->search);
    if (needle_len <= 0)
        return false;
    for (int i = 0; i + needle_len <= line.len; i++) {
        if (strncmp(line.text + i, state->search, (size_t)needle_len) == 0 && col >= i && col < i + needle_len)
            return true;
    }
    return false;
}

static bool is_line_comment_start(Language language, const char *text, int pos)
{
    if (language == LANG_PYTHON || language == LANG_SHELL)
        return text[pos] == '#';
    if (language == LANG_CPP || language == LANG_JS || language == LANG_RUST || language == LANG_CSS)
        return text[pos] == '/' && text[pos + 1] == '/';
    return false;
}

static bool language_has_block_comments(Language language)
{
    return language == LANG_CPP || language == LANG_JS || language == LANG_RUST || language == LANG_CSS;
}

static bool line_starts_inside_block_comment(const TextBuffer *buffer, int line_index)
{
    if (!buffer || !language_has_block_comments(buffer->language))
        return false;

    bool in_block_comment = false;
    for (int line = 0; line < line_index; line++) {
        const TextLine &text_line = buffer->lines[line];
        bool in_string = false;
        char quote = 0;
        for (int col = 0; col < text_line.len; col++) {
            char c = text_line.text[col];
            char next = col + 1 < text_line.len ? text_line.text[col + 1] : 0;
            if (in_block_comment) {
                if (c == '*' && next == '/') {
                    in_block_comment = false;
                    col++;
                }
                continue;
            }
            if (in_string) {
                if (c == quote && (col == 0 || text_line.text[col - 1] != '\\')) {
                    in_string = false;
                    quote = 0;
                }
                continue;
            }
            if (c == '"' || c == '\'' || c == '`') {
                in_string = true;
                quote = c;
                continue;
            }
            if (c == '/' && next == '/')
                break;
            if (c == '/' && next == '*') {
                in_block_comment = true;
                col++;
            }
        }
    }
    return in_block_comment;
}

static void draw_mono_run(Surface *win, const GuiFont *font, const AppState *state, const TextLine &line,
                          int row_start_col, int start_col, int end_col, int x, int y, int cell_w, int cell_h,
                          uint32_t fg, uint32_t row_bg)
{
    if (!win || !font || !state)
        return;
    for (int col = start_col; col < end_col; col++) {
        if (col >= row_start_col) {
            uint32_t bg = search_covers_col(state, line, col) ? g_gui_style.accent_soft : row_bg;
            gui_draw_mono_cell(win, font, x + (col - row_start_col) * cell_w, y, cell_w, cell_h, line.text[col], fg,
                               bg);
        }
    }
}

static bool word_is_json_literal(const char *word, int len)
{
    return keyword_match(word, len, "true") || keyword_match(word, len, "false") || keyword_match(word, len, "null");
}

static void draw_code_line(Surface *win, const AppState *state, int line_index, int x, int y, int max_cols,
                           uint32_t row_bg, int first_col)
{
    if (!win || !state || !state->buffer || line_index < 0 || line_index >= state->buffer->line_count)
        return;
    const TextLine &line = state->buffer->lines[line_index];
    const GuiFont *font = gui_font_mono();
    int cell_w = gui_font_mono_cell_width(font);
    int cell_h = gui_font_line_height(font);
    if (cell_w <= 0)
        cell_w = 8;
    if (cell_h <= 0)
        cell_h = 16;

    Language language = state->buffer->language;
    bool in_block_comment = line_starts_inside_block_comment(state->buffer, line_index);
    bool html_tag = false;
    bool markdown_heading = language == LANG_MARKDOWN && line.len > 0 && line.text[0] == '#';

    int start = first_col;
    int end = min_int(line.len, start + max_cols);
    if (!state->highlight_enabled) {
        draw_mono_run(win, font, state, line, start, start, end, x, y, cell_w, cell_h, g_gui_style.text, row_bg);
        return;
    }
    for (int col = 0; col < end;) {
        char c = line.text[col];
        uint32_t fg = syntax_text();

        if (markdown_heading) {
            fg = (col == 0 || line.text[col - 1] == '#') ? syntax_keyword() : g_gui_style.text;
        } else if (language == LANG_HTML) {
            if (col + 3 < line.len && strncmp(line.text + col, "<!--", 4) == 0) {
                int comment_end = col + 4;
                while (comment_end + 2 < line.len && strncmp(line.text + comment_end, "-->", 3) != 0)
                    comment_end++;
                if (comment_end + 2 < line.len)
                    comment_end += 3;
                else
                    comment_end = line.len;
                int draw_end = min_int(comment_end, end);
                draw_mono_run(win, font, state, line, start, col, draw_end, x, y, cell_w, cell_h, syntax_comment(),
                              row_bg);
                col = draw_end;
                continue;
            }
            if (c == '<')
                html_tag = true;
            if (html_tag) {
                fg = (c == '<' || c == '>' || c == '/' || c == '=') ? syntax_punct() : syntax_tag();
                if (c == '"' || c == '\'') {
                    char q = c;
                    int string_start = col;
                    col++;
                    while (col < end) {
                        if (line.text[col] == q) {
                            col++;
                            break;
                        }
                        col++;
                    }
                    draw_mono_run(win, font, state, line, start, string_start, col, x, y, cell_w, cell_h,
                                  syntax_string(), row_bg);
                    continue;
                }
            }
            if (c == '>')
                html_tag = false;
        } else {
            if (!in_block_comment && is_line_comment_start(language, line.text, col)) {
                draw_mono_run(win, font, state, line, start, col, end, x, y, cell_w, cell_h, syntax_comment(), row_bg);
                return;
            }
            if (!in_block_comment && language_has_block_comments(language) && line.text[col] == '/' &&
                col + 1 < line.len && line.text[col + 1] == '*') {
                in_block_comment = true;
            }
            if (in_block_comment) {
                fg = syntax_comment();
                if (line.text[col] == '*' && col + 1 < line.len && line.text[col + 1] == '/') {
                    draw_mono_run(win, font, state, line, start, col, min_int(col + 2, end), x, y, cell_w, cell_h, fg,
                                  row_bg);
                    col += 2;
                    in_block_comment = false;
                    continue;
                }
            } else if (c == '"' || c == '\'' || c == '`') {
                int string_start = col;
                char quote = c;
                col++;
                while (col < end) {
                    if (line.text[col] == quote && line.text[col - 1] != '\\') {
                        col++;
                        break;
                    }
                    col++;
                }
                draw_mono_run(win, font, state, line, start, string_start, col, x, y, cell_w, cell_h, syntax_string(),
                              row_bg);
                continue;
            } else if (is_digit(c)) {
                int number_start = col;
                int number_end = col + 1;
                while (number_end < line.len &&
                       (is_digit(line.text[number_end]) || line.text[number_end] == '.' ||
                        ascii_lower(line.text[number_end]) == 'x' ||
                        (ascii_lower(line.text[number_end]) >= 'a' && ascii_lower(line.text[number_end]) <= 'f') ||
                        line.text[number_end] == '_'))
                    number_end++;
                int draw_end = min_int(number_end, end);
                draw_mono_run(win, font, state, line, start, number_start, draw_end, x, y, cell_w, cell_h,
                              syntax_number(), row_bg);
                col = draw_end;
                continue;
            } else if (is_alpha(c)) {
                int word_start = col;
                int word_end = col + 1;
                while (word_end < line.len && is_ident(line.text[word_end]))
                    word_end++;
                if (is_keyword(language, line.text + word_start, word_end - word_start) ||
                    (language == LANG_JSON && word_is_json_literal(line.text + word_start, word_end - word_start))) {
                    fg = syntax_keyword();
                } else {
                    int scan = word_end;
                    while (scan < line.len && is_space(line.text[scan]))
                        scan++;
                    fg = (scan < line.len && line.text[scan] == '(') ? syntax_function() : syntax_text();
                }
                int draw_end = min_int(word_end, end);
                draw_mono_run(win, font, state, line, start, word_start, draw_end, x, y, cell_w, cell_h, fg, row_bg);
                col = draw_end;
                continue;
            } else if (c == '#' && col == 0 && language == LANG_CPP) {
                int directive_end = col + 1;
                while (directive_end < line.len && !is_space(line.text[directive_end]))
                    directive_end++;
                int draw_end = min_int(directive_end, end);
                draw_mono_run(win, font, state, line, start, col, draw_end, x, y, cell_w, cell_h, syntax_keyword(),
                              row_bg);
                col = draw_end;
                continue;
            } else if (strchr("{}[]().,:;+-*/%=!<>|&", c) != nullptr) {
                fg = syntax_punct();
            }
        }

        if (col >= start) {
            uint32_t bg = search_covers_col(state, line, col) ? g_gui_style.accent_soft : row_bg;
            gui_draw_mono_cell(win, font, x + (col - start) * cell_w, y, cell_w, cell_h, c, fg, bg);
        }
        col++;
    }
}

static void copy_symbol(char *out, size_t out_size, const char *start, int max_len)
{
    if (!out || out_size == 0)
        return;
    int len = 0;
    while (len < max_len && start[len] && start[len] != '(' && start[len] != ':' && start[len] != '{' &&
           start[len] != '=' && start[len] != ' ' && start[len] != '\t') {
        len++;
    }
    if (len >= (int)out_size)
        len = (int)out_size - 1;
    memcpy(out, start, (size_t)len);
    out[len] = '\0';
}

static void push_outline(AppState *state, const char *badge, const char *label, int line)
{
    if (!state || outline_count_of(state) >= MAX_OUTLINE_ROWS || !label || !label[0])
        return;
    OutlineRow row = {};
    copy_cstr(row.badge, sizeof(row.badge), badge ? badge : "SYM");
    copy_cstr(row.label, sizeof(row.label), label);
    row.line = line;
    state->outline_rows.push(row);
}

static bool is_control_statement(const char *word)
{
    return strcmp(word, "if") == 0 || strcmp(word, "for") == 0 || strcmp(word, "while") == 0 ||
           strcmp(word, "switch") == 0 || strcmp(word, "catch") == 0;
}

static void build_outline(AppState *state)
{
    if (!state || !state->buffer)
        return;
    state->outline_rows.clear();
    state->outline_hovered = -1;
    state->outline_first_row = 0;
    Language language = state->buffer->language;
    for (int i = 0; i < state->buffer->line_count && outline_count_of(state) < MAX_OUTLINE_ROWS; i++) {
        const char *text = state->buffer->lines[i].text;
        while (*text == ' ' || *text == '\t')
            text++;
        if (!*text)
            continue;

        char name[96];
        memset(name, 0, sizeof(name));
        if (language == LANG_MARKDOWN && text[0] == '#') {
            int hashes = 0;
            while (text[hashes] == '#')
                hashes++;
            while (text[hashes] == ' ')
                hashes++;
            copy_symbol(name, sizeof(name), text + hashes, 80);
            if (name[0])
                push_outline(state, "H", name, i);
        } else if (language == LANG_PYTHON) {
            if (starts_with(text, "def ")) {
                copy_symbol(name, sizeof(name), text + 4, 80);
                push_outline(state, "DEF", name, i);
            } else if (starts_with(text, "class ")) {
                copy_symbol(name, sizeof(name), text + 6, 80);
                push_outline(state, "CLS", name, i);
            }
        } else if (language == LANG_RUST) {
            const char *fn = strstr(text, "fn ");
            if (fn) {
                copy_symbol(name, sizeof(name), fn + 3, 80);
                push_outline(state, "FN", name, i);
            } else if (starts_with(text, "struct ")) {
                copy_symbol(name, sizeof(name), text + 7, 80);
                push_outline(state, "ST", name, i);
            } else if (starts_with(text, "enum ")) {
                copy_symbol(name, sizeof(name), text + 5, 80);
                push_outline(state, "EN", name, i);
            }
        } else if (language == LANG_JS) {
            if (starts_with(text, "function ")) {
                copy_symbol(name, sizeof(name), text + 9, 80);
                push_outline(state, "FN", name, i);
            } else if (starts_with(text, "class ")) {
                copy_symbol(name, sizeof(name), text + 6, 80);
                push_outline(state, "CLS", name, i);
            } else {
                const char *arrow = strstr(text, "=>");
                if (arrow) {
                    const char *name_start = text;
                    if (starts_with(text, "const "))
                        name_start = text + 6;
                    else if (starts_with(text, "let "))
                        name_start = text + 4;
                    else if (starts_with(text, "var "))
                        name_start = text + 4;
                    while (*name_start == ' ' || *name_start == '\t')
                        name_start++;
                    copy_symbol(name, sizeof(name), name_start, 80);
                    if (name[0])
                        push_outline(state, "FN", name, i);
                }
            }
        } else if (language == LANG_CPP) {
            const char *paren = strchr(text, '(');
            if (paren && strchr(text, ')')) {
                const char *start_fn = paren;
                while (start_fn > text && (is_ident(*(start_fn - 1)) || *(start_fn - 1) == ':'))
                    start_fn--;
                copy_symbol(name, sizeof(name), start_fn, (int)(paren - start_fn));
                if (name[0] && !is_control_statement(name))
                    push_outline(state, "FN", name, i);
            } else if (starts_with(text, "class ") || starts_with(text, "struct ")) {
                const char *name_start = starts_with(text, "class ") ? text + 6 : text + 7;
                copy_symbol(name, sizeof(name), name_start, 80);
                push_outline(state, "TYPE", name, i);
            }
        }
    }
}

static void find_next(AppState *state)
{
    if (!state || !state->buffer || !state->search[0])
        return;
    int needle_len = (int)strlen(state->search);
    int start_line = state->cursor_line;
    int start_col = state->cursor_col + 1;
    for (int pass = 0; pass < 2; pass++) {
        int from = pass == 0 ? start_line : 0;
        int to = pass == 0 ? state->buffer->line_count : start_line + 1;
        for (int line = from; line < to; line++) {
            int col = (line == start_line && pass == 0) ? start_col : 0;
            TextLine &text_line = state->buffer->lines[line];
            while (col + needle_len <= text_line.len) {
                if (strncmp(text_line.text + col, state->search, (size_t)needle_len) == 0) {
                    state->cursor_line = line;
                    state->cursor_col = col;
                    state->desired_col = col;
                    ensure_cursor_visible(state);
                    set_status(state, "Match found");
                    app_invalidate_all(state->app);
                    return;
                }
                col++;
            }
        }
    }
    set_status(state, "No matches");
    app_invalidate_all(state->app);
}

static uint32_t editor_bg()
{
    // Continuous editor canvas: a deep neutral well in dark mode, pure white in
    // light mode — never the same tone as the surrounding chrome.
    uint32_t bg = g_gui_style.app_bg;
    int r = (int)((bg >> 16) & 0xFFu);
    int g = (int)((bg >> 8) & 0xFFu);
    int b = (int)(bg & 0xFFu);
    bool dark = ((r * 54 + g * 183 + b * 19) >> 8) < 128;
    return dark ? 0xFF1A1A1Eu : 0xFFFFFFFFu;
}

// Translucent accent wash for the editor text selection (shared with fields).
static uint32_t editor_selection_color()
{
    return gui_text_selection_color();
}

static int latitude_view_width(Surface *win)
{
    int w = win ? (int)win->width : 0;
    if (g_my_window && g_my_window->w > 0)
        w = g_my_window->w;
    return max_int(1, w);
}

static int latitude_view_height(Surface *win)
{
    int h = win ? (int)win->height : 0;
    if (g_my_window && g_my_window->h > 0)
        h = g_my_window->h;
    return max_int(1, h);
}

static void draw_minimap(Surface *win, const AppState *state, Rect rect, int first_line, int visible_lines)
{
    if (!win || !state || !state->buffer || rect.w <= 0 || rect.h <= 0)
        return;

    gui_fill_rect(win, rect.x, rect.y, rect.w, rect.h, g_gui_style.app_surface_alt);
    gui_draw_separator_v(win, rect.x, rect.y, rect.h, gui_hairline_color());

    int max_rows = max_int(1, rect.h / 2);
    int count = max_int(max_rows, state->buffer->line_count);
    int step = max_int(1, (count + max_rows - 1) / max_rows);
    int inner_x = rect.x + gui_scaled_metric(4);
    int inner_w = max_int(2, rect.w - gui_scaled_metric(8));

    for (int line = 0; line < state->buffer->line_count; line += step) {
        const TextLine &text = state->buffer->lines[line];
        int y = rect.y + (line * rect.h) / count;
        if (y >= rect.y + rect.h)
            break;
        int used = text.len;
        int mark_w = min_int(inner_w, max_int(2, (used * inner_w) / 96));
        uint32_t color = line == state->cursor_line ? g_gui_style.accent : g_gui_style.text_muted;
        if (text.len == 0)
            color = g_gui_style.chrome_edge;
        gui_fill_rect(win, inner_x, y, mark_w, max_int(1, gui_scaled_metric(1)), color);
    }

    if (visible_lines > 0) {
        int y0 = rect.y + (first_line * rect.h) / count;
        int y1 = rect.y + ((first_line + visible_lines) * rect.h) / count;
        if (y1 <= y0)
            y1 = y0 + gui_scaled_metric(8);
        if (y1 > rect.y + rect.h)
            y1 = rect.y + rect.h;
        gui_draw_rounded_rect(win, rect.x + 2, y0, rect.w - 4, y1 - y0, gui_radius_sm(), g_gui_style.border_focus);
    }
}

static int latitude_project_area_bottom(const AppState *state, Rect sidebar)
{
    // Top area: caption + project path line above the first row.
    int sy = sidebar.y + gui_space_1() + gui_line_height() + gui_space_0_5() + gui_line_height() + gui_space_0_5();
    int needed_project_h = (sy - sidebar.y) + project_count_of(state) * (gui_app_nav_h() + gui_app_row_gap());
    int max_project_area = max_int(gui_scaled_metric(150), (sidebar.h * 58) / 100);
    int project_area_bottom = sidebar.y + min_int(max_project_area, needed_project_h);
    if (project_area_bottom > sidebar.y + sidebar.h - gui_scaled_metric(90))
        project_area_bottom = sidebar.y + sidebar.h - gui_scaled_metric(90);
    return project_area_bottom;
}

// The sidebar lists render by row index, but the shared scroll views work in
// pixels (one row per pitch). Translate the scroll offsets back to first rows.
static void latitude_sync_sidebar_rows(AppState *state)
{
    int pitch = gui_app_nav_h() + gui_app_row_gap();
    if (pitch <= 0)
        return;
    state->project_first_row = state->project_scroll.scroll_y / pitch;
    state->outline_first_row = state->outline_scroll.scroll_y / pitch;
}

static void draw_latitude(Surface *win, AppState *state, LatitudeRects *rects)
{
    if (!win || !state || !state->buffer || !rects)
        return;

    // Reset the cached layout. The row-rect vectors are resized to match the
    // data so hover/hit code can index them safely; resizing after a clear
    // value-initializes every entry (same effect as the old memset).
    rects->project_rows.clear();
    rects->project_rows.resize(project_count_of(state));
    rects->outline_rows.clear();
    rects->outline_rows.resize(outline_count_of(state));
    Rect empty_rect = {};
    rects->new_button = empty_rect;
    rects->save_button = empty_rect;
    rects->reload_button = empty_rect;
    rects->path_field = empty_rect;
    rects->search_field = empty_rect;
    rects->editor_rect = empty_rect;
    rects->sidebar_rect = empty_rect;
    rects->editor_panel = empty_rect;

    int view_w = latitude_view_width(win);
    int view_h = latitude_view_height(win);
    gui_fill_rect(win, 0, 0, view_w, view_h, g_gui_style.app_bg);

    const int header_h = gui_headerbar_h();
    // Edge-to-edge split, the same idiom as Files and Settings: the sidebar is
    // flush with the window frame and spans the full visible height, and the
    // editor column fills the rest. Structure comes from tone + a hairline
    // divider, not from floating inner panels.
    const int sidebar_w = gui_scaled_metric(160);
    const int editor_x = sidebar_w;

    // Unified headerbar over the editor column: [New][Save][Reload] on the left,
    // the buffer tab pill (or the path field while editing it) in the center,
    // search on the right — vertically centered in the band and published as
    // header input so they stay clickable. The WM traffic lights sit over the
    // sidebar, so these controls need no traffic-light clearance.
    int left_x = editor_x + gui_space_1();
    int right_pad = gui_space_1_5();
    int button_y = (header_h - gui_app_control_h()) / 2;

    rects->new_button = gui_rect_make(left_x, button_y, gui_scaled_metric(58), gui_app_control_h());
    rects->save_button = gui_rect_make(rects->new_button.x + rects->new_button.w + gui_space_1(), button_y,
                                       gui_scaled_metric(58), gui_app_control_h());
    rects->reload_button = gui_rect_make(rects->save_button.x + rects->save_button.w + gui_space_1(), button_y,
                                         gui_scaled_metric(70), gui_app_control_h());

    gui_app_draw_button_ex(win, rects->new_button.x, rects->new_button.y, rects->new_button.w, rects->new_button.h,
                           "New", false, false, state->hovered == HOVER_NEW_FILE, state->button_pressed == 1);
    gui_app_draw_button_ex(win, rects->save_button.x, rects->save_button.y, rects->save_button.w, rects->save_button.h,
                           "Save", true, false, state->hovered == HOVER_SAVE, state->button_pressed == 2);
    gui_app_draw_button_ex(win, rects->reload_button.x, rects->reload_button.y, rects->reload_button.w,
                           rects->reload_button.h, "Reload", false, false, state->hovered == HOVER_RELOAD,
                           state->button_pressed == 3);

    int header_span = view_w - left_x;
    int search_w = min_int(gui_scaled_metric(210), max_int(gui_scaled_metric(120), header_span / 5));
    if (state->search_field.focused)
        search_w = max_int(search_w, gui_scaled_metric(240));
    rects->search_field = gui_rect_make(view_w - right_pad - search_w, button_y, search_w, gui_app_control_h());
    state->search_field.hovered = state->hovered == HOVER_SEARCH;
    widget_field_draw(win, &state->search_field, rects->search_field.x, rects->search_field.y, rects->search_field.w,
                      rects->search_field.h);
    if (!state->search[0] && !state->search_field.focused) {
        int ph_y = gui_align_text_y(gui_font_default(), rects->search_field.y, rects->search_field.h);
        gui_draw_text_clipped(win, gui_font_default(), rects->search_field.x + gui_space_1(), ph_y,
                              rects->search_field.w - gui_space_2(), "Search", g_gui_style.text_muted,
                              g_gui_style.app_bg);
    }

    // Center slot: the tab pill, or the path field while it is focused. The
    // window min width keeps this slot wide enough, so it always renders.
    int center_left = rects->reload_button.x + rects->reload_button.w + gui_space_2();
    int center_right = rects->search_field.x - gui_space_2();
    int center_w = center_right - center_left;
    if (state->path_field.focused || state->path_input[0]) {
        rects->path_field = gui_rect_make(center_left, button_y, center_w, gui_app_control_h());
        state->path_field.hovered = state->hovered == HOVER_PATH;
        widget_field_draw(win, &state->path_field, rects->path_field.x, rects->path_field.y, rects->path_field.w,
                          rects->path_field.h);
        if (!state->path_input[0] && !state->path_field.focused) {
            int ph_y = gui_align_text_y(gui_font_default(), rects->path_field.y, rects->path_field.h);
            gui_draw_text_clipped(win, gui_font_default(), rects->path_field.x + gui_space_1(), ph_y,
                                  rects->path_field.w - gui_space_2(), "File path", g_gui_style.text_muted,
                                  g_gui_style.app_bg);
        }
    } else {
        rects->path_field = gui_rect_make(0, 0, 0, 0);
        int tab_w = min_int(gui_scaled_metric(260), max_int(gui_scaled_metric(130), center_w));
        if (tab_w > center_w)
            tab_w = center_w;
        int tab_x = center_left + (center_w - tab_w) / 2;
        int tab_h = gui_app_control_h() + gui_scaled_metric(2);
        int tab_y = (header_h - tab_h) / 2;
        gui_fill_rounded_rect(win, tab_x, tab_y, tab_w, tab_h, gui_radius_sm(), g_gui_style.app_surface_alt);
        char tab_label[160];
        snprintf(tab_label, sizeof(tab_label), "%s%s", state->buffer->title, state->buffer->modified ? " *" : "");
        gui_draw_text_clipped(win, gui_font_default(), tab_x + gui_space_1(),
                              gui_align_text_y(gui_font_default(), tab_y, tab_h), tab_w - gui_space_2(), tab_label,
                              g_gui_style.text, g_gui_style.app_surface_alt);
    }

    // Publish the interactive headerbar controls so the WM forwards clicks to
    // them instead of treating the band as a window-drag zone.
    Rect header_input[5];
    int header_input_count = 0;
    header_input[header_input_count++] = rects->new_button;
    header_input[header_input_count++] = rects->save_button;
    header_input[header_input_count++] = rects->reload_button;
    header_input[header_input_count++] = rects->search_field;
    if (!gui_rect_is_empty(rects->path_field))
        header_input[header_input_count++] = rects->path_field;
    gui_window_set_header_input(header_input, header_input_count);

    int body_y = header_h;
    int body_h = max_int(0, view_h - body_y);
    // The window min width guarantees the editor pane (and its minimap) fit, so
    // neither collapses at narrow sizes.
    int editor_w = max_int(0, view_w - sidebar_w);

    rects->sidebar_rect = gui_rect_make(0, body_y, sidebar_w, body_h);
    rects->editor_panel = gui_rect_make(editor_x, body_y, editor_w, body_h);

    // Sidebar surface: flush left, full visible height, split from the editor
    // column by a single hairline — no floating rounded panel.
    gui_fill_rect(win, 0, 0, sidebar_w, view_h, g_gui_style.app_surface);
    gui_draw_separator_v(win, sidebar_w - 1, 0, view_h, gui_hairline_color());

    int sy = rects->sidebar_rect.y + gui_space_1();
    gui_app_draw_section_caption(win, rects->sidebar_rect.x + gui_space_1_5(), sy,
                                 rects->sidebar_rect.w - gui_space_3(), "Explorer");
    sy += gui_line_height() + gui_space_0_5();
    gui_draw_text_clipped(win, gui_font_default(), rects->sidebar_rect.x + gui_space_1_5(), sy,
                          rects->sidebar_rect.w - gui_space_3(), state->project_path, g_gui_style.text_muted, 0);
    sy += gui_line_height() + gui_space_0_5();

    int outline_header_h = gui_line_height() + gui_space_0_5();
    int project_area_bottom = latitude_project_area_bottom(state, rects->sidebar_rect);
    int row_inset = gui_scaled_metric(6);

    // Record how many project rows actually fit so keyboard paging uses the
    // real page size instead of an editor-derived estimate.
    int row_pitch = gui_app_nav_h() + gui_app_row_gap();
    {
        int fits = 0;
        for (int yy = sy; yy + gui_app_nav_h() <= project_area_bottom; yy += row_pitch)
            fits++;
        state->project_visible_rows = fits > 0 ? fits : 1;
    }

    // Shared scroll view for the project list: rows map to pixels (one row per
    // pitch), so the wheel/thumb/track and the scrollbar come from the widget.
    int project_rows_top = sy;
    state->project_scroll.row_h = row_pitch;
    state->project_scroll.scroll_y = state->project_first_row * row_pitch;
    widget_scroll_view_configure(&state->project_scroll,
                                 gui_rect_make(rects->sidebar_rect.x, project_rows_top, rects->sidebar_rect.w,
                                               project_area_bottom - project_rows_top),
                                 rects->sidebar_rect.w, project_count_of(state) * row_pitch);
    state->project_first_row = state->project_scroll.scroll_y / row_pitch;
    int project_sb = widget_scroll_view_max_y(&state->project_scroll) > 0 ? gui_scrollbar_w() : 0;

    for (int i = state->project_first_row; i < project_count_of(state) && sy + gui_app_nav_h() <= project_area_bottom;
         i++) {
        rects->project_rows[i] = gui_rect_make(rects->sidebar_rect.x + row_inset, sy,
                                               rects->sidebar_rect.w - row_inset * 2 - project_sb, gui_app_nav_h());
        FileKind kind = state->project_rows[i].kind;
        GuiGlyphKind glyph = state->project_rows[i].is_dir
                                 ? (state->project_rows[i].parent ? GUI_GLYPH_ARROW_UP : GUI_GLYPH_FOLDER)
                                 : file_kind_glyph(kind);
        const char *detail_text =
            state->project_rows[i].is_dir ? "Folder" : file_kind_label(state->project_rows[i].path, kind);
        bool muted = !state->project_rows[i].is_dir && !file_kind_opens_as_text(kind);
        gui_app_draw_list_row(win, rects->project_rows[i].x, rects->project_rows[i].y, rects->project_rows[i].w,
                              rects->project_rows[i].h, glyph, state->project_rows[i].name, detail_text,
                              i == state->project_selected, i == state->project_hovered, muted);
        sy += gui_app_nav_h() + gui_app_row_gap();
    }
    widget_scroll_view_draw(&state->project_scroll, win);

    int outline_y = project_area_bottom + gui_space_1();
    gui_draw_separator_h(win, rects->sidebar_rect.x + gui_space_2(), outline_y - gui_space_1(),
                         rects->sidebar_rect.w - gui_space_4(), gui_hairline_color());
    gui_app_draw_section_caption(win, rects->sidebar_rect.x + gui_space_1_5(), outline_y,
                                 rects->sidebar_rect.w - gui_space_3(), "Outline");

    sy = outline_y + outline_header_h;
    int outline_rows_top = sy;
    int sidebar_bottom = rects->sidebar_rect.y + rects->sidebar_rect.h;
    state->outline_scroll.row_h = row_pitch;
    state->outline_scroll.scroll_y = state->outline_first_row * row_pitch;
    widget_scroll_view_configure(&state->outline_scroll,
                                 gui_rect_make(rects->sidebar_rect.x, outline_rows_top, rects->sidebar_rect.w,
                                               sidebar_bottom - outline_rows_top),
                                 rects->sidebar_rect.w, outline_count_of(state) * row_pitch);
    state->outline_first_row = state->outline_scroll.scroll_y / row_pitch;
    int outline_sb = widget_scroll_view_max_y(&state->outline_scroll) > 0 ? gui_scrollbar_w() : 0;

    for (int i = state->outline_first_row; i < outline_count_of(state) && sy + gui_app_nav_h() < sidebar_bottom; i++) {
        rects->outline_rows[i] = gui_rect_make(rects->sidebar_rect.x + row_inset, sy,
                                               rects->sidebar_rect.w - row_inset * 2 - outline_sb, gui_app_nav_h());
        char detail_line[32];
        snprintf(detail_line, sizeof(detail_line), "Line %d", state->outline_rows[i].line + 1);
        gui_app_draw_badged_row(win, rects->outline_rows[i].x, rects->outline_rows[i].y, rects->outline_rows[i].w,
                                rects->outline_rows[i].h, state->outline_rows[i].badge, state->outline_rows[i].label,
                                detail_line, state->cursor_line == state->outline_rows[i].line,
                                i == state->outline_hovered, false);
        sy += gui_app_nav_h() + gui_app_row_gap();
    }
    widget_scroll_view_draw(&state->outline_scroll, win);

    // Editor well: flush with the sidebar divider and the window edges, tone
    // alone separates it from the headerband — no floating rounded panel.
    gui_fill_rect(win, rects->editor_panel.x, rects->editor_panel.y, rects->editor_panel.w, rects->editor_panel.h,
                  editor_bg());

    int panel_x = rects->editor_panel.x;
    int panel_y = rects->editor_panel.y;
    int panel_w = rects->editor_panel.w;
    int panel_h = rects->editor_panel.h;
    int status_h = gui_scaled_metric(22);

    int status_y = panel_y + panel_h - status_h;
    int edit_y = panel_y + 1;
    int edit_h = status_y - edit_y;
    if (edit_h < gui_scaled_metric(24))
        edit_h = gui_scaled_metric(24);

    int minimap_w = gui_scaled_metric(76);
    int gutter_w = latitude_gutter_w(state);
    Rect edit_area = gui_rect_make(panel_x + 1, edit_y, panel_w - 2 - minimap_w, edit_h);
    Rect minimap_rect = gui_rect_make(edit_area.x + edit_area.w, edit_y, minimap_w, edit_h);
    rects->editor_rect = edit_area;

    gui_fill_rect(win, edit_area.x, edit_area.y, edit_area.w, edit_area.h, editor_bg());
    // Gutter separator: the gutter shares the editor canvas and is split off by
    // a single hairline.
    if (gutter_w > 0 && edit_area.w > gutter_w)
        gui_draw_separator_v(win, edit_area.x + gutter_w - 1, edit_area.y, edit_area.h, gui_hairline_color());

    const GuiFont *mono = gui_font_mono();
    int cell_w = gui_font_mono_cell_width(mono);
    int cell_h = gui_font_line_height(mono);
    if (cell_w <= 0)
        cell_w = 8;
    if (cell_h <= 0)
        cell_h = 16;

    state->visible_lines = max_int(1, edit_h / cell_h);
    state->visible_cols = max_int(1, (edit_area.w - gutter_w - gui_space_1()) / cell_w);
    ensure_cursor_visible(state);

    int text_x = edit_area.x + gutter_w + gui_space_1();
    int cursor_visual = -1;
    int cursor_col_in_seg = 0;
    {
        int visual = 0;
        int line_index = state->first_line;
        int seg = state->wrap_enabled ? state->first_seg : 0;
        while (visual < state->visible_lines && line_index >= 0 && line_index < state->buffer->line_count) {
            int row_y = edit_area.y + visual * cell_h;
            if (row_y + cell_h > edit_area.y + edit_area.h)
                break;
            int seg_start = state->wrap_enabled ? seg * state->visible_cols : state->first_col;
            uint32_t row_bg = line_index == state->cursor_line ? g_gui_style.app_surface_alt : editor_bg();
            if (line_index == state->cursor_line && edit_area.w > gutter_w)
                gui_fill_rect(win, edit_area.x + gutter_w, row_y, edit_area.w - gutter_w, cell_h, row_bg);

            // Gutter number on the first visual line of a buffer line only.
            if (gutter_w > 0 && seg == 0) {
                char line_no[16];
                snprintf(line_no, sizeof(line_no), "%d", line_index + 1);
                int number_w = gui_measure_text(gui_font_default(), line_no);
                gui_draw_text_clipped(win, gui_font_default(), edit_area.x + gutter_w - gui_space_1() - number_w,
                                      gui_align_text_y(gui_font_default(), row_y, cell_h), number_w, line_no,
                                      line_index == state->cursor_line ? g_gui_style.text : syntax_muted(),
                                      editor_bg());
            }

            draw_code_line(win, state, line_index, text_x, row_y, state->visible_cols, row_bg, seg_start);

            if (selection_active(state)) {
                int sl, sc, el, ec;
                selection_ordered(state, &sl, &sc, &el, &ec);
                if (line_index >= sl && line_index <= el) {
                    int seg_end = seg_start + state->visible_cols;
                    int sel_start = (line_index == sl) ? sc : 0;
                    int sel_end = (line_index == el) ? ec : state->buffer->lines[line_index].len;
                    int ov_start = max_int(sel_start, seg_start);
                    int ov_end = min_int(sel_end, seg_end);
                    if (ov_end > ov_start) {
                        gui_fill_rect_blend(win, text_x + (ov_start - seg_start) * cell_w, row_y,
                                            (ov_end - ov_start) * cell_w, cell_h, editor_selection_color());
                    }
                }
            }

            if (line_index == state->cursor_line) {
                int caret_seg = 0;
                if (state->wrap_enabled && state->visible_cols > 0) {
                    caret_seg = state->cursor_col / state->visible_cols;
                    int segs = wrap_segments_for(state, line_index);
                    if (caret_seg >= segs)
                        caret_seg = segs - 1;
                    if (caret_seg < 0)
                        caret_seg = 0;
                }
                if (caret_seg == seg) {
                    cursor_visual = visual;
                    cursor_col_in_seg = state->cursor_col - seg_start;
                }
            }

            visual++;
            if (state->wrap_enabled) {
                seg++;
                if (seg >= wrap_segments_for(state, line_index)) {
                    seg = 0;
                    line_index++;
                }
            } else {
                line_index++;
            }
        }
    }

    if (state->focus == FOCUS_EDITOR && cursor_visual >= 0) {
        int caret_x = text_x + cursor_col_in_seg * cell_w;
        int caret_y = edit_area.y + cursor_visual * cell_h;
        gui_fill_rect(win, caret_x, caret_y + 2, gui_scaled_metric(2), cell_h - 4, g_gui_style.accent);
    }

    if (state->focus == FOCUS_EDITOR) {
        // Draw a sharp focus frame to avoid rounding artifacts over the gutter
        gui_draw_rect(win, panel_x + 1, edit_y, panel_w - 2, edit_h, g_gui_style.border_focus);
        if (panel_w > 4 && edit_h > 4) {
            gui_draw_rect(win, panel_x + 2, edit_y + 1, panel_w - 4, edit_h - 2, g_gui_style.accent_soft);
        }
    }

    draw_minimap(win, state, minimap_rect, state->first_line, state->visible_lines);

    gui_draw_separator_h(win, panel_x + 1, status_y, panel_w - 2, gui_hairline_color());

    char left_status[224];
    snprintf(left_status, sizeof(left_status), "%s%s%s", state->status, state->buffer->modified ? "  -  " : "",
             state->buffer->modified ? "Unsaved" : "");

    char right_status[128];
    snprintf(right_status, sizeof(right_status), "Spaces: %d  |  Ln %d, Col %d  |  UTF-8", DEFAULT_TAB_SPACES,
             state->cursor_line + 1, state->cursor_col + 1);

    int rw = gui_measure_text(gui_font_default(), right_status);
    int right_status_x = panel_x + panel_w - gui_space_1_5() - rw;
    int max_left_w = max_int(40, right_status_x - (panel_x + gui_space_1_5()) - gui_space_2());

    gui_draw_text_clipped(win, gui_font_default(), panel_x + gui_space_1_5(),
                          gui_align_text_y(gui_font_default(), status_y, status_h), max_left_w, left_status,
                          g_gui_style.text_muted, 0);

    gui_draw_text_clipped(win, gui_font_default(), right_status_x,
                          gui_align_text_y(gui_font_default(), status_y, status_h), rw, right_status,
                          g_gui_style.text_muted, 0);

    if (state->help.open) {
        static const char *tips[] = {
            "Ctrl+S save, Ctrl+N new, Ctrl+O open selected file",
            "Ctrl+Z / Ctrl+Y undo and redo",
            "Ctrl+X / Ctrl+C / Ctrl+V cut, copy, paste",
            "Ctrl+A selects the whole buffer",
            "Shift+arrows or mouse drag selects text",
            "Ctrl+F find, Ctrl+L edit the file path",
        };
        widget_help_draw(win, (int)win->width, (int)win->height, "Latitude Help", tips,
                         (int)(sizeof(tips) / sizeof(tips[0])));
    }
}

static HoverTarget update_hover(AppState *state, LatitudeRects *rects, int x, int y)
{
    if (!state || !rects)
        return HOVER_NONE;
    state->project_hovered = -1;
    state->outline_hovered = -1;
    // The rect Vecs reflect the last draw; the row lists may have grown inside
    // this same event batch (project load, outline rebuild), so bound every
    // scan by the cached geometry, never by the live list count.
    int project_count = project_count_of(state);
    if (project_count > (int)rects->project_rows.size())
        project_count = (int)rects->project_rows.size();
    for (int i = 0; i < project_count; i++) {
        if (!gui_rect_is_empty(rects->project_rows[i]) && widget_contains(rects->project_rows[i], x, y)) {
            state->project_hovered = i;
            return HOVER_PROJECT_ROW;
        }
    }
    int outline_count = outline_count_of(state);
    if (outline_count > (int)rects->outline_rows.size())
        outline_count = (int)rects->outline_rows.size();
    for (int i = 0; i < outline_count; i++) {
        if (!gui_rect_is_empty(rects->outline_rows[i]) && widget_contains(rects->outline_rows[i], x, y)) {
            state->outline_hovered = i;
            return HOVER_OUTLINE_ROW;
        }
    }
    if (widget_contains(rects->new_button, x, y))
        return HOVER_NEW_FILE;
    if (widget_contains(rects->save_button, x, y))
        return HOVER_SAVE;
    if (widget_contains(rects->reload_button, x, y))
        return HOVER_RELOAD;
    if (widget_contains(rects->path_field, x, y))
        return HOVER_PATH;
    if (widget_contains(rects->search_field, x, y))
        return HOVER_SEARCH;
    if (widget_contains(rects->editor_rect, x, y))
        return HOVER_EDITOR;
    return HOVER_NONE;
}

static void jump_to_outline(AppState *state, int index)
{
    if (!state || index < 0 || index >= outline_count_of(state))
        return;
    state->cursor_line = clamp_int(state->outline_rows[index].line, 0, state->buffer->line_count - 1);
    state->cursor_col = 0;
    state->desired_col = 0;
    state->focus = FOCUS_EDITOR;
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static void editor_pos_from_point(AppState *state, LatitudeRects *rects, int x, int y, int *out_line, int *out_col)
{
    if (!state || !rects || !out_line || !out_col || !state->buffer)
        return;
    const GuiFont *mono = gui_font_mono();
    int cell_w = gui_font_mono_cell_width(mono);
    int cell_h = gui_font_line_height(mono);
    if (cell_w <= 0)
        cell_w = 8;
    if (cell_h <= 0)
        cell_h = 16;
    int gutter_w = latitude_gutter_w(state);
    int text_x = rects->editor_rect.x + gutter_w + gui_space_1();
    int visual_row = (y - rects->editor_rect.y) / cell_h;
    if (visual_row < 0)
        visual_row = 0;

    int line;
    int seg_start;
    if (state->wrap_enabled && state->visible_cols > 0) {
        // Walk visual rows from (first_line, first_seg) to the target row.
        line = state->first_line;
        int seg = state->first_seg;
        int row = 0;
        while (row < visual_row && line < state->buffer->line_count) {
            seg++;
            if (seg >= wrap_segments_for(state, line)) {
                seg = 0;
                line++;
            }
            row++;
        }
        if (line >= state->buffer->line_count)
            line = state->buffer->line_count - 1;
        seg_start = seg * state->visible_cols;
    } else {
        line = state->first_line + visual_row;
        seg_start = state->first_col;
    }

    int col = seg_start + (x - text_x) / cell_w;
    if (col < 0)
        col = 0;
    line = clamp_int(line, 0, state->buffer->line_count - 1);
    col = clamp_int(col, 0, state->buffer->lines[line].len);
    *out_line = line;
    *out_col = col;
}

static void click_editor(AppState *state, LatitudeRects *rects, int x, int y)
{
    if (!state || !rects || !widget_contains(rects->editor_rect, x, y))
        return;
    int line, col;
    editor_pos_from_point(state, rects, x, y, &line, &col);
    state->cursor_line = line;
    state->cursor_col = col;
    state->desired_col = col;
    state->anchor_line = line;
    state->anchor_col = col;

    // Multi-click: double selects the word at the click, triple the whole line.
    uint64_t now = get_ticks();
    if (state->editor_click_count >= 1 && line == state->editor_click_line && now - state->editor_click_ticks < 450)
        state->editor_click_count++;
    else
        state->editor_click_count = 1;
    state->editor_click_ticks = now;
    state->editor_click_line = line;
    TextLine &clicked = state->buffer->lines[line];
    if (state->editor_click_count == 2) {
        // Same word semantics as the single-line fields' double-click.
        TextEdit word;
        word.text = clicked.text;
        word.capacity = clicked.len + 1;
        word.len = clicked.len;
        word.cursor = word.anchor = (size_t)col;
        word.view = 0;
        textedit_select_word(&word, (size_t)col);
        state->anchor_col = (int)word.anchor;
        state->cursor_col = (int)word.cursor;
        state->desired_col = state->cursor_col;
    } else if (state->editor_click_count >= 3) {
        state->anchor_col = 0;
        state->cursor_col = clicked.len;
        state->desired_col = state->cursor_col;
        state->editor_click_count = 0; // next click starts a fresh sequence
    }

    state->selecting = true;
    state->focus = FOCUS_EDITOR;
    clear_field_focus(state);
    ensure_cursor_visible(state);
    app_invalidate_all(state->app);
}

static void drag_editor(AppState *state, LatitudeRects *rects, int x, int y)
{
    if (!state || !rects || !state->selecting)
        return;
    // Autoscroll while dragging past the visible text region.
    const GuiFont *mono = gui_font_mono();
    int cell_h = gui_font_line_height(mono);
    if (cell_h <= 0)
        cell_h = 16;
    if (y < rects->editor_rect.y && state->first_line > 0) {
        state->first_line--;
        state->first_seg = 0; // keep the wrap row<->line mapping in sync
    } else if (y >= rects->editor_rect.y + rects->editor_rect.h &&
               state->first_line < max_int(0, state->buffer->line_count - state->visible_lines)) {
        state->first_line++;
        state->first_seg = 0;
    }
    int cx = clamp_int(x, rects->editor_rect.x, rects->editor_rect.x + rects->editor_rect.w - 1);
    int cy = clamp_int(y, rects->editor_rect.y, rects->editor_rect.y + rects->editor_rect.h - 1);
    int line, col;
    editor_pos_from_point(state, rects, cx, cy, &line, &col);
    if (line != state->cursor_line || col != state->cursor_col) {
        state->cursor_line = line;
        state->cursor_col = col;
        state->desired_col = col;
        app_invalidate_all(state->app);
    }
}

static void commit_path_input_for_open(AppState *state)
{
    char resolved[512];
    if (!resolve_input_path(state, state ? state->path_input : nullptr, resolved, sizeof(resolved))) {
        set_status(state, "Enter a file path");
        if (state)
            app_invalidate_all(state->app);
        return;
    }

    VNodeStat st = {};
    if (stat(resolved, &st) == 0) {
        if (st.is_dir) {
            load_project(state, resolved);
            clear_field_focus(state);
            state->focus = FOCUS_PROJECT;
            set_status(state, "Project folder opened");
            app_invalidate_all(state->app);
        } else {
            load_file(state, resolved);
        }
        return;
    }

    set_buffer_path(state, resolved, true);
    clear_field_focus(state);
    state->focus = FOCUS_EDITOR;
    set_status(state, "Path set for new file");
    app_invalidate_all(state->app);
}

static void handle_path_key(AppState *state, const LatitudeRects *rects, const Event *ev)
{
    if (!state)
        return;
    const uint8_t c = (uint8_t)ev->key.c;
    if (c == 19) { // Ctrl+S
        if (set_buffer_path_from_input(state, false))
            save_file(state);
        return;
    }
    if (c == '\n' || c == '\r') {
        commit_path_input_for_open(state);
        return;
    }
    if (c == 27) {
        sync_path_input(state);
        clear_field_focus(state);
        state->focus = FOCUS_EDITOR;
        app_invalidate_all(state->app);
        return;
    }
    // Full editing (caret, selection, clipboard, word ops) via the shared field.
    if (widget_field_event(&state->path_field, rects->path_field, ev) & WIDGET_CHANGED)
        app_invalidate_all(state->app);
}

static void move_project_selection(AppState *state, int delta)
{
    if (!state || project_count_of(state) <= 0)
        return;

    int selected = state->project_selected;
    if (selected < 0)
        selected = 0;
    else
        selected = clamp_int(selected + delta, 0, project_count_of(state) - 1);

    state->project_selected = selected;
    state->project_hovered = -1;
    state->focus = FOCUS_PROJECT;

    int visible_rows = state->project_visible_rows > 0 ? state->project_visible_rows : 1;
    if (state->project_selected < state->project_first_row)
        state->project_first_row = state->project_selected;
    if (state->project_selected >= state->project_first_row + visible_rows)
        state->project_first_row = state->project_selected - visible_rows + 1;
    state->project_first_row = clamp_int(state->project_first_row, 0, max_int(0, project_count_of(state) - 1));
    app_invalidate_all(state->app);
}

static void latitude_handle_menu_command(AppState *state, uint32_t cmd);

static void handle_key(AppState *state, const LatitudeRects *rects, const Event *ev)
{
    if (!state || !state->buffer || ev->key.c == 0)
        return;
    const uint8_t c = (uint8_t)ev->key.c;

    if (state->path_field.focused) {
        handle_path_key(state, rects, ev);
        return;
    }

    if (state->search_field.focused) {
        if (c == 19) { // Ctrl+S
            save_file(state);
        } else if (c == 12) { // Ctrl+L
            sync_path_input(state);
            state->path_field.focused = true;
            state->search_field.focused = false;
            state->focus = FOCUS_PATH;
            app_invalidate_all(state->app);
        } else if (c == '\n' || c == '\r') {
            find_next(state);
        } else if (c == 27) {
            clear_field_focus(state);
            state->focus = FOCUS_EDITOR;
            app_invalidate_all(state->app);
        } else if (widget_field_event(&state->search_field, rects->search_field, ev) & WIDGET_CHANGED) {
            app_invalidate_all(state->app);
        }
        return;
    }

    if (c == 19) { // Ctrl+S
        save_file(state);
        return;
    }
    if (c == 14) { // Ctrl+N
        new_file(state);
        return;
    }
    if (c == 6) { // Ctrl+F
        state->path_field.focused = false;
        state->search_field.focused = true;
        state->focus = FOCUS_SEARCH;
        textedit_select_all(&state->search_field.edit); // typing replaces the old query
        app_invalidate_all(state->app);
        return;
    }
    if (c == 12) { // Ctrl+L
        sync_path_input(state);
        state->path_field.focused = true;
        state->search_field.focused = false;
        state->focus = FOCUS_PATH;
        app_invalidate_all(state->app);
        return;
    }
    if (c == 15) { // Ctrl+O opens the highlighted project row.
        if (state->project_selected >= 0)
            open_project_row(state, state->project_selected);
        return;
    }

    if (state->focus == FOCUS_EDITOR) {
        // Route the standard edit shortcuts through the shared command
        // handler so menu and keyboard paths stay in one place.
        uint32_t cmd = app_edit_shortcut(ev);
        if (cmd != 0) {
            latitude_handle_menu_command(state, cmd);
            return;
        }
    }

    if (state->focus == FOCUS_PROJECT) {
        if (c == KEY_UP_ARROW) {
            move_project_selection(state, -1);
            return;
        }
        if (c == KEY_DOWN_ARROW) {
            move_project_selection(state, 1);
            return;
        }
        if (c == '\n' || c == '\r') {
            if (state->project_selected >= 0)
                open_project_row(state, state->project_selected);
            return;
        }
        if (c == 27 || c == KEY_RIGHT_ARROW) {
            state->focus = FOCUS_EDITOR;
            app_invalidate_all(state->app);
            return;
        }
    }

    bool extend = (c == KEY_SHIFT_UP || c == KEY_SHIFT_DOWN || c == KEY_SHIFT_LEFT || c == KEY_SHIFT_RIGHT ||
                   c == KEY_SHIFT_HOME || c == KEY_SHIFT_END || c == KEY_CTRL_SHIFT_LEFT || c == KEY_CTRL_SHIFT_RIGHT);
    if (extend && !selection_active(state)) {
        state->anchor_line = state->cursor_line;
        state->anchor_col = state->cursor_col;
    }

    if (c == KEY_UP_ARROW || c == KEY_SHIFT_UP) {
        move_cursor(state, -1, 0, true);
    } else if (c == KEY_DOWN_ARROW || c == KEY_SHIFT_DOWN) {
        move_cursor(state, 1, 0, true);
    } else if (c == KEY_LEFT_ARROW || c == KEY_SHIFT_LEFT) {
        if (selection_active(state) && !extend) {
            int sl, sc, el, ec;
            selection_ordered(state, &sl, &sc, &el, &ec);
            state->cursor_line = sl;
            state->cursor_col = sc;
            state->desired_col = sc;
            collapse_selection(state);
            ensure_cursor_visible(state);
            app_invalidate_all(state->app);
            return;
        }
        move_cursor(state, 0, -1, false);
    } else if (c == KEY_RIGHT_ARROW || c == KEY_SHIFT_RIGHT) {
        if (selection_active(state) && !extend) {
            int sl, sc, el, ec;
            selection_ordered(state, &sl, &sc, &el, &ec);
            state->cursor_line = el;
            state->cursor_col = ec;
            state->desired_col = ec;
            collapse_selection(state);
            ensure_cursor_visible(state);
            app_invalidate_all(state->app);
            return;
        }
        move_cursor(state, 0, 1, false);
    } else if (c == KEY_HOME || c == KEY_SHIFT_HOME) {
        TextLine *line = current_line(state);
        state->cursor_col = line ? leading_indent(*line) : 0;
        state->desired_col = state->cursor_col;
        ensure_cursor_visible(state);
        app_invalidate_all(state->app);
    } else if (c == KEY_END || c == KEY_SHIFT_END) {
        TextLine *line = current_line(state);
        state->cursor_col = line ? line->len : 0;
        state->desired_col = state->cursor_col;
        ensure_cursor_visible(state);
        app_invalidate_all(state->app);
    } else if (c == KEY_PAGEUP) {
        move_cursor(state, -max_int(1, state->visible_lines - 1), 0, true);
    } else if (c == KEY_PAGEDOWN) {
        move_cursor(state, max_int(1, state->visible_lines - 1), 0, true);
    } else if (c == KEY_CTRL_LEFT || c == KEY_CTRL_SHIFT_LEFT) {
        move_cursor_word(state, -1, c == KEY_CTRL_SHIFT_LEFT);
    } else if (c == KEY_CTRL_RIGHT || c == KEY_CTRL_SHIFT_RIGHT) {
        move_cursor_word(state, 1, c == KEY_CTRL_SHIFT_RIGHT);
    } else if (c == KEY_CTRL_HOME) {
        state->cursor_line = 0;
        state->cursor_col = 0;
        state->desired_col = 0;
        collapse_selection(state);
        ensure_cursor_visible(state);
        app_invalidate_all(state->app);
    } else if (c == KEY_CTRL_END) {
        state->cursor_line = state->buffer->line_count - 1;
        state->cursor_col = state->buffer->lines[state->cursor_line].len;
        state->desired_col = state->cursor_col;
        collapse_selection(state);
        ensure_cursor_visible(state);
        app_invalidate_all(state->app);
    } else if (c == KEY_CTRL_BACKSPACE) {
        delete_word(state, -1);
    } else if (c == KEY_CTRL_DELETE) {
        delete_word(state, 1);
    } else if (c == KEY_DELETE) {
        if (selection_active(state)) {
            delete_selection(state);
            return;
        }
        delete_forward(state);
    } else if (c == '\b' || c == 127) {
        if (selection_active(state)) {
            delete_selection(state);
            return;
        }
        backspace(state);
    } else if (c == '\n' || c == '\r') {
        if (selection_active(state))
            delete_selection(state);
        insert_newline(state);
    } else if (c == '\t') {
        if (selection_active(state))
            delete_selection(state);
        insert_spaces(state, DEFAULT_TAB_SPACES);
    } else if (c >= 32 && c <= 126) {
        if (selection_active(state))
            delete_selection(state);
        insert_text_char(state, (char)c);
    }

    if (!extend)
        collapse_selection(state);
}

// Menubar command IDs (dispatched through WindowEntry.menu_command_id).
// Standard edit actions use the shared APP_CMD_* IDs from libapp.
enum LatitudeMenuId
{
    LAT_MENU_NEW = 1,
    LAT_MENU_OPEN,
    LAT_MENU_SAVE,
    LAT_MENU_RELOAD,
    LAT_MENU_WRAP,
    LAT_MENU_GUTTER,
    LAT_MENU_HIGHLIGHT,
    LAT_MENU_HELP = 0x80,
};

static void latitude_publish_menus(AppState *state)
{
    MenuModel model;
    gui_menu_model_reset(&model);
    bool has_sel = selection_active(state);
    bool has_text = state->buffer->line_count > 1 || state->buffer->lines[0].len > 0;

    int file = gui_menu_model_add_menu(&model, "File");
    gui_menu_model_add_item(&model, file, "New", LAT_MENU_NEW, 0, "Ctrl+N");
    gui_menu_model_add_item(&model, file, "Open...", LAT_MENU_OPEN,
                            state->project_selected >= 0 ? 0 : MENU_FLAG_DISABLED, "Ctrl+O");
    gui_menu_model_add_item(&model, file, "Save", LAT_MENU_SAVE, 0, "Ctrl+S");
    gui_menu_model_add_item(&model, file, "Reload", LAT_MENU_RELOAD, state->buffer->path[0] ? 0 : MENU_FLAG_DISABLED,
                            nullptr);

    int edit =
        app_menus_add_edit(&model,
                           APP_EDIT_UNDO | APP_EDIT_REDO | APP_EDIT_CUT | APP_EDIT_COPY | APP_EDIT_PASTE |
                               APP_EDIT_DELETE | APP_EDIT_SELECT_ALL,
                           (state->undo_count > 0 ? APP_EDIT_UNDO : 0) | (state->redo_count > 0 ? APP_EDIT_REDO : 0) |
                               (has_sel ? (APP_EDIT_CUT | APP_EDIT_COPY | APP_EDIT_DELETE) : 0) | APP_EDIT_PASTE |
                               (has_text ? APP_EDIT_SELECT_ALL : 0));
    (void)edit;

    int view = gui_menu_model_add_menu(&model, "View");
    gui_menu_model_add_item(&model, view, "Word Wrap", LAT_MENU_WRAP, state->wrap_enabled ? MENU_FLAG_CHECKED : 0,
                            nullptr);
    gui_menu_model_add_item(&model, view, "Line Numbers", LAT_MENU_GUTTER,
                            state->gutter_enabled ? MENU_FLAG_CHECKED : 0, nullptr);
    gui_menu_model_add_item(&model, view, "Syntax Highlight", LAT_MENU_HIGHLIGHT,
                            state->highlight_enabled ? MENU_FLAG_CHECKED : 0, nullptr);

    app_menus_add_help(&model, LAT_MENU_HELP);

    gui_menu_publish(&model);
}

static void latitude_request_new(AppState *state)
{
    if (state->buffer->modified) {
        if (state->pending_confirm == 1 && get_ticks() - state->pending_confirm_ticks < 3000) {
            state->pending_confirm = 0;
            new_file(state);
        } else {
            state->pending_confirm = 1;
            state->pending_confirm_ticks = get_ticks();
            set_status(state, "Unsaved changes - trigger New again to discard");
            app_invalidate_all(state->app);
        }
    } else {
        state->pending_confirm = 0;
        new_file(state);
    }
}

static void latitude_request_reload(AppState *state)
{
    if (state->buffer->modified && state->buffer->path[0]) {
        if (state->pending_confirm == 2 && get_ticks() - state->pending_confirm_ticks < 3000) {
            state->pending_confirm = 0;
            load_file(state, state->buffer->path);
        } else {
            state->pending_confirm = 2;
            state->pending_confirm_ticks = get_ticks();
            set_status(state, "Unsaved changes - trigger Reload again to discard");
            app_invalidate_all(state->app);
        }
    } else {
        state->pending_confirm = 0;
        if (state->buffer->path[0])
            load_file(state, state->buffer->path);
    }
}

static void latitude_handle_menu_command(AppState *state, uint32_t cmd)
{
    if (!state)
        return;
    switch (cmd) {
        case LAT_MENU_NEW:
            latitude_request_new(state);
            break;
        case LAT_MENU_OPEN:
            if (state->project_selected >= 0)
                open_project_row(state, state->project_selected);
            break;
        case LAT_MENU_SAVE:
            save_file(state);
            break;
        case LAT_MENU_RELOAD:
            latitude_request_reload(state);
            break;
        case APP_CMD_UNDO:
            perform_undo(state);
            break;
        case APP_CMD_REDO:
            perform_redo(state);
            break;
        case APP_CMD_CUT:
            selection_to_clipboard(state, true);
            break;
        case APP_CMD_COPY:
            selection_to_clipboard(state, false);
            break;
        case APP_CMD_PASTE:
            paste_clipboard(state);
            break;
        case APP_CMD_DELETE:
            delete_selection(state);
            break;
        case APP_CMD_SELECT_ALL:
            select_all(state);
            break;
        case LAT_MENU_WRAP:
            state->wrap_enabled = !state->wrap_enabled;
            state->first_seg = 0;
            app_setting_save_int("latitude_wrap", state->wrap_enabled ? 1 : 0);
            ensure_cursor_visible(state);
            app_invalidate_all(state->app);
            break;
        case LAT_MENU_GUTTER:
            state->gutter_enabled = !state->gutter_enabled;
            app_setting_save_int("latitude_gutter", state->gutter_enabled ? 1 : 0);
            ensure_cursor_visible(state);
            app_invalidate_all(state->app);
            break;
        case LAT_MENU_HIGHLIGHT:
            state->highlight_enabled = !state->highlight_enabled;
            app_setting_save_int("latitude_highlight", state->highlight_enabled ? 1 : 0);
            app_invalidate_all(state->app);
            break;
        case LAT_MENU_HELP:
            state->help.open = true;
            app_invalidate_all(state->app);
            break;
        default:
            break;
    }
}

struct LatitudeApp
{
    TextBuffer buffer;
    AppState state;
    LatitudeRects rects;
};

static void latitude_draw(App *app, Surface *canvas)
{
    LatitudeApp *lat = (LatitudeApp *)app_user(app);
    AppState *state = &lat->state;
    state->app = app;
    draw_latitude(canvas, state, &lat->rects);

    // Keep the titlebar in sync with the open file.
    char title[128];
    if (state->buffer->title[0])
        snprintf(title, sizeof(title), "%s%s - Latitude", state->buffer->modified ? "* " : "", state->buffer->title);
    else
        snprintf(title, sizeof(title), "%suntitled - Latitude", state->buffer->modified ? "* " : "");
    app_set_title(app, title);
}

static void latitude_menus(App *app)
{
    LatitudeApp *lat = (LatitudeApp *)app_user(app);
    latitude_publish_menus(&lat->state);
}

static void latitude_menu(App *app, uint32_t cmd)
{
    LatitudeApp *lat = (LatitudeApp *)app_user(app);
    latitude_handle_menu_command(&lat->state, cmd);
    app_invalidate_all(app);
}

static void latitude_settings(App *app)
{
    app_invalidate_all(app);
}

static void latitude_idle(App *app)
{
    LatitudeApp *lat = (LatitudeApp *)app_user(app);
    AppState *state = &lat->state;

    uint64_t loop_ticks = get_ticks();
    if (state->button_pressed != 0 && loop_ticks - state->button_pressed_ticks >= 150) {
        state->button_pressed = 0;
        app_invalidate_all(state->app);
    }
    if (state->pending_confirm != 0 && loop_ticks - state->pending_confirm_ticks >= 3000) {
        state->pending_confirm = 0;
        set_status(state, state->buffer->modified ? "Unsaved changes" : "Ready");
        app_invalidate_all(state->app);
    }

    // The menubar model tracks buffer state; keep it fresh while focused.
    Registry *registry = gui_registry();
    if (app_focused(app) && registry && registry->focused_owner_pid == (uint32_t)syscall1(SYS_GETPID, 0))
        latitude_publish_menus(state);
}

static void latitude_event(App *app, const Event *ev)
{
    LatitudeApp *lat = (LatitudeApp *)app_user(app);
    AppState *state = &lat->state;
    LatitudeRects *rects = &lat->rects;

    switch (ev->type) {
        case EVT_UNFOCUS:
        case EVT_MOUSE_LEAVE: {
            widget_scroll_view_event(&state->project_scroll, ev);
            widget_scroll_view_event(&state->outline_scroll, ev);
            bool changed = state->hovered != HOVER_NONE || state->project_hovered >= 0 || state->outline_hovered >= 0;
            state->hovered = HOVER_NONE;
            state->project_hovered = -1;
            state->outline_hovered = -1;
            state->button_pressed = 0;
            if (changed)
                app_invalidate_all(state->app);
            break;
        }

        case EVT_MOUSE_MOVE: {
            if (state->selecting) {
                drag_editor(state, rects, ev->mouse.x, ev->mouse.y);
                break;
            }
            // Header field selection drags extend while the button is held.
            if (state->path_field.dragging) {
                if (widget_field_event(&state->path_field, rects->path_field, ev) & WIDGET_CHANGED)
                    app_invalidate_all(state->app);
                break;
            }
            if (state->search_field.dragging) {
                if (widget_field_event(&state->search_field, rects->search_field, ev) & WIDGET_CHANGED)
                    app_invalidate_all(state->app);
                break;
            }
            // Sidebar scrollbar thumb drag / hover.
            int sb_rc = widget_scroll_view_event(&state->project_scroll, ev) |
                        widget_scroll_view_event(&state->outline_scroll, ev);
            if (state->project_scroll.dragging_v || state->outline_scroll.dragging_v) {
                latitude_sync_sidebar_rows(state);
                app_invalidate_all(state->app);
                break;
            }
            if (sb_rc & WIDGET_CHANGED)
                app_invalidate_all(state->app);
            HoverTarget previous = state->hovered;
            int previous_project_hovered = state->project_hovered;
            int previous_outline_hovered = state->outline_hovered;
            HoverTarget hovered = update_hover(state, rects, ev->mouse.x, ev->mouse.y);
            bool hover_changed = hovered != previous || state->project_hovered != previous_project_hovered ||
                                 state->outline_hovered != previous_outline_hovered;
            if (hover_changed) {
                state->hovered = hovered;
                app_invalidate_all(state->app);
            }
            break;
        }

        case EVT_MOUSE_UP: {
            if (ev->mouse.button != 1)
                break;
            if ((widget_scroll_view_event(&state->project_scroll, ev) |
                 widget_scroll_view_event(&state->outline_scroll, ev)) &
                WIDGET_CHANGED) {
                latitude_sync_sidebar_rows(state);
                app_invalidate_all(state->app);
            }
            if (state->selecting) {
                state->selecting = false;
                app_invalidate_all(state->app);
            }
            if (state->path_field.dragging)
                widget_field_event(&state->path_field, rects->path_field, ev);
            if (state->search_field.dragging)
                widget_field_event(&state->search_field, rects->search_field, ev);
            break;
        }

        case EVT_MOUSE_SCROLL: {
            if (widget_contains(rects->editor_rect, ev->mouse.x, ev->mouse.y)) {
                state->first_line += ev->mouse.scroll_y < 0 ? 3 : -3;
                // Stop at the point where the last line is at the bottom of
                // the view, not when only one line remains.
                int max_first = state->visible_lines > 1 ? max_int(0, state->buffer->line_count - state->visible_lines)
                                                         : max_int(0, state->buffer->line_count - 1);
                state->first_line = clamp_int(state->first_line, 0, max_first);
                // In wrap mode the top visual row must start at a line start:
                // reset the segment offset so the view does not open on a
                // continuation fragment (drag_editor keeps the same invariant).
                if (state->wrap_enabled)
                    state->first_seg = 0;
                app_invalidate_all(state->app);
            } else if (widget_contains(rects->sidebar_rect, ev->mouse.x, ev->mouse.y)) {
                int project_area_bottom = latitude_project_area_bottom(state, rects->sidebar_rect);
                WidgetScrollView *sv =
                    ev->mouse.y < project_area_bottom ? &state->project_scroll : &state->outline_scroll;
                if (widget_scroll_view_event(sv, ev) & WIDGET_CHANGED) {
                    latitude_sync_sidebar_rows(state);
                    app_invalidate_all(state->app);
                }
            }
            break;
        }

        case EVT_MOUSE_DOWN: {
            if (ev->mouse.button != 1)
                break;
            if (state->help.open) {
                if (widget_help_event(&state->help, ev))
                    app_invalidate_all(state->app);
                break;
            }
            // Sidebar scrollbar thumb grab / track page-jump takes priority over
            // row/content clicks; off the scrollbar the widgets report nothing.
            if ((widget_scroll_view_event(&state->project_scroll, ev) |
                 widget_scroll_view_event(&state->outline_scroll, ev)) &
                WIDGET_CHANGED) {
                latitude_sync_sidebar_rows(state);
                app_invalidate_all(state->app);
                break;
            }
            HoverTarget target = update_hover(state, rects, ev->mouse.x, ev->mouse.y);
            state->hovered = target;
            if (target == HOVER_NEW_FILE) {
                clear_field_focus(state);
                state->button_pressed = 1;
                state->button_pressed_ticks = get_ticks();
                if (state->buffer->modified) {
                    // Destructive: require a second confirming click.
                    if (state->pending_confirm == 1 && get_ticks() - state->pending_confirm_ticks < 3000) {
                        state->pending_confirm = 0;
                        new_file(state);
                    } else {
                        state->pending_confirm = 1;
                        state->pending_confirm_ticks = get_ticks();
                        set_status(state, "Unsaved changes - click New again to discard");
                        app_invalidate_all(state->app);
                    }
                } else {
                    state->pending_confirm = 0;
                    new_file(state);
                }
            } else if (target == HOVER_SAVE) {
                bool path_ok = !state->path_field.focused || set_buffer_path_from_input(state, false);
                clear_field_focus(state);
                state->button_pressed = 2;
                state->button_pressed_ticks = get_ticks();
                state->pending_confirm = 0;
                if (path_ok)
                    save_file(state);
            } else if (target == HOVER_RELOAD) {
                clear_field_focus(state);
                state->button_pressed = 3;
                state->button_pressed_ticks = get_ticks();
                if (state->buffer->modified && state->buffer->path[0]) {
                    if (state->pending_confirm == 2 && get_ticks() - state->pending_confirm_ticks < 3000) {
                        state->pending_confirm = 0;
                        load_file(state, state->buffer->path);
                    } else {
                        state->pending_confirm = 2;
                        state->pending_confirm_ticks = get_ticks();
                        set_status(state, "Unsaved changes - click Reload again to discard");
                        app_invalidate_all(state->app);
                    }
                } else {
                    state->pending_confirm = 0;
                    if (state->buffer->path[0])
                        load_file(state, state->buffer->path);
                }
            } else if (target == HOVER_PATH) {
                // Clicking the already-focused path field must keep the
                // user's in-progress edits (place the caret, do not re-copy
                // the buffer path over the field).
                if (!state->path_field.focused)
                    sync_path_input(state);
                state->path_field.focused = true;
                state->search_field.focused = false;
                state->focus = FOCUS_PATH;
                widget_field_event(&state->path_field, rects->path_field, ev);
                app_invalidate_all(state->app);
            } else if (target == HOVER_SEARCH) {
                state->path_field.focused = false;
                state->search_field.focused = true;
                state->focus = FOCUS_SEARCH;
                widget_field_event(&state->search_field, rects->search_field, ev);
                app_invalidate_all(state->app);
            } else if (target == HOVER_PROJECT_ROW && state->project_hovered >= 0) {
                uint64_t now = get_ticks();
                bool double_click = app_double_click(&state->project_click, state->project_hovered, now, 450);
                state->project_selected = state->project_hovered;
                state->focus = FOCUS_PROJECT;
                clear_field_focus(state);
                if (double_click)
                    open_project_row(state, state->project_hovered);
                app_invalidate_all(state->app);
            } else if (target == HOVER_OUTLINE_ROW && state->outline_hovered >= 0) {
                jump_to_outline(state, state->outline_hovered);
            } else if (target == HOVER_EDITOR) {
                click_editor(state, rects, ev->mouse.x, ev->mouse.y);
            } else {
                clear_field_focus(state);
                state->focus = FOCUS_EDITOR;
                app_invalidate_all(state->app);
            }
            break;
        }

        case EVT_KEY_DOWN: {
            if (state->help.open) {
                if (widget_help_event(&state->help, ev))
                    app_invalidate_all(state->app);
                break;
            }
            handle_key(state, rects, ev);
            break;
        }

        default:
            break;
    }
}

extern "C" int main()
{
    static LatitudeApp lat = {};
    AppState *state = &lat.state;
    TextBuffer *buffer = &lat.buffer;

    state->buffer = buffer;
    widget_field_init(&state->path_field, state->path_input, sizeof(state->path_input));
    widget_field_init(&state->search_field, state->search, sizeof(state->search));
    state->project_selected = -1;
    state->project_hovered = -1;
    state->outline_hovered = -1;
    app_double_click_reset(&state->project_click);
    state->focus = FOCUS_EDITOR;
    app_invalidate_all(state->app);
    state->gutter_enabled = app_setting_load_int("latitude_gutter", 1) != 0;
    state->highlight_enabled = app_setting_load_int("latitude_highlight", 1) != 0;
    state->wrap_enabled = app_setting_load_int("latitude_wrap", 0) != 0;
    state->first_seg = 0;
    reset_buffer(buffer, "/data/untitled.txt");
    sync_path_input(state);
    set_status(state, "Ready");
    load_project(state, "/data");
    build_outline(state);

    AppConfig config = {};
    config.title = "Latitude";
    config.width = gui_scaled_metric(980);
    config.height = gui_scaled_metric(620);
    // The min width keeps the sidebar, editor pane and minimap all visible, so
    // the layout never collapses or drops the minimap at narrow sizes.
    config.min_width = gui_scaled_metric(960);
    config.min_height = gui_scaled_metric(470);
    config.flags = WIN_FLAG_RESIZABLE;
    config.idle_ms = 10;
    config.on_draw = latitude_draw;
    config.on_event = latitude_event;
    config.on_menu = latitude_menu;
    config.on_menus = latitude_menus;
    config.on_settings = latitude_settings;
    config.on_idle = latitude_idle;

    return app_run(&config, &lat);
}
