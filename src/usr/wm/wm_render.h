#pragma once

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
bool ensure_surface_capacity(Surface *surface, uint32_t width, uint32_t height);

// Glass.
struct GlassStyle
{
    int radius;    // Corner radius in output pixels.
    int scale_pct; // UI scale, for solid-mode rings and shadow offsets.
    // Optical parameters, already scaled to output pixels where applicable.
    float bezel;         // Bezel parameter before the reference profile's 1.45 widening.
    float thickness;     // Refracted ray travel before the reference 1.35 gain.
    float dispersion;    // Chromatic split; the sampler applies the reference 0.6 gain.
    float blur;          // Residual golden-spiral blur radius.
    float preblur;       // Gaussian sigma of the captured backdrop.
    float tint_mix;      // Flat tint amount, 0..1.
    float saturation;    // Backdrop saturation, 1 is unchanged.
    float rim;           // Specular rim strength.
    float grain;         // Triangular noise amplitude, 0..1 of full channel range.
    float magnify;       // Vertical lens parameter; the map applies the reference 1.5 gain.
    float shadow_amount; // Drop-shadow strength, 0..1.
    uint8_t dark;        // 0 light, 1 dark.
};
// Refract `src`, the backdrop with a margin round the panel, into the premultiplied `dst` (the panel).
bool glass_surface(const Surface *src, Surface *dst, const GlassStyle &style);
// An opaque body through the panel's silhouette: `fill`, a ring of `edge` on the outline and one of `inner` inside it.
void glass_solid(Surface *dst, const GlassStyle &style, uint32_t fill, uint32_t edge, uint32_t inner);
// Fill `mask`, laid out like the dock window, with the multipliers (0..255 in each channel) of the drop shadow the
// panel at (panel_x, panel_y) casts: black, moved `offset_y` down, with the reference smooth falloff and `opacity` /
// 255.
void glass_shadow(Surface *mask, int panel_x, int panel_y, int panel_w, int panel_h, int radius, int offset_y,
                  int opacity);
// Compositing primitives for the dock backdrop: source-over of premultiplied pixels onto an opaque row, and
// darkening an opaque row by a shadow mask row.
void glass_over_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ src, int count);
void glass_shade_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ mask, int count);
bool glass_self_test(void);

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
// Compose the backdrop captured since the last call, refract it and join the
// panel to the frame's damage. Runs before the compose pass of a frame that
// is going to be built.
void flush_shell_glass_updates(Registry *registry);
// Paint shadow and Glass under the dock's canvas for `clip`, inside the dock window.
void draw_dock_glass_under(Surface *dst, const DirtyRect &clip);
// The panel is the dock's for input although its canvas is empty there.
bool dock_glass_hit_test(int px, int py);

// Composition helpers.
bool move_backbuffer_rect(const DirtyRect &old_rect, const DirtyRect &new_rect);
bool compose_rect_clipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                          const Registry *registry);
void compose_rect_unclipped(const DirtyRect &r, int focused_index, int hover_frame_index, int hover_button,
                            const Registry *registry);
