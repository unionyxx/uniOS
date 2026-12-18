#pragma once
#include <stddef.h>
#include <stdint.h>
#include <textedit.h>
#include <uapi/gui.h>

#include "gui_shape.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    uint32_t *buffer;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    bool owns_buffer;
    DisplayBufferHandle display_handle;
    // Padded allocation footprint (see gui_create_surface / resize capacity
    // users): width/height carry the caller's current logical size, capacity
    // carries how big the buffer actually is.
    uint32_t capacity_w;
    uint32_t capacity_h;
} Surface;

// One glyph of a loaded UOF v3 font (see tools/uof_convert.py). The advance is
// 26.6 fixed point at the font's current pixel_size and axis position; the
// outline indices refer to the shared font-unit tables owned by libgui.
// Contours are cubic: on-curve endpoints with off-curve control points in
// pairs, every contour starting and ending on-curve.
typedef struct
{
    uint32_t codepoint;
    int16_t advance_x26;
    int16_t x_min, y_min, x_max, y_max; // ink bbox at the current instance, font units
    uint16_t contour_start;             // index into the contour count table
    uint16_t contour_count;
    uint32_t point_start; // index into the point stream
    uint16_t point_count;
    uint8_t kern_left;
    uint8_t kern_right;
    uint16_t delta_start; // index into the variation delta set table
    uint16_t delta_count;
} GuiGlyph;

typedef struct
{
    uint32_t left;
    uint32_t right;
    int16_t value; // 26.6 at the font's current pixel_size, additive with the class matrix
} GuiKern;

#define GUI_FONT_FLAG_MONO 0x0001u // integer grid: no subpixel phases
#define GUI_FONT_MAX_AXES 4

// A variation axis in user-space coordinates (16.16 fixed point), e.g. wght
// 100..900. Read via gui_font_axes(); pass user values to gui_font_instance().
typedef struct
{
    uint32_t tag; // FourCC, little-endian ('wght' = 0x74686777)
    int32_t min_value;
    int32_t default_value;
    int32_t max_value;
} GuiFontAxisDef;

// A UOF v3 font instance rendered at one pixel size and axis position. The
// outline data is shared between instances of the same family (e.g. terminal
// zoom sizes or a bold title); metrics, kerning and the raster cache are
// per-instance. The data/cache pointers are libgui-private; apps read only
// the metric fields.
typedef struct
{
    uint32_t magic;
    uint32_t glyph_count;
    uint32_t fallback_index;
    uint16_t pixel_size;
    uint16_t units_per_em;
    uint16_t flags;
    uint16_t axis_count;
    int16_t axis_norm[GUI_FONT_MAX_AXES]; // normalized axis position, F2Dot14 (16384 = 1.0)
    int16_t ascent;
    int16_t descent;
    int16_t line_gap;
    int16_t line_height;
    int16_t max_advance;
    int16_t max_ink_width;
    int16_t ascii_index[128];
    int16_t ascii_advance26[128];
    GuiGlyph *glyphs;
    GuiKern *kern_pairs;
    uint32_t kern_count;
    int16_t *kern_matrix; // (matrix_c1+1) x (matrix_c2+1), row-major, 26.6
    uint16_t matrix_c1;
    uint16_t matrix_c2;
    const struct GuiFontData *data;
    struct GuiGlyphCache *cache;
} GuiFont;

typedef struct
{
    uint32_t app_bg;
    uint32_t app_surface;
    uint32_t app_surface_alt;
    uint32_t chrome_bg;
    uint32_t chrome_bg_alt;
    uint32_t chrome_edge;
    uint32_t border;
    uint32_t border_focus;
    uint32_t border_hover;
    uint32_t accent;
    uint32_t accent_soft;
    uint32_t text;
    uint32_t text_dim;
    uint32_t text_muted;
    uint32_t success;
    uint32_t warning;
    uint32_t danger;
    uint32_t overlay_scrim;
} GuiStylePalette;

typedef struct
{
    uint32_t desktop_bg;
    uint32_t frame_outline;
    uint32_t button_close;
    uint32_t button_minimize;
    uint32_t button_maximize;
    uint32_t button_outline;
} GuiChromePalette;

enum
{
    GUI_SPACE_0_5 = 4,
    GUI_SPACE_1 = 8,
    GUI_SPACE_1_5 = 12,
    GUI_SPACE_2 = 16,
    GUI_SPACE_3 = 24,
    GUI_SPACE_4 = 32,
    GUI_CARD_HEADER_H = 30,
    GUI_BADGE_H = 18,
    GUI_BADGE_PAD_X = 8,
    GUI_BADGE_RADIUS = 9,
    GUI_APP_OUTER_PADDING = 16,
    GUI_APP_SECTION_GAP = 14,
    GUI_APP_HEADER_H = 58,
    GUI_APP_ROW_H = 34,
    GUI_APP_CONTROL_H = 26,
    GUI_DIALOG_MIN_W = 360,
    GUI_DIALOG_MAX_W = 480,
    GUI_DIALOG_BUTTON_W = 88
};

typedef struct
{
    Rect header_rect;
    Rect body_rect;
    int outer_x;
    int outer_y;
    int outer_w;
    int outer_h;
} GuiAppLayout;

// Modal dialog geometry. `panel` is the centered dialog box, `field` the
// optional text input, and `cancel`/`confirm` the footer buttons (`cancel`
// only valid when the dialog was laid out with a cancel label).
typedef struct
{
    Rect panel;
    Rect field;
    Rect cancel;
    Rect confirm;
} GuiDialogLayout;

typedef struct
{
    const char *label;
    bool enabled;
    bool separator;
} GuiMenuItem;

extern GuiStylePalette g_gui_style;
extern GuiChromePalette g_gui_chrome;

typedef enum
{
    GUI_CURSOR_ARROW = 0,
    GUI_CURSOR_MOVE,
    GUI_CURSOR_RESIZE_H,
    GUI_CURSOR_RESIZE_V,
    GUI_CURSOR_RESIZE_D1,
    GUI_CURSOR_RESIZE_D2,
} GuiCursorKind;

// Monochrome icon set authored as SVG sources under glyphs/ and rasterized to
// white .uoic silhouettes staged at /usr/share/glyphs/. gui_draw_glyph loads
// and caches a silhouette per kind/size and tints it to `fg` at draw time, so
// one asset serves every color context. `size` is the square edge.
typedef enum
{
    GUI_GLYPH_NONE = 0,
    GUI_GLYPH_FOLDER,
    GUI_GLYPH_FOLDER_UP,
    GUI_GLYPH_FILE,
    GUI_GLYPH_FILE_TEXT,
    GUI_GLYPH_FILE_CODE,
    GUI_GLYPH_FILE_CONFIG,
    GUI_GLYPH_FILE_IMAGE,
    GUI_GLYPH_FILE_ARCHIVE,
    GUI_GLYPH_FILE_BINARY,
    GUI_GLYPH_DRIVE,
    GUI_GLYPH_HOME,
    GUI_GLYPH_DESKTOP,
    GUI_GLYPH_DOCUMENTS,
    GUI_GLYPH_DOWNLOADS,
    GUI_GLYPH_MUSIC,
    GUI_GLYPH_PICTURES,
    GUI_GLYPH_ARROW_UP,
    GUI_GLYPH_NETWORK,
    GUI_GLYPH_SETTINGS,
    GUI_GLYPH_APPEARANCE,
    GUI_GLYPH_DEVICES,
    GUI_GLYPH_INFO,
    GUI_GLYPH_WARNING,
    GUI_GLYPH_DISPLAY,
    GUI_GLYPH_CLOCK,
    GUI_GLYPH_GRID,
    GUI_GLYPH_ANIMATION,
    GUI_GLYPH_TRANSPARENCY,
    GUI_GLYPH_VOLUME,
    GUI_GLYPH_STORAGE,
    GUI_GLYPH_CALENDAR,
    GUI_GLYPH_TERMINAL,
    GUI_GLYPH_APP,
    GUI_GLYPH_COMMAND,
    GUI_GLYPH_SEARCH,
    GUI_GLYPH_COUNT,
} GuiGlyphKind;

void gui_draw_glyph(Surface *s, int32_t x, int32_t y, int32_t size, GuiGlyphKind glyph, uint32_t fg);
// Square edge for the standard 16px sidebar/list glyph, UI-scaled.
int gui_glyph_std_size(void);

#define GUI_UOWP_VARIANT_DEFAULT 0u
#define GUI_UOWP_VARIANT_LIGHT 1u
#define GUI_UOWP_VARIANT_DARK 2u
#define GUI_UOWP_VARIANT_LOCK_BLUR 3u
#define GUI_UOWP_VARIANT_DYNAMIC 4u

#define GUI_UOCU_VARIANT_DEFAULT 0u
#define GUI_UOCU_VARIANT_DARK 1u
#define GUI_UOCU_VARIANT_LIGHT 2u
#define GUI_UOCU_VARIANT_HIGH_CONTRAST 3u
#define GUI_UOCU_VARIANT_LARGE 4u

#define GUI_UOCU_ROLE_ARROW 0u
#define GUI_UOCU_ROLE_IBEAM 1u
#define GUI_UOCU_ROLE_HAND 2u
#define GUI_UOCU_ROLE_CROSSHAIR 3u
#define GUI_UOCU_ROLE_WAIT 4u
#define GUI_UOCU_ROLE_PROGRESS 5u
#define GUI_UOCU_ROLE_MOVE 6u
#define GUI_UOCU_ROLE_RESIZE_NS 7u
#define GUI_UOCU_ROLE_RESIZE_EW 8u
#define GUI_UOCU_ROLE_RESIZE_NESW 9u
#define GUI_UOCU_ROLE_RESIZE_NWSE 10u
#define GUI_UOCU_ROLE_NOT_ALLOWED 11u

Surface gui_init_framebuffer(void);

Surface gui_register_window(const char *title, uint32_t width, uint32_t height);
Surface gui_register_window_ex(const char *title, uint32_t width, uint32_t height, uint32_t flags);
int gui_set_window_owner_pid(uint32_t pid);
int gui_set_window_title(const char *title);
bool gui_window_title_matches(const char *window_title, const char *app_title);
void gui_notify(const char *title, const char *message);

void gui_menu_model_reset(MenuModel *model);
int gui_menu_model_add_menu(MenuModel *model, const char *name);
bool gui_menu_model_add_item(MenuModel *model, int menu_index, const char *label, uint32_t id, uint32_t flags,
                             const char *accel);
bool gui_menu_model_add_separator(MenuModel *model, int menu_index);
bool gui_menu_publish(const MenuModel *model);
bool gui_menu_take_command(uint32_t *out_id);

bool gui_clipboard_copy(const char *text, size_t len);
bool gui_clipboard_paste(char *out, size_t out_size, size_t *out_len);

int gui_request_focus(void);
int gui_sync_window_size(Surface *s);
int gui_commit_window_damage(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h);
int gui_wait_frame(uint64_t *frame_ticks, uint32_t *completed_sequence);
int gui_poll_frame(uint64_t *frame_ticks, uint32_t *completed_sequence);
int gui_window_set_min_size(int width, int height);
int gui_window_get_min_size(int *width, int *height);
// Declare the interactive (non-drag) rects of the unified headerbar band, in
// client canvas coordinates. The WM forwards clicks/hovers landing in them to
// this window instead of treating them as a titlebar drag. count 0 makes the
// whole band draggable. Rects beyond WINDOW_HEADER_INPUT_MAX are dropped.
void gui_window_set_header_input(const Rect *rects, int count);
extern WindowEntry *g_my_window;

Surface gui_create_surface(uint32_t width, uint32_t height);
void gui_destroy_surface(Surface *s);

void gui_draw_pixel(Surface *s, int32_t x, int32_t y, uint32_t color);
void gui_draw_rect(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color);
void gui_fill_rect(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color);
// Alpha-blending fill (color's alpha channel is respected), unlike gui_fill_rect
// which overwrites. Used for dimming scrims over content.
void gui_fill_rect_blend(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color);
void gui_fill_rounded_rect(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t color);
void gui_fill_top_rounded_panel(Surface *s, int x, int y, int w, int h, int r, uint32_t color);
void gui_draw_rounded_rect(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t color);
void gui_fill_circle(Surface *s, int32_t x, int32_t y, int32_t r, uint32_t color);
void gui_draw_circle_stroke(Surface *s, int32_t x, int32_t y, int32_t r, int32_t thickness, uint32_t color);

bool gui_fonts_init(void);
// Debug self-test: outline rasterization, subpixel phases, exact-size zoom,
// variation instances, kerning, cache budget and draw-vs-measure agreement.
// Returns true on PASS.
bool gui_font_self_test(void);
const GuiFont *gui_font_default(void);
const GuiFont *gui_font_title(void);
const GuiFont *gui_font_mono(void);
const GuiFont *gui_font_mono_size(int pixel_size);
// Variation axis definitions of a font (user-space 16.16 ranges), or NULL
// when the font has no axes. *count receives the axis count.
const GuiFontAxisDef *gui_font_axes(const GuiFont *font, int *count);
// Font instance at an exact pixel size and axis position. axis_values holds
// one user-space 16.16 value per axis (see gui_font_axes); NULL selects the
// default instance. Instances are cached per family and never freed, so the
// returned pointer stays valid for the process lifetime. Returns the base
// font when the instance table is full.
const GuiFont *gui_font_instance(const GuiFont *base, int pixel_size, const int32_t *axis_values);
int gui_font_line_height(const GuiFont *font);
int gui_font_ascent(const GuiFont *font);
int gui_font_max_advance(const GuiFont *font);
int gui_font_mono_cell_width(const GuiFont *font);
int gui_measure_text(const GuiFont *font, const char *str);
void gui_draw_text(Surface *s, const GuiFont *font, int32_t x, int32_t y, const char *str, uint32_t fg, uint32_t bg);
void gui_draw_mono_cell(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t cell_w, int32_t cell_h, char c,
                        uint32_t fg, uint32_t bg);
void gui_draw_char(Surface *s, int32_t x, int32_t y, char c, uint32_t fg, uint32_t bg);
void gui_draw_string(Surface *s, int32_t x, int32_t y, const char *str, uint32_t fg, uint32_t bg);
int gui_measure_text_n(const GuiFont *font, const char *str, size_t len);
size_t gui_truncate_text(const GuiFont *font, const char *str, int max_width, char *out, size_t out_size);
void gui_draw_text_clipped(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t max_width, const char *str,
                           uint32_t fg, uint32_t bg);
// Soft shadow for a text run, drawn underneath its glyphs: the run's coverage
// is blurred (the halo reaches 3 * radius pixels, radius 1..5) and composited
// in `color` as straight alpha at the origin gui_draw_text_clipped would use.
// Over the last rows of `s` the halo fades out rather than being cut off at
// its bottom edge. `max_width` truncates like gui_draw_text_clipped; <= 0
// disables truncation.
void gui_draw_text_shadow(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t max_width, const char *str,
                          uint32_t color, int32_t radius);
void gui_draw_text_rect_clipped(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t max_width,
                                int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h, const char *str,
                                uint32_t fg, uint32_t bg);

// Horizontally center a single line across the surface width at row y, on the
// app background. Shared by the empty/status states of imageviewer, musicplayer,
// etc. so they do not each re-implement centering.
void gui_draw_text_centered(Surface *s, const GuiFont *font, int32_t y, const char *text, uint32_t fg);

void gui_blit(Surface *dest, Surface *src, int32_t dest_x, int32_t dest_y);
void gui_blit_alpha(Surface *dest, Surface *src, int32_t dest_x, int32_t dest_y);
// Blit a tightly-packed straight-alpha ARGB8888 image (A<<24|R<<16|G<<8|B, the
// layout libmedia decodes to) onto the surface with per-pixel src-over blending,
// clipped to the destination. Unlike gui_blit_alpha (premultiplied Surface blit),
// the source here is straight alpha, so opaque pixels overwrite and partial
// pixels blend against the destination. Shared by imageviewer and files thumbnails.
void gui_blit_argb(Surface *dest, const uint32_t *pixels, int32_t src_w, int32_t src_h, int32_t dest_x, int32_t dest_y);

typedef struct
{
    int radius;
    int blur_radius;
    // Straight-alpha tint applied to the blurred backdrop. The RGB channels
    // are also the solid/fallback body color.
    uint32_t tint;
    // Body coverage: 0 leaves the backdrop untouched, 255 selects a solid body.
    uint8_t opacity;
    uint8_t saturation_pct;
    uint32_t rim_color;
} GuiGlassPanelStyle;

GuiGlassPanelStyle gui_glass_panel_style_for_ui(int radius, uint32_t transparency_level);
GuiGlassPanelStyle gui_glass_menu_style_for_ui(int radius, uint32_t transparency_level);
// Render one panel over an already-composed opaque surface. Reads may extend
// blur_radius beyond panel, but writes are restricted to panel intersect clip
// and the surface. An empty clip selects the full surface. Reused bounded
// scratch keeps rendering allocation-free. False means solid fallback was used.
bool gui_draw_glass_panel(Surface *surface, Rect panel, Rect clip, const GuiGlassPanelStyle *style);
// Theme-independent foregrounds sampled from the actual glass backdrop.
uint32_t gui_glass_text_color(uint32_t backdrop, bool muted);

void gui_blit_rect(Surface *dest, Surface *src, int32_t dx, int32_t dy, int32_t sx, int32_t sy, int32_t w, int32_t h);
void gui_blit_rect_fill(Surface *dest, Surface *src, int32_t dx, int32_t dy, int32_t sx, int32_t sy, int32_t w,
                        int32_t h, uint32_t fill);
void gui_blit_to_screen_rect(Surface *src, int32_t x, int32_t y, int32_t w, int32_t h);

bool gui_load_uoic(const char *path, uint32_t logical_px, uint32_t display_scale_pct, Surface *out);
bool gui_load_uowp(const char *path, uint16_t preferred_variant, uint32_t target_width, uint32_t target_height,
                   Surface *out);
// Wallpaper packages and ordinary images share one loader. max_file_bytes is
// an optional source-size bound for lazy previews; zero applies no extra bound.
bool gui_wallpaper_name_supported(const char *name);
bool gui_load_wallpaper(const char *path, uint16_t preferred_variant, uint32_t target_width, uint32_t target_height,
                        uint32_t max_file_bytes, Surface *out);
bool gui_load_uocu(const char *path, uint16_t cursor_role, uint32_t logical_px, uint32_t display_scale_pct,
                   uint16_t preferred_variant, Surface *out, uint16_t *hotspot_x, uint16_t *hotspot_y,
                   uint32_t *frame_duration_ms);
// Smooth center-crop cover scaling with straight-alpha source compositing.
void gui_blit_scaled_cover(Surface *dest, const Surface *src);

bool gui_intersect_rect(int x1, int y1, int w1, int h1, int x2, int y2, int w2, int h2, int *ox, int *oy, int *ow,
                        int *oh);
bool gui_load_file(const char *path, uint8_t **out_data, uint32_t *out_size);
Registry *gui_registry(void);
// Ask the WM to switch the persistent-storage mode (STORAGE_MODE_* in uapi/fs.h)
// by publishing a storage request into the registry. Shared by preferences and
// latitude so the seq/fence protocol lives in one place. Returns false on a bad
// registry or out-of-range mode.
bool gui_request_storage_mode(Registry *registry, int new_mode);
// Effective persistent-storage mode: the WM's registry mirror when sane, else
// a direct kernel query. Apps that poll storage state share this fallback.
int gui_storage_mode(void);
// Request writable storage and block until the WM switches (20 ms polls, up
// to timeout_ms). True once writable; immediate when already writable. Call
// from a user action, never from a draw path.
bool gui_storage_wait_writable(uint32_t timeout_ms);
void gui_apply_theme(GuiThemeMode mode);
void gui_apply_accent_color(uint32_t rgb);
bool gui_sync_theme_from_registry(void);
int gui_ui_scale_pct(void);
int gui_scaled_metric(int base_px);
int gui_space_0_5(void);
int gui_space_1(void);
int gui_space_1_5(void);
int gui_space_2(void);
int gui_space_3(void);
int gui_space_4(void);
int gui_card_header_h(void);
int gui_badge_h(void);
int gui_badge_pad_x(void);
int gui_app_outer_padding(void);
int gui_app_section_gap(void);
int gui_app_header_h(void);
int gui_app_row_h(void);
// Vertical gap between consecutive list/nav rows.
int gui_app_row_gap(void);
// Two-line row (title + detail) for toggles and settings rows.
int gui_app_row_tall_h(void);
// Two-line navigation item (title + detail).
int gui_app_nav_h(void);
int gui_app_control_h(void);
// The unified headerbar height — the top region of the client area that apps
// reserve for traffic lights + toolbar. The WM overlays traffic lights there.
int gui_headerbar_h(void);
// Width of the WM traffic-light cluster (close/minimize/maximize) at the left
// of the headerbar, so apps keep their own controls clear of it.
int gui_traffic_lights_w(void);
int gui_menubar_h(void);
int gui_system_menubar_canvas_h(void);
int gui_scrollbar_w(void);
int gui_scrollbar_min_thumb(void);
int gui_dialog_button_w(void);

GuiAppLayout gui_app_begin(Surface *s);
void gui_app_draw_nav_item(Surface *s, int x, int y, int w, int h, GuiGlyphKind icon, const char *label, bool active,
                           bool hovered);
void gui_app_draw_list_row(Surface *s, int x, int y, int w, int h, GuiGlyphKind icon, const char *title,
                           const char *detail, bool active, bool hovered, bool muted);
// Flat list row carrying a small text badge pill (for symbol/outline markers
// where a glyph is not a fit).
void gui_app_draw_badged_row(Surface *s, int x, int y, int w, int h, const char *badge, const char *title,
                             const char *detail, bool active, bool hovered, bool muted);
void gui_app_draw_toggle_row(Surface *s, int x, int y, int w, int h, GuiGlyphKind icon, const char *label,
                             const char *detail, bool on, bool active, bool hovered);
// Slider row: label left, percent value right, track along the bottom.
// Track geometry for hit-testing comes from gui_app_slider_track_rect; map a
// pointer x position to a value with gui_app_slider_value_from_x.
int gui_app_slider_h(void);
Rect gui_app_slider_track_rect(int x, int y, int w, int h);
uint32_t gui_app_slider_value_from_x(int mouse_x, const Rect *track, uint32_t max_value);
// value_text overrides the right-aligned percent readout (NULL = percent);
// lets a caller show e.g. a position instead of a percentage.
void gui_app_draw_slider(Surface *s, int x, int y, int w, int h, const char *label, uint32_t value, uint32_t max_value,
                         bool hovered, const char *value_text);
// Compact label-less slider: a thin full-width track with a small knob, for
// media progress / volume bars. Height is just the knob; pair with
// gui_app_slider_compact_track_rect for hit-testing and the same
// gui_app_slider_value_from_x for pointer->value mapping.
int gui_app_slider_compact_h(void);
Rect gui_app_slider_compact_track_rect(int x, int y, int w, int h);
void gui_app_draw_slider_compact(Surface *s, int x, int y, int w, int h, uint32_t value, uint32_t max_value,
                                 bool hovered);
void gui_app_draw_segmented_choice(Surface *s, int x, int y, int w, int h, const char *const *labels, int count,
                                   int selected, int hovered_index);

// --- Shared text-field editing (TextEdit core from libc) ----------------------
// Pixel hit testing and caret scrolling over a TextEdit, plus the full field
// renderer (chrome + selection wash + positioned caret + horizontal scroll).
// Every input surface uses these so selection and caret behavior is identical
// everywhere. px arguments are relative to the visible text origin (the field
// content left edge, after padding and the view offset).

// Byte index nearest to px pixels into the visible text (mouse click-to-position).
size_t gui_textedit_index_at(const GuiFont *font, const TextEdit *te, int px);
// Adjusts te->view so the caret stays within budget_px of visible text width.
void gui_textedit_scroll_to_cursor(const GuiFont *font, TextEdit *te, int budget_px);
// Translucent accent wash for text selection, shared by fields and editors.
uint32_t gui_text_selection_color(void);
// Draws the field chrome, the selection, the text scrolled to keep the caret
// visible, and the caret at the cursor. Mutates te->view (scroll position).
void gui_draw_text_edit(Surface *s, int x, int y, int w, int h, TextEdit *te, bool focused, bool hovered);
void gui_app_draw_button(Surface *s, int x, int y, int w, int h, const char *label, bool primary, bool focused,
                         bool hovered);
// Button with an explicit pressed state (darker fill, no drop shadow, label
// nudged down) for click feedback.
void gui_app_draw_button_ex(Surface *s, int x, int y, int w, int h, const char *label, bool primary, bool focused,
                            bool hovered, bool pressed);

// Boxed list group (libadwaita-style grouped card): one continuous rounded
// container that rows share, instead of each row carrying its own framed box.
void gui_draw_boxed_container(Surface *s, int x, int y, int w, int h);
// Hairline divider between boxed rows. The stroke is indented from the left so
// it starts past the row's icon/label gutter and never touches the card edge.
void gui_draw_boxed_divider(Surface *s, int x, int y, int w, int indent);
// Uppercase, reduced-opacity caption used to segment sidebar sections without
// horizontal rules.
void gui_app_draw_section_caption(Surface *s, int x, int y, int w, const char *caption);
// Height of a single-line sidebar navigation pill.
int gui_app_sidebar_row_h(void);
int gui_popup_menu_item_h(void);
int gui_popup_menu_height(const GuiMenuItem *items, int count);
int gui_popup_menu_width(const GuiMenuItem *items, int count, int min_width);
int gui_popup_menu_hit_test(const GuiMenuItem *items, int count, int x, int y, int w, int mx, int my);
void gui_draw_popup_menu(Surface *s, int x, int y, int w, const GuiMenuItem *items, int count, int hovered_index);
void gui_draw_popup_menu_ext(Surface *s, int x, int y, int w, const GuiMenuItem *items, int count, int hovered_index,
                             const char *const *accel_labels, const bool *checked_flags);
typedef enum GuiPopupMenuMaterial
{
    GUI_POPUP_MENU_OPAQUE = 0,
    GUI_POPUP_MENU_GLASS,
    GUI_POPUP_MENU_CONTENTS,
} GuiPopupMenuMaterial;
// Compositor-safe variants clip every translucent operation. GLASS samples an
// opaque surface in place; CONTENTS draws only items over a panel supplied by
// the compositor, which is required for transparent shell canvases.
void gui_draw_popup_menu_material_clipped(Surface *s, int x, int y, int w, const GuiMenuItem *items, int count,
                                          int hovered_index, const char *const *accel_labels, const bool *checked_flags,
                                          GuiPopupMenuMaterial material, const GuiGlassPanelStyle *glass_style,
                                          int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h);
void gui_draw_popup_menu_clipped(Surface *s, int x, int y, int w, const GuiMenuItem *items, int count,
                                 int hovered_index, int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h);
void gui_draw_popup_menu_ext_clipped(Surface *s, int x, int y, int w, const GuiMenuItem *items, int count,
                                     int hovered_index, const char *const *accel_labels, const bool *checked_flags,
                                     int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h);

// Canonical drop shadow for floating panels (popups, dialogs, shell
// overlays): a rounded-rect distance-field falloff below/around the panel.
// Draw it before the panel itself. Compositors redrawing into a dirty rect
// must use the _clipped variant — the shadow is translucent, so an unclipped
// redraw accumulates.
int gui_panel_shadow_pad(void);
void gui_draw_panel_shadow(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r);
void gui_draw_panel_shadow_clipped(Surface *s, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, int32_t clip_x,
                                   int32_t clip_y, int32_t clip_w, int32_t clip_h);

// Modal dialog: scrim + shadow + panel + card header + body lines (or a text
// field) + footer buttons. gui_dialog_layout computes every rect (panel width
// is derived from the longest line); gui_draw_dialog renders the whole stack.
GuiDialogLayout gui_dialog_layout(int view_w, int view_h, const char *const *lines, int line_count, bool has_field);
// `field` (NULL for a lines-only dialog) renders with its live cursor and
// selection; `field_focused` controls the focus ring and caret.
void gui_draw_dialog(Surface *s, int view_w, int view_h, const GuiDialogLayout *layout, const char *title,
                     const char *const *lines, int line_count, TextEdit *field, bool field_focused,
                     const char *confirm_label, bool confirm_hovered, bool confirm_pressed, const char *cancel_label,
                     bool cancel_hovered, bool cancel_pressed);

// Vertical scrollbar: track + rounded thumb. thumb_offset is the thumb top
// relative to the track top; pass hovered to brighten the thumb.
void gui_draw_scrollbar(Surface *s, int x, int y, int w, int h, int thumb_offset, int thumb_length, bool hovered);

void gui_draw_cursor(Surface *s, int32_t x, int32_t y);
void gui_draw_cursor_kind(Surface *s, int32_t x, int32_t y, GuiCursorKind kind);
void gui_get_cursor_hotspot(GuiCursorKind kind, int32_t *hot_x, int32_t *hot_y);
void gui_get_cursor_bounds(GuiCursorKind kind, int32_t x, int32_t y, int32_t *bx, int32_t *by, int32_t *bw,
                           int32_t *bh);

static inline int gui_text_width(const char *str)
{
    return gui_measure_text(gui_font_default(), str);
}

static inline int gui_line_height(void)
{
    return gui_font_line_height(gui_font_default());
}

static inline int gui_text_baseline_offset(void)
{
    return gui_font_ascent(gui_font_default());
}

static inline int gui_align_text_y(const GuiFont *font, int box_y, int box_h)
{
    int line_h = gui_font_line_height(font);
    if (box_h <= line_h)
        return box_y;
    return box_y + (box_h - line_h) / 2;
}

static inline int gui_align_text_x_center(const GuiFont *font, int box_x, int box_w, const char *text)
{
    int text_w = gui_measure_text(font, text ? text : "");
    if (text_w >= box_w)
        return box_x;
    return box_x + (box_w - text_w) / 2;
}

static inline int gui_align_text_x_right(const GuiFont *font, int box_x, int box_w, const char *text)
{
    int text_w = gui_measure_text(font, text ? text : "");
    if (text_w >= box_w)
        return box_x;
    return box_x + box_w - text_w;
}

static inline int gui_corner_radius(int w, int h, int preferred)
{
    if (w <= 0 || h <= 0)
        return 0;
    int max_radius = (w < h ? w : h) / 2;
    if (preferred > max_radius)
        preferred = max_radius;
    if (preferred < 0)
        preferred = 0;
    return preferred;
}

static inline int gui_radius_xs(void)
{
    return gui_scaled_metric(6);
}

static inline int gui_radius_sm(void)
{
    return gui_scaled_metric(10);
}

static inline int gui_radius_md(void)
{
    return gui_scaled_metric(12);
}

static inline int gui_radius_lg(void)
{
    return gui_scaled_metric(24);
}

static inline int gui_radius_xl(void)
{
    return gui_scaled_metric(32);
}

// Semantic surface radii. Keep geometry decisions at call sites explicit while
// sharing the same scale and clamping rules across applications and the shell.
static inline int gui_radius_control(void)
{
    return gui_scaled_metric(12);
}

static inline int gui_radius_row(void)
{
    return gui_radius_sm();
}

static inline int gui_radius_card(void)
{
    return gui_radius_md();
}

static inline int gui_radius_field(void)
{
    return gui_radius_control();
}

static inline int gui_radius_utility(void)
{
    return gui_scaled_metric(24);
}

static inline int gui_radius_window(void)
{
    return gui_scaled_metric(32);
}

static inline int gui_radius_dock(void)
{
    return gui_scaled_metric(30);
}

static inline int gui_radius_alert(void)
{
    return gui_scaled_metric(42);
}

static inline int gui_panel_radius(int w, int h)
{
    return gui_corner_radius(w, h, gui_radius_card());
}

static inline int gui_inset_radius(int outer_radius, int inset)
{
    int radius = outer_radius - (inset > 0 ? inset : 0);
    return radius > 0 ? radius : 0;
}

static inline int gui_icon_radius(int size)
{
    // 0.6 smoothing expands a 22.37% circular radius to a 35.792% extent.
    int preferred = static_cast<int>((static_cast<int64_t>(size) * 3592 + 5000) / 10000);
    return gui_corner_radius(size, size, preferred);
}

static inline void gui_fill_surface(Surface *s, uint32_t color)
{
    gui_fill_rect(s, 0, 0, (int32_t)s->width, (int32_t)s->height, color);
}

static inline void gui_draw_separator_h(Surface *s, int x, int y, int w, uint32_t color)
{
    gui_fill_rect_blend(s, x, y, w, 1, color);
}

static inline void gui_draw_separator_v(Surface *s, int x, int y, int h, uint32_t color)
{
    gui_fill_rect_blend(s, x, y, 1, h, color);
}

// Theme-aware translucent washes. Dark theme washes are white at low alpha
// (specular lifts on #141416..#22222A); light theme washes are black at low
// alpha. All row hovers, hairlines and inset wells route through these so both
// themes read identically.
uint32_t gui_hairline_color(void);         // divider hairlines (~8%)
uint32_t gui_hover_wash_color(void);       // row/button hover lift (~6%)
uint32_t gui_inset_wash_color(void);       // wells: off switch tracks, slider tracks
uint32_t gui_edge_wash_color(void);        // input/segment container edges (~7%)
uint32_t gui_subtle_card_wash_color(void); // flat tiles/notification cards (~6%)
uint32_t gui_active_wash_color(void);      // active sidebar selection pill (~12%)
bool gui_theme_is_light(void);             // true when the active theme is GUI_THEME_LIGHT

// The edge every floating surface shares with windows: a dark
// translucent stroke on the outside of the silhouette (it reads as part of the
// drop shadow) and a light translucent rim just inside it so the layer stays
// defined when windows overlap. Dark theme raises both opacities a little for a
// crisper, more defined edge. Popup menus, dialogs, shell overlays and the dock
// all use these so every edge is pixel-identical to a window frame.
uint32_t gui_window_outer_stroke_color(void);
uint32_t gui_window_inner_rim_color(void);
// Opaque body fill + the outer/inner edge strokes.
void gui_draw_window_frame(Surface *s, int x, int y, int w, int h, int radius, uint32_t body);
// Body + outer stroke only, without the light inner rim. For surfaces that draw
// content flush to the top edge and then draw the rim on top of it.
void gui_draw_window_frame_no_rim(Surface *s, int x, int y, int w, int h, int radius, uint32_t body);
// The light inner rim only.
void gui_draw_window_rim(Surface *s, int x, int y, int w, int h, int radius);
// Edge strokes only, for surfaces that paint their own body (glass panels).
void gui_draw_window_ring(Surface *s, int x, int y, int w, int h, int radius);

static inline void gui_draw_card_header_ext(Surface *s, int x, int y, int w, int r, const char *title,
                                            const char *detail)
{
    int header_h = gui_card_header_h();
    gui_fill_top_rounded_panel(s, x, y, w, header_h, gui_corner_radius(w, header_h, r), g_gui_style.app_surface_alt);
    gui_draw_separator_h(s, x + gui_space_1_5(), y + header_h - 1, w - gui_space_3(), gui_hairline_color());
    int title_y = gui_align_text_y(gui_font_title(), y, header_h);
    if (title)
        gui_draw_text_clipped(s, gui_font_title(), x + gui_space_2(), title_y, w - gui_space_3(), title,
                              g_gui_style.text, g_gui_style.app_surface_alt);
    if (detail && *detail) {
        int detail_w = gui_measure_text(gui_font_default(), detail);
        int detail_x = x + w - gui_space_2() - detail_w;
        if (detail_x < x + gui_space_4())
            detail_x = x + gui_space_4();
        int detail_y = gui_align_text_y(gui_font_default(), y, header_h);
        gui_draw_text_clipped(s, gui_font_default(), detail_x, detail_y, w - (detail_x - x) - gui_space_2(), detail,
                              g_gui_style.text_muted, g_gui_style.app_surface_alt);
    }
}

static inline void gui_draw_card_header(Surface *s, int x, int y, int w, const char *title, const char *detail)
{
    gui_draw_card_header_ext(s, x, y, w, gui_panel_radius(w, gui_card_header_h()), title, detail);
}

static inline void gui_draw_badge(Surface *s, int x, int y, const char *label, uint32_t bg, uint32_t fg)
{
    int text_w = gui_measure_text(gui_font_default(), label);
    int badge_pad_x = gui_badge_pad_x();
    int h = gui_badge_h();
    int w = text_w + badge_pad_x * 2;
    int r = h / 2; // Pill shape
    gui_fill_rounded_rect(s, x, y, w, h, r, bg);
    int text_y = gui_align_text_y(gui_font_default(), y, h);
    gui_draw_text_clipped(s, gui_font_default(), x + badge_pad_x, text_y, text_w, label, fg, bg);
}

static inline void gui_draw_focus_frame(Surface *s, int x, int y, int w, int h, bool focused, bool hovered)
{
    uint32_t border = hovered ? g_gui_style.border_hover : (focused ? g_gui_style.border_focus : g_gui_style.border);
    int r = gui_panel_radius(w, h);
    gui_draw_rounded_rect(s, x, y, w, h, r, border);
    if (focused && w > 4 && h > 4)
        gui_draw_rounded_rect(s, x + 1, y + 1, w - 2, h - 2, gui_corner_radius(w - 2, h - 2, r - 1),
                              g_gui_style.accent_soft);
}

static inline int gui_draw_wrapped_value(Surface *s, int x, int y, int w, const char *value, uint32_t fg, uint32_t bg)
{
    if (!value || !*value || w <= 0)
        return 0;

    const GuiFont *font = gui_font_default();
    char line[160];
    int line_count = 0;
    const char *ptr = value;

    while (*ptr) {
        while (*ptr == ' ')
            ptr++;
        if (!*ptr)
            break;

        const char *start = ptr;
        const char *best = nullptr;
        const char *scan = ptr;
        while (*scan) {
            if (*scan == ' ')
                best = scan;
            int measured = gui_measure_text_n(font, start, (size_t)(scan - start + 1));
            if (measured > w)
                break;
            scan++;
        }

        const char *end = scan;
        if (*scan && best && best > start)
            end = best;
        if (end == start)
            end = start + 1;

        int copy_len = (int)(end - start);
        if (copy_len > (int)sizeof(line) - 1)
            copy_len = (int)sizeof(line) - 1;
        for (int i = 0; i < copy_len; i++)
            line[i] = start[i];
        line[copy_len] = '\0';

        gui_draw_text_clipped(s, font, x, y + line_count * gui_line_height(), w, line, fg, bg);
        line_count++;

        ptr = (*end == ' ') ? end + 1 : end;
    }

    return line_count * gui_line_height();
}

#ifdef __cplusplus
}
#endif
