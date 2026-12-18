#pragma once

#include "gui.h"

struct GlassStyle
{
    int radius;
    int scale_pct;
    float bezel;
    float thickness;
    float dispersion;
    float blur;
    float preblur;
    float tint_mix;
    float saturation;
    float rim;
    float grain;
    float magnify;
    float shadow_amount;
    uint8_t dark;
};

GlassStyle gui_optical_glass_style(int height, int radius, uint32_t transparency_level, bool light);
bool glass_surface(const Surface *src, Surface *dst, const GlassStyle &style);
void glass_solid(Surface *dst, const GlassStyle &style, uint32_t fill, uint32_t edge, uint32_t inner);
void glass_shadow(Surface *mask, int panel_x, int panel_y, int panel_w, int panel_h, int radius, int offset_y,
                  int opacity);
void glass_over_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ src, int count);
void glass_shade_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ mask, int count);
bool glass_self_test(void);
bool ensure_surface_capacity(Surface *surface, uint32_t width, uint32_t height);
