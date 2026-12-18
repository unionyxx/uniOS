#include "wm_desktop.h"

#include <sys/stat.h>

#include "../libc/dir.h"
#include "wm_damage.h"
#include "wm_metrics.h"
#include "wm_present.h"
#include "wm_render.h"

static constexpr char DESKTOP_PATH[] = "/Users/root/Desktop";
static constexpr int DESKTOP_MAX_ITEMS = 64;
static constexpr int DESKTOP_MAX_SCANNED_ITEMS = 512;
static constexpr int DESKTOP_NAME_CAP = 256;
static constexpr int DESKTOP_PATH_CAP = 288;
static constexpr int DESKTOP_ICON_SIZE = 48;

enum DesktopIconKind
{
    DESKTOP_ICON_FOLDER = 0,
    DESKTOP_ICON_FILE,
    DESKTOP_ICON_IMAGE,
    DESKTOP_ICON_AUDIO,
    DESKTOP_ICON_COUNT,
};

struct DesktopItem
{
    char name[DESKTOP_NAME_CAP];
    char path[DESKTOP_PATH_CAP];
    DirtyRect bounds;
    DirtyRect icon_bounds;
    DirtyRect label_bounds;
    uint8_t icon_kind;
};

struct DesktopPointerState
{
    bool captured;
    bool rubber_band;
    int pressed_item;
    int anchor_x;
    int anchor_y;
    DirtyRect band;
};

static bool g_desktop_initialized = false;
static DesktopItem g_desktop_items[DESKTOP_MAX_ITEMS] = {};
static int g_desktop_item_count = 0;
static char g_desktop_selected_paths[DESKTOP_MAX_ITEMS][DESKTOP_PATH_CAP] = {};
static int g_desktop_selected_count = 0;
static DesktopPointerState g_desktop_pointer = {};
static Surface g_desktop_icons[DESKTOP_ICON_COUNT] = {};
static bool g_desktop_icons_attempted = false;
static int g_desktop_icon_scale = 0;

static void mark_desktop_damage(const DirtyRect &rect)
{
    if (rect.w <= 0 || rect.h <= 0)
        return;
    enqueue_damage_rect(rect.x, rect.y, rect.w, rect.h);
    capture_shell_backdrop_for_rect(rect, gui_registry());
}

static void mark_all_desktop_items_damage()
{
    for (int i = 0; i < g_desktop_item_count; i++)
        mark_desktop_damage(g_desktop_items[i].bounds);
}

static bool desktop_path_selected(const char *path)
{
    if (!path)
        return false;
    for (int i = 0; i < g_desktop_selected_count; i++)
        if (strcmp(g_desktop_selected_paths[i], path) == 0)
            return true;
    return false;
}

static void set_only_desktop_item_selected(int selected_item)
{
    bool next[DESKTOP_MAX_ITEMS] = {};
    bool changed = false;
    for (int i = 0; i < g_desktop_item_count; i++) {
        next[i] = i == selected_item;
        if (next[i] != desktop_path_selected(g_desktop_items[i].path))
            changed = true;
    }
    int wanted_count = selected_item >= 0 && selected_item < g_desktop_item_count ? 1 : 0;
    if (!changed && g_desktop_selected_count == wanted_count)
        return;

    for (int i = 0; i < g_desktop_item_count; i++) {
        bool was_selected = desktop_path_selected(g_desktop_items[i].path);
        if (was_selected != next[i])
            mark_desktop_damage(g_desktop_items[i].bounds);
    }

    g_desktop_selected_count = 0;
    if (selected_item >= 0 && selected_item < g_desktop_item_count) {
        strncpy(g_desktop_selected_paths[0], g_desktop_items[selected_item].path, DESKTOP_PATH_CAP - 1);
        g_desktop_selected_paths[0][DESKTOP_PATH_CAP - 1] = '\0';
        g_desktop_selected_count = 1;
    }
}

static void set_desktop_selection_from_rect(const DirtyRect &rect)
{
    bool next[DESKTOP_MAX_ITEMS] = {};
    bool changed = false;
    for (int i = 0; i < g_desktop_item_count; i++) {
        next[i] = rect_intersection(rect, g_desktop_items[i].bounds, nullptr);
        bool was_selected = desktop_path_selected(g_desktop_items[i].path);
        if (next[i] != was_selected) {
            changed = true;
            mark_desktop_damage(g_desktop_items[i].bounds);
        }
    }
    if (!changed)
        return;

    g_desktop_selected_count = 0;
    for (int i = 0; i < g_desktop_item_count; i++) {
        if (!next[i])
            continue;
        strncpy(g_desktop_selected_paths[g_desktop_selected_count], g_desktop_items[i].path, DESKTOP_PATH_CAP - 1);
        g_desktop_selected_paths[g_desktop_selected_count][DESKTOP_PATH_CAP - 1] = '\0';
        g_desktop_selected_count++;
    }
}

static char ascii_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

static int desktop_name_compare(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] && b[i]) {
        unsigned char ac = static_cast<unsigned char>(ascii_lower(a[i]));
        unsigned char bc = static_cast<unsigned char>(ascii_lower(b[i]));
        if (ac != bc)
            return ac < bc ? -1 : 1;
        i++;
    }
    if (a[i] != b[i])
        return a[i] ? 1 : -1;
    return strcmp(a, b);
}

static bool desktop_item_before(const DesktopItem &a, const DesktopItem &b)
{
    bool a_dir = a.icon_kind == DESKTOP_ICON_FOLDER;
    bool b_dir = b.icon_kind == DESKTOP_ICON_FOLDER;
    if (a_dir != b_dir)
        return a_dir;
    int name_order = desktop_name_compare(a.name, b.name);
    if (name_order != 0)
        return name_order < 0;
    return strcmp(a.path, b.path) < 0;
}

static void sort_desktop_items()
{
    for (int i = 1; i < g_desktop_item_count; i++) {
        DesktopItem item = g_desktop_items[i];
        int j = i;
        while (j > 0 && desktop_item_before(item, g_desktop_items[j - 1])) {
            g_desktop_items[j] = g_desktop_items[j - 1];
            j--;
        }
        g_desktop_items[j] = item;
    }
}

static bool suffix_match_icase(const char *name, const char *suffix)
{
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);
    if (name_len < suffix_len)
        return false;
    const char *end = name + name_len - suffix_len;
    for (size_t i = 0; i < suffix_len; i++)
        if (ascii_lower(end[i]) != suffix[i])
            return false;
    return true;
}

static uint8_t desktop_file_icon_kind(const char *name)
{
    if (suffix_match_icase(name, ".png") || suffix_match_icase(name, ".jpg") || suffix_match_icase(name, ".jpeg") ||
        suffix_match_icase(name, ".bmp") || suffix_match_icase(name, ".gif") || suffix_match_icase(name, ".qoi") ||
        suffix_match_icase(name, ".uowp"))
        return DESKTOP_ICON_IMAGE;
    if (suffix_match_icase(name, ".wav") || suffix_match_icase(name, ".mp3") || suffix_match_icase(name, ".flac") ||
        suffix_match_icase(name, ".ogg"))
        return DESKTOP_ICON_AUDIO;
    return DESKTOP_ICON_FILE;
}

static void keep_desktop_item(const DesktopItem &item)
{
    if (g_desktop_item_count < DESKTOP_MAX_ITEMS) {
        g_desktop_items[g_desktop_item_count++] = item;
        return;
    }

    int worst = 0;
    for (int i = 1; i < DESKTOP_MAX_ITEMS; i++)
        if (desktop_item_before(g_desktop_items[worst], g_desktop_items[i]))
            worst = i;
    if (desktop_item_before(item, g_desktop_items[worst]))
        g_desktop_items[worst] = item;
}

static void enumerate_desktop()
{
    g_desktop_item_count = 0;
    Dir dir;
    if (!dir_open(&dir, DESKTOP_PATH))
        return;

    int scanned = 0;
    while (scanned < DESKTOP_MAX_SCANNED_ITEMS && dir_next(&dir)) {
        scanned++;
        if (!dir.name[0] || strcmp(dir.name, ".") == 0 || strcmp(dir.name, "..") == 0 || strchr(dir.name, '/'))
            continue;

        DesktopItem item = {};
        strncpy(item.name, dir.name, sizeof(item.name) - 1);
        item.name[sizeof(item.name) - 1] = '\0';
        int path_len = snprintf(item.path, sizeof(item.path), "%s/%s", DESKTOP_PATH, item.name);
        if (path_len <= 0 || path_len >= static_cast<int>(sizeof(item.path)))
            continue;

        bool is_dir = dir.is_dir;
        struct stat st = {};
        if (stat(item.path, &st) == 0)
            is_dir = S_ISDIR(st.st_mode);
        item.icon_kind = is_dir ? DESKTOP_ICON_FOLDER : desktop_file_icon_kind(item.name);
        keep_desktop_item(item);
    }
    dir_close(&dir);
    sort_desktop_items();
}

static void prune_desktop_selection()
{
    int kept = 0;
    for (int i = 0; i < g_desktop_selected_count; i++) {
        bool exists = false;
        for (int item = 0; item < g_desktop_item_count; item++) {
            if (strcmp(g_desktop_selected_paths[i], g_desktop_items[item].path) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists)
            continue;
        if (kept != i) {
            memmove(g_desktop_selected_paths[kept], g_desktop_selected_paths[i], DESKTOP_PATH_CAP);
            g_desktop_selected_paths[kept][DESKTOP_PATH_CAP - 1] = '\0';
        }
        kept++;
    }
    g_desktop_selected_count = kept;
}

static void ensure_desktop_icons()
{
    int scale = gui_ui_scale_pct();
    if (g_desktop_icons_attempted && g_desktop_icon_scale == scale)
        return;

    static const char *const names[DESKTOP_ICON_COUNT] = {"folder", "file", "file-image", "file-music"};
    for (int i = 0; i < DESKTOP_ICON_COUNT; i++) {
        if (g_desktop_icons[i].buffer)
            gui_destroy_surface(&g_desktop_icons[i]);
        g_desktop_icons[i] = {};
        char path[96];
        snprintf(path, sizeof(path), "/usr/share/appicons/%s.uoic", names[i]);
        gui_load_uoic(path, DESKTOP_ICON_SIZE, static_cast<uint32_t>(scale), &g_desktop_icons[i]);
    }
    g_desktop_icons_attempted = true;
    g_desktop_icon_scale = scale;
}

void wm_desktop_cancel()
{
    if (!g_desktop_pointer.captured)
        return;
    if (g_desktop_pointer.rubber_band)
        mark_desktop_damage(g_desktop_pointer.band);
    g_desktop_pointer = {};
}

void wm_desktop_layout()
{
    if (!g_desktop_initialized)
        return;
    wm_desktop_cancel();
    mark_all_desktop_items_damage();
    ensure_desktop_icons();

    int margin = wm_desktop_margin() + gui_space_1();
    int work_x = margin;
    int work_y = wm_menubar_h() + margin;
    int work_right = static_cast<int>(g_screen.width) - margin;
    int work_bottom = static_cast<int>(g_screen.height) - wm_dock_reserved_h();
    int work_w = work_right - work_x;
    int work_h = work_bottom - work_y;

    int icon_size = gui_scaled_metric(DESKTOP_ICON_SIZE);
    int cell_w = gui_scaled_metric(92);
    int cell_pad = gui_scaled_metric(5);
    int label_gap = gui_scaled_metric(4);
    int line_h = gui_font_line_height(gui_font_default());
    int cell_h = cell_pad * 2 + icon_size + label_gap + line_h + 1;
    if (cell_w < icon_size + cell_pad * 2)
        cell_w = icon_size + cell_pad * 2;

    int rows = cell_h > 0 && work_h > 0 ? work_h / cell_h : 0;
    int columns = cell_w > 0 && work_w > 0 ? work_w / cell_w : 0;
    for (int i = 0; i < g_desktop_item_count; i++) {
        DesktopItem &item = g_desktop_items[i];
        item.bounds = {};
        item.icon_bounds = {};
        item.label_bounds = {};
        if (rows <= 0 || columns <= 0 || i >= rows * columns)
            continue;

        int column = i / rows;
        int row = i % rows;
        item.bounds = {work_x + column * cell_w, work_y + row * cell_h, cell_w, cell_h};
        item.icon_bounds = {item.bounds.x + (cell_w - icon_size) / 2, item.bounds.y + cell_pad, icon_size, icon_size};
        item.label_bounds = {item.bounds.x + cell_pad / 2, item.icon_bounds.y + icon_size + label_gap,
                             cell_w - cell_pad, line_h + 1};
    }
    mark_all_desktop_items_damage();
}

void wm_desktop_reload()
{
    if (!g_desktop_initialized)
        return;
    wm_desktop_cancel();
    mark_all_desktop_items_damage();
    enumerate_desktop();
    prune_desktop_selection();
    g_desktop_icons_attempted = false;
    wm_desktop_layout();
}

void wm_desktop_initialize()
{
    if (g_desktop_initialized)
        return;
    g_desktop_initialized = true;
    wm_desktop_reload();
}

static bool visible_screen_rect(Surface *dst, const DirtyRect &screen_clip, int origin_x, int origin_y,
                                const DirtyRect &rect, DirtyRect *visible)
{
    if (!dst || !dst->buffer || dst->pitch == 0 || !visible)
        return false;
    DirtyRect dst_bounds = {origin_x, origin_y, static_cast<int>(dst->width), static_cast<int>(dst->height)};
    DirtyRect clipped = {};
    return rect_intersection(screen_clip, dst_bounds, &clipped) && rect_intersection(clipped, rect, visible);
}

static void fill_desktop_rect(Surface *dst, const DirtyRect &screen_clip, int origin_x, int origin_y,
                              const DirtyRect &rect, uint32_t color)
{
    DirtyRect visible = {};
    if ((color >> 24) == 0 || !visible_screen_rect(dst, screen_clip, origin_x, origin_y, rect, &visible))
        return;
    uint32_t stride = dst->pitch / 4u;
    for (int y = visible.y; y < visible.y + visible.h; y++) {
        uint32_t *row = &dst->buffer[static_cast<size_t>(y - origin_y) * stride + (visible.x - origin_x)];
        for (int x = 0; x < visible.w; x++)
            row[x] = blend_rgb(row[x], color, 255);
    }
}

static void fill_desktop_rounded_rect(Surface *dst, const DirtyRect &screen_clip, int origin_x, int origin_y,
                                      const DirtyRect &rect, int radius, uint32_t color, bool outline)
{
    DirtyRect visible = {};
    if ((color >> 24) == 0 || rect.w <= 0 || rect.h <= 0 ||
        !visible_screen_rect(dst, screen_clip, origin_x, origin_y, rect, &visible))
        return;
    if (radius > rect.w / 2)
        radius = rect.w / 2;
    if (radius > rect.h / 2)
        radius = rect.h / 2;

    uint32_t stride = dst->pitch / 4u;
    for (int y = visible.y; y < visible.y + visible.h; y++) {
        uint32_t *row = &dst->buffer[static_cast<size_t>(y - origin_y) * stride];
        for (int x = visible.x; x < visible.x + visible.w; x++) {
            uint8_t coverage =
                gui_rounded_rect_coverage_local(x - rect.x, y - rect.y, rect.w, rect.h, radius, GUI_ROUNDED_EDGE_ALL);
            if (outline && coverage) {
                uint8_t inner = 0;
                if (rect.w > 2 && rect.h > 2) {
                    inner = gui_rounded_rect_coverage_local(x - rect.x - 1, y - rect.y - 1, rect.w - 2, rect.h - 2,
                                                            radius > 0 ? radius - 1 : 0, GUI_ROUNDED_EDGE_ALL);
                }
                coverage = static_cast<uint8_t>(div255(static_cast<uint32_t>(coverage) * (255u - inner)));
            }
            if (coverage)
                row[x - origin_x] = blend_rgb(row[x - origin_x], color, coverage);
        }
    }
}

static uint32_t interpolate_icon_channel(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fx,
                                         uint32_t fy)
{
    uint32_t inv_fx = 256u - fx;
    uint32_t inv_fy = 256u - fy;
    uint32_t top = c00 * inv_fx + c10 * fx;
    uint32_t bottom = c01 * inv_fx + c11 * fx;
    return (top * inv_fy + bottom * fy + 32768u) >> 16;
}

static void draw_desktop_icon_asset(Surface *dst, const DirtyRect &screen_clip, int origin_x, int origin_y,
                                    const DirtyRect &rect, const Surface *icon)
{
    DirtyRect visible = {};
    if (!icon || !icon->buffer || icon->width == 0 || icon->height == 0 || rect.w <= 0 || rect.h <= 0 ||
        !visible_screen_rect(dst, screen_clip, origin_x, origin_y, rect, &visible))
        return;

    uint32_t dst_stride = dst->pitch / 4u;
    uint32_t src_stride = icon->pitch / 4u;
    if (icon->width == static_cast<uint32_t>(rect.w) && icon->height == static_cast<uint32_t>(rect.h)) {
        uint32_t *output = &dst->buffer[static_cast<size_t>(visible.y - origin_y) * dst_stride + visible.x - origin_x];
        const uint32_t *input =
            &icon->buffer[static_cast<size_t>(visible.y - rect.y) * src_stride + visible.x - rect.x];
        blit_alpha_blend_rect(output, dst_stride, input, src_stride, visible.w, visible.h);
        return;
    }
    for (int y = visible.y; y < visible.y + visible.h; y++) {
        int local_y = y - rect.y;
        uint64_t src_y_fp = (static_cast<uint64_t>(local_y) * icon->height * 65536u) / static_cast<uint32_t>(rect.h);
        uint32_t sy0 = static_cast<uint32_t>(src_y_fp >> 16);
        uint32_t fy = (static_cast<uint32_t>(src_y_fp) >> 8) & 0xFFu;
        uint32_t sy1 = sy0 + 1 < icon->height ? sy0 + 1 : sy0;
        const uint32_t *src0 = &icon->buffer[static_cast<size_t>(sy0) * src_stride];
        const uint32_t *src1 = &icon->buffer[static_cast<size_t>(sy1) * src_stride];
        uint32_t *output = &dst->buffer[static_cast<size_t>(y - origin_y) * dst_stride];

        for (int x = visible.x; x < visible.x + visible.w; x++) {
            int local_x = x - rect.x;
            uint64_t src_x_fp = (static_cast<uint64_t>(local_x) * icon->width * 65536u) / static_cast<uint32_t>(rect.w);
            uint32_t sx0 = static_cast<uint32_t>(src_x_fp >> 16);
            uint32_t fx = (static_cast<uint32_t>(src_x_fp) >> 8) & 0xFFu;
            uint32_t sx1 = sx0 + 1 < icon->width ? sx0 + 1 : sx0;
            uint32_t p00 = src0[sx0], p10 = src0[sx1], p01 = src1[sx0], p11 = src1[sx1];
            uint32_t alpha = interpolate_icon_channel(p00 >> 24, p10 >> 24, p01 >> 24, p11 >> 24, fx, fy);
            if (!alpha)
                continue;
            if (alpha > 255)
                alpha = 255;
            uint32_t red = interpolate_icon_channel((p00 >> 16) & 0xFFu, (p10 >> 16) & 0xFFu, (p01 >> 16) & 0xFFu,
                                                    (p11 >> 16) & 0xFFu, fx, fy);
            uint32_t green = interpolate_icon_channel((p00 >> 8) & 0xFFu, (p10 >> 8) & 0xFFu, (p01 >> 8) & 0xFFu,
                                                      (p11 >> 8) & 0xFFu, fx, fy);
            uint32_t blue = interpolate_icon_channel(p00 & 0xFFu, p10 & 0xFFu, p01 & 0xFFu, p11 & 0xFFu, fx, fy);
            uint32_t &pixel = output[x - origin_x];
            if (alpha == 255) {
                pixel = 0xFF000000u | (red << 16) | (green << 8) | blue;
            } else {
                uint32_t inverse = 255u - alpha;
                uint32_t dr = (((pixel >> 16) & 0xFFu) * inverse + 127u) / 255u;
                uint32_t dg = (((pixel >> 8) & 0xFFu) * inverse + 127u) / 255u;
                uint32_t db = ((pixel & 0xFFu) * inverse + 127u) / 255u;
                pixel = 0xFF000000u | ((red + dr) << 16) | ((green + dg) << 8) | (blue + db);
            }
        }
    }
}

static void draw_desktop_fallback_icon(Surface *dst, const DirtyRect &clip, int origin_x, int origin_y,
                                       const DesktopItem &item)
{
    const DirtyRect &r = item.icon_bounds;
    if (item.icon_kind == DESKTOP_ICON_FOLDER) {
        uint32_t color = mix_rgb(g_gui_style.accent, 0xFFFFFFFFu, 36);
        fill_desktop_rect(dst, clip, origin_x, origin_y, {r.x + r.w / 12, r.y + r.h / 7, r.w * 5 / 12, r.h / 5}, color);
        fill_desktop_rect(dst, clip, origin_x, origin_y, {r.x + r.w / 12, r.y + r.h / 4, r.w * 5 / 6, r.h * 2 / 3},
                          color);
        return;
    }

    DirtyRect page = {r.x + r.w / 5, r.y + r.h / 14, r.w * 3 / 5, r.h * 6 / 7};
    fill_desktop_rect(dst, clip, origin_x, origin_y, page, 0xFFE8EAF0u);
    uint32_t detail = item.icon_kind == DESKTOP_ICON_FILE ? 0xFF7C8494u : g_gui_style.accent;
    for (int line = 0; line < 3; line++) {
        DirtyRect stripe = {page.x + page.w / 6, page.y + page.h * (line + 2) / 5, page.w * 2 / 3,
                            page.h / 16 > 0 ? page.h / 16 : 1};
        fill_desktop_rect(dst, clip, origin_x, origin_y, stripe, detail);
    }
}

static void draw_desktop_label(Surface *dst, const DirtyRect &screen_clip, int origin_x, int origin_y,
                               const DesktopItem &item)
{
    const GuiFont *font = gui_font_default();
    DirtyRect visible = {};
    if (!font || !visible_screen_rect(dst, screen_clip, origin_x, origin_y, item.label_bounds, &visible))
        return;

    char label[DESKTOP_NAME_CAP];
    if (!gui_truncate_text(font, item.name, item.label_bounds.w, label, sizeof(label)))
        return;
    int text_w = gui_measure_text(font, label);
    if (text_w <= 0)
        return;
    if (text_w > item.label_bounds.w)
        text_w = item.label_bounds.w;
    int text_x = item.label_bounds.x + (item.label_bounds.w - text_w) / 2;
    int text_y = item.label_bounds.y;
    DirtyRect local_clip = {visible.x - origin_x, visible.y - origin_y, visible.w, visible.h};
    gui_draw_text_rect_clipped(dst, font, text_x - origin_x, text_y + 1 - origin_y, text_w, local_clip.x, local_clip.y,
                               local_clip.w, local_clip.h, label, 0xA0000000u, 0);
    gui_draw_text_rect_clipped(dst, font, text_x - origin_x, text_y - origin_y, text_w, local_clip.x, local_clip.y,
                               local_clip.w, local_clip.h, label, 0xFFF7F7F5u, 0);
}

static void draw_desktop_rubber_band(Surface *dst, const DirtyRect &clip, int origin_x, int origin_y)
{
    if (!g_desktop_pointer.rubber_band)
        return;
    const DirtyRect &band = g_desktop_pointer.band;
    uint32_t accent = g_gui_style.accent & 0x00FFFFFFu;
    fill_desktop_rect(dst, clip, origin_x, origin_y, band, 0x38000000u | accent);
    uint32_t outline = 0xD0000000u | accent;
    fill_desktop_rect(dst, clip, origin_x, origin_y, {band.x, band.y, band.w, 1}, outline);
    fill_desktop_rect(dst, clip, origin_x, origin_y, {band.x, band.y + band.h - 1, band.w, 1}, outline);
    fill_desktop_rect(dst, clip, origin_x, origin_y, {band.x, band.y, 1, band.h}, outline);
    fill_desktop_rect(dst, clip, origin_x, origin_y, {band.x + band.w - 1, band.y, 1, band.h}, outline);
}

void wm_desktop_draw_clipped(Surface *dst, const DirtyRect &screen_clip, int screen_origin_x, int screen_origin_y)
{
    if (!g_desktop_initialized || !dst || !dst->buffer)
        return;

    int inset = gui_scaled_metric(2);
    int radius = gui_scaled_metric(8);
    for (int i = 0; i < g_desktop_item_count; i++) {
        DesktopItem &item = g_desktop_items[i];
        if (!rect_intersection(screen_clip, item.bounds, nullptr))
            continue;
        if (desktop_path_selected(item.path)) {
            DirtyRect tile = {item.bounds.x + inset, item.bounds.y + inset, item.bounds.w - inset * 2,
                              item.bounds.h - inset * 2};
            uint32_t accent = g_gui_style.accent & 0x00FFFFFFu;
            fill_desktop_rounded_rect(dst, screen_clip, screen_origin_x, screen_origin_y, tile, radius,
                                      0x50000000u | accent, false);
            fill_desktop_rounded_rect(dst, screen_clip, screen_origin_x, screen_origin_y, tile, radius,
                                      0x90000000u | accent, true);
        }

        const Surface *icon = &g_desktop_icons[item.icon_kind];
        if (!icon->buffer && item.icon_kind != DESKTOP_ICON_FOLDER)
            icon = &g_desktop_icons[DESKTOP_ICON_FILE];
        if (icon->buffer)
            draw_desktop_icon_asset(dst, screen_clip, screen_origin_x, screen_origin_y, item.icon_bounds, icon);
        else
            draw_desktop_fallback_icon(dst, screen_clip, screen_origin_x, screen_origin_y, item);
        draw_desktop_label(dst, screen_clip, screen_origin_x, screen_origin_y, item);
    }
    draw_desktop_rubber_band(dst, screen_clip, screen_origin_x, screen_origin_y);
}

static int desktop_item_at(int x, int y)
{
    for (int i = g_desktop_item_count - 1; i >= 0; i--)
        if (point_in_rect(g_desktop_items[i].bounds, x, y))
            return i;
    return -1;
}

bool wm_desktop_pointer_down(int x, int y)
{
    if (!g_desktop_initialized)
        return false;
    if (g_desktop_pointer.captured)
        return true;

    g_desktop_pointer = {};
    g_desktop_pointer.captured = true;
    g_desktop_pointer.pressed_item = desktop_item_at(x, y);
    g_desktop_pointer.anchor_x = x;
    g_desktop_pointer.anchor_y = y;
    set_only_desktop_item_selected(g_desktop_pointer.pressed_item);
    return true;
}

void wm_desktop_pointer_move(int x, int y)
{
    if (!g_desktop_pointer.captured || g_desktop_pointer.pressed_item >= 0)
        return;

    int dx = x - g_desktop_pointer.anchor_x;
    int dy = y - g_desktop_pointer.anchor_y;
    int threshold = gui_scaled_metric(3);
    if (threshold < 2)
        threshold = 2;
    if (!g_desktop_pointer.rubber_band && dx < threshold && dx > -threshold && dy < threshold && dy > -threshold)
        return;

    DirtyRect next = {dx < 0 ? x : g_desktop_pointer.anchor_x, dy < 0 ? y : g_desktop_pointer.anchor_y,
                      (dx < 0 ? -dx : dx) + 1, (dy < 0 ? -dy : dy) + 1};
    if (g_desktop_pointer.rubber_band && next.x == g_desktop_pointer.band.x && next.y == g_desktop_pointer.band.y &&
        next.w == g_desktop_pointer.band.w && next.h == g_desktop_pointer.band.h)
        return;

    DirtyRect previous = g_desktop_pointer.band;
    bool had_band = g_desktop_pointer.rubber_band;
    g_desktop_pointer.rubber_band = true;
    g_desktop_pointer.band = next;
    if (had_band)
        mark_desktop_damage(previous);
    mark_desktop_damage(next);
    set_desktop_selection_from_rect(next);
}

bool wm_desktop_pointer_up(int x, int y)
{
    (void)x;
    (void)y;
    if (!g_desktop_pointer.captured)
        return false;
    wm_desktop_cancel();
    return true;
}

bool wm_desktop_pointer_active()
{
    return g_desktop_pointer.captured;
}

bool wm_desktop_rubber_band_active()
{
    return g_desktop_pointer.rubber_band;
}
