#pragma once

#include "../libgui/optical_glass.h"
#include "wm_window.h"

// Pixel and surface primitives.
uint32_t mix_rgb(uint32_t a, uint32_t b, uint8_t t);
uint32_t mix_rgb_keep_alpha(uint32_t base, uint32_t tint, uint8_t t);
int color_luma(uint32_t color);
uint32_t blend_rgb(uint32_t dst, uint32_t src, uint8_t coverage);
void blit_alpha_blend_rect(uint32_t *__restrict__ dst, uint32_t dst_stride, const uint32_t *__restrict__ src,
                           uint32_t src_stride, int w, int h);
bool wm_alpha_blit_self_test();
void copy_surface_rect(Surface *dst, int dst_x, int dst_y, const Surface *src, int src_x, int src_y, int w, int h);

// Lightweight Glass for overlays and app popups. The backdrop is sampled from
// the already-composed opaque target; no secondary scene capture is needed.
static inline int wm_overlay_shadow_margin()
{
    return gui_panel_shadow_pad();
}

static inline DirtyRect wm_overlay_damage_bounds(const DirtyRect &panel)
{
    return rect_expand(panel, wm_overlay_shadow_margin());
}

static inline DirtyRect wm_optical_overlay_source_bounds(const DirtyRect &panel)
{
    return rect_expand(panel, gui_scaled_metric(64));
}

static inline GuiGlassPanelStyle wm_overlay_glass_style(int radius, uint32_t transparency_level)
{
    return gui_glass_panel_style_for_ui(radius, transparency_level);
}

static inline bool wm_draw_overlay_glass(Surface *dst, const DirtyRect &panel, const DirtyRect &clip, int radius,
                                         uint32_t transparency_level)
{
    GuiGlassPanelStyle style = wm_overlay_glass_style(radius, transparency_level);
    return gui_draw_glass_panel(dst, gui_rect_make(panel.x, panel.y, panel.w, panel.h),
                                gui_rect_make(clip.x, clip.y, clip.w, clip.h), &style);
}

// Shared optical material used by the dock and shell overlays.
GlassStyle wm_shared_glass_style(int height, int radius, uint32_t transparency_level, bool light);
// A null rectangle invalidates every visible field; a real damage rectangle
// invalidates only fields whose optical source intersects it.
void wm_note_backdrop_changed(const DirtyRect *changed = nullptr);
// Prepare shell fields after the user backdrop and tail fields after the shell.
// Every emission later in the corresponding pass reuses these clean captures.
void wm_prepare_shell_optical_overlays(const Registry *registry);
void wm_prepare_overlay_glass(const Registry *registry);
// Guarantee clean-source damage for a live field with no usable cache entry;
// force_invalidation also rejects a clean entry left by an earlier preview.
void wm_request_optical_overlay_source(const DirtyRect &panel, bool force_invalidation);
bool wm_optical_overlay_begin(Surface *backdrop, const DirtyRect &panel, int radius, uint32_t transparency_level);
void wm_optical_overlay_emit_panel(Surface *dst, const DirtyRect &panel, const DirtyRect &clip);
void wm_optical_overlay_emit_capsule(Surface *dst, const DirtyRect &panel, const DirtyRect &capsule, int radius,
                                     const DirtyRect &clip);

// Window decoration and client drawing.
void invalidate_window_decoration_cache(Window &w);
bool wm_decoration_self_test();
void draw_window_decoration_clipped(Surface *dst, Window &w, const DirtyRect &clip);
void draw_window_decoration_buttons_clipped(Surface *dst, const Window &w, const DirtyRect &clip, bool focused,
                                            int hovered_button);
void draw_window_client_clipped(Surface *dst, const Window &w, const DirtyRect &clip);

#ifdef __cplusplus
extern "C" {
#endif
uint8_t gui_rounded_rect_coverage_local(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r,
                                        uint32_t rounded_edges);
#ifdef __cplusplus
}
#endif

// Wallpaper and desktop base.
void init_wallpaper();
void reload_wallpaper(Registry *registry, bool prefer_requested);
void paint_desktop_base(Surface *surface);
void fill_top_rounded_rect_clipped(Surface *dst, int x, int y, int w, int h, int r, uint32_t color,
                                   const DirtyRect *clip = nullptr);
uint32_t get_window_app_background(const Window &w);

// Dock backdrop. The compositor paints it under the dock's canvas, in the
// frame the desktop it refracts changes: a drop shadow, then the Glass panel.
bool init_shell_glass_buffers(Registry *registry, uint32_t dock_w, uint32_t dock_h);
void capture_shell_backdrop_for_rect(const DirtyRect &rect, Registry *registry);
void recapture_shell_glass_sources(Registry *registry);
bool shell_glass_pending();
bool dock_glass_live_preview_bounds(DirtyRect *panel);
// Compose the backdrop captured since the last call, refract it and join the
// panel to the frame's damage. Runs before the compose pass of a frame that
// is going to be built.
void flush_shell_glass_updates(Registry *registry);
// Paint shadow and Glass under the dock's canvas for `clip`, inside the dock window.
void draw_dock_glass_under(Surface *dst, const DirtyRect &clip);
// The panel is the dock's for input although its canvas is empty there.
bool dock_glass_hit_test(int px, int py);

// Composition helpers.
DirtyRect menubar_dropdown_bounds(const Registry *registry);
bool move_backbuffer_rect(const DirtyRect &old_rect, const DirtyRect &new_rect);
bool compose_rect_clipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                          const Registry *registry);
void compose_rect_unclipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                            const Registry *registry);
void compose_shell_rect(const DirtyRect &r, const Registry *registry);
void compose_overlays_rect(const DirtyRect &r, const Registry *registry);
