#include <dir.h>
#include <path.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <uapi/event.h>
#include <uapi/fs.h>
#include <unistd.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/config_utils.h"
#include "../../libc/vec.h"
#include "../../libgui/gui.h"
#include "../../libmedia/media_image.h"

static constexpr int MAX_VOLUMES = 16;
static constexpr char USER_HOME_PATH[] = "/Users/root";
// Safety bound on a single directory listing so a hostile or corrupt volume
// cannot exhaust memory; ordinary directories are far smaller.
static constexpr int MAX_LIST_ROWS = 100000;
static constexpr int MAX_PLACES = 6;
static constexpr int FILES_ICON_SIZE_PX = 48;
static constexpr int FILES_HISTORY_LIMIT = 64;

struct PlaceEntry
{
    const char *label;
    const char *detail;
    const char *path;
};

static constexpr PlaceEntry k_places[MAX_PLACES] = {
    {"Home", "User storage", USER_HOME_PATH},
    {"Desktop", "Desktop files", "/Users/root/Desktop"},
    {"Documents", "Documents", "/Users/root/Documents"},
    {"Downloads", "Downloads", "/Users/root/Downloads"},
    {"Music", "Music", "/Users/root/Music"},
    {"Pictures", "Pictures", "/Users/root/Pictures"},
};

static constexpr GuiGlyphKind k_place_glyphs[MAX_PLACES] = {
    GUI_GLYPH_HOME, GUI_GLYPH_DESKTOP, GUI_GLYPH_DOCUMENTS, GUI_GLYPH_DOWNLOADS, GUI_GLYPH_MUSIC, GUI_GLYPH_PICTURES,
};

struct FileRow
{
    char name[256];
    char path[512];
    bool is_dir;
    uint64_t size;
    bool selected;
};

struct FilesLocation
{
    char path[512];
    bool volume_home;
};

enum DialogMode
{
    DIALOG_NONE = 0,
    DIALOG_NEW_FOLDER,
    DIALOG_RENAME,
    DIALOG_COPY,
    DIALOG_MOVE,
    DIALOG_HELP,
};

enum MenuKind
{
    MENU_NONE = 0,
    MENU_BACKGROUND,
    MENU_ENTRY,
    MENU_VOLUME,
};

enum MenuCommand
{
    CMD_NONE = -1,
    CMD_OPEN = 0,
    CMD_UP,
    CMD_REFRESH,
    CMD_NEW_FOLDER,
    CMD_RENAME,
    CMD_DELETE,
    CMD_COPY,
    CMD_MOVE,
};

// Menubar command IDs (dispatched through WindowEntry.menu_command_id).
enum FilesMenuId
{
    FILES_MENU_NEW_FOLDER = 1,
    FILES_MENU_RENAME,
    FILES_MENU_DELETE,
    FILES_MENU_REFRESH,
    FILES_MENU_UP,
    FILES_MENU_TOGGLE_SIDEBAR,
    FILES_MENU_TOGGLE_VIEW,
    FILES_MENU_GO_PLACE = 0x20,  // + place index
    FILES_MENU_GO_VOLUME = 0x40, // + visible volume index
    FILES_MENU_HELP = 0x80,
};

namespace {
struct ThumbCache
{
    char path[512];
    media_image img;
    bool tried;
};

struct AppState
{
    VolumeInfo volumes[MAX_VOLUMES];
    int volume_count;
    int active_volume;
    int storage_mode;
    Vec<FileRow> rows;
    int selected_row;
    int selected_count;
    bool volume_home;
    bool load_failed;
    char current_path[512];
    FilesLocation history[FILES_HISTORY_LIMIT];
    int history_count;
    int history_index;
    char status[160];
    AppDoubleClick click;
    DialogMode dialog_mode;
    char dialog_title[64];
    WidgetDialog dialog;
    MenuKind menu_kind;
    int menu_target_row;
    int menu_target_volume;
    WidgetPopup popup;
    GuiMenuItem popup_items[10];
    MenuCommand popup_commands[10];
    int popup_count;
    // Runtime handle so state code can signal damage directly (app_invalidate)
    // instead of keeping a private redraw flag. Set once the app is created.
    App *app;
    // Pointer/hover tracking, in window (viewport) coordinates.
    int mouse_x;
    int mouse_y;
    bool have_mouse;
    bool marquee_active;
    int marquee_anchor_x;
    int marquee_anchor_y;
    int marquee_current_x;
    int marquee_current_y;
    // Client-owned scrolling for the file body. The window and backing stay
    // viewport-sized; scrolling translates the body inside the client instead
    // of asking the compositor to scroll the whole backing under the chrome.
    // The shared scroll view owns the offset, wheel/thumb/track input and the
    // scrollbar overlay.
    WidgetScrollView scroll;
    // Signature of the region under the pointer; moves that keep it unchanged
    // do not repaint (hover washes are position-derived, not stateful).
    int hover_region;
    int selected_volume_row;
    char window_title[96];
    bool show_sidebar;
    bool icon_view;
    WidgetSidebarSplitter sidebar;
    Vec<ThumbCache> thumbs;
};
} // namespace

struct LayoutCache
{
    Rect place_rects[MAX_PLACES];
    Rect volume_rects[MAX_VOLUMES];
    Vec<Rect> row_rects;
    Rect back_button;
    Rect forward_button;
    Rect view_switch;
    Rect body_viewport;
};

// Human-readable size for the list-view Size column.
static void files_format_size(uint64_t bytes, char *out, size_t out_size)
{
    if (bytes < 1024ull) {
        snprintf(out, out_size, "%llu B", (unsigned long long)bytes);
    } else if (bytes < 1048576ull) {
        uint64_t kb10 = (bytes * 10ull) >> 10;
        snprintf(out, out_size, "%llu.%llu KB", (unsigned long long)(kb10 / 10ull), (unsigned long long)(kb10 % 10ull));
    } else if (bytes < 1073741824ull) {
        uint64_t mb10 = (bytes * 10ull) >> 20;
        snprintf(out, out_size, "%llu.%llu MB", (unsigned long long)(mb10 / 10ull), (unsigned long long)(mb10 % 10ull));
    } else {
        uint64_t gb10 = (bytes * 10ull) >> 30;
        snprintf(out, out_size, "%llu.%llu GB", (unsigned long long)(gb10 / 10ull), (unsigned long long)(gb10 % 10ull));
    }
}

// Breadcrumb label for the header toolbar (e.g. "Home > Documents").
static void files_breadcrumb(const AppState *state, char *out, size_t out_size)
{
    if (!state || !out || out_size == 0)
        return;
    if (state->volume_home) {
        snprintf(out, out_size, "Storage");
        return;
    }
    const char *path = state->current_path;
    char root_label[96];
    const char *rest = nullptr;
    root_label[0] = '\0';
    constexpr size_t home_len = sizeof(USER_HOME_PATH) - 1;
    if (strncmp(path, USER_HOME_PATH, home_len) == 0 && (path[home_len] == '\0' || path[home_len] == '/')) {
        snprintf(root_label, sizeof(root_label), "Home");
        rest = path + home_len;
    } else {
        for (int i = 0; i < state->volume_count; i++) {
            const VolumeInfo &v = state->volumes[i];
            size_t len = strlen(v.mount_path);
            if (len > 0 && strncmp(path, v.mount_path, len) == 0 && (path[len] == '\0' || path[len] == '/')) {
                snprintf(root_label, sizeof(root_label), "%s", v.display_name[0] ? v.display_name : v.mount_path);
                rest = path + len;
                break;
            }
        }
    }
    if (!root_label[0]) {
        snprintf(out, out_size, "%s", path);
        return;
    }
    if (!rest || !*rest || strcmp(rest, "/") == 0) {
        snprintf(out, out_size, "%s", root_label);
        return;
    }
    if (*rest == '/')
        rest++;
    char segments[192];
    size_t seg_len = 0;
    segments[0] = '\0';
    const char *p = rest;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (n > 0) {
            if (seg_len > 0 && seg_len + 3 < sizeof(segments)) {
                memcpy(segments + seg_len, " > ", 3);
                seg_len += 3;
            }
            if (seg_len + n < sizeof(segments)) {
                memcpy(segments + seg_len, p, n);
                seg_len += n;
            }
        }
        segments[seg_len] = '\0';
        if (!slash)
            break;
        p = slash + 1;
    }
    snprintf(out, out_size, "%s > %s", root_label, segments);
}

static void set_status(AppState *state, const char *msg)
{
    if (!state)
        return;
    strncpy(state->status, msg ? msg : "", sizeof(state->status) - 1);
    state->status[sizeof(state->status) - 1] = '\0';
}

static int row_count_of(const AppState *state)
{
    return state ? (int)state->rows.size() : 0;
}

static void files_clear_selection(AppState *state)
{
    if (!state)
        return;
    for (size_t i = 0; i < state->rows.size(); i++)
        state->rows[i].selected = false;
    state->selected_row = -1;
    state->selected_count = 0;
}

static void files_select_single(AppState *state, int index)
{
    if (!state || state->volume_home || index < 0 || index >= row_count_of(state)) {
        if (state)
            files_clear_selection(state);
        return;
    }
    if (state->selected_count == 1 && state->rows[index].selected) {
        state->selected_row = index;
        return;
    }
    for (size_t i = 0; i < state->rows.size(); i++)
        state->rows[i].selected = false;
    state->rows[index].selected = true;
    state->selected_row = index;
    state->selected_count = 1;
}

static bool storage_is_writable(const AppState *state)
{
    return state && state->storage_mode == STORAGE_MODE_WRITABLE;
}

static int find_data_volume_index(const AppState *state)
{
    if (!state)
        return -1;
    for (int i = 0; i < state->volume_count; i++) {
        if ((state->volumes[i].flags & VOLUME_FLAG_SYSTEM_DATA) != 0)
            return i;
    }
    return -1;
}

static bool is_visible_volume(const VolumeInfo &volume)
{
    return (volume.flags & VOLUME_FLAG_STORAGE_DEVICE) != 0;
}

static int visible_volume_count(const AppState *state)
{
    if (!state)
        return 0;
    int count = 0;
    for (int i = 0; i < state->volume_count; i++) {
        if (is_visible_volume(state->volumes[i]))
            count++;
    }
    return count;
}

static int visible_volume_index_at(const AppState *state, int visible_index)
{
    if (!state || visible_index < 0)
        return -1;
    int count = 0;
    for (int i = 0; i < state->volume_count; i++) {
        if (!is_visible_volume(state->volumes[i]))
            continue;
        if (count == visible_index)
            return i;
        count++;
    }
    return -1;
}

static void trim_ascii_whitespace(const char *src, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (!src)
        return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n')
        src++;
    size_t len = strlen(src);
    while (len > 0) {
        char ch = src[len - 1];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            break;
        len--;
    }
    if (len >= out_size)
        len = out_size - 1;
    memcpy(out, src, len);
    out[len] = '\0';
}

// Window title for the browsed location. At a storage root the raw last path
// segment is a device/internal name ("data", "ata0p1"), so the root's friendly
// label (Home / the volume name) is used instead; real folders below a root keep
// their own name.
static void files_location_title(const AppState *state, char *out, size_t out_size)
{
    if (!state || !out || out_size == 0)
        return;
    if (state->volume_home) {
        snprintf(out, out_size, "Storage");
        return;
    }
    const char *path = state->current_path;
    constexpr size_t home_len = sizeof(USER_HOME_PATH) - 1;
    if (strncmp(path, USER_HOME_PATH, home_len) == 0 && (path[home_len] == '\0' || path[home_len] == '/')) {
        if (path[home_len] == '\0') {
            snprintf(out, out_size, "Home");
            return;
        }
    } else {
        for (int i = 0; i < state->volume_count; i++) {
            const VolumeInfo &v = state->volumes[i];
            size_t len = strlen(v.mount_path);
            if (len > 0 && strncmp(path, v.mount_path, len) == 0 && (path[len] == '\0' || path[len] == '/')) {
                if (path[len] == '\0') {
                    snprintf(out, out_size, "%s", v.display_name[0] ? v.display_name : v.mount_path);
                    return;
                }
                break;
            }
        }
    }
    const char *label = state->load_failed ? state->current_path : path_basename(path);
    if (!label || !label[0] || strcmp(label, "/") == 0)
        snprintf(out, out_size, "Files");
    else
        snprintf(out, out_size, "%s", label);
}

static bool suffix_match_icase(const char *name, const char *suffix)
{
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);
    if (name_len < suffix_len)
        return false;
    const char *p = name + name_len - suffix_len;
    for (size_t i = 0; i < suffix_len; i++) {
        char a = p[i];
        if (a >= 'A' && a <= 'Z')
            a = static_cast<char>(a - 'A' + 'a');
        if (a != suffix[i])
            return false;
    }
    return true;
}

static bool name_is_image(const char *name)
{
    if (!name)
        return false;
    return suffix_match_icase(name, ".png") || suffix_match_icase(name, ".jpg") || suffix_match_icase(name, ".jpeg") ||
           suffix_match_icase(name, ".bmp") || suffix_match_icase(name, ".gif") || suffix_match_icase(name, ".qoi");
}

static bool name_is_audio(const char *name)
{
    if (!name)
        return false;
    return suffix_match_icase(name, ".wav");
}

static bool path_equals(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}

static bool validate_simple_name(const char *name)
{
    return name && name[0] && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && strchr(name, '/') == nullptr;
}

static bool resolve_destination_path(const AppState *state, const FileRow *row, const char *input, char *dst,
                                     size_t dst_size)
{
    if (!dst || dst_size == 0)
        return false;
    dst[0] = '\0';
    if (!state || !row || !input || !input[0])
        return false;

    if (strchr(input, '/'))
        strncpy(dst, input, dst_size - 1);
    else
        path_join(state->current_path, input, dst, dst_size);
    dst[dst_size - 1] = '\0';

    struct stat st = {};
    if (stat(dst, &st) == 0 && S_ISDIR(st.st_mode)) {
        char nested[512];
        path_join(dst, path_basename(row->path), nested, sizeof(nested));
        strncpy(dst, nested, dst_size - 1);
        dst[dst_size - 1] = '\0';
    }
    return true;
}

static bool copy_file_stream(const char *src, const char *dst, char *error, size_t error_size)
{
    if (!src || !dst) {
        snprintf(error, error_size, "invalid copy path");
        return false;
    }
    if (path_equals(src, dst)) {
        snprintf(error, error_size, "source and destination are the same");
        return false;
    }

    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) {
        snprintf(error, error_size, "open failed for %s", src);
        return false;
    }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmpcopy", dst);
    unlink(tmp_path);
    int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        close(in_fd);
        snprintf(error, error_size, "open failed for %s", tmp_path);
        return false;
    }

    char buffer[4096];
    bool ok = true;
    int n = 0;
    while ((n = read(in_fd, buffer, sizeof(buffer))) > 0) {
        int written_total = 0;
        while (written_total < n) {
            int chunk = write(out_fd, buffer + written_total, (size_t)(n - written_total));
            if (chunk <= 0) {
                ok = false;
                snprintf(error, error_size, "write failed for %s", tmp_path);
                break;
            }
            written_total += chunk;
        }
        if (!ok)
            break;
    }
    if (n < 0) {
        ok = false;
        snprintf(error, error_size, "read failed for %s", src);
    }
    close(in_fd);
    close(out_fd);

    if (!ok) {
        unlink(tmp_path);
        return false;
    }

    // Put the staged temp file in place. rename() is the authoritative
    // step; on FAT32 it refuses to overwrite, so a failed rename is retried
    // after unlinking the destination. unlink() itself refuses directories,
    // and no stat() gates a mutation here, so there is no check/use race.
    // The stat below only picks an error message once every mutation failed.
    int placed = rename(tmp_path, dst);
    if (placed != 0 && unlink(dst) == 0)
        placed = rename(tmp_path, dst);
    if (placed != 0) {
        unlink(tmp_path);
        struct stat st = {};
        if (stat(dst, &st) == 0 && S_ISDIR(st.st_mode))
            snprintf(error, error_size, "destination is a directory");
        else
            snprintf(error, error_size, "rename failed for %s", dst);
        return false;
    }
    return true;
}

static bool path_is_within(const char *child, const char *parent)
{
    if (!child || !parent || !parent[0])
        return false;
    size_t len = strlen(parent);
    if (strncmp(child, parent, len) != 0)
        return false;
    return child[len] == '\0' || child[len] == '/';
}

// Userspace stacks are 32 KB and each recursion level needs ~1.4 KB of
// path/stat buffers, so keep the tree depth bounded well below that.
static constexpr int MAX_TREE_DEPTH = 12;

static bool delete_directory_tree(const char *path, int depth, char *error, size_t error_size);

static bool copy_directory_tree(const char *src, const char *dst, int depth, char *error, size_t error_size)
{
    if (!src || !dst || depth > MAX_TREE_DEPTH) {
        snprintf(error, error_size, "invalid or too deep copy");
        return false;
    }
    if (path_is_within(dst, src)) {
        snprintf(error, error_size, "destination is inside source");
        return false;
    }

    // Open src before stat-ing it: a stat() -> open() sequence on the same
    // path is a TOCTOU race, so the descriptor is opened first and the type
    // is verified afterwards (open() succeeds for directories and files alike).
    Dir dir;
    if (!dir_open(&dir, src)) {
        snprintf(error, error_size, "open failed for %s", src);
        return false;
    }
    struct stat st = {};
    if (stat(src, &st) != 0 || !S_ISDIR(st.st_mode)) {
        dir_close(&dir);
        snprintf(error, error_size, "source is not a directory");
        return false;
    }
    struct stat dst_st = {};
    if (stat(dst, &dst_st) == 0) {
        dir_close(&dir);
        snprintf(error, error_size, "destination already exists");
        return false;
    }
    if (mkdir(dst, 0755) != 0) {
        dir_close(&dir);
        snprintf(error, error_size, "mkdir failed for %s", dst);
        return false;
    }

    bool ok = true;
    while (dir_next(&dir)) {
        const char *name = dir.name;
        char child_src[512];
        char child_dst[512];
        path_join(src, name, child_src, sizeof(child_src));
        path_join(dst, name, child_dst, sizeof(child_dst));

        struct stat child_st = {};
        if (stat(child_src, &child_st) != 0) {
            snprintf(error, error_size, "stat failed for %s", child_src);
            ok = false;
            break;
        }
        if (S_ISDIR(child_st.st_mode)) {
            if (!copy_directory_tree(child_src, child_dst, depth + 1, error, error_size)) {
                ok = false;
                break;
            }
        } else if (!copy_file_stream(child_src, child_dst, error, error_size)) {
            ok = false;
            break;
        }
    }
    dir_close(&dir);

    if (!ok)
        delete_directory_tree(dst, depth, nullptr, 0); // best-effort cleanup
    return ok;
}

static bool delete_directory_tree(const char *path, int depth, char *error, size_t error_size)
{
    if (!path || depth > MAX_TREE_DEPTH) {
        if (error)
            snprintf(error, error_size, "invalid or too deep delete");
        return false;
    }

    Dir dir;
    if (!dir_open(&dir, path)) {
        if (error)
            snprintf(error, error_size, "open failed for %s", path);
        return false;
    }

    bool ok = true;
    while (dir_next(&dir)) {
        char child[512];
        path_join(path, dir.name, child, sizeof(child));
        struct stat child_st = {};
        if (stat(child, &child_st) == 0 && S_ISDIR(child_st.st_mode)) {
            if (!delete_directory_tree(child, depth + 1, error, error_size)) {
                ok = false;
                break;
            }
        } else if (unlink(child) != 0) {
            if (error)
                snprintf(error, error_size, "unlink failed for %s", child);
            ok = false;
            break;
        }
    }
    dir_close(&dir);

    if (!ok)
        return false;
    if (rmdir(path) != 0) {
        if (error)
            snprintf(error, error_size, "rmdir failed for %s", path);
        return false;
    }
    return true;
}

static bool move_entry(const FileRow *row, const char *dst, char *error, size_t error_size)
{
    if (!row || !dst) {
        snprintf(error, error_size, "invalid move path");
        return false;
    }
    if (path_equals(row->path, dst)) {
        snprintf(error, error_size, "source and destination are the same");
        return false;
    }
    if (rename(row->path, dst) == 0)
        return true;
    if (row->is_dir) {
        // Cross-volume: fall back to recursive copy + delete of the source.
        if (!copy_directory_tree(row->path, dst, 0, error, error_size))
            return false;
        if (!delete_directory_tree(row->path, 0, nullptr, 0)) {
            snprintf(error, error_size, "source cleanup failed");
            return false;
        }
        return true;
    }
    if (!copy_file_stream(row->path, dst, error, error_size))
        return false;
    if (unlink(row->path) != 0) {
        unlink(dst);
        snprintf(error, error_size, "source cleanup failed");
        return false;
    }
    return true;
}

static bool delete_selected(const FileRow *row, char *error, size_t error_size)
{
    if (!row) {
        snprintf(error, error_size, "no selection");
        return false;
    }
    if (row->is_dir) {
        if (rmdir(row->path) == 0)
            return true;
        snprintf(error, error_size, "directory is not empty or cannot be removed");
        return false;
    }
    if (unlink(row->path) == 0)
        return true;
    snprintf(error, error_size, "failed to delete file");
    return false;
}

struct MenuEntryDef
{
    GuiMenuItem item;
    MenuCommand command;
};

static int build_menu_entries(const AppState *state, MenuEntryDef *out, int max_count)
{
    if (!state || !out || max_count <= 0)
        return 0;

    int count = 0;
    auto push = [&](const char *label, MenuCommand command, bool enabled, bool separator) {
        if (count >= max_count)
            return;
        out[count].item.label = label;
        out[count].item.enabled = enabled;
        out[count].item.separator = separator;
        out[count].command = command;
        count++;
    };

    if (state->menu_kind == MENU_VOLUME) {
        push("Open Volume", CMD_OPEN, state->menu_target_volume >= 0 && state->menu_target_volume < state->volume_count,
             false);
        push("Refresh", CMD_REFRESH, true, false);
        return count;
    }

    if (state->menu_kind == MENU_ENTRY && state->menu_target_row >= 0 && state->menu_target_row < row_count_of(state)) {
        bool single = state->selected_count == 1 && state->rows[state->menu_target_row].selected;
        push(state->rows[state->menu_target_row].is_dir ? "Open Folder" : "Open", CMD_OPEN, true, false);
        push(nullptr, CMD_NONE, false, true);
        push("Rename", CMD_RENAME, single && storage_is_writable(state), false);
        push("Delete", CMD_DELETE, single && storage_is_writable(state), false);
        push("Copy To...", CMD_COPY,
             single && storage_is_writable(state) && !state->rows[state->menu_target_row].is_dir, false);
        push("Move To...", CMD_MOVE, single && storage_is_writable(state), false);
        push(nullptr, CMD_NONE, false, true);
        push("Refresh", CMD_REFRESH, true, false);
        push("Up", CMD_UP, true, false);
        return count;
    }

    if (state->menu_kind == MENU_BACKGROUND) {
        if (!state->volume_home) {
            push("New Folder", CMD_NEW_FOLDER, storage_is_writable(state), false);
            push(nullptr, CMD_NONE, false, true);
            push("Refresh", CMD_REFRESH, true, false);
            push("Up", CMD_UP, true, false);
        } else {
            push("Refresh", CMD_REFRESH, true, false);
        }
    }
    return count;
}

static void close_menu(AppState *state)
{
    if (!state)
        return;
    state->menu_kind = MENU_NONE;
    state->menu_target_row = -1;
    state->menu_target_volume = -1;
    widget_popup_close(&state->popup);
    app_invalidate_all(state->app);
}

static void refresh_volumes(AppState *state)
{
    state->storage_mode = gui_storage_mode();
    if (state->storage_mode < STORAGE_MODE_OFF || state->storage_mode > STORAGE_MODE_WRITABLE)
        state->storage_mode = STORAGE_MODE_READ_ONLY;
    state->volume_count = get_volumes(state->volumes, MAX_VOLUMES);
    if (state->volume_count < 0)
        state->volume_count = 0;
    if (state->active_volume >= state->volume_count)
        state->active_volume = state->volume_count > 0 ? 0 : -1;
}

static void clear_thumbs(AppState *state)
{
    if (!state)
        return;
    for (size_t i = 0; i < state->thumbs.size(); i++)
        media_image_free(&state->thumbs[i].img);
    state->thumbs.clear();
}

// Sort entries into display order: directories first, then files, each group
// by name. Heapsort (worst-case O(n log n), no recursion) — directory order
// from GETDENTS is creation order and would degrade quicksort.
static bool files_row_before(const FileRow &a, const FileRow &b)
{
    if (a.is_dir != b.is_dir)
        return a.is_dir;
    return strcmp(a.name, b.name) < 0;
}

static void files_rows_sift_down(Vec<FileRow> &rows, int start, int end)
{
    int root = start;
    while (root * 2 + 1 <= end) {
        int child = root * 2 + 1;
        if (child + 1 <= end && files_row_before(rows[root * 2 + 1], rows[child]))
            child++;
        if (files_row_before(rows[root], rows[child]))
            return;
        FileRow tmp = rows[root];
        rows[root] = rows[child];
        rows[child] = tmp;
        root = child;
    }
}

static void files_rows_sort(Vec<FileRow> &rows)
{
    int count = (int)rows.size();
    if (count < 2)
        return;
    for (int start = count / 2 - 1; start >= 0; start--)
        files_rows_sift_down(rows, start, count - 1);
    for (int end = count - 1; end > 0; end--) {
        FileRow tmp = rows[end];
        rows[end] = rows[0];
        rows[0] = tmp;
        files_rows_sift_down(rows, 0, end - 1);
    }
}

static void load_directory(AppState *state)
{
    if (!state)
        return;

    char selected_path[sizeof(state->current_path)] = {};
    if (state->selected_row >= 0 && state->selected_row < row_count_of(state)) {
        strncpy(selected_path, state->rows[state->selected_row].path, sizeof(selected_path) - 1);
        selected_path[sizeof(selected_path) - 1] = '\0';
    }
    Vec<FileRow> selected_before;
    for (size_t i = 0; i < state->rows.size(); i++) {
        if (state->rows[i].selected && !selected_before.push(state->rows[i]))
            break;
    }

    state->rows.clear();
    state->selected_row = -1;
    state->selected_count = 0;
    state->marquee_active = false;
    state->load_failed = false;
    state->scroll.scroll_y = 0;
    clear_thumbs(state);
    app_double_click_reset(&state->click);
    if (state->volume_home || state->current_path[0] == '\0')
        return;

    struct stat dir_stat = {};
    if (stat(state->current_path, &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode)) {
        state->load_failed = true;
        return;
    }

    Dir dir;
    if (!dir_open(&dir, state->current_path)) {
        state->load_failed = true;
        return;
    }

    while (row_count_of(state) < MAX_LIST_ROWS && dir_next(&dir)) {
        const char *name = dir.name;
        FileRow row = {};
        strncpy(row.name, name, sizeof(row.name) - 1);
        path_join(state->current_path, name, row.path, sizeof(row.path));
        struct stat st = {};
        if (stat(row.path, &st) == 0) {
            row.is_dir = S_ISDIR(st.st_mode);
            row.size = st.st_size;
        }
        if (!state->rows.push(row))
            break;
    }
    dir_close(&dir);

    files_rows_sort(state->rows);

    // Keep one thumbnail slot per row so refresh_thumb can index by row. If the
    // table cannot be grown, drop the rows it would not cover so row indexing
    // stays in bounds.
    if (!state->thumbs.resize(state->rows.size())) {
        while (state->rows.size() > state->thumbs.size())
            state->rows.pop();
    }

    // Both collections have the same display order, so restore every selected
    // path in one merge rather than retaining fragile row indices.
    size_t previous = 0;
    for (size_t i = 0; i < state->rows.size(); i++) {
        FileRow &row = state->rows[i];
        while (previous < selected_before.size() && files_row_before(selected_before[previous], row))
            previous++;
        if (previous >= selected_before.size() || strcmp(selected_before[previous].path, row.path) != 0)
            continue;
        row.selected = true;
        state->selected_count++;
        if (state->selected_row < 0 || (selected_path[0] && strcmp(selected_path, row.path) == 0))
            state->selected_row = (int)i;
    }
}

static int files_volume_for_path(const AppState *state, const char *path)
{
    if (!state || !path || !path[0])
        return -1;
    if (path_is_within(path, USER_HOME_PATH))
        return find_data_volume_index(state);
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < state->volume_count; i++) {
        const char *mount = state->volumes[i].mount_path;
        size_t len = strlen(mount);
        if (len > best_len && path_is_within(path, mount)) {
            best = i;
            best_len = len;
        }
    }
    return best;
}

static void files_history_reset(AppState *state)
{
    if (!state)
        return;
    state->history[0].volume_home = state->volume_home;
    strncpy(state->history[0].path, state->current_path, sizeof(state->history[0].path) - 1);
    state->history[0].path[sizeof(state->history[0].path) - 1] = '\0';
    state->history_count = 1;
    state->history_index = 0;
}

static void files_apply_location(AppState *state, const FilesLocation &location)
{
    if (!state)
        return;
    state->volume_home = location.volume_home;
    strncpy(state->current_path, location.path, sizeof(state->current_path) - 1);
    state->current_path[sizeof(state->current_path) - 1] = '\0';
    state->active_volume = state->volume_home ? -1 : files_volume_for_path(state, state->current_path);
    state->selected_volume_row = -1;
    state->marquee_active = false;
    load_directory(state);
    app_invalidate_all(state->app);
}

static void files_navigate_to(AppState *state, bool volume_home, const char *path)
{
    if (!state)
        return;
    const char *next_path = path ? path : "";
    if (state->volume_home == volume_home && strcmp(state->current_path, next_path) == 0)
        return;

    FilesLocation location = {};
    location.volume_home = volume_home;
    strncpy(location.path, next_path, sizeof(location.path) - 1);
    files_apply_location(state, location);

    if (state->history_count <= 0)
        state->history_index = -1;
    int next = state->history_index + 1;
    if (next >= FILES_HISTORY_LIMIT) {
        memmove(&state->history[0], &state->history[1], sizeof(state->history[0]) * (FILES_HISTORY_LIMIT - 1));
        next = FILES_HISTORY_LIMIT - 1;
    }
    state->history[next] = location;
    state->history_index = next;
    state->history_count = next + 1;
}

static bool files_can_go_back(const AppState *state)
{
    return state && state->history_count > 0 && state->history_index > 0;
}

static bool files_can_go_forward(const AppState *state)
{
    return state && state->history_index >= 0 && state->history_index + 1 < state->history_count;
}

static void files_navigate_history(AppState *state, int direction)
{
    if (!state || (direction < 0 && !files_can_go_back(state)) || (direction > 0 && !files_can_go_forward(state)) ||
        direction == 0)
        return;
    state->history_index += direction;
    files_apply_location(state, state->history[state->history_index]);
}

static bool ensure_place_directory(AppState *state, const char *path)
{
    if (!state || !path)
        return false;
    struct stat st = {};
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        return true;
    if (state->storage_mode != STORAGE_MODE_WRITABLE) {
        set_status(state, "Folder is unavailable until storage is writable");
        return false;
    }
    if (mkdir(path, 0755) == 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        return true;
    set_status(state, "Failed to prepare user folder");
    return false;
}

static void open_user_home(AppState *state)
{
    files_navigate_to(state, false, USER_HOME_PATH);
}

static void activate_place(AppState *state, int place_index)
{
    if (!state || place_index < 0 || place_index >= MAX_PLACES)
        return;
    app_double_click_reset(&state->click);
    if (state->storage_mode == STORAGE_MODE_OFF) {
        set_status(state, "Storage is off");
        app_invalidate_all(state->app);
        return;
    }
    if (place_index > 0) {
        struct stat st = {};
        if (stat(k_places[place_index].path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            if (!storage_is_writable(state)) {
                open_user_home(state);
                set_status(state, "Folder is unavailable in read-only mode");
                app_invalidate_all(state->app);
                return;
            }
            if (!ensure_place_directory(state, k_places[place_index].path)) {
                app_invalidate_all(state->app);
                return;
            }
        }
    }
    files_navigate_to(state, false, k_places[place_index].path);
    app_invalidate_all(state->app);
}

static void select_default_location(AppState *state, bool force_user_home)
{
    if (!state)
        return;
    if (state->storage_mode == STORAGE_MODE_OFF) {
        files_navigate_to(state, true, "");
        return;
    }

    if (force_user_home || state->current_path[0] == '\0' || state->volume_home) {
        activate_place(state, 0);
        return;
    }

    if (state->current_path[0] != '\0' && path_is_storage(state->current_path)) {
        load_directory(state);
        return;
    }

    files_navigate_to(state, true, "");
}

static void enter_volume(AppState *state, int index)
{
    if (!state || index < 0 || index >= state->volume_count)
        return;
    app_double_click_reset(&state->click);
    files_navigate_to(state, false, state->volumes[index].mount_path);
    app_invalidate_all(state->app);
}

static void open_dialog(AppState *state, DialogMode mode, const char *title, const char *prefill)
{
    state->dialog_mode = mode;
    strncpy(state->dialog_title, title, sizeof(state->dialog_title) - 1);
    state->dialog_title[sizeof(state->dialog_title) - 1] = '\0';
    bool is_help = mode == DIALOG_HELP;
    widget_dialog_open(&state->dialog, !is_help, !is_help, prefill);
    app_invalidate_all(state->app);
}

static void close_dialog(AppState *state)
{
    state->dialog_mode = DIALOG_NONE;
    widget_dialog_close(&state->dialog);
    app_invalidate_all(state->app);
}

static bool confirm_dialog(AppState *state)
{
    if (!state || state->dialog_mode == DIALOG_NONE)
        return false;

    if (state->dialog_mode == DIALOG_HELP) {
        close_dialog(state);
        return true;
    }

    char input[256] = {};
    trim_ascii_whitespace(widget_dialog_input(&state->dialog), input, sizeof(input));
    char err[160] = {};

    if (state->dialog_mode == DIALOG_NEW_FOLDER) {
        if (!storage_is_writable(state)) {
            set_status(state, "Storage is read-only");
        } else if (!validate_simple_name(input)) {
            set_status(state, "Enter a valid folder name");
        } else {
            char path[512];
            path_join(state->current_path, input, path, sizeof(path));
            if (mkdir(path, 0755) == 0) {
                set_status(state, "Folder created");
                load_directory(state);
            } else {
                set_status(state, "Failed to create folder");
            }
        }
        close_dialog(state);
        return true;
    }

    if (state->selected_count != 1 || state->selected_row < 0 || state->selected_row >= row_count_of(state) ||
        !state->rows[state->selected_row].selected) {
        set_status(state, "Select one item");
        close_dialog(state);
        return false;
    }
    if (!storage_is_writable(state)) {
        set_status(state, "Storage is read-only");
        close_dialog(state);
        return false;
    }

    FileRow &row = state->rows[state->selected_row];
    if (state->dialog_mode == DIALOG_RENAME) {
        if (!validate_simple_name(input)) {
            set_status(state, "Enter a valid name");
            close_dialog(state);
            return false;
        }
        char path[512];
        char parent[512];
        path_parent(row.path, parent, sizeof(parent));
        path_join(parent, input, path, sizeof(path));
        if (path_equals(row.path, path)) {
            set_status(state, "Name is unchanged");
        } else if (rename(row.path, path) == 0) {
            set_status(state, "Item renamed");
            load_directory(state);
        } else {
            set_status(state, "Rename failed");
        }
        close_dialog(state);
        return true;
    }

    if (state->dialog_mode == DIALOG_COPY) {
        char dst[512];
        if (!resolve_destination_path(state, &row, input, dst, sizeof(dst))) {
            set_status(state, "Enter a destination path");
        } else if (row.is_dir) {
            if (copy_directory_tree(row.path, dst, 0, err, sizeof(err))) {
                set_status(state, "Copy complete");
                load_directory(state);
            } else {
                set_status(state, err);
            }
        } else if (copy_file_stream(row.path, dst, err, sizeof(err))) {
            set_status(state, "Copy complete");
            load_directory(state);
        } else {
            set_status(state, err);
        }
        close_dialog(state);
        return true;
    }

    if (state->dialog_mode == DIALOG_MOVE) {
        char dst[512];
        if (!resolve_destination_path(state, &row, input, dst, sizeof(dst))) {
            set_status(state, "Enter a destination path");
        } else if (move_entry(&row, dst, err, sizeof(err))) {
            set_status(state, "Move complete");
            load_directory(state);
        } else {
            set_status(state, err);
        }
        close_dialog(state);
        return true;
    }

    return false;
}

static void draw_volume_home(Surface *win, const GuiAppLayout *layout, AppState *state, LayoutCache *cache, int view_h)
{
    int volume_rows = visible_volume_count(state);
    int y = layout->body_rect.y;
    int row_pitch = gui_app_nav_h() + gui_app_row_gap();
    // row_rects was cleared by the caller and is only resized on the icon/list
    // paths; size it here too so the indexed writes below stay in bounds.
    int needed = (state->storage_mode == STORAGE_MODE_OFF || volume_rows == 0) ? 1 : volume_rows;
    if (!cache->row_rects.resize(needed))
        return;
    if (state->storage_mode == STORAGE_MODE_OFF || volume_rows == 0) {
        cache->row_rects[0] = gui_rect_make(layout->body_rect.x, y, layout->body_rect.w, gui_app_nav_h());
        if (y + gui_app_nav_h() > 0 && y < view_h) {
            gui_app_draw_list_row(
                win, cache->row_rects[0].x, cache->row_rects[0].y, cache->row_rects[0].w, cache->row_rects[0].h,
                GUI_GLYPH_INFO,
                state->storage_mode == STORAGE_MODE_OFF ? "Storage is off" : "No storage volumes available",
                state->storage_mode == STORAGE_MODE_OFF ? "Enable a storage mode to browse /Users/root"
                                                        : "Attach a supported FAT32 volume",
                false, false, false);
        }
        return;
    }
    for (int visible = 0; visible < volume_rows; visible++) {
        int i = visible_volume_index_at(state, visible);
        int row_y = y + visible * row_pitch;
        if (i < 0) {
            cache->row_rects[visible] = {};
            continue;
        }
        cache->row_rects[visible] = gui_rect_make(layout->body_rect.x, row_y, layout->body_rect.w, gui_app_nav_h());
        if (row_y + gui_app_nav_h() <= 0 || row_y >= view_h)
            continue;
        bool hovered = state->have_mouse && state->menu_kind == MENU_NONE &&
                       widget_contains(cache->row_rects[visible], state->mouse_x, state->mouse_y);
        gui_app_draw_list_row(win, cache->row_rects[visible].x, cache->row_rects[visible].y,
                              cache->row_rects[visible].w, cache->row_rects[visible].h, GUI_GLYPH_DRIVE,
                              state->volumes[i].display_name[0] ? state->volumes[i].display_name
                                                                : state->volumes[i].mount_path,
                              state->volumes[i].mount_path, visible == state->selected_volume_row, hovered, false);
    }
}

static void draw_dialog(Surface *win, AppState *state, LayoutCache *cache)
{
    (void)cache;
    if (state->dialog_mode == DIALOG_NONE)
        return;

    static const char *tips[] = {
        "Click a folder to select it, Enter opens it.",     "Backspace or Left arrow goes up one level.",
        "Right-click items to copy, move, rename, delete.", "Edit > Cut/Copy then Paste moves items between folders.",
        "Storage home lists every mounted volume.",
    };

    // Dialogs live in viewport coordinates: the client owns scrolling, so the
    // canvas is exactly the window and the overlay centers in the visible area.
    int view_w = (int)win->width;
    int view_h = (int)win->height;
    bool is_help = state->dialog_mode == DIALOG_HELP;

    widget_dialog_draw(win, &state->dialog, view_w, view_h, state->dialog_title, is_help ? tips : nullptr,
                       is_help ? (int)(sizeof(tips) / sizeof(tips[0])) : 0, is_help ? "Close" : "OK",
                       is_help ? nullptr : "Cancel");
}

static void draw_menu(Surface *win, AppState *state, LayoutCache *cache)
{
    (void)cache;
    if (!state || state->menu_kind == MENU_NONE)
        return;
    widget_popup_draw_optical(win, &state->popup, app_canvas_content_revision(state->app));
}

static inline int files_icon_cell_w()
{
    return gui_scaled_metric(84);
}

static inline int files_icon_cell_h()
{
    return gui_scaled_metric(90);
}

static inline int files_icon_size()
{
    return gui_scaled_metric(FILES_ICON_SIZE_PX);
}

static inline int files_sidebar_w(const AppState *state)
{
    return state ? state->sidebar.width : 0;
}

static inline int files_nav_pitch()
{
    return gui_app_nav_h() + gui_app_row_gap();
}

static inline int files_icon_grid_gap()
{
    return gui_scaled_metric(16);
}

// Column count for the icon grid: cells plus the gaps between them must fit,
// so the last column is never cropped at the right edge. Shared by the content
// height computation and the draw path so they can never diverge.
static int files_icon_grid_cols(int main_w)
{
    int cell_w = files_icon_cell_w();
    int gap = files_icon_grid_gap();
    int usable_w = main_w - gui_scaled_metric(32);
    if (cell_w <= 0 || usable_w <= 0)
        return 1;
    int cols = (usable_w + gap) / (cell_w + gap);
    return cols < 1 ? 1 : cols;
}

// Shape-based fallback icon: folder = tab + body, file = page with text
// lines. Used only when the per-type .uoic thumbnail assets fail to load.
static void draw_shape_icon(Surface *win, int x, int y, int size, bool is_dir, uint32_t fg, uint32_t detail)
{
    if (!win || size <= 0)
        return;
    int r = size / 8;
    if (r < 2)
        r = 2;
    if (is_dir) {
        int tab_w = size * 42 / 100;
        int tab_h = size * 18 / 100;
        gui_fill_rounded_rect(win, x, y, tab_w, tab_h + r, r, fg);
        gui_fill_rounded_rect(win, x, y + tab_h, size, size - tab_h, r, fg);
    } else {
        int page_w = size * 76 / 100;
        int page_x = x + (size - page_w) / 2;
        gui_fill_rounded_rect(win, page_x, y, page_w, size, r, fg);
        int line_w = page_w * 56 / 100;
        int line_x = page_x + (page_w - line_w) / 2;
        int line_h = size / 16;
        if (line_h < 2)
            line_h = 2;
        int gap_v = size / 5;
        int line_y = y + size * 32 / 100;
        for (int i = 0; i < 3 && line_y + line_h <= y + size - r; i++) {
            gui_fill_rect(win, line_x, line_y, line_w, line_h, detail);
            line_y += gap_v;
        }
    }
}

enum
{
    FILES_TYPE_ICON_FOLDER = 0,
    FILES_TYPE_ICON_FILE = 1,
    FILES_TYPE_ICON_IMAGE = 2,
    FILES_TYPE_ICON_AUDIO = 3,
    FILES_TYPE_ICON_COUNT = 4
};

static Surface g_type_icons[FILES_TYPE_ICON_COUNT] = {};
static bool g_type_icon_attempted[FILES_TYPE_ICON_COUNT] = {};

// Per-type thumbnail assets (folder / generic file / image / audio), loaded once
// at icon-view size. Falls back to draw_shape_icon when an asset is missing.
static const Surface *files_type_icon(int kind)
{
    if (kind < 0 || kind >= FILES_TYPE_ICON_COUNT)
        return nullptr;
    if (!g_type_icon_attempted[kind]) {
        g_type_icon_attempted[kind] = true;
        static const char *const names[FILES_TYPE_ICON_COUNT] = {"folder", "file", "file-image", "file-music"};
        char path[64];
        snprintf(path, sizeof(path), "/usr/share/appicons/%s.uoic", names[kind]);
        if (!gui_load_uoic(path, FILES_ICON_SIZE_PX, (uint32_t)gui_ui_scale_pct(), &g_type_icons[kind]))
            memset(&g_type_icons[kind], 0, sizeof(g_type_icons[kind]));
    }
    return g_type_icons[kind].buffer ? &g_type_icons[kind] : nullptr;
}

static inline uint32_t type_icon_blend_channel(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fx,
                                               uint32_t fy)
{
    uint32_t inv_fx = 256u - fx;
    uint32_t inv_fy = 256u - fy;
    uint32_t top = c00 * inv_fx + c10 * fx;
    uint32_t bot = c01 * inv_fx + c11 * fx;
    return (top * inv_fy + bot * fy + 32768u) >> 16;
}

// Bilinear-scaled blit of a premultiplied-alpha UOIC surface onto the opaque
// window canvas. The loader picks the smallest frame covering the scaled size,
// which is not necessarily an exact match, so the draw scales to icon_size.
static void draw_type_icon(Surface *win, const Surface *icon, int x, int y, int size)
{
    if (!win || !win->buffer || !icon || !icon->buffer || size <= 0 || icon->width == 0 || icon->height == 0)
        return;

    int clip_left = x < 0 ? 0 : x;
    int clip_top = y < 0 ? 0 : y;
    int clip_right = x + size > (int)win->width ? (int)win->width : x + size;
    int clip_bottom = y + size > (int)win->height ? (int)win->height : y + size;
    if (clip_left >= clip_right || clip_top >= clip_bottom)
        return;

    uint32_t dst_stride = win->pitch / 4u;
    uint32_t src_stride = icon->pitch / 4u;
    uint32_t src_w = icon->width;
    uint32_t src_h = icon->height;

    for (int py = clip_top; py < clip_bottom; py++) {
        int local_y = py - y;
        uint64_t src_y_fp = ((uint64_t)local_y * (uint64_t)src_h * 65536u) / (uint32_t)size;
        uint32_t sy0 = (uint32_t)(src_y_fp >> 16);
        uint32_t frac_y = ((uint32_t)src_y_fp >> 8) & 0xFFu;
        uint32_t sy1 = sy0 + 1u < src_h ? sy0 + 1u : sy0;

        uint32_t *dst_row = &win->buffer[(size_t)py * dst_stride];
        const uint32_t *src_row0 = &icon->buffer[(size_t)sy0 * src_stride];
        const uint32_t *src_row1 = &icon->buffer[(size_t)sy1 * src_stride];

        for (int px = clip_left; px < clip_right; px++) {
            int local_x = px - x;
            uint64_t src_x_fp = ((uint64_t)local_x * (uint64_t)src_w * 65536u) / (uint32_t)size;
            uint32_t sx0 = (uint32_t)(src_x_fp >> 16);
            uint32_t frac_x = ((uint32_t)src_x_fp >> 8) & 0xFFu;
            uint32_t sx1 = sx0 + 1u < src_w ? sx0 + 1u : sx0;

            uint32_t p00 = src_row0[sx0];
            uint32_t p10 = src_row0[sx1];
            uint32_t p01 = src_row1[sx0];
            uint32_t p11 = src_row1[sx1];

            uint32_t a = type_icon_blend_channel(p00 >> 24, p10 >> 24, p01 >> 24, p11 >> 24, frac_x, frac_y);
            if (a == 0)
                continue;
            uint32_t r = type_icon_blend_channel((p00 >> 16) & 0xFFu, (p10 >> 16) & 0xFFu, (p01 >> 16) & 0xFFu,
                                                 (p11 >> 16) & 0xFFu, frac_x, frac_y);
            uint32_t g = type_icon_blend_channel((p00 >> 8) & 0xFFu, (p10 >> 8) & 0xFFu, (p01 >> 8) & 0xFFu,
                                                 (p11 >> 8) & 0xFFu, frac_x, frac_y);
            uint32_t b = type_icon_blend_channel(p00 & 0xFFu, p10 & 0xFFu, p01 & 0xFFu, p11 & 0xFFu, frac_x, frac_y);
            if (a > 255u)
                a = 255u;

            uint32_t &dst = dst_row[px];
            if (a == 255u) {
                dst = 0xFF000000u | (r << 16) | (g << 8) | b;
            } else {
                uint32_t ia = 255u - a;
                uint32_t dr = (((dst >> 16) & 0xFFu) * ia + 127u) / 255u;
                uint32_t dg = (((dst >> 8) & 0xFFu) * ia + 127u) / 255u;
                uint32_t db = ((dst & 0xFFu) * ia + 127u) / 255u;
                dst = 0xFF000000u | ((r + dr) << 16) | ((g + dg) << 8) | (b + db);
            }
        }
    }
}

static constexpr uint64_t THUMB_MAX_FILE_BYTES = 8ull * 1024 * 1024;

// Decode a directory entry into a cached icon-sized thumbnail. Called lazily
// from the draw path so only visible cells pay the decode cost, and only once
// per entry per directory load.
static void refresh_thumb(AppState *state, int index)
{
    ThumbCache *thumb = &state->thumbs[index];
    media_image_free(&thumb->img);
    thumb->tried = true;
    strncpy(thumb->path, state->rows[index].path, sizeof(thumb->path) - 1);
    thumb->path[sizeof(thumb->path) - 1] = '\0';

    const FileRow &row = state->rows[index];
    if (row.size == 0 || row.size > THUMB_MAX_FILE_BYTES)
        return;
    uint8_t *data = nullptr;
    uint32_t size = 0;
    if (!gui_load_file(row.path, &data, &size))
        return;
    media_image full = {};
    bool ok = media_image_decode(data, size, &full);
    free(data);
    if (!ok)
        return;

    int box = gui_scaled_metric(80);
    int tw = 1, th = 1;
    if (full.width > 0 && full.height > 0) {
        if (full.width >= full.height) {
            tw = box;
            th = static_cast<int>(static_cast<uint64_t>(full.height) * box / full.width);
        } else {
            th = box;
            tw = static_cast<int>(static_cast<uint64_t>(full.width) * box / full.height);
        }
    }
    if (tw < 1)
        tw = 1;
    if (th < 1)
        th = 1;
    if (!media_image_scale(&full, &thumb->img, tw, th))
        media_image_free(&thumb->img);
    media_image_free(&full);
}

static void draw_file_icon_cell(Surface *win, AppState *state, const Rect &cell, int index)
{
    if (!win || !state || index < 0 || index >= row_count_of(state))
        return;
    const FileRow &row = state->rows[index];
    bool selected = row.selected;
    bool hovered = state->have_mouse && state->menu_kind == MENU_NONE && state->dialog_mode == DIALOG_NONE &&
                   widget_contains(cell, state->mouse_x, state->mouse_y);

    int icon_size = files_icon_size();
    int icon_x = cell.x + (cell.w - icon_size) / 2;
    int icon_y = cell.y + gui_space_2();

    bool drew_thumb = false;
    if (!row.is_dir && name_is_image(row.name)) {
        ThumbCache *thumb = &state->thumbs[index];
        // Cells are laid out in viewport coordinates now, so decode only the
        // ones actually on screen instead of the whole directory.
        bool cell_visible = cell.y + cell.h > 0 && cell.y < (int)win->height;
        if ((!thumb->tried || strcmp(thumb->path, row.path) != 0) && cell_visible)
            refresh_thumb(state, index);
        if (thumb->img.pixels) {
            int pad = gui_scaled_metric(2);
            gui_fill_rounded_rect(win, icon_x - pad, icon_y - pad, icon_size + pad * 2, icon_size + pad * 2,
                                  gui_radius_card(), g_gui_style.app_surface_alt);
            gui_draw_rounded_rect(win, icon_x - pad, icon_y - pad, icon_size + pad * 2, icon_size + pad * 2,
                                  gui_radius_card(), g_gui_style.border);
            int tx = icon_x + (icon_size - thumb->img.width) / 2;
            int ty = icon_y + (icon_size - thumb->img.height) / 2;
            gui_blit_argb(win, thumb->img.pixels, thumb->img.width, thumb->img.height, tx, ty);
            drew_thumb = true;
        }
    }
    if (!drew_thumb) {
        int kind = row.is_dir ? FILES_TYPE_ICON_FOLDER
                              : (name_is_image(row.name)
                                     ? FILES_TYPE_ICON_IMAGE
                                     : (name_is_audio(row.name) ? FILES_TYPE_ICON_AUDIO : FILES_TYPE_ICON_FILE));
        const Surface *type_icon = files_type_icon(kind);
        if (type_icon) {
            draw_type_icon(win, type_icon, icon_x, icon_y, icon_size);
        } else {
            uint32_t icon_color = row.is_dir ? g_gui_style.accent : g_gui_style.text_dim;
            draw_shape_icon(win, icon_x, icon_y, icon_size, row.is_dir, icon_color, g_gui_style.app_surface);
        }
    }

    int label_y = icon_y + icon_size + gui_space_1();
    int max_label_w = cell.w - gui_space_2();
    int label_w = gui_measure_text(gui_font_default(), row.name);
    int label_x = cell.x + (cell.w - label_w) / 2;
    if (label_w > max_label_w) {
        label_x = cell.x + gui_space_1();
        label_w = max_label_w;
    }
    // Selected and hovered items highlight the label only — a capsule behind
    // the name, never a wash over the whole cell. Hover uses the neutral wash;
    // selection the accent tint, so both states share one shape.
    if (selected || hovered) {
        int pad = gui_scaled_metric(3);
        int capsule_h = gui_line_height() + gui_scaled_metric(2);
        int capsule_y = label_y - gui_scaled_metric(1);
        uint32_t capsule_color = selected ? g_gui_style.accent_soft : gui_hover_wash_color();
        gui_fill_rounded_rect(win, label_x - pad, capsule_y, label_w + pad * 2, capsule_h, capsule_h / 2,
                              capsule_color);
    }
    gui_draw_text_clipped(win, gui_font_default(), label_x, label_y, label_w, row.name, g_gui_style.text,
                          selected ? g_gui_style.accent_soft : 0);
}

// Table-style list row: icon + name (flex), then right-aligned Type (100px) and
// Size (80px) columns. The window min width keeps both meta columns clear of the
// name, so they always render. Selection and hover are tonal washes, not framed
// boxes.
static void files_draw_table_row(Surface *win, const Rect *r, const FileRow *row, bool selected, bool hovered)
{
    if (!win || !r || !row || r->w <= 0 || r->h <= 0)
        return;
    const int pad = gui_space_1_5();
    int rad = gui_radius_row();
    uint32_t wash = selected ? g_gui_style.accent_soft : (hovered ? gui_hover_wash_color() : 0);
    if (wash)
        gui_fill_rounded_rect(win, r->x, r->y, r->w, r->h, rad, wash);

    int text_y = gui_align_text_y(gui_font_default(), r->y, r->h);
    uint32_t meta_fg = g_gui_style.text_muted;
    int right_pad = gui_space_1_5();
    int icon_size = gui_glyph_std_size();
    int icon_x = r->x + pad;
    int name_x = icon_x + icon_size + gui_space_1();

    char size_buf[32];
    if (row->is_dir)
        size_buf[0] = '\0';
    else
        files_format_size(row->size, size_buf, sizeof(size_buf));

    int size_col_w = gui_scaled_metric(80);
    int type_col_w = gui_scaled_metric(100);
    int size_x = r->x + r->w - right_pad - size_col_w;
    int type_x = size_x - gui_space_1() - type_col_w;

    const char *type_label = row->is_dir
                                 ? "Directory"
                                 : (name_is_image(row->name) ? "Image" : (name_is_audio(row->name) ? "Audio" : "File"));
    int type_w = gui_measure_text(gui_font_default(), type_label);
    int type_align_x = type_x + type_col_w - type_w;
    if (type_align_x < type_x)
        type_align_x = type_x;
    gui_draw_text_clipped(win, gui_font_default(), type_align_x, text_y, type_col_w, type_label, meta_fg, 0);

    if (size_buf[0]) {
        int size_w = gui_measure_text(gui_font_default(), size_buf);
        int size_align_x = size_x + size_col_w - size_w;
        if (size_align_x < size_x)
            size_align_x = size_x;
        gui_draw_text_clipped(win, gui_font_default(), size_align_x, text_y, size_col_w, size_buf, meta_fg, 0);
    }

    GuiGlyphKind glyph =
        row->is_dir ? GUI_GLYPH_FOLDER
                    : (name_is_image(row->name) ? GUI_GLYPH_FILE_IMAGE
                                                : (name_is_audio(row->name) ? GUI_GLYPH_MUSIC : GUI_GLYPH_FILE_TEXT));
    gui_draw_glyph(win, icon_x, r->y + (r->h - icon_size) / 2, icon_size, glyph,
                   selected ? g_gui_style.accent : g_gui_style.text_dim);

    int name_w = type_x - gui_space_1() - name_x;
    if (name_w < 0)
        name_w = 0;
    gui_draw_text_clipped(win, gui_font_default(), name_x, text_y, name_w, row->name, g_gui_style.text, 0);
}

static Rect files_marquee_rect(const AppState *state)
{
    int x1 = state->marquee_anchor_x < state->marquee_current_x ? state->marquee_anchor_x : state->marquee_current_x;
    int y1 = state->marquee_anchor_y < state->marquee_current_y ? state->marquee_anchor_y : state->marquee_current_y;
    int x2 = state->marquee_anchor_x >= state->marquee_current_x ? state->marquee_anchor_x : state->marquee_current_x;
    int y2 = state->marquee_anchor_y >= state->marquee_current_y ? state->marquee_anchor_y : state->marquee_current_y;
    return gui_rect_make(x1, y1, x2 - x1, y2 - y1);
}

static bool files_update_marquee_selection(AppState *state, const LayoutCache *cache)
{
    if (!state || !cache || state->volume_home)
        return false;
    Rect marquee = files_marquee_rect(state);
    int ix, iy, iw, ih;
    if (!gui_intersect_rect(marquee.x, marquee.y, marquee.w, marquee.h, cache->body_viewport.x, cache->body_viewport.y,
                            cache->body_viewport.w, cache->body_viewport.h, &ix, &iy, &iw, &ih)) {
        ix = iy = iw = ih = 0;
    }

    bool changed = false;
    int first_selected = -1;
    int selected_count = 0;
    int count = row_count_of(state);
    if (count > (int)cache->row_rects.size())
        count = (int)cache->row_rects.size();
    for (int i = 0; i < count; i++) {
        const Rect &cell = cache->row_rects[i];
        bool selected =
            iw > 0 && ih > 0 &&
            gui_intersect_rect(ix, iy, iw, ih, cell.x, cell.y, cell.w, cell.h, nullptr, nullptr, nullptr, nullptr);
        if (state->rows[i].selected != selected) {
            state->rows[i].selected = selected;
            changed = true;
        }
        if (selected) {
            if (first_selected < 0)
                first_selected = i;
            selected_count++;
        }
    }
    // A cached rectangle can be stale by one draw after navigation. Never leave
    // selections on rows that were not part of this hit-test pass.
    for (int i = count; i < row_count_of(state); i++) {
        if (state->rows[i].selected) {
            state->rows[i].selected = false;
            changed = true;
        }
    }

    int anchor = state->selected_row;
    if (anchor < 0 || anchor >= row_count_of(state) || !state->rows[anchor].selected)
        anchor = first_selected;
    if (anchor != state->selected_row) {
        state->selected_row = anchor;
        changed = true;
    }
    if (selected_count != state->selected_count) {
        state->selected_count = selected_count;
        changed = true;
    }
    return changed;
}

static void files_draw_marquee(Surface *win, const AppState *state, const LayoutCache *cache)
{
    if (!state->marquee_active || state->volume_home)
        return;
    Rect marquee = files_marquee_rect(state);
    int x, y, w, h;
    if (!gui_intersect_rect(marquee.x, marquee.y, marquee.w, marquee.h, cache->body_viewport.x, cache->body_viewport.y,
                            cache->body_viewport.w, cache->body_viewport.h, &x, &y, &w, &h))
        return;
    gui_fill_rect_blend(win, x, y, w, h, gui_text_selection_color());
    gui_draw_rect(win, x, y, w, h, g_gui_style.accent);
}

static void files_draw_history_button(Surface *win, const Rect &rect, const char *label, bool enabled, bool hovered)
{
    if (gui_rect_is_empty(rect))
        return;
    bool lifted = enabled && hovered;
    gui_fill_rounded_rect(win, rect.x, rect.y, rect.w, rect.h, gui_radius_control(),
                          lifted ? gui_hover_wash_color() : g_gui_style.app_surface_alt);
    gui_draw_rounded_rect(win, rect.x, rect.y, rect.w, rect.h, gui_radius_control(),
                          lifted ? g_gui_style.border_hover : gui_edge_wash_color());
    uint32_t fg = enabled ? (lifted ? g_gui_style.accent : g_gui_style.text_dim) : g_gui_style.text_muted;
    int text_x = gui_align_text_x_center(gui_font_title(), rect.x, rect.w, label);
    int text_y = gui_align_text_y(gui_font_title(), rect.y, rect.h);
    gui_draw_text_clipped(win, gui_font_title(), text_x, text_y, rect.w, label, fg, 0);
}

static int compute_files_content_height(AppState *state, int content_w)
{
    int sidebar_h = 0;
    if (state->show_sidebar) {
        // Headerbar deadzone (traffic lights) + pad + PLACES caption + gap.
        sidebar_h = gui_headerbar_h() + gui_space_1() + gui_line_height() + gui_scaled_metric(4);
        if (state->storage_mode != STORAGE_MODE_OFF)
            sidebar_h += MAX_PLACES * files_nav_pitch() + gui_space_1();
        else
            sidebar_h += files_nav_pitch() + gui_space_1();
        sidebar_h += gui_line_height() + gui_scaled_metric(4); // STORAGE caption
        int visible_vols = 0;
        for (int i = 0; i < state->volume_count; i++) {
            if (is_visible_volume(state->volumes[i]))
                visible_vols++;
        }
        sidebar_h += visible_vols * files_nav_pitch() + gui_space_1();
    }

    int sidebar_w = state->show_sidebar ? files_sidebar_w(state) : 0;
    int main_w = content_w - sidebar_w;

    int main_h = gui_space_1();
    if (state->volume_home) {
        int vols = visible_volume_count(state);
        main_h += (vols > 0 ? vols : 1) * (gui_app_nav_h() + gui_app_row_gap());
    } else if (state->load_failed) {
        main_h += gui_app_nav_h();
    } else if (state->icon_view) {
        int cols = files_icon_grid_cols(main_w);
        int rows = (row_count_of(state) + cols - 1) / cols;
        main_h +=
            rows * files_icon_cell_h() + (rows > 1 ? (rows - 1) * files_icon_grid_gap() : 0) + gui_scaled_metric(32);
    } else {
        main_h += row_count_of(state) * (gui_app_nav_h() + gui_app_row_gap());
    }
    main_h += gui_space_1();

    return sidebar_h > main_h ? sidebar_h : main_h;
}

static void draw_files(App *app, Surface *win, AppState *state, LayoutCache *cache)
{
    (void)app;
    memset(cache->place_rects, 0, sizeof(cache->place_rects));
    memset(cache->volume_rects, 0, sizeof(cache->volume_rects));
    cache->row_rects.clear();
    cache->back_button = {};
    cache->forward_button = {};
    cache->body_viewport = {};
    GuiAppLayout layout = gui_app_begin(win);
    int view_w = layout.outer_w + layout.outer_x * 2;
    int view_h = layout.outer_h + layout.outer_y + gui_app_outer_padding();

    widget_sidebar_splitter_configure(&state->sidebar, view_w, view_h, gui_scaled_metric(440));
    int sidebar_w = state->show_sidebar ? files_sidebar_w(state) : 0;
    // Edge-to-edge split: the sidebar is flush against the window frame and the
    // content column fills the rest — no floating inner panels.
    int main_x = sidebar_w;
    int main_w = view_w - sidebar_w;
    if (main_w < 0)
        main_w = 0;
    // The sticky toolbar IS the unified headerbar band over the content column.
    int toolbar_h = gui_headerbar_h();

    // Client-side scroll: the shared scroll view clamps the offset against this
    // frame's content and owns the wheel/thumb/track input plus the scrollbar
    // overlay. The sidebar and toolbar are drawn afterwards at fixed viewport
    // coordinates, so they stay solid while the content moves underneath.
    Rect body_viewport = gui_rect_make(main_x, toolbar_h, main_w, view_h - toolbar_h);
    cache->body_viewport = body_viewport;
    int wheel_step = gui_scaled_metric(48);
    if (wheel_step < 16)
        wheel_step = 16;
    state->scroll.row_h = wheel_step;
    int body_content_h = compute_files_content_height(state, main_w);
    widget_scroll_view_configure(&state->scroll, body_viewport, main_w, body_content_h + gui_space_1());
    // Keep the rows clear of the scrollbar overlay when the body overflows.
    int sb_reserve = widget_scroll_view_max_y(&state->scroll) > 0 ? gui_scrollbar_w() : 0;
    int content_w = main_w - sb_reserve;
    if (sb_reserve > 0)
        body_content_h = compute_files_content_height(state, content_w);
    widget_scroll_view_configure(&state->scroll, body_viewport, content_w, body_content_h + gui_space_1());
    int scroll_y = state->scroll.scroll_y;

    // 1. Sidebar surface: full visible height, flush left, split from the
    // content column by a single hairline divider.
    if (state->show_sidebar && sidebar_w > 0)
        gui_fill_rect(win, 0, 0, sidebar_w, view_h, g_gui_style.app_surface);

    // 2. Draw scrolling content, translated inside the viewport.
    int list_y = toolbar_h + gui_space_0_5() - scroll_y;
    if (state->volume_home) {
        GuiAppLayout home_layout = layout;
        home_layout.body_rect =
            gui_rect_make(main_x + gui_space_1(), list_y, content_w - gui_space_2(), body_content_h);
        draw_volume_home(win, &home_layout, state, cache, view_h);
    } else if (state->load_failed) {
        gui_app_draw_list_row(win, main_x + gui_space_1(), list_y, content_w - gui_space_2(), gui_app_nav_h(),
                              GUI_GLYPH_WARNING, "Unable to open directory", state->current_path, false, false, true);
    } else if (state->icon_view) {
        int cell_w = files_icon_cell_w();
        int cell_h = files_icon_cell_h();
        int grid_gap = files_icon_grid_gap();
        int cols = files_icon_grid_cols(content_w);
        // Center the grid block inside the content column so the margins on
        // both sides are even instead of crowding the left edge.
        int grid_total_w = cols * cell_w + (cols - 1) * grid_gap;
        int grid_x = main_x + (content_w - grid_total_w) / 2;
        if (grid_x < main_x + gui_scaled_metric(16))
            grid_x = main_x + gui_scaled_metric(16);
        int icon_count = row_count_of(state);
        if (!cache->row_rects.resize(icon_count))
            icon_count = 0;
        for (int i = 0; i < icon_count; i++) {
            int col = i % cols;
            int grid_row = i / cols;
            int cell_y = list_y + grid_row * (cell_h + grid_gap);
            if (cell_y + cell_h <= body_viewport.y || cell_y >= body_viewport.y + body_viewport.h) {
                cache->row_rects[i] = {};
                continue;
            }
            cache->row_rects[i] = gui_rect_make(grid_x + col * (cell_w + grid_gap), cell_y, cell_w, cell_h);
            draw_file_icon_cell(win, state, cache->row_rects[i], i);
        }
    } else {
        int list_count = row_count_of(state);
        if (!cache->row_rects.resize(list_count))
            list_count = 0;
        int row_pitch = gui_app_nav_h() + gui_app_row_gap();
        for (int i = 0; i < list_count; i++) {
            int row_y = list_y + i * row_pitch;
            if (row_y + gui_app_nav_h() <= body_viewport.y || row_y >= body_viewport.y + body_viewport.h) {
                cache->row_rects[i] = {};
                continue;
            }
            cache->row_rects[i] =
                gui_rect_make(main_x + gui_space_1(), row_y, content_w - gui_space_2(), gui_app_nav_h());
            bool hovered = state->have_mouse && state->menu_kind == MENU_NONE && state->dialog_mode == DIALOG_NONE &&
                           widget_contains(cache->row_rects[i], state->mouse_x, state->mouse_y);
            files_draw_table_row(win, &cache->row_rects[i], &state->rows[i], state->rows[i].selected, hovered);
        }
    }

    // 2b. Empty state: a loaded-but-empty directory gets a muted hint row
    // instead of blank space (failure/off states render elsewhere).
    if (row_count_of(state) == 0 && !state->volume_home && !state->load_failed &&
        state->storage_mode != STORAGE_MODE_OFF && state->current_path[0]) {
        Rect empty_rect = gui_rect_make(main_x + gui_space_1(), list_y, content_w - gui_space_2(), gui_app_nav_h());
        gui_app_draw_list_row(win, empty_rect.x, empty_rect.y, empty_rect.w, empty_rect.h, GUI_GLYPH_FOLDER,
                              "Folder is empty", "No items in this location", false, false, true);
    }

    files_draw_marquee(win, state, cache);

    // Scrollbar overlay on the body's right edge (only when the body overflows).
    widget_scroll_view_draw(&state->scroll, win);

    // 3. Sticky sidebar content (the surface itself is already painted).
    if (state->show_sidebar) {
        int pill_inset = gui_scaled_metric(8);
        int item_x = pill_inset;
        int item_w = sidebar_w - pill_inset * 2;
        int caption_x = gui_scaled_metric(10);
        int caption_w = sidebar_w - gui_scaled_metric(20);
        int sy = gui_headerbar_h() + gui_space_1();
        gui_app_draw_section_caption(win, caption_x, sy, caption_w, "Places");
        sy += gui_line_height() + gui_scaled_metric(4);
        if (state->storage_mode != STORAGE_MODE_OFF) {
            for (int i = 0; i < MAX_PLACES; i++) {
                cache->place_rects[i] = gui_rect_make(item_x, sy, item_w, gui_app_nav_h());
                bool active = !state->volume_home && strcmp(state->current_path, k_places[i].path) == 0;
                bool hovered = state->have_mouse && state->menu_kind == MENU_NONE &&
                               state->dialog_mode == DIALOG_NONE &&
                               widget_contains(cache->place_rects[i], state->mouse_x, state->mouse_y);
                gui_app_draw_nav_item(win, cache->place_rects[i].x, cache->place_rects[i].y, cache->place_rects[i].w,
                                      cache->place_rects[i].h, k_place_glyphs[i], k_places[i].label, active, hovered);
                sy += files_nav_pitch();
            }
            sy += gui_space_1();
        } else {
            cache->place_rects[0] = gui_rect_make(item_x, sy, item_w, gui_app_nav_h());
            gui_app_draw_nav_item(win, cache->place_rects[0].x, cache->place_rects[0].y, cache->place_rects[0].w,
                                  cache->place_rects[0].h, GUI_GLYPH_HOME, "Home", false, false);
            sy += files_nav_pitch() + gui_space_1();
        }

        gui_app_draw_section_caption(win, caption_x, sy, caption_w, "Storage");
        sy += gui_line_height() + gui_scaled_metric(4);
        int visible = 0;
        for (int i = 0; i < state->volume_count; i++) {
            if (!is_visible_volume(state->volumes[i]))
                continue;
            cache->volume_rects[visible] = gui_rect_make(item_x, sy, item_w, gui_app_nav_h());
            bool active = !state->volume_home && strcmp(state->current_path, state->volumes[i].mount_path) == 0;
            bool hovered = state->have_mouse && state->menu_kind == MENU_NONE && state->dialog_mode == DIALOG_NONE &&
                           widget_contains(cache->volume_rects[visible], state->mouse_x, state->mouse_y);
            gui_app_draw_nav_item(win, cache->volume_rects[visible].x, cache->volume_rects[visible].y,
                                  cache->volume_rects[visible].w, cache->volume_rects[visible].h, GUI_GLYPH_DRIVE,
                                  state->volumes[i].display_name[0] ? state->volumes[i].display_name
                                                                    : state->volumes[i].mount_path,
                                  active, hovered);
            sy += files_nav_pitch();
            visible++;
        }
    } // show_sidebar

    // 4. Sticky content toolbar: breadcrumb on the left, status + view switcher
    // on the right — one continuous band at the top of the content column.
    {
        gui_fill_rect(win, main_x, 0, main_w, toolbar_h, g_gui_style.app_bg);

        int switch_w = gui_scaled_metric(150);
        int switch_h = gui_app_control_h();
        int switch_x = view_w - switch_w - gui_space_1_5();
        int switch_y = (toolbar_h - switch_h) / 2;
        cache->view_switch = gui_rect_make(switch_x, switch_y, switch_w, switch_h);

        // Without a sidebar the content column starts at the window's left edge
        // under the traffic lights; keep the history controls clear of them.
        int history_x = main_x > 0 ? main_x + gui_space_2() : gui_traffic_lights_w() + gui_space_1();
        int history_w = gui_scaled_metric(28);
        cache->back_button = gui_rect_make(history_x, switch_y, history_w, switch_h);
        cache->forward_button = gui_rect_make(history_x + history_w + gui_space_0_5(), switch_y, history_w, switch_h);
        int text_x = cache->forward_button.x + cache->forward_button.w + gui_space_2();
        bool hover_controls = state->have_mouse && state->menu_kind == MENU_NONE && state->dialog_mode == DIALOG_NONE;
        files_draw_history_button(win, cache->back_button, "<", files_can_go_back(state),
                                  hover_controls &&
                                      widget_contains(cache->back_button, state->mouse_x, state->mouse_y));
        files_draw_history_button(win, cache->forward_button, ">", files_can_go_forward(state),
                                  hover_controls &&
                                      widget_contains(cache->forward_button, state->mouse_x, state->mouse_y));

        // Transient status messages sit right-aligned beside the view switcher
        // and never replace the path bar.
        int status_reserved = 0;
        if (state->status[0]) {
            int status_w = gui_measure_text(gui_font_default(), state->status);
            status_reserved = status_w + gui_space_2();
            int status_y = gui_align_text_y(gui_font_default(), 0, toolbar_h);
            gui_draw_text_clipped(win, gui_font_default(), switch_x - gui_space_1() - status_w, status_y, status_w,
                                  state->status, g_gui_style.text_muted, g_gui_style.app_bg);
        }

        // The path bar (breadcrumb) is always visible.
        char breadcrumb[256];
        files_breadcrumb(state, breadcrumb, sizeof(breadcrumb));
        int bc_y = gui_align_text_y(gui_font_title(), 0, toolbar_h);
        int bc_w = switch_x - gui_space_1() - status_reserved - text_x;
        if (bc_w < 0)
            bc_w = 0;
        gui_draw_text_clipped(win, gui_font_title(), text_x, bc_y, bc_w, breadcrumb, g_gui_style.text,
                              g_gui_style.app_bg);

        const char *view_labels[2] = {"List", "Icons"};
        int switch_hover = -1;
        if (state->have_mouse && state->menu_kind == MENU_NONE && state->dialog_mode == DIALOG_NONE &&
            widget_contains(cache->view_switch, state->mouse_x, state->mouse_y)) {
            int seg_w = cache->view_switch.w / 2;
            switch_hover = (state->mouse_x - cache->view_switch.x) >= seg_w ? 1 : 0;
        }
        gui_app_draw_segmented_choice(win, switch_x, switch_y, switch_w, switch_h, view_labels, 2,
                                      state->icon_view ? 1 : 0, switch_hover);

        // Publish all interactive header controls in one update so the window
        // manager forwards them instead of starting a window drag.
        Rect header_input[4];
        int header_count = 0;
        header_input[header_count++] = cache->back_button;
        header_input[header_count++] = cache->forward_button;
        header_input[header_count++] = cache->view_switch;
        if (state->show_sidebar)
            header_input[header_count++] = state->sidebar.handle;
        gui_window_set_header_input(header_input, header_count);
    }

    if (state->show_sidebar)
        widget_sidebar_splitter_draw(win, &state->sidebar);

    // Keep the titlebar in sync with the location being browsed.
    char location[96];
    files_location_title(state, location, sizeof(location));
    char title[96];
    if (strcmp(location, "Files") == 0)
        snprintf(title, sizeof(title), "Files");
    else
        snprintf(title, sizeof(title), "%s - Files", location);
    if (strcmp(title, state->window_title) != 0) {
        strncpy(state->window_title, title, sizeof(state->window_title) - 1);
        state->window_title[sizeof(state->window_title) - 1] = '\0';
        gui_set_window_title(state->window_title);
    }

    draw_menu(win, state, cache);
    draw_dialog(win, state, cache);
}

static void navigate_up(AppState *state)
{
    if (state->volume_home)
        return;
    app_double_click_reset(&state->click);
    const bool at_user_home = strcmp(state->current_path, USER_HOME_PATH) == 0;
    const bool at_volume_root = state->active_volume >= 0 && state->active_volume < state->volume_count &&
                                strcmp(state->current_path, state->volumes[state->active_volume].mount_path) == 0;
    if (at_user_home || at_volume_root) {
        files_navigate_to(state, true, "");
        return;
    }
    char parent[512];
    path_parent(state->current_path, parent, sizeof(parent));
    if (strcmp(parent, state->current_path) == 0)
        files_navigate_to(state, true, "");
    else
        files_navigate_to(state, false, parent);
}

static void open_in_image_viewer(AppState *state, const FileRow *row)
{
    if (!state || !row)
        return;
    int pid = fork();
    if (pid == 0) {
        execl("/bin/imageviewer.elf", "imageviewer", row->path, static_cast<char *>(nullptr));
        exit(127);
    }
    if (pid < 0) {
        set_status(state, "Launch failed");
        return;
    }
    char msg[sizeof(state->status)];
    snprintf(msg, sizeof(msg), "Opening %s", row->name);
    set_status(state, msg);
}

static void open_in_music_player(AppState *state, const FileRow *row)
{
    if (!state || !row)
        return;
    int pid = fork();
    if (pid == 0) {
        execl("/bin/musicplayer.elf", "musicplayer", row->path, static_cast<char *>(nullptr));
        exit(127);
    }
    if (pid < 0) {
        set_status(state, "Launch failed");
        return;
    }
    char msg[sizeof(state->status)];
    snprintf(msg, sizeof(msg), "Opening %s", row->name);
    set_status(state, msg);
}

static void activate_row(AppState *state, int index)
{
    if (state->volume_home) {
        int volume_index = visible_volume_index_at(state, index);
        if (volume_index >= 0)
            enter_volume(state, volume_index);
        return;
    }
    if (index < 0 || index >= row_count_of(state))
        return;
    files_select_single(state, index);
    if (!state->rows[index].is_dir) {
        if (name_is_image(state->rows[index].name))
            open_in_image_viewer(state, &state->rows[index]);
        else if (name_is_audio(state->rows[index].name))
            open_in_music_player(state, &state->rows[index]);
        app_invalidate_all(state->app);
        return;
    }
    files_navigate_to(state, false, state->rows[index].path);
    app_invalidate_all(state->app);
}

// Rebuild the popup's item list in place; the widget keeps pointing at it.
static int files_popup_build_items(AppState *state)
{
    MenuEntryDef entries[10];
    int count = build_menu_entries(state, entries, 10);
    for (int i = 0; i < count; i++) {
        state->popup_items[i] = entries[i].item;
        state->popup_commands[i] = entries[i].command;
    }
    state->popup_count = count;
    return count;
}

static void open_menu(AppState *state, MenuKind kind, int target_row, int target_volume, int mouse_x, int mouse_y,
                      int canvas_w, int view_y, int view_h)
{
    if (!state)
        return;
    state->menu_kind = kind;
    state->menu_target_row = target_row;
    state->menu_target_volume = target_volume;
    int count = files_popup_build_items(state);
    if (count <= 0) {
        close_menu(state);
        return;
    }

    // widget_popup_open clamps to the canvas width and the visible viewport
    // (not the full content height), so the menu never opens below the fold.
    widget_popup_open(&state->popup, state->popup_items, count, mouse_x, mouse_y, canvas_w, view_y, view_h,
                      gui_scaled_metric(170));
    app_invalidate_all(state->app);
}

static void execute_menu_command(AppState *state, MenuCommand command)
{
    if (!state || command == CMD_NONE)
        return;

    if (command == CMD_OPEN) {
        if (state->menu_kind == MENU_VOLUME) {
            enter_volume(state, state->menu_target_volume);
        } else if (state->menu_kind == MENU_ENTRY) {
            activate_row(state, state->menu_target_row);
        }
        return;
    }

    if (command == CMD_REFRESH) {
        refresh_volumes(state);
        select_default_location(state, false);
        if (!state->volume_home)
            load_directory(state);
        app_invalidate_all(state->app);
        return;
    }

    if (command == CMD_UP) {
        navigate_up(state);
        return;
    }

    if (command == CMD_NEW_FOLDER) {
        open_dialog(state, DIALOG_NEW_FOLDER, "New Folder", "");
        return;
    }

    if (state->menu_target_row < 0 || state->menu_target_row >= row_count_of(state))
        return;
    if (command != CMD_OPEN && (state->selected_count != 1 || !state->rows[state->menu_target_row].selected))
        return;
    state->selected_row = state->menu_target_row;

    if (command == CMD_RENAME) {
        open_dialog(state, DIALOG_RENAME, "Rename", state->rows[state->selected_row].name);
        return;
    }

    if (command == CMD_DELETE) {
        char err[160] = {};
        if (delete_selected(&state->rows[state->selected_row], err, sizeof(err))) {
            set_status(state, "Item deleted");
            load_directory(state);
        } else {
            set_status(state, err[0] ? err : "Delete failed");
        }
        app_invalidate_all(state->app);
        return;
    }

    if (command == CMD_COPY) {
        open_dialog(state, DIALOG_COPY, "Copy To", state->rows[state->selected_row].name);
        return;
    }

    if (command == CMD_MOVE) {
        open_dialog(state, DIALOG_MOVE, "Move To", state->rows[state->selected_row].name);
    }
}

static bool files_has_selection(const AppState *state)
{
    return !state->volume_home && state->selected_count == 1 && state->selected_row >= 0 &&
           state->selected_row < row_count_of(state) && state->rows[state->selected_row].selected;
}

static void files_publish_menus(AppState *state)
{
    MenuModel model;
    gui_menu_model_reset(&model);
    bool writable = storage_is_writable(state);
    bool has_sel = files_has_selection(state);
    bool in_dir = !state->volume_home;

    int file = gui_menu_model_add_menu(&model, "File");
    gui_menu_model_add_item(&model, file, "New Folder...", FILES_MENU_NEW_FOLDER,
                            writable && in_dir ? 0 : MENU_FLAG_DISABLED, "Ctrl+N");
    gui_menu_model_add_separator(&model, file);
    gui_menu_model_add_item(&model, file, "Rename...", FILES_MENU_RENAME, has_sel && writable ? 0 : MENU_FLAG_DISABLED,
                            nullptr);
    gui_menu_model_add_item(&model, file, "Delete", FILES_MENU_DELETE, has_sel && writable ? 0 : MENU_FLAG_DISABLED,
                            nullptr);

    int edit = app_menus_add_edit(&model, APP_EDIT_CUT | APP_EDIT_COPY | APP_EDIT_PASTE,
                                  (has_sel && writable ? APP_EDIT_CUT : 0) | (has_sel ? APP_EDIT_COPY : 0) |
                                      (writable && in_dir ? APP_EDIT_PASTE : 0));
    (void)edit;

    int view = gui_menu_model_add_menu(&model, "View");
    gui_menu_model_add_item(&model, view, "Show Sidebar", FILES_MENU_TOGGLE_SIDEBAR,
                            state->show_sidebar ? MENU_FLAG_CHECKED : 0, nullptr);
    gui_menu_model_add_item(&model, view, "Show as Icons", FILES_MENU_TOGGLE_VIEW,
                            state->icon_view ? MENU_FLAG_CHECKED : 0, nullptr);
    gui_menu_model_add_separator(&model, view);
    gui_menu_model_add_item(&model, view, "Refresh", FILES_MENU_REFRESH, 0, nullptr);

    int go = gui_menu_model_add_menu(&model, "Go");
    gui_menu_model_add_item(&model, go, "Up", FILES_MENU_UP, in_dir ? 0 : MENU_FLAG_DISABLED, nullptr);
    gui_menu_model_add_separator(&model, go);
    for (int i = 0; i < MAX_PLACES; i++) {
        bool checked = in_dir && path_equals(state->current_path, k_places[i].path);
        gui_menu_model_add_item(&model, go, k_places[i].label, FILES_MENU_GO_PLACE + (uint32_t)i,
                                checked ? MENU_FLAG_CHECKED : 0, nullptr);
    }
    int vol_count = visible_volume_count(state);
    if (vol_count > 0) {
        gui_menu_model_add_separator(&model, go);
        for (int i = 0; i < vol_count && i < 8; i++) {
            int vi = visible_volume_index_at(state, i);
            if (vi < 0)
                continue;
            bool checked = state->active_volume == vi;
            gui_menu_model_add_item(&model, go, state->volumes[vi].display_name, FILES_MENU_GO_VOLUME + (uint32_t)i,
                                    checked ? MENU_FLAG_CHECKED : 0, nullptr);
        }
    }

    app_menus_add_help(&model, FILES_MENU_HELP);

    gui_menu_publish(&model);
}

static bool files_clipboard_path(const char *prefix, char *out, size_t out_size)
{
    char clip[640];
    size_t len = 0;
    if (!gui_clipboard_paste(clip, sizeof(clip), &len))
        return false;
    size_t plen = strlen(prefix);
    if (len < plen + 1 || strncmp(clip, prefix, plen) != 0)
        return false;
    strncpy(out, clip + plen, out_size - 1);
    out[out_size - 1] = '\0';
    return true;
}

static void files_cut_or_copy(AppState *state, bool cut)
{
    if (!files_has_selection(state))
        return;
    const FileRow &row = state->rows[state->selected_row];
    char text[600];
    snprintf(text, sizeof(text), "%s:%s", cut ? "cut" : "copy", row.path);
    if (gui_clipboard_copy(text, strlen(text))) {
        char msg[300];
        snprintf(msg, sizeof(msg), "%s %s", cut ? "Cut" : "Copied", row.name);
        set_status(state, msg);
    } else {
        set_status(state, "Clipboard unavailable");
    }
}

static void files_paste(AppState *state)
{
    if (state->volume_home || !storage_is_writable(state))
        return;
    char src[512];
    bool cut;
    if (files_clipboard_path("cut:", src, sizeof(src)))
        cut = true;
    else if (files_clipboard_path("copy:", src, sizeof(src)))
        cut = false;
    else {
        set_status(state, "Clipboard has no file");
        return;
    }
    const char *base = strrchr(src, '/');
    base = base ? base + 1 : src;
    if (!base[0] || !validate_simple_name(base)) {
        set_status(state, "Clipboard has no file");
        return;
    }
    if (path_is_within(state->current_path, src)) {
        set_status(state, "Cannot paste a folder into itself");
        return;
    }
    struct stat st = {};
    if (stat(src, &st) != 0) {
        set_status(state, "Clipboard item no longer exists");
        return;
    }
    FileRow row = {};
    strncpy(row.path, src, sizeof(row.path) - 1);
    row.is_dir = S_ISDIR(st.st_mode);
    char dst[512];
    path_join(state->current_path, base, dst, sizeof(dst));
    char err[160] = {};
    bool ok;
    if (cut)
        ok = move_entry(&row, dst, err, sizeof(err));
    else if (row.is_dir)
        ok = copy_directory_tree(row.path, dst, 0, err, sizeof(err));
    else
        ok = copy_file_stream(row.path, dst, err, sizeof(err));
    if (ok) {
        set_status(state, cut ? "Move complete" : "Copy complete");
        load_directory(state);
    } else {
        set_status(state, err[0] ? err : "Paste failed");
    }
}

static void files_handle_menu_command(AppState *state, uint32_t cmd)
{
    if (!state || cmd == 0)
        return;
    bool writable = storage_is_writable(state);
    bool has_sel = files_has_selection(state);

    if (cmd == FILES_MENU_NEW_FOLDER) {
        if (writable && !state->volume_home)
            open_dialog(state, DIALOG_NEW_FOLDER, "New Folder", "");
        return;
    }
    if (cmd == FILES_MENU_RENAME) {
        if (has_sel && writable)
            open_dialog(state, DIALOG_RENAME, "Rename", state->rows[state->selected_row].name);
        return;
    }
    if (cmd == FILES_MENU_DELETE) {
        if (!has_sel || !writable)
            return;
        char err[160] = {};
        if (delete_selected(&state->rows[state->selected_row], err, sizeof(err))) {
            set_status(state, "Item deleted");
            load_directory(state);
        } else {
            set_status(state, err[0] ? err : "Delete failed");
        }
        return;
    }
    if (cmd == APP_CMD_CUT) {
        if (has_sel && writable)
            files_cut_or_copy(state, true);
        return;
    }
    if (cmd == APP_CMD_COPY) {
        if (has_sel)
            files_cut_or_copy(state, false);
        return;
    }
    if (cmd == APP_CMD_PASTE) {
        files_paste(state);
        return;
    }
    if (cmd == FILES_MENU_REFRESH) {
        refresh_volumes(state);
        select_default_location(state, false);
        if (!state->volume_home)
            load_directory(state);
        return;
    }
    if (cmd == FILES_MENU_TOGGLE_SIDEBAR) {
        state->show_sidebar = !state->show_sidebar;
        app_setting_save_int("files_sidebar", state->show_sidebar ? 1 : 0);
        app_invalidate_all(state->app);
        return;
    }
    if (cmd == FILES_MENU_TOGGLE_VIEW) {
        state->icon_view = !state->icon_view;
        app_setting_save_int("files_view_mode", state->icon_view ? 1 : 0);
        app_invalidate_all(state->app);
        return;
    }
    if (cmd == FILES_MENU_UP) {
        if (!state->volume_home)
            navigate_up(state);
        return;
    }
    if (cmd >= FILES_MENU_GO_PLACE && cmd < FILES_MENU_GO_VOLUME) {
        int index = (int)(cmd - FILES_MENU_GO_PLACE);
        if (index >= 0 && index < MAX_PLACES)
            activate_place(state, index);
        return;
    }
    if (cmd >= FILES_MENU_GO_VOLUME && cmd < FILES_MENU_HELP) {
        int index = visible_volume_index_at(state, (int)(cmd - FILES_MENU_GO_VOLUME));
        if (index >= 0)
            enter_volume(state, index);
        return;
    }
    if (cmd == FILES_MENU_HELP) {
        open_dialog(state, DIALOG_HELP, "Files Help", "");
        return;
    }
}

struct FilesApp
{
    AppState state;
    LayoutCache cache;
};

static void files_draw(App *app, Surface *canvas)
{
    FilesApp *st = (FilesApp *)app_user(app);
    draw_files(app, canvas, &st->state, &st->cache);
}

static void files_menus(App *app)
{
    FilesApp *st = (FilesApp *)app_user(app);
    files_publish_menus(&st->state);
}

static void files_menu(App *app, uint32_t cmd)
{
    FilesApp *st = (FilesApp *)app_user(app);
    files_handle_menu_command(&st->state, cmd);
    // Menubar commands mutate state (dialogs, delete, refresh, clipboard,
    // status) outside the mouse paths that invalidate themselves.
    app_invalidate_all(app);
}

static void files_idle(App *app)
{
    FilesApp *st = (FilesApp *)app_user(app);
    AppState *state = &st->state;

    if (gui_storage_mode() != state->storage_mode) {
        refresh_volumes(state);
        select_default_location(state, false);
        app_invalidate_all(state->app);
    }

    // The menubar model tracks selection, view toggles and mounted volumes;
    // keep it fresh while this window owns the focus.
    if (app_is_active(app))
        files_publish_menus(state);
}

static void files_dialog_event(FilesApp *st, const Event *ev)
{
    AppState *state = &st->state;
    int rc = widget_dialog_event(&state->dialog, ev);
    int action = rc & (WIDGET_DIALOG_CONFIRM | WIDGET_DIALOG_CANCEL | WIDGET_DIALOG_DISMISS);
    if (action == WIDGET_DIALOG_CONFIRM)
        confirm_dialog(state);
    else if (action == WIDGET_DIALOG_CANCEL || action == WIDGET_DIALOG_DISMISS)
        close_dialog(state);
    if (rc)
        app_invalidate_all(state->app);
}

// Signature of the interactive region under the pointer. All hover washes in
// the file view are derived at draw time from the pointer position, so a move
// that keeps this signature unchanged cannot change any pixel.
static int files_hover_region(const AppState *state, const LayoutCache *cache)
{
    if (!state->have_mouse)
        return -1;
    if (widget_contains(cache->back_button, state->mouse_x, state->mouse_y))
        return 0x50000;
    if (widget_contains(cache->forward_button, state->mouse_x, state->mouse_y))
        return 0x50001;
    if (state->show_sidebar && widget_contains(state->sidebar.handle, state->mouse_x, state->mouse_y))
        return 0x50002;
    if (!gui_rect_is_empty(cache->view_switch) && widget_contains(cache->view_switch, state->mouse_x, state->mouse_y))
        return 0x40000 + (state->mouse_x >= cache->view_switch.x + cache->view_switch.w / 2 ? 1 : 0);
    for (int i = 0; i < MAX_PLACES; i++) {
        if (gui_rect_is_empty(cache->place_rects[i]))
            continue;
        if (widget_contains(cache->place_rects[i], state->mouse_x, state->mouse_y))
            return 0x10000 + i;
    }
    for (int i = 0; i < MAX_VOLUMES; i++) {
        if (gui_rect_is_empty(cache->volume_rects[i]))
            continue;
        if (widget_contains(cache->volume_rects[i], state->mouse_x, state->mouse_y))
            return 0x20000 + i;
    }
    if (!widget_contains(cache->body_viewport, state->mouse_x, state->mouse_y))
        return 0x30000;
    int rows = (int)cache->row_rects.size();
    if (rows > 0x10000)
        rows = 0x10000;
    for (int i = 0; i < rows; i++) {
        if (widget_contains(cache->row_rects[i], state->mouse_x, state->mouse_y))
            return i;
    }
    return 0x30000;
}

// Damage only the scrolling body below the toolbar. The sidebar and toolbar
// are viewport chrome: they do not move when the list scrolls, so repainting
// them (and copying them to the compositor) would be pure waste.
static void files_invalidate_body(App *app, const AppState *state)
{
    int view_w = app_view_w(app);
    int view_h = app_view_h(app);
    int sidebar_w = (state->show_sidebar && view_w >= 0) ? files_sidebar_w(state) : 0;
    int toolbar_h = gui_headerbar_h();
    int body_w = view_w - sidebar_w;
    int body_h = view_h - toolbar_h;
    if (body_w > 0 && body_h > 0)
        app_invalidate(app, sidebar_w, toolbar_h, body_w, body_h);
}

static void files_event(App *app, const Event *ev)
{
    FilesApp *st = (FilesApp *)app_user(app);
    AppState *state = &st->state;
    LayoutCache *cache = &st->cache;
    Surface *win = app_canvas(app);

    switch (ev->type) {
        case EVT_WINDOW_RESIZE:
            if (state->menu_kind != MENU_NONE && state->popup.open) {
                // The popup was clamped to the old canvas. Re-clamp before the
                // full resize redraw so its backdrop and contents use the same
                // in-bounds rectangle instead of clipping stale old-position
                // material back into the new window.
                const int max_x = app_view_w(app) - state->popup.w - gui_space_1();
                const int max_y = app_view_h(app) - state->popup.h - gui_space_1();
                if (state->popup.x > max_x)
                    state->popup.x = max_x;
                if (state->popup.y > max_y)
                    state->popup.y = max_y;
                if (state->popup.x < 0)
                    state->popup.x = 0;
                if (state->popup.y < 0)
                    state->popup.y = 0;
                state->popup.hovered = -1;
            }
            break;

        case EVT_UNFOCUS:
            if (state->menu_kind != MENU_NONE)
                close_menu(state);
            widget_scroll_view_event(&state->scroll, ev);
            widget_sidebar_splitter_event(&state->sidebar, ev);
            state->marquee_active = false;
            state->have_mouse = false;
            state->hover_region = -1;
            app_invalidate_all(state->app);
            break;

        case EVT_MOUSE_LEAVE:
            widget_scroll_view_event(&state->scroll, ev);
            widget_sidebar_splitter_event(&state->sidebar, ev);
            if (state->menu_kind != MENU_NONE)
                widget_popup_event(&state->popup, ev);
            state->marquee_active = false;
            state->have_mouse = false;
            state->hover_region = -1;
            app_invalidate_all(state->app);
            break;

        case EVT_MOUSE_SCROLL: {
            // Menus and dialogs own the wheel while they are open.
            if (state->dialog_mode != DIALOG_NONE || state->menu_kind != MENU_NONE || state->marquee_active ||
                state->sidebar.dragging)
                break;
            // Client-owned scrolling: the shared scroll view moves the body and
            // we repaint only the viewport. The sidebar and toolbar are viewport
            // chrome and never move, so they stay solid under the pointer.
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                files_invalidate_body(app, state);
            }
            break;
        }

        case EVT_MOUSE_MOVE: {
            state->mouse_x = ev->mouse.x;
            state->mouse_y = ev->mouse.y;
            state->have_mouse = true;
            if (state->dialog_mode != DIALOG_NONE) {
                // Field hover and selection-drag extension live in the dialog.
                files_dialog_event(st, ev);
                break;
            }
            if (state->menu_kind != MENU_NONE) {
                if (widget_popup_event(&state->popup, ev) == WIDGET_POPUP_HOVERED)
                    app_invalidate_hover(state->app);
                break;
            }
            if (state->marquee_active) {
                state->marquee_current_x = ev->mouse.x;
                state->marquee_current_y = ev->mouse.y;
                files_update_marquee_selection(state, cache);
                files_invalidate_body(app, state);
                break;
            }
            if (state->show_sidebar) {
                int splitter_rc = widget_sidebar_splitter_event(&state->sidebar, ev);
                if (splitter_rc & WIDGET_CHANGED)
                    app_invalidate_all(state->app);
                if (state->sidebar.dragging)
                    break;
            }
            // Scrollbar thumb drag / hover.
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                files_invalidate_body(app, state);
            }
            // Repaint only when the hovered region actually changed: the
            // hover washes are position-derived, so moves within one region
            // are visually identical and a full-content repaint is waste.
            int region = files_hover_region(state, cache);
            if (region != state->hover_region) {
                state->hover_region = region;
                app_invalidate_all(state->app);
            }
            break;
        }

        case EVT_MOUSE_UP: {
            if (ev->mouse.button != 1)
                break;
            if (state->marquee_active) {
                state->mouse_x = state->marquee_current_x = ev->mouse.x;
                state->mouse_y = state->marquee_current_y = ev->mouse.y;
                files_update_marquee_selection(state, cache);
                state->marquee_active = false;
                files_invalidate_body(app, state);
                break;
            }
            if (state->sidebar.dragging) {
                int splitter_rc = widget_sidebar_splitter_event(&state->sidebar, ev);
                if (splitter_rc & WIDGET_CLICKED)
                    app_setting_save_int("files_sidebar_width", state->sidebar.width);
                app_invalidate_all(state->app);
                break;
            }
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                files_invalidate_body(app, state);
            }
            if (state->dialog_mode != DIALOG_NONE) {
                files_dialog_event(st, ev);
                break;
            }
            break;
        }

        case EVT_MOUSE_DOWN: {
            if (ev->mouse.button == 1) {
                state->mouse_x = ev->mouse.x;
                state->mouse_y = ev->mouse.y;
                state->have_mouse = true;

                if (state->dialog_mode != DIALOG_NONE) {
                    files_dialog_event(st, ev);
                    break;
                }

                if (state->menu_kind != MENU_NONE) {
                    int rc = widget_popup_event(&state->popup, ev);
                    if (rc >= 0) {
                        MenuCommand command = state->popup_commands[rc];
                        // Execute before closing: the command dispatches on
                        // menu_kind/menu_target_row, which close_menu resets.
                        execute_menu_command(state, command);
                        close_menu(state);
                    } else if (rc == WIDGET_POPUP_DISMISSED) {
                        close_menu(state);
                    }
                    break;
                }

                if (state->show_sidebar) {
                    int splitter_rc = widget_sidebar_splitter_event(&state->sidebar, ev);
                    if (splitter_rc & WIDGET_CHANGED)
                        app_invalidate_all(state->app);
                    if (state->sidebar.dragging)
                        break;
                }

                if (widget_contains(cache->back_button, ev->mouse.x, ev->mouse.y)) {
                    if (files_can_go_back(state))
                        files_navigate_history(state, -1);
                    break;
                }
                if (widget_contains(cache->forward_button, ev->mouse.x, ev->mouse.y)) {
                    if (files_can_go_forward(state))
                        files_navigate_history(state, 1);
                    break;
                }

                // Scrollbar thumb grab / track page-jump takes priority over
                // content clicks; off the scrollbar the widget reports nothing.
                if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                    files_invalidate_body(app, state);
                    break;
                }

                // Header view switcher (List | Icons).
                if (!gui_rect_is_empty(cache->view_switch) &&
                    widget_contains(cache->view_switch, ev->mouse.x, ev->mouse.y)) {
                    bool want_icons = ev->mouse.x >= cache->view_switch.x + cache->view_switch.w / 2;
                    if (want_icons != state->icon_view) {
                        state->icon_view = want_icons;
                        app_setting_save_int("files_view_mode", state->icon_view ? 1 : 0);
                        app_invalidate_all(state->app);
                    }
                    break;
                }

                bool handled_left_click = false;
                for (int i = 0; i < MAX_PLACES; i++) {
                    if (gui_rect_is_empty(cache->place_rects[i]))
                        continue;
                    if (widget_contains(cache->place_rects[i], ev->mouse.x, ev->mouse.y)) {
                        activate_place(state, i);
                        handled_left_click = true;
                        break;
                    }
                }
                if (handled_left_click)
                    break;

                int sidebar_volume_count = visible_volume_count(state);
                for (int i = 0; i < sidebar_volume_count; i++) {
                    if (widget_contains(cache->volume_rects[i], ev->mouse.x, ev->mouse.y)) {
                        int volume_index = visible_volume_index_at(state, i);
                        if (volume_index >= 0)
                            enter_volume(state, volume_index);
                        handled_left_click = true;
                        break;
                    }
                }
                if (handled_left_click)
                    break;

                int row_count = state->volume_home ? visible_volume_count(state) : row_count_of(state);
                // The rect Vec still reflects the last draw; state->rows may
                // have grown inside this same event batch (a directory load),
                // so never index past the cached geometry.
                if (row_count > (int)cache->row_rects.size())
                    row_count = (int)cache->row_rects.size();
                for (int i = 0; i < row_count; i++) {
                    if (!widget_contains(cache->row_rects[i], ev->mouse.x, ev->mouse.y))
                        continue;
                    handled_left_click = true;
                    uint64_t now = get_ticks();
                    bool double_click = app_double_click(&state->click, i, now, 400);
                    if (state->volume_home) {
                        state->selected_volume_row = i;
                        app_invalidate_all(state->app);
                        if (double_click)
                            activate_row(state, i);
                    } else {
                        files_select_single(state, i);
                        if (double_click)
                            activate_row(state, i);
                        app_invalidate_all(state->app);
                    }
                    break;
                }
                if (!handled_left_click && !state->volume_home && !state->load_failed &&
                    widget_contains(cache->body_viewport, ev->mouse.x, ev->mouse.y)) {
                    files_clear_selection(state);
                    state->marquee_active = true;
                    state->marquee_anchor_x = state->marquee_current_x = ev->mouse.x;
                    state->marquee_anchor_y = state->marquee_current_y = ev->mouse.y;
                    files_update_marquee_selection(state, cache);
                    app_invalidate_all(state->app);
                }
            } else if (ev->mouse.button == 2) {
                if (state->dialog_mode != DIALOG_NONE)
                    break;

                // Popups are clamped to the viewport, which is now exactly the
                // client canvas.
                int view_y = 0;
                int view_h = app_view_h(app);

                int sidebar_volume_count = visible_volume_count(state);
                bool opened = false;
                for (int i = 0; i < sidebar_volume_count && !opened; i++) {
                    if (!widget_contains(cache->volume_rects[i], ev->mouse.x, ev->mouse.y))
                        continue;
                    int volume_index = visible_volume_index_at(state, i);
                    open_menu(state, MENU_VOLUME, -1, volume_index, ev->mouse.x, ev->mouse.y, (int)win->width, view_y,
                              view_h);
                    opened = true;
                }

                if (!opened && !state->volume_home) {
                    int hit_count = row_count_of(state);
                    if (hit_count > (int)cache->row_rects.size())
                        hit_count = (int)cache->row_rects.size();
                    for (int i = 0; i < hit_count && !opened; i++) {
                        if (!widget_contains(cache->row_rects[i], ev->mouse.x, ev->mouse.y))
                            continue;
                        if (!state->rows[i].selected)
                            files_select_single(state, i);
                        else
                            state->selected_row = i;
                        open_menu(state, MENU_ENTRY, i, -1, ev->mouse.x, ev->mouse.y, (int)win->width, view_y, view_h);
                        opened = true;
                    }
                } else if (!opened && state->volume_home) {
                    int hit_count = visible_volume_count(state);
                    if (hit_count > (int)cache->row_rects.size())
                        hit_count = (int)cache->row_rects.size();
                    for (int i = 0; i < hit_count && !opened; i++) {
                        if (!widget_contains(cache->row_rects[i], ev->mouse.x, ev->mouse.y))
                            continue;
                        int volume_index = visible_volume_index_at(state, i);
                        open_menu(state, MENU_VOLUME, -1, volume_index, ev->mouse.x, ev->mouse.y, (int)win->width,
                                  view_y, view_h);
                        opened = true;
                    }
                }

                if (!opened)
                    open_menu(state, MENU_BACKGROUND, -1, -1, ev->mouse.x, ev->mouse.y, (int)win->width, view_y,
                              view_h);
                app_invalidate_all(state->app);
            }
            break;
        }

        case EVT_KEY_DOWN: {
            if (state->menu_kind != MENU_NONE)
                close_menu(state);
            if (state->dialog_mode == DIALOG_NONE && ev->key.c > 0 && ev->key.c < 32) {
                bool handled = true;
                if (ev->key.c == 14) { // Ctrl+N
                    files_handle_menu_command(state, FILES_MENU_NEW_FOLDER);
                } else {
                    uint32_t shortcut = app_edit_shortcut(ev);
                    if (shortcut == APP_CMD_CUT || shortcut == APP_CMD_COPY || shortcut == APP_CMD_PASTE)
                        files_handle_menu_command(state, shortcut);
                    else
                        handled = false;
                }
                if (handled) {
                    app_invalidate_all(state->app);
                    break;
                }
            }
            if (state->dialog_mode != DIALOG_NONE) {
                files_dialog_event(st, ev);
                break;
            }
            if (ev->key.c == '\n' || ev->key.c == '\r') {
                if (state->volume_home) {
                    if (state->selected_volume_row >= 0)
                        activate_row(state, state->selected_volume_row);
                } else if (state->selected_row >= 0) {
                    activate_row(state, state->selected_row);
                }
            } else if (ev->key.c == 8 || ev->key.c == 127) {
                navigate_up(state);
            } else {
                uint8_t key = (uint8_t)ev->key.c;
                int row_count = state->volume_home ? visible_volume_count(state) : row_count_of(state);
                int selection = state->volume_home ? state->selected_volume_row : state->selected_row;
                if (key == KEY_UP_ARROW || key == KEY_DOWN_ARROW) {
                    if (row_count > 0) {
                        int next = key == KEY_UP_ARROW ? ((selection <= 0) ? row_count - 1 : selection - 1)
                                                       : ((selection >= row_count - 1) ? 0 : selection + 1);
                        if (state->volume_home)
                            state->selected_volume_row = next;
                        else
                            files_select_single(state, next);
                        app_invalidate_all(state->app);
                    }
                } else if (key == KEY_LEFT_ARROW) { // Left = navigate up
                    navigate_up(state);
                } else if (key == KEY_RIGHT_ARROW) { // Right = open selection
                    if (state->volume_home) {
                        if (state->selected_volume_row >= 0)
                            activate_row(state, state->selected_volume_row);
                    } else if (state->selected_row >= 0) {
                        activate_row(state, state->selected_row);
                    }
                }
            }
            break;
        }

        default:
            break;
    }
}

// Registry-backed seeding runs once the window exists: volume list, storage
// mode and the default location all read the shared registry.
static void files_init(App *app)
{
    FilesApp *st = (FilesApp *)app_user(app);
    AppState *state = &st->state;
    state->app = app;
    refresh_volumes(state);
    select_default_location(state, true);
    files_history_reset(state);
}

extern "C" int main()
{
    static FilesApp st = {};
    AppState *state = &st.state;

    state->active_volume = -1;
    state->selected_row = -1;
    app_double_click_reset(&state->click);
    state->menu_target_row = -1;
    state->menu_target_volume = -1;
    state->volume_home = true;
    state->mouse_x = -1;
    state->mouse_y = -1;
    state->have_mouse = false;
    state->selected_volume_row = -1;
    state->window_title[0] = '\0';
    state->hover_region = -1; // 0 is a valid region key (first row)
    state->show_sidebar = app_setting_load_int("files_sidebar", 1) != 0;
    state->icon_view = app_setting_load_int("files_view_mode", 1) != 0;
    state->sidebar.width = app_setting_load_int("files_sidebar_width", gui_scaled_metric(200));

    AppConfig config = {};
    config.title = "Files";
    config.width = gui_scaled_metric(920);
    config.height = gui_scaled_metric(560);
    // The min width keeps the sidebar plus both list meta columns (Type/Size)
    // clear of the name, so list rows never need to drop columns.
    config.min_width = gui_scaled_metric(640);
    config.min_height = gui_scaled_metric(420);
    config.flags = WIN_FLAG_RESIZABLE;
    config.idle_ms = 35;
    config.on_init = files_init;
    config.on_draw = files_draw;
    config.on_event = files_event;
    config.on_menu = files_menu;
    config.on_menus = files_menus;
    config.on_idle = files_idle;

    int code = app_run(&config, &st);
    clear_thumbs(state);
    return code;
}
