#pragma once

#include <stddef.h>
#include <stdint.h>

constexpr int GUI_CORNER_PATH_CAPACITY = 64;

struct GuiCornerPoint
{
    float x;
    float y;
};

struct GuiCornerPath
{
    GuiCornerPoint points[GUI_CORNER_PATH_CAPACITY];
    uint8_t count;
};

struct GuiRoundedCornerMask
{
    int radius;
    uint16_t smoothing_q15;
    uint32_t age;
    uint8_t *fill;
    // Smoothed masks cache distance and normals; capsule masks use their
    // analytic circular distance and leave these fields null and path empty.
    int16_t *distance_q8;
    int8_t *gradient_x;
    int8_t *gradient_y;
    GuiCornerPath path;
};

const GuiRoundedCornerMask *gui_rounded_corner_mask_acquire(int radius, uint16_t smoothing_q15);

static inline uint8_t gui_rounded_corner_mask_alpha(const GuiRoundedCornerMask *mask, int local_x, int local_y)
{
    if (!mask || !mask->fill || local_x < 0 || local_y < 0 || local_x >= mask->radius || local_y >= mask->radius)
        return 0;
    return mask->fill[static_cast<size_t>(local_y) * static_cast<size_t>(mask->radius) + static_cast<size_t>(local_x)];
}
