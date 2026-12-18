#include <dir.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <uapi/display.h>
#include <uapi/event.h>
#include <uapi/fs.h>
#include <uapi/gui.h>
#include <uapi/input.h>
#include <uapi/sysinfo.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/config_utils.h"
#include "../../libc/log.h"
#include "../../libc/ntp.h"
#include "../../libc/time.h"
#include "../../libc/unistd.h"
#include "../../libc/wallpaper_defaults.h"

static constexpr const char *SYSTEM_CONFIG_PATH = "/data/SYSTEM.CFG";
static constexpr const char *SYSTEM_BOOTSTRAP_CONFIG_PATH = "/etc/system.conf";
static constexpr const char *WALLPAPER_CONFIG_PATH = "/data/WALLPAPR.CFG";
static constexpr const char *WALLPAPER_BOOTSTRAP_CONFIG_PATH = "/etc/wallpaper.conf";
static constexpr const char *USER_WALLPAPER_DIRECTORY = "/Users/root/Pictures";
static constexpr int WALLPAPER_CARD_MAX = 49; // Default plus at most 48 user images.
static constexpr uint32_t WALLPAPER_PREVIEW_MAX_FILE_BYTES = 64u * 1024u * 1024u;

struct AccentChoice
{
    const char *name;
    uint32_t rgb;
};

static constexpr AccentChoice ACCENT_CHOICES[] = {
    {"Blue", 0x3584E4u}, {"Purple", 0x9141ACu}, {"Pink", 0xC64692u},
    {"Red", 0xE01B24u},  {"Orange", 0xE66100u}, {"Green", 0x2EC27Eu},
};
static constexpr int ACCENT_CHOICE_COUNT = static_cast<int>(sizeof(ACCENT_CHOICES) / sizeof(ACCENT_CHOICES[0]));

struct WallpaperCard
{
    char path[256];
    char name[256];
    Surface preview;
    int preview_w;
    int preview_h;
    bool load_tried;
};

// Menubar command IDs (dispatched through WindowEntry.menu_command_id).
enum
{
    PREF_MENU_HELP = 0x80,
};

enum PrefSection
{
    PREF_SECTION_APPEARANCE = 0,
    PREF_SECTION_DESKTOP = 1,
    PREF_SECTION_NETWORK = 2,
    PREF_SECTION_DATETIME = 3,
    PREF_SECTION_SYSTEM = 4,
    PREF_SECTION_DEVICES = 5,
    PREF_SECTION_ABOUT = 6,
    PREF_SECTION_COUNT = 7,
};

// Closest-city timezone database (Settings > Date & Time), staged from
// rootfs/usr/share/zoneinfo/cities.txt: City|Country|std minutes|DST rule.
static constexpr const char *CITY_DB_PATH = "/usr/share/zoneinfo/cities.txt";
static constexpr int CITY_MAX = 256;
static constexpr int CITY_RESULTS_MAX = 8;

// Pointer-speed slider runs 50..200 (percent of 1.0x); the kernel multiplier is
// Q8 (256 == 1.0x), so value 100 maps to 256. Both conversions round (the Q8
// step is finer than one slider percent) so a value survives the mult
// round-trip without the knob snapping back a step. Key-repeat slider runs
// 0..100 (higher == faster); rate_ms is derived from it while the delay is
// persisted.
static constexpr uint32_t POINTER_SPEED_MIN = 50;
static constexpr uint32_t POINTER_SPEED_MAX = 200;
static constexpr uint32_t KEY_REPEAT_DEFAULT = 95;

static uint32_t pointer_speed_to_mult(uint32_t slider)
{
    return (slider * 256u + 50u) / 100u;
}
static uint32_t pointer_mult_to_slider(uint32_t mult)
{
    return (mult * 100u + 128u) / 256u;
}
static uint32_t key_repeat_slider_to_rate(uint32_t slider)
{
    if (slider > 100)
        slider = 100;
    return 500u - slider * 490u / 100u;
}
static uint32_t key_repeat_rate_to_slider(uint32_t rate_ms)
{
    // Clamp so (500 - rate_ms) cannot underflow for out-of-range input.
    if (rate_ms < 10u)
        rate_ms = 10u;
    if (rate_ms > 500u)
        rate_ms = 500u;
    return (500u - rate_ms) * 100u / 490u;
}

// Snapshot of the system profile shown in the About section (the standalone
// About app was folded into this window).
struct AboutSnapshot
{
    SystemProfile profile;
    MemInfo mem;
    DisplayCaps caps;
    SysTime now;
    uint64_t uptime_seconds;
    int proc_count;
    char vendor[16];
};

struct PreferencesState
{
    GuiThemeMode theme_mode;
    uint32_t accent_color;
    uint32_t system_flags;
    int storage_mode;
    bool animations_enabled;
    uint32_t transparency_level;
    uint32_t volume_level;
    char wallpaper_path[256];
    char status[128];
    int section;
    // Client-owned scrolling for the detail pane. The window stays viewport-sized;
    // the nav rail and title band are viewport chrome and do not move. The shared
    // scroll view owns the offset, wheel/thumb/track input and the scrollbar.
    WidgetScrollView scroll;
    // Live network snapshot (Network tab, refreshed on section entry).
    NetStatus net;
    bool net_valid;
    // Input device settings (Devices tab).
    uint32_t input_pointer_speed; // Q8 kernel multiplier (256 == 1.0x)
    uint32_t input_repeat_delay;  // ms
    uint32_t input_repeat_rate;   // ms
    InputDeviceInfo devices[INPUT_MAX_DEVICES];
    int device_count;
    uint64_t last_enum_tick;
    // About section snapshot (refreshed at 1 Hz while the section is shown).
    AboutSnapshot about;
    bool about_ready;
    uint64_t about_refresh_tick;
    // Date & Time section.
    bool ntp_enabled;
    char ntp_server[64];
    char tz_city[64];
    char tz_country[64];
    int tz_std_offset; // standard UTC offset in minutes
    int tz_rule;       // TIMEUTIL_TZ_*
    char city_query[64];
    int city_matches[CITY_RESULTS_MAX]; // indices into the city database
    int city_match_count;
    int city_selected; // keyboard selection within city_matches, -1 = none
    SysTime time_now;  // live local time for the readout rows
    uint64_t time_refresh_tick;
    uint64_t last_sync_epoch;    // mirrored from the registry (0 = never)
    uint32_t time_sync_gen_seen; // registry generation consumed
};

struct PreferencesApp
{
    PreferencesState state;
    Rect nav[PREF_SECTION_COUNT];
    int nav_hover;
    WidgetSidebarSplitter sidebar;
    WidgetSegment theme;
    WidgetSegment storage;
    WallpaperCard wallpapers[WALLPAPER_CARD_MAX];
    Rect wallpaper_card_rects[WALLPAPER_CARD_MAX];
    int wallpaper_count;
    WidgetRegions wallpaper_regions;
    Rect accent_rects[ACCENT_CHOICE_COUNT];
    WidgetRegions accent_regions;
    WidgetButton renew;
    WidgetToggle animations;
    WidgetSlider transparency;
    WidgetToggle grid;
    WidgetToggle seconds;
    WidgetToggle terminal;
    WidgetSlider volume;
    WidgetSlider pointer_speed;
    WidgetSlider key_repeat;
    WidgetToggle device_toggles[INPUT_MAX_DEVICES];
    WidgetToggle ntp_toggle;
    WidgetField server_field;
    WidgetButton sync_now;
    WidgetField city_field;
    WidgetRegions city_rows;
    Rect server_rect;
    Rect search_rect;
    Rect city_row_rects[CITY_RESULTS_MAX];
    WidgetHelp help;
};

// --- Closest-city database -----------------------------------------------------

struct CityEntry
{
    const char *city;
    const char *country;
    int std_minutes;
    int rule;
};

static CityEntry s_cities[CITY_MAX];
static int s_city_count = 0;
static char s_city_buf[16384];

// Load and parse the city database once, on first entry to the section.
// Pointers reference s_city_buf; fields are NUL-terminated in place.
static bool city_db_load()
{
    if (s_city_count > 0)
        return true;
    if (!cfg_read_text_file(CITY_DB_PATH, s_city_buf, sizeof(s_city_buf)))
        return false;

    char *line = s_city_buf;
    while (*line && s_city_count < CITY_MAX) {
        char *next = strchr(line, '\n');
        if (next)
            *next = '\0';
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\r')
            line[len - 1] = '\0';

        if (line[0] && line[0] != '#') {
            char *sep1 = strchr(line, '|');
            char *sep2 = sep1 ? strchr(sep1 + 1, '|') : nullptr;
            char *sep3 = sep2 ? strchr(sep2 + 1, '|') : nullptr;
            if (sep1 && sep2 && sep3) {
                *sep1 = *sep2 = *sep3 = '\0';
                const int std_minutes = atoi(sep2 + 1);
                if (std_minutes >= -14 * 60 && std_minutes <= 14 * 60) {
                    CityEntry *e = &s_cities[s_city_count++];
                    e->city = line;
                    e->country = sep1 + 1;
                    e->std_minutes = std_minutes;
                    e->rule = time_tz_rule_from_name(sep3 + 1);
                }
            }
        }
        if (!next)
            break;
        line = next + 1;
    }
    return s_city_count > 0;
}

// Prefix matches on the city name rank first, then substring matches on the
// city or country name; results are capped at CITY_RESULTS_MAX.
static void city_search_recompute(PreferencesState *state)
{
    state->city_match_count = 0;
    if (!state->city_query[0] || s_city_count == 0)
        return;

    const size_t query_len = strlen(state->city_query);
    for (int pass = 0; pass < 2 && state->city_match_count < CITY_RESULTS_MAX; pass++) {
        for (int i = 0; i < s_city_count && state->city_match_count < CITY_RESULTS_MAX; i++) {
            bool already = false;
            for (int j = 0; j < state->city_match_count; j++) {
                if (state->city_matches[j] == i) {
                    already = true;
                    break;
                }
            }
            if (already)
                continue;
            const CityEntry *e = &s_cities[i];
            const bool hit = pass == 0 ? strncasecmp(e->city, state->city_query, query_len) == 0
                                       : (strcasestr(e->city, state->city_query) != nullptr ||
                                          strcasestr(e->country, state->city_query) != nullptr);
            if (hit)
                state->city_matches[state->city_match_count++] = i;
        }
    }
}

// --- About section -----------------------------------------------------------
// The standalone About app was folded into this window as a section. The
// snapshot helpers below mirror its formatting so the data reads identically.

static void about_format_size_kb(uint64_t kb, char *out, size_t out_size)
{
    if (kb >= 1048576ull) {
        uint64_t gib10 = (kb * 10ull) >> 20;
        snprintf(out, out_size, "%llu.%llu GiB", (unsigned long long)(gib10 / 10ull),
                 (unsigned long long)(gib10 % 10ull));
        return;
    }
    uint64_t mib10 = (kb * 10ull) >> 10;
    snprintf(out, out_size, "%llu.%llu MiB", (unsigned long long)(mib10 / 10ull), (unsigned long long)(mib10 % 10ull));
}

static void about_format_uptime(uint64_t uptime, char *out, size_t out_size)
{
    uint64_t days = uptime / 86400ull;
    uint64_t hours = (uptime / 3600ull) % 24ull;
    uint64_t mins = (uptime / 60ull) % 60ull;
    uint64_t secs = uptime % 60ull;
    if (days > 0)
        snprintf(out, out_size, "%llud %02lluh %02llum %02llus", (unsigned long long)days, (unsigned long long)hours,
                 (unsigned long long)mins, (unsigned long long)secs);
    else
        snprintf(out, out_size, "%02lluh %02llum %02llus", (unsigned long long)hours, (unsigned long long)mins,
                 (unsigned long long)secs);
}

static void about_format_display_flags(uint32_t flags, char *out, size_t out_size)
{
    out[0] = '\0';
    char *p = out;
    size_t rem = out_size;
    auto append = [&](const char *str) {
        if (p != out && rem > 2) {
            *p++ = ',';
            *p++ = ' ';
            rem -= 2;
        }
        size_t len = strlen(str);
        if (len >= rem)
            len = rem > 0 ? rem - 1 : 0;
        memcpy(p, str, len);
        p += len;
        rem -= len;
        *p = '\0';
    };
    if (flags & DISPLAY_FLAG_HAS_VBLANK)
        append("VBlank");
    if (flags & DISPLAY_FLAG_HAS_PAGE_FLIP)
        append("Page Flip");
    if (flags & DISPLAY_FLAG_HAS_CURSOR_PLANE)
        append("Cursor Plane");
    if (flags & DISPLAY_FLAG_HAS_OVERLAY)
        append("Overlay");
    if (flags & DISPLAY_FLAG_HAS_COMPOSITOR)
        append("Compositor");
    if (flags & DISPLAY_FLAG_USES_COPY_PATH)
        append("Copy Path");
    if (flags & DISPLAY_FLAG_STRICT_SYNC_ONLY)
        append("Strict Sync");
    if (p == out)
        snprintf(out, out_size, "Basic");
}

static void about_format_refresh(uint32_t refresh_millihz, char *out, size_t out_size)
{
    if (refresh_millihz == 0) {
        snprintf(out, out_size, "Unavailable");
        return;
    }
    snprintf(out, out_size, "%u.%03u Hz", refresh_millihz / 1000u, refresh_millihz % 1000u);
}

static void about_cpu_vendor(char *out)
{
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0));
    *reinterpret_cast<uint32_t *>(&out[0]) = ebx;
    *reinterpret_cast<uint32_t *>(&out[4]) = edx;
    *reinterpret_cast<uint32_t *>(&out[8]) = ecx;
    out[12] = '\0';
}

static void about_collect_snapshot(AboutSnapshot *snapshot)
{
    if (!snapshot)
        return;
    memset(snapshot, 0, sizeof(*snapshot));

    static char s_vendor[16] = {0};
    static SystemProfile s_profile = {};
    static bool s_static_loaded = false;
    if (!s_static_loaded) {
        about_cpu_vendor(s_vendor);
        get_sysinfo(&s_profile);
        s_static_loaded = true;
    }

    memcpy(snapshot->vendor, s_vendor, sizeof(snapshot->vendor));
    snapshot->profile = s_profile;
    get_meminfo(&snapshot->mem);
    display_get_caps(&snapshot->caps);
    get_time(&snapshot->now);

    ProcessInfo procs[64];
    snapshot->proc_count = get_procs(procs, 64);
    if (snapshot->proc_count < 0)
        snapshot->proc_count = 0;
    snapshot->uptime_seconds = get_uptime();
}

// --- Section metrics ---------------------------------------------------------
// The detail pane is laid out as boxed groups: a continuous rounded card per
// group, with rows separated by inset hairlines. These helpers
// compute row/group heights so content sizing and drawing stay in agreement.

static inline int pref_boxed_row_h(void)
{
    return gui_app_row_tall_h();
}
static inline int pref_boxed_slider_h(void)
{
    return gui_app_slider_h();
}
// Compact label/value row used by the About section.
static inline int pref_kv_row_h(void)
{
    int h = gui_line_height() + gui_space_1();
    return h < gui_scaled_metric(26) ? gui_scaled_metric(26) : h;
}
static inline int pref_group_gap(void)
{
    return gui_space_2();
}
static inline int pref_group_height(const int *row_heights, int count)
{
    int h = 0;
    for (int i = 0; i < count; i++)
        h += row_heights[i];
    return h;
}

// Drawing state for one boxed group: the container and its hairlines are
// painted up front, then rows are consumed top-down with pref_group_next.
struct PrefGroup
{
    int x, y, w;
    int row_y;
};

static void pref_group_begin(Surface *win, PrefGroup *g, int x, int y, int w, const int *row_heights, int count)
{
    int total = pref_group_height(row_heights, count);
    gui_draw_boxed_container(win, x, y, w, total);
    int divider_y = y;
    for (int i = 0; i + 1 < count; i++) {
        divider_y += row_heights[i];
        gui_draw_boxed_divider(win, x, divider_y, w, gui_space_2());
    }
    g->x = x;
    g->y = y;
    g->w = w;
    g->row_y = y;
}

static Rect pref_group_next(PrefGroup *g, int row_h)
{
    Rect r = gui_rect_make(g->x, g->row_y, g->w, row_h);
    g->row_y += row_h;
    return r;
}

static void wallpaper_cards_reset_previews(PreferencesApp *st)
{
    for (int i = 0; i < st->wallpaper_count; i++) {
        gui_destroy_surface(&st->wallpapers[i].preview);
        st->wallpapers[i].preview_w = 0;
        st->wallpapers[i].preview_h = 0;
        st->wallpapers[i].load_tried = false;
    }
}

static bool wallpaper_card_add(PreferencesApp *st, const char *path, const char *name)
{
    if (st->wallpaper_count >= WALLPAPER_CARD_MAX)
        return false;
    WallpaperCard &card = st->wallpapers[st->wallpaper_count];
    card = {};
    strlcpy(card.path, path, sizeof(card.path));
    strlcpy(card.name, name, sizeof(card.name));
    st->wallpaper_count++;
    return true;
}

static void wallpaper_cards_load_catalog(PreferencesApp *st)
{
    wallpaper_cards_reset_previews(st);
    st->wallpaper_count = 0;
    wallpaper_card_add(st, wallpaper_default_path_for_theme(st->state.theme_mode), "Default");

    Dir dir;
    if (!dir_open(&dir, USER_WALLPAPER_DIRECTORY))
        return;
    while (st->wallpaper_count < WALLPAPER_CARD_MAX && dir_next(&dir)) {
        if (dir.is_dir || !gui_wallpaper_name_supported(dir.name))
            continue;
        char path[256];
        int n = snprintf(path, sizeof(path), "%s/%s", USER_WALLPAPER_DIRECTORY, dir.name);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(path))
            continue;
        struct stat file_stat = {};
        if (stat(path, &file_stat) != 0 || S_ISDIR(file_stat.st_mode))
            continue;
        if (!wallpaper_card_add(st, path, dir.name))
            break;

        // Keep Default first and user choices in deterministic filename order.
        int index = st->wallpaper_count - 1;
        while (index > 1 && strcmp(st->wallpapers[index].name, st->wallpapers[index - 1].name) < 0) {
            WallpaperCard tmp = st->wallpapers[index];
            st->wallpapers[index] = st->wallpapers[index - 1];
            st->wallpapers[index - 1] = tmp;
            index--;
        }
    }
    dir_close(&dir);
}

// Label/value metric row for boxed groups (label left, value right-aligned).
static void pref_kv_row(Surface *win, const Rect *r, const char *label, const char *value)
{
    if (!win || !r || r->w <= 0 || r->h <= 0)
        return;
    int text_y = r->y + (r->h - gui_line_height()) / 2;
    gui_draw_text_clipped(win, gui_font_default(), r->x + gui_space_2(), text_y, r->w / 2, label ? label : "",
                          g_gui_style.text_dim, 0);
    int value_w = gui_measure_text(gui_font_default(), value ? value : "");
    int value_x = r->x + r->w - gui_space_2() - value_w;
    if (value_x < r->x + r->w / 2)
        value_x = r->x + r->w / 2;
    gui_draw_text_clipped(win, gui_font_default(), value_x, text_y, r->x + r->w - gui_space_2() - value_x,
                          value ? value : "", g_gui_style.text, 0);
}

// Refresh the live network snapshot from the kernel. Called when the Network
// tab becomes active (mirrors the Devices-tab lazy refresh).
static void refresh_network_status(PreferencesState *state)
{
    if (!state)
        return;
    state->net_valid = net_status(&state->net) == 0;
}

// Refresh the input-device snapshot from the kernel. Called lazily when the
// Devices tab is shown and debounced from idle to track hotplug.
static void refresh_input_devices(PreferencesState *state)
{
    if (!state)
        return;
    int count = input_enum_devices(state->devices, INPUT_MAX_DEVICES);
    state->device_count = count < 0 ? 0 : (count > INPUT_MAX_DEVICES ? INPUT_MAX_DEVICES : count);
}

static bool input_device_find(const PreferencesState *state, uint32_t id, int *out_index)
{
    if (!state || !out_index)
        return false;
    for (int i = 0; i < state->device_count; i++) {
        if (state->devices[i].id == id) {
            *out_index = i;
            return true;
        }
    }
    return false;
}

static void load_preferences_state(PreferencesState *state, Registry *registry)
{
    if (!state)
        return;
    memset(state, 0, sizeof(*state));
    state->theme_mode = GUI_THEME_DARK;
    state->accent_color = GUI_ACCENT_DEFAULT;
    state->system_flags = SYSTEM_FLAG_SHOW_DESKTOP_GRID;
    state->storage_mode = STORAGE_MODE_READ_ONLY;
    state->animations_enabled = true;
    state->transparency_level = 180;
    state->volume_level = 75;
    state->input_pointer_speed = 256;
    state->input_repeat_delay = 500;
    state->input_repeat_rate = 33;
    state->device_count = 0;
    state->last_enum_tick = 0;
    state->section = PREF_SECTION_APPEARANCE;
    state->ntp_enabled = true;
    strlcpy(state->ntp_server, NTP_DEFAULT_SERVER, sizeof(state->ntp_server));
    // Default zone is UTC until a closest city is picked (the kernel offset
    // starts at 0, so the readouts agree before any selection).
    strlcpy(state->tz_city, "UTC", sizeof(state->tz_city));
    strlcpy(state->tz_country, "Coordinated Universal Time", sizeof(state->tz_country));
    state->tz_std_offset = 0;
    state->tz_rule = TIMEUTIL_TZ_NONE;
    state->city_selected = -1;
    strlcpy(state->wallpaper_path, wallpaper_default_path_for_theme(state->theme_mode), sizeof(state->wallpaper_path));

    char config[768];
    const char *system_candidates[] = {SYSTEM_CONFIG_PATH, SYSTEM_BOOTSTRAP_CONFIG_PATH};
    if (cfg_read_text_from_candidates(system_candidates, sizeof(system_candidates) / sizeof(system_candidates[0]),
                                      config, sizeof(config))) {
        char value[64];
        if (cfg_line_value(config, "theme", value, sizeof(value))) {
            state->theme_mode = (strcmp(value, "light") == 0) ? GUI_THEME_LIGHT : GUI_THEME_DARK;
        }
        if (cfg_line_value(config, "accent_color", value, sizeof(value))) {
            char *end = nullptr;
            const unsigned long accent = strtoul(value, &end, 0);
            if (end != value && end && *end == '\0' && accent <= 0xFFFFFFul)
                state->accent_color = static_cast<uint32_t>(accent);
        }
        if (cfg_line_value(config, "show_desktop_grid", value, sizeof(value))) {
            if (cfg_value_enabled(value, (state->system_flags & SYSTEM_FLAG_SHOW_DESKTOP_GRID) != 0))
                state->system_flags |= SYSTEM_FLAG_SHOW_DESKTOP_GRID;
            else
                state->system_flags &= ~SYSTEM_FLAG_SHOW_DESKTOP_GRID;
        }
        if (cfg_line_value(config, "clock_show_seconds", value, sizeof(value))) {
            if (cfg_value_enabled(value, (state->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0))
                state->system_flags |= SYSTEM_FLAG_CLOCK_SHOW_SECONDS;
            else
                state->system_flags &= ~SYSTEM_FLAG_CLOCK_SHOW_SECONDS;
        }
        if (cfg_line_value(config, "launch_terminal_on_boot", value, sizeof(value))) {
            if (cfg_value_enabled(value, (state->system_flags & SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT) != 0))
                state->system_flags |= SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT;
            else
                state->system_flags &= ~SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT;
        }
        if (cfg_line_value(config, "animations_enabled", value, sizeof(value)))
            state->animations_enabled = cfg_value_enabled(value, state->animations_enabled);
        if (cfg_line_value(config, "transparency_level", value, sizeof(value))) {
            int level = atoi(value);
            if (level < 0)
                level = 0;
            if (level > 255)
                level = 255;
            state->transparency_level = (uint32_t)level;
        }
        if (cfg_line_value(config, "volume_level", value, sizeof(value))) {
            int volume = atoi(value);
            if (volume < 0)
                volume = 0;
            if (volume > 100)
                volume = 100;
            state->volume_level = (uint32_t)volume;
        }
        if (cfg_line_value(config, "input_pointer_speed", value, sizeof(value))) {
            int mult = atoi(value);
            // Q8 multiplier, matching the kernel's accepted range (16..1024).
            // The slider writes 128..512; wider acceptance keeps speeds set at
            // other UIs from being silently reset on boot.
            if (mult >= 16 && mult <= 1024)
                state->input_pointer_speed = (uint32_t)mult;
        }
        if (cfg_line_value(config, "input_repeat_delay", value, sizeof(value))) {
            int delay = atoi(value);
            if (delay > 0 && delay <= 2000)
                state->input_repeat_delay = (uint32_t)delay;
        }
        if (cfg_line_value(config, "input_repeat_rate", value, sizeof(value))) {
            int rate = atoi(value);
            // key_repeat_rate_to_slider expects the rate within [10, 500] ms.
            if (rate >= 10 && rate <= 500)
                state->input_repeat_rate = (uint32_t)rate;
        }
        if (cfg_line_value(config, "ntp_enabled", value, sizeof(value)))
            state->ntp_enabled = cfg_value_enabled(value, state->ntp_enabled);
        if (cfg_line_value(config, "ntp_server", value, sizeof(value)) && value[0])
            strlcpy(state->ntp_server, value, sizeof(state->ntp_server));
        if (cfg_line_value(config, "tz_city", value, sizeof(value)) && value[0]) {
            strlcpy(state->tz_city, value, sizeof(state->tz_city));
            state->tz_country[0] = '\0';
            if (cfg_line_value(config, "tz_country", value, sizeof(value)))
                strlcpy(state->tz_country, value, sizeof(state->tz_country));
            state->tz_std_offset = 0;
            if (cfg_line_value(config, "tz_std_offset", value, sizeof(value))) {
                int std_minutes = atoi(value);
                if (std_minutes >= -14 * 60 && std_minutes <= 14 * 60)
                    state->tz_std_offset = std_minutes;
            }
            state->tz_rule = TIMEUTIL_TZ_NONE;
            if (cfg_line_value(config, "tz_rule", value, sizeof(value)))
                state->tz_rule = time_tz_rule_from_name(value);
        }
    }
    if (wallpaper_is_default_family_path(state->wallpaper_path)) {
        strlcpy(state->wallpaper_path, wallpaper_default_path_for_theme(state->theme_mode),
                sizeof(state->wallpaper_path));
    }

    const char *wallpaper_candidates[] = {WALLPAPER_CONFIG_PATH, WALLPAPER_BOOTSTRAP_CONFIG_PATH};
    if (cfg_read_text_from_candidates(wallpaper_candidates,
                                      sizeof(wallpaper_candidates) / sizeof(wallpaper_candidates[0]), config,
                                      sizeof(config))) {
        char value[256];
        if (cfg_line_value(config, "", value, sizeof(value))) {
            strlcpy(state->wallpaper_path, value, sizeof(state->wallpaper_path));
        } else {
            for (size_t i = 0; config[i]; i++) {
                if (config[i] == '\n' || config[i] == '\r') {
                    config[i] = '\0';
                    break;
                }
            }
            if (config[0]) {
                strlcpy(state->wallpaper_path, config, sizeof(state->wallpaper_path));
            }
        }
    }
    if (wallpaper_is_default_family_path(state->wallpaper_path)) {
        strlcpy(state->wallpaper_path, wallpaper_default_path_for_theme(state->theme_mode),
                sizeof(state->wallpaper_path));
    }

    if (registry) {
        state->theme_mode = (registry->theme_mode == GUI_THEME_LIGHT) ? GUI_THEME_LIGHT : GUI_THEME_DARK;
        state->accent_color = registry->accent_color & 0x00FFFFFFu;
        state->system_flags = registry->system_flags;
        state->animations_enabled = registry->animations_enabled;
        state->transparency_level = registry->transparency_level;
        state->volume_level = registry->volume_level <= 100 ? registry->volume_level : 100;
        if (registry->storage_mode <= STORAGE_MODE_WRITABLE)
            state->storage_mode = (int)registry->storage_mode;
        if (registry->wallpaper_active[0]) {
            strlcpy(state->wallpaper_path, registry->wallpaper_active, sizeof(state->wallpaper_path));
        } else if (registry->wallpaper_requested[0]) {
            strlcpy(state->wallpaper_path, registry->wallpaper_requested, sizeof(state->wallpaper_path));
        }
    }
    if (wallpaper_is_default_family_path(state->wallpaper_path)) {
        strlcpy(state->wallpaper_path, wallpaper_default_path_for_theme(state->theme_mode),
                sizeof(state->wallpaper_path));
    }
    int storage_mode = get_storage_mode();
    if (storage_mode >= STORAGE_MODE_OFF && storage_mode <= STORAGE_MODE_WRITABLE)
        state->storage_mode = storage_mode;
    snprintf(state->status, sizeof(state->status), "Ready");
}

static bool storage_is_persist_writable(const PreferencesState &state)
{
    return state.storage_mode == STORAGE_MODE_WRITABLE;
}

static void set_session_only_status(PreferencesState *state, const char *session_only_status)
{
    if (!state)
        return;
    if (state->storage_mode == STORAGE_MODE_OFF) {
        snprintf(state->status, sizeof(state->status), "%s (storage is off)", session_only_status);
    } else if (state->storage_mode == STORAGE_MODE_READ_ONLY) {
        snprintf(state->status, sizeof(state->status), "%s (storage is read-only)", session_only_status);
    } else {
        snprintf(state->status, sizeof(state->status), "%s", session_only_status);
    }
}

static bool persist_system_settings(const PreferencesState &state)
{
    char config[768];
    snprintf(config, sizeof(config),
             "theme=%s\n"
             "accent_color=0x%06X\n"
             "show_desktop_grid=%d\n"
             "clock_show_seconds=%d\n"
             "launch_terminal_on_boot=%d\n"
             "animations_enabled=%d\n"
             "transparency_level=%u\n"
             "volume_level=%u\n"
             "input_pointer_speed=%u\n"
             "input_repeat_delay=%u\n"
             "input_repeat_rate=%u\n"
             "ntp_enabled=%d\n"
             "ntp_server=%s\n"
             "tz_city=%s\n"
             "tz_country=%s\n"
             "tz_std_offset=%d\n"
             "tz_rule=%s\n",
             state.theme_mode == GUI_THEME_LIGHT ? "light" : "dark", state.accent_color & 0x00FFFFFFu,
             (state.system_flags & SYSTEM_FLAG_SHOW_DESKTOP_GRID) ? 1 : 0,
             (state.system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) ? 1 : 0,
             (state.system_flags & SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT) ? 1 : 0, state.animations_enabled ? 1 : 0,
             state.transparency_level, state.volume_level <= 100 ? state.volume_level : 100, state.input_pointer_speed,
             state.input_repeat_delay, state.input_repeat_rate, state.ntp_enabled ? 1 : 0, state.ntp_server,
             state.tz_city, state.tz_country, state.tz_std_offset, time_tz_rule_name(state.tz_rule));
    // Atomic write-temp-then-rename so a crashed write cannot corrupt the boot
    // config (the bootstrap /etc/system.conf covers the rename window).
    return cfg_write_text_file_atomic(SYSTEM_CONFIG_PATH, config);
}

static void publish_system_settings(const PreferencesState &state, Registry *registry)
{
    if (!registry)
        return;
    registry->theme_mode = (uint32_t)state.theme_mode;
    registry->accent_color = state.accent_color & 0x00FFFFFFu;
    registry->system_flags = state.system_flags;
    registry->animations_enabled = state.animations_enabled;
    registry->transparency_level = state.transparency_level;
    registry->volume_level = state.volume_level <= 100 ? state.volume_level : 100;
    asm volatile("sfence" ::: "memory");
    registry->settings_generation = registry->settings_generation + 1u;
    asm volatile("sfence" ::: "memory");
}

// Publish to the WM Registry and persist to SYSTEM.CFG. apply_system_settings
// and apply_network_settings were byte-identical save for status strings, so a
// single helper covers both; callers supply the persisted/session labels.
static void apply_settings(PreferencesState *state, Registry *registry, const char *persisted_status,
                           const char *session_only_status)
{
    if (!state)
        return;
    publish_system_settings(*state, registry);
    if (!storage_is_persist_writable(*state)) {
        set_session_only_status(state, session_only_status);
        return;
    }
    if (persist_system_settings(*state)) {
        snprintf(state->status, sizeof(state->status), "%s", persisted_status);
    } else {
        LOG_ERROR("preferences", "failed to persist %s to %s", persisted_status, SYSTEM_CONFIG_PATH);
        snprintf(state->status, sizeof(state->status), "%s", session_only_status);
    }
}

static bool apply_wallpaper(PreferencesState *state, Registry *registry, const char *path)
{
    if (!state || !path || !*path)
        return false;
    char resolved_path[256];
    const char *requested_path = wallpaper_resolve_path_for_theme(path, state->theme_mode);
    strlcpy(resolved_path, requested_path, sizeof(resolved_path));
    Surface image = {};
    if (!gui_load_wallpaper(resolved_path, wallpaper_uowp_variant_for_theme(state->theme_mode), 64, 64, 0, &image)) {
        snprintf(state->status, sizeof(state->status), "Wallpaper is not a readable supported image");
        return false;
    }
    gui_destroy_surface(&image);

    strlcpy(state->wallpaper_path, resolved_path, sizeof(state->wallpaper_path));
    if (registry) {
        strlcpy(registry->wallpaper_requested, resolved_path, sizeof(registry->wallpaper_requested));
        registry->wallpaper_generation = registry->wallpaper_generation + 1u;
        registry->wallpaper_reload_requested = true;
        asm volatile("sfence" ::: "memory");
    }
    if (!storage_is_persist_writable(*state)) {
        set_session_only_status(state, "Wallpaper applied for this session");
        return true;
    }
    char config[320];
    snprintf(config, sizeof(config), "%s\n", resolved_path);
    if (cfg_write_text_file_atomic(WALLPAPER_CONFIG_PATH, config)) {
        snprintf(state->status, sizeof(state->status), "Wallpaper updated");
    } else {
        LOG_ERROR("preferences", "failed to persist wallpaper to %s", WALLPAPER_CONFIG_PATH);
        snprintf(state->status, sizeof(state->status), "Wallpaper applied for this session");
    }
    return true;
}

// --- Date & Time actions -------------------------------------------------------

static void datetime_refresh_live(PreferencesState *state, Registry *registry)
{
    get_time(&state->time_now);
    if (registry && registry->time_sync_generation != state->time_sync_gen_seen) {
        state->time_sync_gen_seen = registry->time_sync_generation;
        state->last_sync_epoch = registry->time_last_sync_epoch;
    }
}

// Current DST-correct display offset for the configured zone.
static int datetime_current_offset(const PreferencesState *state)
{
    return time_tz_offset_minutes(state->tz_rule, state->tz_std_offset, (int64_t)get_utc_epoch());
}

static void datetime_select_city(App *app, PreferencesApp *st, int db_index)
{
    PreferencesState *state = &st->state;
    if (db_index < 0 || db_index >= s_city_count)
        return;
    const CityEntry *c = &s_cities[db_index];
    const int offset = time_tz_offset_minutes(c->rule, c->std_minutes, (int64_t)get_utc_epoch());
    set_timezone(offset);
    strlcpy(state->tz_city, c->city, sizeof(state->tz_city));
    strlcpy(state->tz_country, c->country, sizeof(state->tz_country));
    state->tz_std_offset = c->std_minutes;
    state->tz_rule = c->rule;
    // Collapse the search back to the current-selection row.
    state->city_query[0] = '\0';
    widget_field_set(&st->city_field, "");
    st->city_field.focused = false;
    state->city_selected = -1;
    city_search_recompute(state);
    apply_settings(state, gui_registry(), "Time zone updated", "Time zone applied for this session");
    char offset_text[24];
    time_format_utc_offset(offset_text, sizeof(offset_text), offset);
    snprintf(state->status, sizeof(state->status), "Time zone set to %s (%s)", c->city, offset_text);
    app_invalidate_all(app);
}

static void datetime_sync_now(App *app, PreferencesApp *st)
{
    PreferencesState *state = &st->state;
    Registry *registry = gui_registry();
    // Persist the server/toggle first so the daemon agrees with this sync.
    apply_settings(state, registry, "Time settings updated", "Time settings applied for this session");
    gui_time_sync_request(registry);
    snprintf(state->status, sizeof(state->status), "Syncing with %s...", state->ntp_server);
    app_invalidate_all(app);
    app_commit(app);

    uint64_t epoch = 0;
    if (ntp_sync(state->ntp_server, &epoch) == 0) {
        state->last_sync_epoch = epoch;
        snprintf(state->status, sizeof(state->status), "Clock synced with %s", state->ntp_server);
        LOG_INFO("preferences", "ntp synced with %s", state->ntp_server);
    } else {
        snprintf(state->status, sizeof(state->status), "Sync failed (no network or no NTP reply)");
    }
    datetime_refresh_live(state, registry);
    app_invalidate_all(app);
}

static inline int pref_control_row_h(void)
{
    return gui_app_control_h() + gui_space_1() * 2;
}

static int pref_heading_h(void)
{
    return gui_font_line_height(gui_font_title()) + gui_space_2();
}

struct WallpaperGridMetrics
{
    int columns;
    int gap;
    int card_w;
    int card_h;
    int image_h;
};

static WallpaperGridMetrics wallpaper_grid_metrics(int content_w)
{
    WallpaperGridMetrics m = {};
    m.columns = content_w >= gui_scaled_metric(460) ? 3 : 2;
    m.gap = gui_space_1_5();
    m.card_w = (content_w - m.gap * (m.columns - 1)) / m.columns;
    m.image_h = m.card_w > 0 ? (m.card_w - gui_space_1()) * 9 / 16 : 0;
    m.card_h = m.image_h + gui_line_height() + gui_space_2();
    return m;
}

static int wallpaper_grid_height(int content_w, int count)
{
    if (count <= 0)
        return 0;
    const WallpaperGridMetrics m = wallpaper_grid_metrics(content_w);
    const int rows = (count + m.columns - 1) / m.columns;
    return rows * m.card_h + (rows - 1) * m.gap;
}

static void wallpaper_card_load_preview(WallpaperCard &card, int width, int height, GuiThemeMode theme_mode)
{
    if (card.load_tried && card.preview_w == width && card.preview_h == height)
        return;
    gui_destroy_surface(&card.preview);
    card.preview_w = width;
    card.preview_h = height;
    card.load_tried = true;
    if (width <= 0 || height <= 0)
        return;

    Surface full = {};
    if (!gui_load_wallpaper(card.path, wallpaper_uowp_variant_for_theme(theme_mode), width, height,
                            WALLPAPER_PREVIEW_MAX_FILE_BYTES, &full))
        return;
    card.preview = gui_create_surface(width, height);
    if (card.preview.buffer)
        gui_blit_scaled_cover(&card.preview, &full);
    gui_destroy_surface(&full);
}

static int compute_preferences_content_height(PreferencesApp *st, int content_w)
{
    PreferencesState *state = &st->state;
    int gap = pref_group_gap();
    // The section heading lives in the headerbar band, not the scrolling body.
    int section_h = 0;
    int control_row = pref_control_row_h();

    if (state->section == PREF_SECTION_APPEARANCE) {
        section_h += control_row;       // theme
        section_h += gap + control_row; // accent
        section_h += gap + wallpaper_grid_height(content_w, st->wallpaper_count);
        section_h += gap + pref_boxed_row_h() + pref_boxed_slider_h(); // motion + Glass
        section_h += gap + gui_line_height();                          // status
    } else if (state->section == PREF_SECTION_DESKTOP) {
        section_h += 2 * pref_boxed_row_h() + pref_boxed_slider_h();
    } else if (state->section == PREF_SECTION_NETWORK) {
        section_h += 2 * pref_boxed_row_h();
        section_h += gap + gui_line_height() * 2;
    } else if (state->section == PREF_SECTION_DATETIME) {
        section_h += pref_boxed_row_h() + control_row; // NTP toggle + server/sync row
        section_h += gap + control_row;                // city search field
        // Results: matches while searching, otherwise the current-selection
        // row plus a search hint. A query with no hits shows one placeholder.
        const int rows = state->city_query[0] ? (state->city_match_count > 0 ? state->city_match_count : 1) : 2;
        section_h += rows * pref_boxed_row_h();
        section_h += gap + 3 * pref_kv_row_h(); // local time / offset / last synced
        section_h += gap + gui_line_height();   // status
    } else if (state->section == PREF_SECTION_SYSTEM) {
        section_h += pref_boxed_row_h();
        section_h += gap + control_row; // storage mode
        section_h += gap + gui_line_height();
    } else if (state->section == PREF_SECTION_DEVICES) {
        section_h += 2 * pref_boxed_slider_h();
        section_h += gap;
        int rows = state->device_count > 0 ? state->device_count : 1;
        section_h += rows * pref_boxed_row_h();
        section_h += gap + gui_line_height();
    } else { // PREF_SECTION_ABOUT
        int kv = pref_kv_row_h();
        int overview_h = gui_space_2() + gui_font_line_height(gui_font_title()) + gui_space_0_5() + gui_line_height() +
                         gui_space_0_5() + gui_line_height() + gui_space_2();
        section_h += overview_h;
        section_h += gap + 3 * kv; // runtime
        section_h += gap + 5 * kv; // display
        section_h += gap + 5 * kv; // memory
        section_h += gap + 4 * kv; // platform
    }
    return section_h;
}

static void preferences_menus(App *app)
{
    (void)app;
    MenuModel model;
    gui_menu_model_reset(&model);

    app_menus_add_help(&model, PREF_MENU_HELP);

    gui_menu_publish(&model);
}

static void draw_about_section(Surface *win, PreferencesState *state, int content_x, int content_w, int y)
{
    const AboutSnapshot &a = state->about;
    const SystemProfile &profile = a.profile;
    const MemInfo &mem = a.mem;
    const DisplayCaps &caps = a.caps;
    const SysTime &now = a.now;

    int gap = pref_group_gap();
    int kv = pref_kv_row_h();
    int space_2 = gui_space_2();

    // Overview card: product identity, build badge and commit line.
    int title_line_h = gui_font_line_height(gui_font_title());
    int line_h = gui_line_height();
    int overview_h = space_2 + title_line_h + gui_space_0_5() + line_h + gui_space_0_5() + line_h + space_2;
    gui_draw_boxed_container(win, content_x, y, content_w, overview_h);
    int oy = y + space_2;
    const char *build_label = profile.kernel_build_debug ? "Debug Build" : "Release Build";
    int badge_w = gui_measure_text(gui_font_default(), build_label) + gui_badge_pad_x() * 2;
    int badge_x = content_x + content_w - space_2 - badge_w;
    if (badge_x < content_x + gui_scaled_metric(140))
        badge_x = content_x + gui_scaled_metric(140);
    gui_draw_text_clipped(win, gui_font_title(), content_x + space_2, oy,
                          badge_x - (content_x + space_2) - gui_space_1(), "uniOS", g_gui_style.text, 0);
    int badge_y = oy + (title_line_h - gui_badge_h()) / 2;
    gui_draw_badge(win, badge_x, badge_y, build_label, g_gui_style.accent_soft, g_gui_style.text);
    oy += title_line_h + gui_space_0_5();

    char summary[128];
    snprintf(summary, sizeof(summary), "Commit %s  |  x86_64",
             profile.kernel_commit[0] ? profile.kernel_commit : "unknown");
    gui_draw_text_clipped(win, gui_font_default(), content_x + space_2, oy, content_w - space_2 * 2, summary,
                          g_gui_style.text_dim, 0);
    oy += line_h + gui_space_0_5();
    gui_draw_text_clipped(win, gui_font_default(), content_x + space_2, oy, content_w - space_2 * 2,
                          "Core system profile and runtime state", g_gui_style.text_muted, 0);
    y += overview_h + gap;

    char time_buf[64], uptime_buf[64], proc_buf[32];
    snprintf(time_buf, sizeof(time_buf), "%04u-%02u-%02u %02u:%02u:%02u", now.year, now.month, now.day, now.hour,
             now.minute, now.second);
    about_format_uptime(a.uptime_seconds, uptime_buf, sizeof(uptime_buf));
    snprintf(proc_buf, sizeof(proc_buf), "%d", a.proc_count);
    {
        int heights[3] = {kv, kv, kv};
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 3);
        Rect r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Local Time", time_buf);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Uptime", uptime_buf);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Processes", proc_buf);
    }
    y += 3 * kv + gap;

    char resolution[32], depth[32], nominal[32], measured[32], flags[96];
    snprintf(resolution, sizeof(resolution), "%ux%u", caps.width, caps.height);
    snprintf(depth, sizeof(depth), "%u-bit", caps.bpp);
    uint32_t nominal_millihz = caps.nominal_refresh_millihz
                                   ? caps.nominal_refresh_millihz
                                   : (caps.refresh_millihz ? caps.refresh_millihz : caps.refresh_hz * 1000u);
    about_format_refresh(nominal_millihz, nominal, sizeof(nominal));
    about_format_refresh(caps.measured_refresh_millihz, measured, sizeof(measured));
    about_format_display_flags(caps.flags, flags, sizeof(flags));
    {
        int heights[5] = {kv, kv, kv, kv, kv};
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 5);
        Rect r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Resolution", resolution);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Target Refresh", nominal);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Actual Refresh", measured);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Color Depth", depth);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Flags", flags);
    }
    y += 5 * kv + gap;

    char total[32], used[32], free_kb[32], heap_total[32], heap_used[32];
    about_format_size_kb(mem.total_kb, total, sizeof(total));
    about_format_size_kb(mem.used_kb, used, sizeof(used));
    about_format_size_kb(mem.free_kb, free_kb, sizeof(free_kb));
    about_format_size_kb(mem.heap_total_kb, heap_total, sizeof(heap_total));
    about_format_size_kb(mem.heap_used_kb, heap_used, sizeof(heap_used));
    {
        int heights[5] = {kv, kv, kv, kv, kv};
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 5);
        Rect r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Total", total);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Used", used);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Free", free_kb);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Heap Total", heap_total);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Heap Used", heap_used);
    }
    y += 5 * kv + gap;

    char cores_buf[16], timer_hz[32], bootloader[96];
    snprintf(cores_buf, sizeof(cores_buf), "%u", profile.cpu_count ? profile.cpu_count : 1u);
    snprintf(timer_hz, sizeof(timer_hz), "%u Hz", profile.timer_hz);
    if (profile.bootloader_version[0])
        snprintf(bootloader, sizeof(bootloader), "%s %s",
                 profile.bootloader_name[0] ? profile.bootloader_name : "Unknown", profile.bootloader_version);
    else
        snprintf(bootloader, sizeof(bootloader), "%s",
                 profile.bootloader_name[0] ? profile.bootloader_name : "Unknown");
    {
        int heights[4] = {kv, kv, kv, kv};
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 4);
        Rect r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "CPU Vendor", a.vendor);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "CPU Cores", cores_buf);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Timer", timer_hz);
        r = pref_group_next(&g, kv);
        pref_kv_row(win, &r, "Bootloader", bootloader);
    }
}

// One closest-city row: city (accent when it is the current zone) + dimmed
// country on the left, DST-correct UTC offset right-aligned. Hover/keyboard
// selection is a tonal wash like the Files list rows.
static void datetime_draw_city_row(Surface *win, const Rect *r, const char *city, const char *country,
                                   int offset_minutes, bool current, bool highlight)
{
    if (!win || !r || r->w <= 0 || r->h <= 0)
        return;
    if (highlight)
        gui_fill_rounded_rect(win, r->x, r->y, r->w, r->h, gui_radius_row(), gui_hover_wash_color());

    char offset_text[24];
    time_format_utc_offset(offset_text, sizeof(offset_text), offset_minutes);
    int text_y = gui_align_text_y(gui_font_default(), r->y, r->h);
    int offset_w = gui_measure_text(gui_font_default(), offset_text);
    int offset_x = r->x + r->w - gui_space_2() - offset_w;
    gui_draw_text_clipped(win, gui_font_default(), offset_x, text_y, offset_w, offset_text, g_gui_style.text_muted, 0);

    int city_x = r->x + gui_space_2();
    int city_w = gui_measure_text(gui_font_default(), city);
    int city_max_w = offset_x - gui_space_1() - city_x;
    gui_draw_text_clipped(win, gui_font_default(), city_x, text_y, city_max_w, city,
                          current ? g_gui_style.accent : g_gui_style.text, 0);
    int country_x = city_x + city_w + gui_space_1();
    if (country_x < offset_x - gui_space_1())
        gui_draw_text_clipped(win, gui_font_default(), country_x, text_y, offset_x - gui_space_1() - country_x, country,
                              g_gui_style.text_dim, 0);
}

static void draw_preferences(App *app, Surface *win)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    PreferencesState *state = &st->state;
    if (!win)
        return;
    GuiAppLayout layout = gui_app_begin(win);
    int view_w = layout.outer_w + layout.outer_x * 2;
    int view_h = layout.outer_h + layout.outer_y + gui_app_outer_padding();
    int pad = gui_app_outer_padding();

    // The split handle preserves a useful detail pane while allowing the nav
    // rail to adapt from compact labels to a wide browser.
    widget_sidebar_splitter_configure(&st->sidebar, view_w, view_h, gui_scaled_metric(480));
    int nav_w = st->sidebar.width;
    int detail_x = nav_w;
    int detail_w = view_w - nav_w;
    int content_x = detail_x + pad;
    int content_w = detail_w - pad * 2;
    int detail_content_h = compute_preferences_content_height(st, content_w);

    // Client-side scroll: the shared scroll view clamps the offset against this
    // frame's content and owns the wheel/thumb/track input plus the scrollbar
    // overlay. The nav rail and title band are viewport chrome.
    Rect detail_viewport = gui_rect_make(detail_x, gui_headerbar_h(), detail_w, view_h - gui_headerbar_h());
    int wheel_step = gui_scaled_metric(48);
    if (wheel_step < 16)
        wheel_step = 16;
    state->scroll.row_h = wheel_step;
    widget_scroll_view_configure(&state->scroll, detail_viewport, detail_w, pad + detail_content_h + pad);
    int scroll_y = state->scroll.scroll_y;

    memset(st->nav, 0, sizeof(st->nav));

    // Edge-to-edge split view: the nav rail is flush with the window frame and
    // spans the full visible height; the detail pane fills the rest. No nested
    // floating panels — structure comes from tone + a hairline divider.
    gui_fill_rect(win, 0, 0, nav_w, view_h, g_gui_style.app_surface);
    widget_sidebar_splitter_draw(win, &st->sidebar);
    gui_window_set_header_input(&st->sidebar.handle, 1);
    // Detail content starts below the headerbar deadzone.
    int detail_y = gui_headerbar_h() + pad;

    int sticky_nav_y = gui_headerbar_h() + pad;
    int y = detail_y - scroll_y;
    int gap = pref_group_gap();
    int control_row = pref_control_row_h();
    int tall = pref_boxed_row_h();

    if (state->section == PREF_SECTION_APPEARANCE) {
        const char *theme_labels[2] = {"Dark", "Light"};
        {
            int heights[1] = {control_row};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 1);
            Rect row = pref_group_next(&g, control_row);
            int text_y = gui_align_text_y(gui_font_default(), row.y, row.h);
            gui_draw_text_clipped(win, gui_font_default(), row.x + gui_space_2(), text_y, row.w / 2, "Theme",
                                  g_gui_style.text, 0);
            int seg_w = gui_scaled_metric(180);
            st->theme.rect = gui_rect_make(row.x + row.w - seg_w - gui_space_2(),
                                           row.y + (row.h - gui_app_control_h()) / 2, seg_w, gui_app_control_h());
            widget_segment_draw(win, &st->theme, theme_labels, 2, state->theme_mode == GUI_THEME_LIGHT ? 1 : 0);
        }
        y += control_row + gap;

        {
            int heights[1] = {control_row};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 1);
            Rect row = pref_group_next(&g, control_row);
            int text_y = gui_align_text_y(gui_font_default(), row.y, row.h);
            gui_draw_text_clipped(win, gui_font_default(), row.x + gui_space_2(), text_y, row.w / 2, "Accent",
                                  g_gui_style.text, 0);

            const int hit_size = gui_scaled_metric(28);
            const int hit_gap = gui_space_0_5();
            const int total_w = ACCENT_CHOICE_COUNT * hit_size + (ACCENT_CHOICE_COUNT - 1) * hit_gap;
            int hit_x = row.x + row.w - gui_space_2() - total_w;
            const int circle_r = gui_scaled_metric(8);
            for (int i = 0; i < ACCENT_CHOICE_COUNT; i++, hit_x += hit_size + hit_gap) {
                st->accent_rects[i] = gui_rect_make(hit_x, row.y, hit_size, row.h);
                const int cx = hit_x + hit_size / 2;
                const int cy = row.y + row.h / 2;
                const bool selected = state->accent_color == ACCENT_CHOICES[i].rgb;
                if (st->accent_regions.hovered == i)
                    gui_fill_circle(win, cx, cy, circle_r + gui_scaled_metric(5), gui_hover_wash_color());
                if (selected) {
                    gui_draw_circle_stroke(win, cx, cy, circle_r + gui_scaled_metric(4), gui_scaled_metric(2),
                                           g_gui_style.accent);
                }
                gui_fill_circle(win, cx, cy, circle_r, 0xFF000000u | ACCENT_CHOICES[i].rgb);
                gui_draw_circle_stroke(win, cx, cy, circle_r, 1, gui_hairline_color());
            }
        }
        y += control_row + gap;

        const WallpaperGridMetrics grid = wallpaper_grid_metrics(content_w);
        const int inset = gui_space_0_5();
        memset(st->wallpaper_card_rects, 0, sizeof(st->wallpaper_card_rects));
        for (int i = 0; i < st->wallpaper_count; i++) {
            const int col = i % grid.columns;
            const int row = i / grid.columns;
            Rect card_rect = gui_rect_make(content_x + col * (grid.card_w + grid.gap),
                                           y + row * (grid.card_h + grid.gap), grid.card_w, grid.card_h);
            st->wallpaper_card_rects[i] = card_rect;
            WallpaperCard &card = st->wallpapers[i];
            const bool selected = (i == 0 && wallpaper_is_default_family_path(state->wallpaper_path)) ||
                                  (i > 0 && strcmp(card.path, state->wallpaper_path) == 0);
            const bool hovered = st->wallpaper_regions.hovered == i;
            const int radius = gui_radius_card();
            gui_fill_rounded_rect(win, card_rect.x, card_rect.y, card_rect.w, card_rect.h, radius,
                                  selected ? g_gui_style.accent_soft : g_gui_style.app_surface);
            if (hovered && !selected) {
                gui_fill_rounded_rect(win, card_rect.x, card_rect.y, card_rect.w, card_rect.h, radius,
                                      gui_hover_wash_color());
            }

            const int image_x = card_rect.x + inset;
            const int image_y = card_rect.y + inset;
            const int image_w = card_rect.w - inset * 2;
            gui_fill_rect(win, image_x, image_y, image_w, grid.image_h, g_gui_style.app_surface_alt);
            const bool visible =
                card_rect.y + card_rect.h > detail_viewport.y && card_rect.y < detail_viewport.y + detail_viewport.h;
            if (visible)
                wallpaper_card_load_preview(card, image_w, grid.image_h, state->theme_mode);
            if (card.preview.buffer) {
                gui_blit_argb(win, card.preview.buffer, card.preview.width, card.preview.height, image_x, image_y);
            } else {
                const int glyph_size = gui_scaled_metric(28);
                gui_draw_glyph(win, image_x + (image_w - glyph_size) / 2, image_y + (grid.image_h - glyph_size) / 2,
                               glyph_size, GUI_GLYPH_FILE_IMAGE, g_gui_style.text_muted);
            }

            const int label_area_y = image_y + grid.image_h;
            const int label_y = label_area_y + (card_rect.y + card_rect.h - label_area_y - gui_line_height()) / 2;
            gui_draw_text_clipped(win, gui_font_default(), card_rect.x + gui_space_1(), label_y,
                                  card_rect.w - gui_space_2(), card.name,
                                  selected ? g_gui_style.text : g_gui_style.text_dim, 0);
            gui_draw_rounded_rect(win, card_rect.x, card_rect.y, card_rect.w, card_rect.h, radius,
                                  selected ? g_gui_style.accent
                                           : (hovered ? g_gui_style.text_muted : g_gui_style.border));
        }
        y += wallpaper_grid_height(content_w, st->wallpaper_count) + gap;

        {
            int heights[2] = {tall, pref_boxed_slider_h()};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 2);
            st->animations.rect = pref_group_next(&g, tall);
            widget_toggle_draw(win, &st->animations, "Motion", "Animate window and system transitions",
                               state->animations_enabled);
            st->transparency.rect = pref_group_next(&g, pref_boxed_slider_h());
            widget_slider_draw(win, &st->transparency, "Glass", 255);
        }
        y += tall + pref_boxed_slider_h() + gap;

        gui_draw_string(win, content_x, y, state->status, g_gui_style.text_muted, 0);
    } else if (state->section == PREF_SECTION_DESKTOP) {
        int heights[3] = {tall, tall, pref_boxed_slider_h()};
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 3);
        st->grid.rect = pref_group_next(&g, tall);
        widget_toggle_draw(win, &st->grid, "Show desktop grid", nullptr,
                           (state->system_flags & SYSTEM_FLAG_SHOW_DESKTOP_GRID) != 0);
        st->seconds.rect = pref_group_next(&g, tall);
        widget_toggle_draw(win, &st->seconds, "Show seconds in menu bar clock", nullptr,
                           (state->system_flags & SYSTEM_FLAG_CLOCK_SHOW_SECONDS) != 0);
        st->volume.rect = pref_group_next(&g, pref_boxed_slider_h());
        widget_slider_draw(win, &st->volume, "Volume", 100);
    } else if (state->section == PREF_SECTION_NETWORK) {
        if (!state->net_valid)
            refresh_network_status(state);
        const NetStatus *net = &state->net;
        const char *nic = "none";
        if (net->nic == NET_NIC_E1000)
            nic = "e1000";
        else if (net->nic == NET_NIC_RTL8139)
            nic = "rtl8139";
        const char *rows[6][2] = {{"Interface", nic},      {"Link", net->link_up ? "up" : "down"},
                                  {"IP address", nullptr}, // filled below (formatted dotted quads)
                                  {"Netmask", nullptr},    {"Gateway", nullptr},
                                  {"DNS", nullptr}};
        char ip_text[4][20];
        const uint32_t addrs[4] = {net->ip, net->netmask, net->gateway, net->dns};
        for (int i = 0; i < 4; i++) {
            snprintf(ip_text[i], sizeof(ip_text[i]), "%u.%u.%u.%u", addrs[i] & 0xFF, (addrs[i] >> 8) & 0xFF,
                     (addrs[i] >> 16) & 0xFF, (addrs[i] >> 24) & 0xFF);
            rows[i + 2][1] = ip_text[i];
        }
        int heights[7];
        for (int i = 0; i < 6; i++)
            heights[i] = control_row;
        heights[6] = control_row;
        PrefGroup g;
        pref_group_begin(win, &g, content_x, y, content_w, heights, 7);
        for (int i = 0; i < 6; i++) {
            Rect row = pref_group_next(&g, control_row);
            int text_y = gui_align_text_y(gui_font_default(), row.y, row.h);
            gui_draw_text_clipped(win, gui_font_default(), row.x + gui_space_2(), text_y, row.w / 2, rows[i][0],
                                  g_gui_style.text, 0);
            const char *value = rows[i][1];
            if (!state->net_valid)
                value = "unavailable";
            else if (i >= 2 && addrs[i - 2] == 0)
                value = "not configured";
            gui_draw_text_clipped(win, gui_font_default(), row.x + row.w / 2, text_y, row.w / 2 - gui_space_4(), value,
                                  g_gui_style.text_muted, 0);
        }
        {
            Rect row = pref_group_next(&g, control_row);
            int cy = row.y + (row.h - gui_app_control_h()) / 2;
            int renew_w = gui_scaled_metric(150);
            st->renew.rect = gui_rect_make(row.x + row.w - renew_w - gui_space_2(), cy, renew_w, gui_app_control_h());
            widget_button_draw(win, &st->renew, "Renew DHCP Lease", true, false);
        }
        y += 7 * control_row + gap;
        gui_draw_string(win, content_x, y, "DHCP is the only address source; renew the lease with the button above.",
                        g_gui_style.text_muted, 0);
        gui_draw_string(win, content_x, y + gui_line_height(), state->status, g_gui_style.text_muted, 0);
    } else if (state->section == PREF_SECTION_DATETIME) {
        city_db_load();
        const int city_rows = state->city_query[0] ? (state->city_match_count > 0 ? state->city_match_count : 1) : 2;

        // Group 1: automatic sync toggle, then the server field + Sync Now.
        {
            int heights[2] = {tall, control_row};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 2);
            st->ntp_toggle.rect = pref_group_next(&g, tall);
            widget_toggle_draw(win, &st->ntp_toggle, "Set time automatically", "Sync with network time servers",
                               state->ntp_enabled);
            Rect row = pref_group_next(&g, control_row);
            int cy = row.y + (row.h - gui_app_control_h()) / 2;
            int sync_w = gui_scaled_metric(110);
            int right_edge = row.x + row.w - gui_space_2();
            st->sync_now.rect = gui_rect_make(right_edge - sync_w, cy, sync_w, gui_app_control_h());
            st->server_rect =
                gui_rect_make(row.x + gui_space_2(), cy, st->sync_now.rect.x - gui_space_1() - (row.x + gui_space_2()),
                              gui_app_control_h());
            widget_field_draw(win, &st->server_field, st->server_rect.x, st->server_rect.y, st->server_rect.w,
                              st->server_rect.h);
            widget_button_draw(win, &st->sync_now, "Sync Now", true, false);
        }
        y += tall + control_row + gap;

        // Group 2: closest-city search field + result rows.
        {
            int heights[CITY_RESULTS_MAX + 1];
            heights[0] = control_row;
            for (int i = 0; i < city_rows; i++)
                heights[i + 1] = tall;
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, city_rows + 1);
            Rect row = pref_group_next(&g, control_row);
            int cy = row.y + (row.h - gui_app_control_h()) / 2;
            st->search_rect = gui_rect_make(row.x + gui_space_2(), cy, row.w - gui_space_2() * 2, gui_app_control_h());
            widget_field_draw(win, &st->city_field, st->search_rect.x, st->search_rect.y, st->search_rect.w,
                              st->search_rect.h);
            if (!state->city_query[0] && !st->city_field.focused) {
                int text_y = gui_align_text_y(gui_font_default(), st->search_rect.y, st->search_rect.h);
                gui_draw_text_clipped(win, gui_font_default(), st->search_rect.x + gui_space_1(), text_y,
                                      st->search_rect.w - gui_space_2(), "Search for a city", g_gui_style.text_muted,
                                      0);
            }

            memset(st->city_row_rects, 0, sizeof(st->city_row_rects));
            if (!state->city_query[0]) {
                // No query: the current zone plus a search hint.
                Rect r = pref_group_next(&g, tall);
                datetime_draw_city_row(win, &r, state->tz_city, state->tz_country, datetime_current_offset(state), true,
                                       false);
                r = pref_group_next(&g, tall);
                int text_y = gui_align_text_y(gui_font_default(), r.y, r.h);
                gui_draw_text_clipped(win, gui_font_default(), r.x + gui_space_2(), text_y, r.w - gui_space_4(),
                                      "Type a city name to search", g_gui_style.text_muted, 0);
            } else if (state->city_match_count == 0) {
                Rect r = pref_group_next(&g, tall);
                int text_y = gui_align_text_y(gui_font_default(), r.y, r.h);
                gui_draw_text_clipped(win, gui_font_default(), r.x + gui_space_2(), text_y, r.w - gui_space_4(),
                                      "No matching cities", g_gui_style.text_muted, 0);
            } else {
                const int64_t utc = (int64_t)get_utc_epoch();
                for (int i = 0; i < state->city_match_count; i++) {
                    Rect r = pref_group_next(&g, tall);
                    st->city_row_rects[i] = r;
                    const CityEntry *e = &s_cities[state->city_matches[i]];
                    const bool current =
                        strcmp(e->city, state->tz_city) == 0 && strcmp(e->country, state->tz_country) == 0;
                    const bool highlight = i == st->city_rows.hovered || i == state->city_selected;
                    datetime_draw_city_row(win, &r, e->city, e->country,
                                           time_tz_offset_minutes(e->rule, e->std_minutes, utc), current, highlight);
                }
            }
        }
        y += control_row + city_rows * tall + gap;

        // Group 3: live readouts.
        {
            char time_buf[32], offset_buf[24], synced_buf[48];
            snprintf(time_buf, sizeof(time_buf), "%02u:%02u:%02u", state->time_now.hour, state->time_now.minute,
                     state->time_now.second);
            time_format_utc_offset(offset_buf, sizeof(offset_buf), datetime_current_offset(state));
            if (state->last_sync_epoch == 0) {
                strlcpy(synced_buf, state->ntp_enabled ? "Never" : "Disabled", sizeof(synced_buf));
            } else {
                SysTime synced;
                time_sys_from_epoch((int64_t)state->last_sync_epoch + datetime_current_offset(state) * 60, &synced);
                snprintf(synced_buf, sizeof(synced_buf), "%02u:%02u:%02u", synced.hour, synced.minute, synced.second);
            }
            int heights[3] = {pref_kv_row_h(), pref_kv_row_h(), pref_kv_row_h()};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 3);
            Rect r = pref_group_next(&g, pref_kv_row_h());
            pref_kv_row(win, &r, "Local time", time_buf);
            r = pref_group_next(&g, pref_kv_row_h());
            pref_kv_row(win, &r, "UTC offset", offset_buf);
            r = pref_group_next(&g, pref_kv_row_h());
            pref_kv_row(win, &r, "Last synced", synced_buf);
        }
        y += 3 * pref_kv_row_h() + gap;
        gui_draw_string(win, content_x, y, state->status, g_gui_style.text_muted, 0);
    } else if (state->section == PREF_SECTION_SYSTEM) {
        {
            int heights[1] = {tall};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 1);
            st->terminal.rect = pref_group_next(&g, tall);
            widget_toggle_draw(win, &st->terminal, "Open Terminal at startup", nullptr,
                               (state->system_flags & SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT) != 0);
        }
        y += tall + gap;

        const char *storage_labels[3] = {"Off", "Read-Only", "Writable"};
        {
            int heights[1] = {control_row};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 1);
            Rect row = pref_group_next(&g, control_row);
            int text_y = gui_align_text_y(gui_font_default(), row.y, row.h);
            gui_draw_text_clipped(win, gui_font_default(), row.x + gui_space_2(), text_y, row.w / 2, "Storage Mode",
                                  g_gui_style.text, 0);
            int seg_w = gui_scaled_metric(260);
            if (seg_w > row.w - gui_scaled_metric(140))
                seg_w = row.w - gui_scaled_metric(140);
            st->storage.rect = gui_rect_make(row.x + row.w - seg_w - gui_space_2(),
                                             row.y + (row.h - gui_app_control_h()) / 2, seg_w, gui_app_control_h());
            widget_segment_draw(win, &st->storage, storage_labels, 3, state->storage_mode);
        }
        y += control_row + gap;
        gui_draw_string(win, content_x, y, state->status, g_gui_style.text_muted, 0);
    } else if (state->section == PREF_SECTION_DEVICES) {
        {
            int heights[2] = {pref_boxed_slider_h(), pref_boxed_slider_h()};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 2);
            st->pointer_speed.rect = pref_group_next(&g, pref_boxed_slider_h());
            // The slider value is already a percent of 1.0x, so show it directly;
            // the generic readout would divide by the 200 max and halve it.
            char speed_text[16];
            snprintf(speed_text, sizeof(speed_text), "%u%%", st->pointer_speed.value);
            widget_slider_draw_ex(win, &st->pointer_speed, "Pointer speed", POINTER_SPEED_MAX, speed_text);
            st->key_repeat.rect = pref_group_next(&g, pref_boxed_slider_h());
            widget_slider_draw(win, &st->key_repeat, "Key repeat rate", 100);
        }
        y += 2 * pref_boxed_slider_h() + gap;

        if (state->device_count <= 0) {
            int heights[1] = {tall};
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, 1);
            Rect row = pref_group_next(&g, tall);
            int text_y = gui_align_text_y(gui_font_default(), row.y, row.h);
            gui_draw_text_clipped(win, gui_font_default(), row.x + gui_space_2(), text_y, row.w - gui_space_4(),
                                  "No input devices detected.", g_gui_style.text_muted, 0);
        } else {
            int heights[INPUT_MAX_DEVICES];
            for (int i = 0; i < state->device_count; i++)
                heights[i] = tall;
            PrefGroup g;
            pref_group_begin(win, &g, content_x, y, content_w, heights, state->device_count);
            for (int i = 0; i < state->device_count; i++) {
                // Bind the row rect to the toggle: draw and hit-testing both
                // bail on an empty rect, so the widget needs its rect set.
                st->device_toggles[i].rect = pref_group_next(&g, tall);
                char detail[48];
                if (state->devices[i].vendor_id != 0 || state->devices[i].product_id != 0)
                    snprintf(detail, sizeof(detail), "%04X:%04X", state->devices[i].vendor_id,
                             state->devices[i].product_id);
                else
                    strlcpy(detail, "Built-in", sizeof(detail));
                widget_toggle_draw(win, &st->device_toggles[i], state->devices[i].name, detail,
                                   state->devices[i].enabled);
            }
        }
        y += (state->device_count > 0 ? state->device_count : 1) * tall + gap;
        gui_draw_string(win, content_x, y, state->status, g_gui_style.text_muted, 0);
    } else { // PREF_SECTION_ABOUT
        if (!state->about_ready) {
            about_collect_snapshot(&state->about);
            state->about_ready = true;
        }
        draw_about_section(win, state, content_x, content_w, y);
    }

    // Sticky nav rail.
    const char *nav_labels[PREF_SECTION_COUNT] = {"Appearance", "Desktop", "Network", "Date & Time",
                                                  "System",     "Devices", "About"};
    const GuiGlyphKind nav_glyphs[PREF_SECTION_COUNT] = {GUI_GLYPH_APPEARANCE, GUI_GLYPH_DESKTOP,  GUI_GLYPH_NETWORK,
                                                         GUI_GLYPH_CLOCK,      GUI_GLYPH_SETTINGS, GUI_GLYPH_DEVICES,
                                                         GUI_GLYPH_INFO};
    int pill_inset = gui_scaled_metric(8);
    int nav_item_h = gui_app_nav_h();
    int nav_pitch = nav_item_h + gui_app_row_gap();
    for (int i = 0; i < PREF_SECTION_COUNT; i++) {
        int item_x = pill_inset;
        int item_y = sticky_nav_y + i * nav_pitch;
        int item_w = nav_w - pill_inset * 2;
        st->nav[i] = gui_rect_make(item_x, item_y, item_w, nav_item_h);
        gui_app_draw_nav_item(win, st->nav[i].x, st->nav[i].y, st->nav[i].w, st->nav[i].h, nav_glyphs[i], nav_labels[i],
                              state->section == i, st->nav_hover == i);
    }

    // Sticky headerbar over the detail pane: an opaque band carrying the active
    // section title, so the band is viewport content instead of dead space.
    // Drawn last so scrolled content slides beneath it.
    // The title is not interactive, so the band around it remains draggable.
    {
        int band_x = nav_w;
        int band_w = view_w - band_x;
        gui_fill_rect(win, band_x, 0, band_w, gui_headerbar_h(), g_gui_style.app_bg);
        const char *section_titles[PREF_SECTION_COUNT] = {"Appearance", "Desktop", "Network", "Date & Time",
                                                          "System",     "Devices", "About"};
        int title_x = content_x > gui_traffic_lights_w() ? content_x : gui_traffic_lights_w() + gui_space_1();
        int title_y = gui_align_text_y(gui_font_title(), 0, gui_headerbar_h());
        gui_draw_text_clipped(win, gui_font_title(), title_x, title_y, view_w - title_x - pad,
                              section_titles[state->section], g_gui_style.text, 0);
    }

    // Scrollbar overlay on the detail pane's right edge (only when it overflows).
    widget_scroll_view_draw(&state->scroll, win);

    if (st->help.open) {
        static const char *tips[] = {
            "Pick a section on the left to change its settings",
            "Theme, accent, wallpaper and toggles apply immediately",
            "Date & Time syncs the clock over NTP; search a city to set the zone",
            "Devices lists connected mice and keyboards; toggles freeze a source",
            "Pointer speed and key repeat apply to all input devices",
            "Storage mode controls whether changes persist to /data",
            "Settings marked session-only reset on the next boot",
        };
        widget_help_draw(win, view_w, view_h, "Settings Help", tips, 7);
    }
}

static void preferences_draw(App *app, Surface *canvas)
{
    draw_preferences(app, canvas);
}

static void preferences_sync_from_registry(PreferencesApp *st, Registry *registry)
{
    if (!registry)
        return;
    PreferencesState *state = &st->state;
    const GuiThemeMode previous_theme = state->theme_mode;
    state->theme_mode = (registry->theme_mode == GUI_THEME_LIGHT) ? GUI_THEME_LIGHT : GUI_THEME_DARK;
    if (state->theme_mode != previous_theme)
        wallpaper_cards_reset_previews(st);
    state->accent_color = registry->accent_color & 0x00FFFFFFu;
    state->system_flags = registry->system_flags;
    state->animations_enabled = registry->animations_enabled;
    state->transparency_level = registry->transparency_level > 255 ? 255 : registry->transparency_level;
    state->volume_level = registry->volume_level <= 100 ? registry->volume_level : 100;
    st->transparency.value = state->transparency_level;
    st->volume.value = state->volume_level;
    st->pointer_speed.value = pointer_mult_to_slider(state->input_pointer_speed);
    st->key_repeat.value = key_repeat_rate_to_slider(state->input_repeat_rate);
    if (registry->wallpaper_active[0])
        strlcpy(state->wallpaper_path, registry->wallpaper_active, sizeof(state->wallpaper_path));
}

static void preferences_settings(App *app)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    preferences_sync_from_registry(st, gui_registry());
    app_invalidate_all(app);
}

static void preferences_menu(App *app, uint32_t cmd)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    if (cmd == PREF_MENU_HELP) {
        st->help.open = true;
        app_invalidate_all(app);
    } else if (cmd == MENU_CMD_PREFERENCES_ABOUT) {
        st->state.section = PREF_SECTION_ABOUT;
        st->state.scroll.scroll_y = 0;
        app_invalidate_all(app);
    }
}

static void preferences_clear_hover(PreferencesApp *st)
{
    st->nav_hover = -1;
    widget_toggle_reset(&st->animations);
    widget_slider_reset(&st->transparency);
    widget_toggle_reset(&st->grid);
    widget_toggle_reset(&st->seconds);
    widget_toggle_reset(&st->terminal);
    for (int i = 0; i < INPUT_MAX_DEVICES; i++)
        widget_toggle_reset(&st->device_toggles[i]);
    widget_slider_reset(&st->volume);
    widget_slider_reset(&st->pointer_speed);
    widget_slider_reset(&st->key_repeat);
    widget_segment_reset(&st->theme);
    widget_segment_reset(&st->storage);
    widget_regions_reset(&st->wallpaper_regions);
    widget_regions_reset(&st->accent_regions);
    widget_button_reset(&st->sync_now);
    widget_toggle_reset(&st->ntp_toggle);
    widget_regions_reset(&st->city_rows);
    st->server_field.hovered = false;
    st->city_field.hovered = false;
}

// Damage only the scrolling body. The fixed nav rail and title band are
// viewport chrome and are not repainted by a body-only damage.
static void preferences_invalidate_body(App *app)
{
    int view_w = app_view_w(app);
    int view_h = app_view_h(app);
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    int nav_w = st->sidebar.width;
    int top = gui_headerbar_h();
    int body_w = view_w - nav_w;
    int body_h = view_h - top;
    if (body_w > 0 && body_h > 0)
        app_invalidate(app, nav_w, top, body_w, body_h);
}

static void preferences_event(App *app, const Event *ev)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    PreferencesState *state = &st->state;
    Registry *registry = gui_registry();

    switch (ev->type) {
        case EVT_UNFOCUS:
        case EVT_MOUSE_LEAVE:
            if (st->sidebar.dragging)
                app_setting_save_int("preferences_sidebar_width", st->sidebar.width);
            widget_sidebar_splitter_event(&st->sidebar, ev);
            widget_scroll_view_event(&state->scroll, ev);
            preferences_clear_hover(st);
            app_invalidate_all(app);
            break;

        case EVT_MOUSE_SCROLL: {
            if (st->help.open)
                break;
            // Client-owned scrolling: cached widget rects move with the body,
            // so drop hover until the repaint re-establishes it. The fixed nav
            // rail keeps its hover because a body-only damage does not repaint it.
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                int nav_hover = st->nav_hover;
                preferences_clear_hover(st);
                st->nav_hover = nav_hover;
                preferences_invalidate_body(app);
            }
            break;
        }

        case EVT_MOUSE_MOVE: {
            int splitter_rc = widget_sidebar_splitter_event(&st->sidebar, ev);
            if (splitter_rc & WIDGET_CHANGED)
                app_invalidate_all(app);
            if (st->sidebar.dragging)
                break;
            // Slider drags are global (a drag started in one section continues
            // until release) so they are handled before the section gate.
            if (st->transparency.dragging) {
                if (widget_slider_event(&st->transparency, ev, 255) & WIDGET_CHANGED) {
                    state->transparency_level = st->transparency.value;
                    publish_system_settings(*state, registry);
                }
                app_invalidate_all(app);
                break;
            }
            if (st->volume.dragging) {
                if (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED) {
                    state->volume_level = st->volume.value;
                    publish_system_settings(*state, registry);
                }
                app_invalidate_all(app);
                break;
            }
            if (st->pointer_speed.dragging) {
                // Track the value but do not apply it to the kernel yet: the
                // slider maps absolute pointer position, and changing pointer
                // speed mid-drag scales the very pointer doing the dragging
                // (a feedback loop that makes the knob run away). Apply on
                // release instead.
                if (widget_slider_event(&st->pointer_speed, ev, POINTER_SPEED_MAX) & WIDGET_CHANGED) {
                    if (st->pointer_speed.value < POINTER_SPEED_MIN)
                        st->pointer_speed.value = POINTER_SPEED_MIN;
                    state->input_pointer_speed = pointer_speed_to_mult(st->pointer_speed.value);
                }
                app_invalidate_all(app);
                break;
            }
            if (st->key_repeat.dragging) {
                if (widget_slider_event(&st->key_repeat, ev, 100) & WIDGET_CHANGED) {
                    state->input_repeat_rate = key_repeat_slider_to_rate(st->key_repeat.value);
                    input_set_repeat_rate(state->input_repeat_delay, state->input_repeat_rate);
                }
                app_invalidate_all(app);
                break;
            }
            // A scrollbar thumb drag is global like a slider drag: it continues
            // until release regardless of what is under the pointer.
            if (state->scroll.dragging_v) {
                if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                    int nav_hover = st->nav_hover;
                    preferences_clear_hover(st);
                    st->nav_hover = nav_hover;
                    preferences_invalidate_body(app);
                }
                break;
            }
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED)
                preferences_invalidate_body(app);
            int previous_nav = st->nav_hover;
            st->nav_hover = widget_hit_rects(st->nav, PREF_SECTION_COUNT, ev->mouse.x, ev->mouse.y);
            bool changed = st->nav_hover != previous_nav;
            // Only dispatch hover for the current section's widgets; the others
            // hold stale rects from their own draw and must not be hit-tested.
            switch (state->section) {
                case PREF_SECTION_APPEARANCE:
                    changed |= (widget_segment_event(&st->theme, ev, 2, nullptr) & WIDGET_CHANGED) != 0;
                    changed |=
                        (widget_regions_event(&st->accent_regions, st->accent_rects, ACCENT_CHOICE_COUNT, ev, nullptr) &
                         WIDGET_CHANGED) != 0;
                    changed |= (widget_regions_event(&st->wallpaper_regions, st->wallpaper_card_rects,
                                                     st->wallpaper_count, ev, nullptr) &
                                WIDGET_CHANGED) != 0;
                    changed |= (widget_toggle_event(&st->animations, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_slider_event(&st->transparency, ev, 255) & WIDGET_CHANGED) != 0;
                    break;
                case PREF_SECTION_DESKTOP:
                    changed |= (widget_toggle_event(&st->grid, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_toggle_event(&st->seconds, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED) != 0;
                    break;
                case PREF_SECTION_NETWORK:
                    changed |= (widget_button_event(&st->renew, ev) & WIDGET_CHANGED) != 0;
                    break;
                case PREF_SECTION_DATETIME:
                    changed |= (widget_toggle_event(&st->ntp_toggle, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_button_event(&st->sync_now, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_field_event(&st->server_field, st->server_rect, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_field_event(&st->city_field, st->search_rect, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_regions_event(&st->city_rows, st->city_row_rects, state->city_match_count, ev,
                                                     nullptr) &
                                WIDGET_CHANGED) != 0;
                    break;
                case PREF_SECTION_SYSTEM:
                    changed |= (widget_toggle_event(&st->terminal, ev) & WIDGET_CHANGED) != 0;
                    changed |= (widget_segment_event(&st->storage, ev, 3, nullptr) & WIDGET_CHANGED) != 0;
                    break;
                case PREF_SECTION_DEVICES:
                    changed |= (widget_slider_event(&st->pointer_speed, ev, POINTER_SPEED_MAX) & WIDGET_CHANGED) != 0;
                    changed |= (widget_slider_event(&st->key_repeat, ev, 100) & WIDGET_CHANGED) != 0;
                    for (int i = 0; i < state->device_count; i++)
                        changed |= (widget_toggle_event(&st->device_toggles[i], ev) & WIDGET_CHANGED) != 0;
                    break;
            }
            if (changed)
                app_invalidate_all(app);
            break;
        }

        case EVT_MOUSE_DOWN: {
            if (ev->mouse.button != 1)
                break;
            if (st->help.open) {
                if (widget_help_event(&st->help, ev))
                    app_invalidate_all(app);
                break;
            }
            int splitter_rc = widget_sidebar_splitter_event(&st->sidebar, ev);
            if (splitter_rc & WIDGET_CHANGED)
                app_invalidate_all(app);
            if (st->sidebar.dragging)
                break;

            // Scrollbar thumb grab / track page-jump takes priority over the
            // content; off the scrollbar the widget reports nothing.
            if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED) {
                preferences_invalidate_body(app);
                break;
            }

            // Navigation is always live (its rects are recomputed every frame).
            int nav_index = widget_hit_rects(st->nav, PREF_SECTION_COUNT, ev->mouse.x, ev->mouse.y);
            if (nav_index >= 0 && nav_index != state->section) {
                state->section = nav_index;
                if (state->section == PREF_SECTION_DEVICES)
                    refresh_input_devices(state);
                if (state->section == PREF_SECTION_NETWORK)
                    refresh_network_status(state);
                if (state->section == PREF_SECTION_DATETIME) {
                    city_db_load();
                    city_search_recompute(state);
                    datetime_refresh_live(state, registry);
                }
                // The previous section's widgets keep stale hover flags that
                // must not survive the switch (they would re-light when the
                // user returns until the next mouse move). A new section also
                // starts at its top like every tabbed settings UI.
                state->scroll.scroll_y = 0;
                preferences_clear_hover(st);
                app_invalidate_all(app);
                break;
            }

            // Per-section dispatch: only the current section's widgets have
            // valid rects, so stale rects can no longer steal a click.
            switch (state->section) {
                case PREF_SECTION_APPEARANCE: {
                    int seg_index = -1;
                    if (widget_segment_event(&st->theme, ev, 2, &seg_index) & WIDGET_CLICKED) {
                        bool wallpaper_tracks_theme = wallpaper_is_default_family_path(state->wallpaper_path);
                        state->theme_mode = (seg_index == 1) ? GUI_THEME_LIGHT : GUI_THEME_DARK;
                        wallpaper_cards_reset_previews(st);
                        if (wallpaper_tracks_theme) {
                            strlcpy(state->wallpaper_path, wallpaper_default_path_for_theme(state->theme_mode),
                                    sizeof(state->wallpaper_path));
                        }
                        apply_settings(state, registry, "Theme updated", "Theme applied for this session");
                        gui_sync_theme_from_registry();
                        app_invalidate_all(app);
                        break;
                    }
                    int accent_index = -1;
                    int accent_rc = widget_regions_event(&st->accent_regions, st->accent_rects, ACCENT_CHOICE_COUNT, ev,
                                                         &accent_index);
                    if (accent_rc & WIDGET_CLICKED) {
                        state->accent_color = ACCENT_CHOICES[accent_index].rgb;
                        apply_settings(state, registry, "Accent updated", "Accent applied for this session");
                        gui_sync_theme_from_registry();
                        app_invalidate_all(app);
                        break;
                    }
                    int wallpaper_index = -1;
                    int wallpaper_rc = widget_regions_event(&st->wallpaper_regions, st->wallpaper_card_rects,
                                                            st->wallpaper_count, ev, &wallpaper_index);
                    if (wallpaper_rc & WIDGET_CLICKED) {
                        apply_wallpaper(state, registry, st->wallpapers[wallpaper_index].path);
                        app_invalidate_all(app);
                        break;
                    }
                    if ((accent_rc | wallpaper_rc) & WIDGET_CHANGED)
                        app_invalidate_all(app);
                    if (widget_toggle_event(&st->animations, ev) & WIDGET_CLICKED) {
                        state->animations_enabled = !state->animations_enabled;
                        apply_settings(state, registry, "Animations updated", "Animations applied for this session");
                        app_invalidate_all(app);
                        break;
                    }
                    int glass_rc = widget_slider_event(&st->transparency, ev, 255);
                    if (glass_rc & WIDGET_CHANGED) {
                        state->transparency_level = st->transparency.value;
                        publish_system_settings(*state, registry);
                        app_invalidate_all(app);
                    }
                    if (st->transparency.dragging)
                        break;
                    break;
                }
                case PREF_SECTION_DESKTOP: {
                    if (widget_toggle_event(&st->grid, ev) & WIDGET_CLICKED) {
                        state->system_flags ^= SYSTEM_FLAG_SHOW_DESKTOP_GRID;
                        apply_settings(state, registry, "Desktop setting updated",
                                       "Desktop setting applied for this session");
                        app_invalidate_all(app);
                        break;
                    }
                    if (widget_toggle_event(&st->seconds, ev) & WIDGET_CLICKED) {
                        state->system_flags ^= SYSTEM_FLAG_CLOCK_SHOW_SECONDS;
                        apply_settings(state, registry, "Clock setting updated",
                                       "Clock setting applied for this session");
                        app_invalidate_all(app);
                        break;
                    }
                    if (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED) {
                        state->volume_level = st->volume.value;
                        publish_system_settings(*state, registry);
                        app_invalidate_all(app);
                    }
                    break;
                }
                case PREF_SECTION_NETWORK: {
                    if (widget_button_event(&st->renew, ev) & WIDGET_CLICKED) {
                        snprintf(state->status, sizeof(state->status), "Renewing DHCP lease...");
                        app_invalidate_all(app);
                        app_commit(app);

                        errno = 0;
                        const int r = net_renew();
                        const int renew_err = r < 0 ? errno : 0;
                        refresh_network_status(state);
                        if (r == 0)
                            snprintf(state->status, sizeof(state->status), "DHCP lease renewed");
                        else if (renew_err == EBUSY)
                            snprintf(state->status, sizeof(state->status), "A renew is already in progress");
                        else if (renew_err == ENODEV)
                            snprintf(state->status, sizeof(state->status), "No network device");
                        else if (renew_err == EAGAIN)
                            snprintf(state->status, sizeof(state->status), "Network not initialized yet");
                        else
                            snprintf(state->status, sizeof(state->status), "DHCP renew failed (no ACK)");
                        app_invalidate_all(app);
                        break;
                    }
                    break;
                }
                case PREF_SECTION_DATETIME: {
                    if (widget_toggle_event(&st->ntp_toggle, ev) & WIDGET_CLICKED) {
                        state->ntp_enabled = !state->ntp_enabled;
                        apply_settings(state, registry, "Time settings updated",
                                       "Time settings applied for this session");
                        gui_time_sync_request(registry);
                        app_invalidate_all(app);
                        break;
                    }
                    // Sync Now presses here; the exchange fires on mouse-up.
                    if (widget_button_event(&st->sync_now, ev) & WIDGET_CHANGED)
                        app_invalidate_all(app);
                    if (widget_field_event(&st->server_field, st->server_rect, ev) & WIDGET_CHANGED)
                        app_invalidate_all(app);
                    if (widget_field_event(&st->city_field, st->search_rect, ev) & WIDGET_CHANGED)
                        app_invalidate_all(app);
                    int row_index = -1;
                    if (widget_regions_event(&st->city_rows, st->city_row_rects, state->city_match_count, ev,
                                             &row_index) &
                        WIDGET_CLICKED) {
                        if (row_index >= 0 && row_index < state->city_match_count)
                            datetime_select_city(app, st, state->city_matches[row_index]);
                    }
                    break;
                }
                case PREF_SECTION_SYSTEM: {
                    if (widget_toggle_event(&st->terminal, ev) & WIDGET_CLICKED) {
                        state->system_flags ^= SYSTEM_FLAG_LAUNCH_TERMINAL_ON_BOOT;
                        apply_settings(state, registry, "Startup setting updated",
                                       "Startup setting applied for this session");
                        app_invalidate_all(app);
                        break;
                    }
                    int seg_index = -1;
                    if (widget_segment_event(&st->storage, ev, 3, &seg_index) & WIDGET_CLICKED) {
                        if (gui_request_storage_mode(registry, seg_index))
                            snprintf(state->status, sizeof(state->status), "Storage Mode update requested");
                        else
                            snprintf(state->status, sizeof(state->status), "Failed to update Storage Mode");
                        app_invalidate_all(app);
                    }
                    break;
                }
                case PREF_SECTION_DEVICES: {
                    if (widget_slider_event(&st->pointer_speed, ev, POINTER_SPEED_MAX) & WIDGET_CHANGED) {
                        // Defer the kernel apply to release (see the drag path).
                        if (st->pointer_speed.value < POINTER_SPEED_MIN)
                            st->pointer_speed.value = POINTER_SPEED_MIN;
                        state->input_pointer_speed = pointer_speed_to_mult(st->pointer_speed.value);
                        app_invalidate_all(app);
                        break;
                    }
                    if (widget_slider_event(&st->key_repeat, ev, 100) & WIDGET_CHANGED) {
                        state->input_repeat_rate = key_repeat_slider_to_rate(st->key_repeat.value);
                        input_set_repeat_rate(state->input_repeat_delay, state->input_repeat_rate);
                        app_invalidate_all(app);
                        break;
                    }
                    for (int i = 0; i < state->device_count; i++) {
                        if (widget_toggle_event(&st->device_toggles[i], ev) & WIDGET_CLICKED) {
                            bool now_enabled = !state->devices[i].enabled;
                            state->devices[i].enabled = now_enabled;
                            input_set_device_enabled(state->devices[i].id, now_enabled);
                            snprintf(state->status, sizeof(state->status), "%s %s", state->devices[i].name,
                                     now_enabled ? "enabled" : "disabled");
                            app_invalidate_all(app);
                            break;
                        }
                    }
                    break;
                }
            }
            break;
        }

        case EVT_MOUSE_UP: {
            if (ev->mouse.button != 1)
                break;
            if (st->sidebar.dragging) {
                if (widget_sidebar_splitter_event(&st->sidebar, ev) & WIDGET_CLICKED)
                    app_setting_save_int("preferences_sidebar_width", st->sidebar.width);
                app_invalidate_all(app);
                break;
            }
            if (state->scroll.dragging_v) {
                if (widget_scroll_view_event(&state->scroll, ev) & WIDGET_CHANGED)
                    preferences_invalidate_body(app);
                break;
            }
            if (st->transparency.dragging) {
                if (widget_slider_event(&st->transparency, ev, 255) & WIDGET_CLICKED) {
                    state->transparency_level = st->transparency.value;
                    apply_settings(state, registry, "Glass updated", "Glass applied for this session");
                }
                app_invalidate_all(app);
                break;
            }
            if (st->volume.dragging) {
                if (widget_slider_event(&st->volume, ev, 100) & WIDGET_CLICKED)
                    apply_settings(state, registry, "Volume updated", "Volume applied for this session");
                app_invalidate_all(app);
                break;
            }
            if (st->pointer_speed.dragging) {
                if (widget_slider_event(&st->pointer_speed, ev, POINTER_SPEED_MAX) & WIDGET_CLICKED) {
                    input_set_pointer_speed(state->input_pointer_speed);
                    apply_settings(state, registry, "Pointer speed updated", "Pointer speed applied for this session");
                }
                app_invalidate_all(app);
                break;
            }
            if (st->key_repeat.dragging) {
                if (widget_slider_event(&st->key_repeat, ev, 100) & WIDGET_CLICKED)
                    apply_settings(state, registry, "Key repeat updated", "Key repeat applied for this session");
                app_invalidate_all(app);
                break;
            }
            // Release-to-apply: the NTP exchange fires on mouse-up so a drag
            // away cancels it.
            if (widget_button_event(&st->sync_now, ev) & WIDGET_CLICKED) {
                datetime_sync_now(app, st);
                break;
            }
            break;
        }

        case EVT_KEY_DOWN: {
            if (st->help.open) {
                if (widget_help_event(&st->help, ev))
                    app_invalidate_all(app);
                break;
            }
            if (state->section == PREF_SECTION_DATETIME) {
                // City search: typing refilters, Up/Down move the keyboard
                // selection, Enter picks it (or the first match). The field
                // widget passes arrow keys through (they are not printable).
                int field_rc = widget_field_event(&st->city_field, st->search_rect, ev);
                if (field_rc & WIDGET_FIELD_ENTER) {
                    if (state->city_match_count > 0) {
                        const int pick = state->city_selected >= 0 ? state->city_selected : 0;
                        datetime_select_city(app, st, state->city_matches[pick]);
                    } else {
                        app_invalidate_all(app);
                    }
                } else if (field_rc & WIDGET_CHANGED) {
                    city_search_recompute(state);
                    state->city_selected = -1;
                    app_invalidate_all(app);
                } else if (st->city_field.focused && state->city_match_count > 0) {
                    const uint8_t key = (uint8_t)ev->key.c;
                    if (key == KEY_DOWN_ARROW) {
                        if (state->city_selected < state->city_match_count - 1)
                            state->city_selected++;
                        app_invalidate_all(app);
                    } else if (key == KEY_UP_ARROW) {
                        if (state->city_selected > 0)
                            state->city_selected--;
                        app_invalidate_all(app);
                    }
                }
                // Server field: Enter persists and wakes the daemon.
                int server_rc = widget_field_event(&st->server_field, st->server_rect, ev);
                if (server_rc & WIDGET_FIELD_ENTER) {
                    apply_settings(state, registry, "Time settings updated", "Time settings applied for this session");
                    gui_time_sync_request(registry);
                    app_invalidate_all(app);
                } else if (server_rc & WIDGET_CHANGED) {
                    app_invalidate_all(app);
                }
            }
            break;
        }

        default:
            break;
    }
}

static void preferences_idle(App *app)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    PreferencesState *state = &st->state;
    Registry *registry = gui_registry();
    int current_storage_mode = gui_storage_mode();
    if (current_storage_mode >= STORAGE_MODE_OFF && current_storage_mode <= STORAGE_MODE_WRITABLE &&
        current_storage_mode != state->storage_mode) {
        state->storage_mode = current_storage_mode;
        app_invalidate_all(app);
    }

    // Debounced device re-enumeration while the Devices tab is open so USB
    // attach/detach is reflected without a syscall every idle tick.
    if (state->section == PREF_SECTION_DEVICES) {
        uint64_t now = get_ticks();
        if (now - state->last_enum_tick >= 500) {
            state->last_enum_tick = now;
            int prev_count = state->device_count;
            refresh_input_devices(state);
            if (state->device_count != prev_count)
                app_invalidate_all(app);
        }
    }

    // The About section shows live runtime stats: refresh once a second while
    // it is on screen.
    if (state->section == PREF_SECTION_ABOUT) {
        uint64_t now = get_ticks();
        if (now - state->about_refresh_tick >= 1000) {
            state->about_refresh_tick = now;
            about_collect_snapshot(&state->about);
            state->about_ready = true;
            app_invalidate_all(app);
        }
    }

    // Date & Time: live local-time readout and the daemon's last-sync mirror,
    // refreshed at 1 Hz while the section is shown.
    if (state->section == PREF_SECTION_DATETIME) {
        uint64_t now = get_ticks();
        if (now - state->time_refresh_tick >= 1000) {
            state->time_refresh_tick = now;
            datetime_refresh_live(state, registry);
            app_invalidate_all(app);
        }
    }
}

// The first command line argument, if any.
static const char *g_startup_argument;

// Registry-backed seeding runs once the window exists: widget state mirrors
// theme/volume/wallpaper, and an "about" argument jumps to that section.
static void preferences_init(App *app)
{
    PreferencesApp *st = (PreferencesApp *)app_user(app);
    preferences_sync_from_registry(st, gui_registry());
    gui_sync_theme_from_registry();

    // The menubar's "About uniOS" entry launches us with the argument
    // "about", which jumps straight to the About section.
    if (g_startup_argument && strcmp(g_startup_argument, "about") == 0)
        st->state.section = PREF_SECTION_ABOUT;
}

extern "C" int main(int argc, char **argv)
{
    static PreferencesApp st = {};
    if (argc > 1)
        g_startup_argument = argv[1];
    st.nav_hover = -1;
    st.sidebar.width = app_setting_load_int("preferences_sidebar_width", gui_scaled_metric(200));
    load_preferences_state(&st.state, nullptr);
    wallpaper_cards_load_catalog(&st);
    widget_regions_reset(&st.wallpaper_regions);
    st.wallpaper_regions.fire_on_down = true;
    widget_regions_reset(&st.accent_regions);
    st.accent_regions.fire_on_down = true;
    widget_field_init(&st.server_field, st.state.ntp_server, sizeof(st.state.ntp_server));
    widget_field_set(&st.server_field, st.state.ntp_server);
    widget_field_init(&st.city_field, st.state.city_query, sizeof(st.state.city_query));
    st.city_rows.fire_on_down = true; // list rows activate on pointer-down
    st.transparency.value = st.state.transparency_level;
    st.pointer_speed.value = pointer_mult_to_slider(st.state.input_pointer_speed);
    st.key_repeat.value = key_repeat_rate_to_slider(st.state.input_repeat_rate);
    refresh_input_devices(&st.state);

    AppConfig config = {};
    config.title = "Settings";
    config.width = gui_scaled_metric(760);
    config.height = gui_scaled_metric(460);
    // The min width guarantees the nav rail (200) plus outer padding and a
    // usable detail pane, so the split layout never needs a narrow fallback.
    config.min_width = gui_scaled_metric(680);
    config.min_height = gui_scaled_metric(420);
    config.flags = WIN_FLAG_RESIZABLE;
    config.idle_ms = 10;
    config.on_init = preferences_init;
    config.on_draw = preferences_draw;
    config.on_event = preferences_event;
    config.on_menu = preferences_menu;
    config.on_menus = preferences_menus;
    config.on_settings = preferences_settings;
    config.on_idle = preferences_idle;

    return app_run(&config, &st);
}
