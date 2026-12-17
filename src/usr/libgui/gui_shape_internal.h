#pragma once

#include <stddef.h>
#include <stdint.h>

struct GuiRoundedCornerMask
{
    int radius;
    bool circular;
    uint32_t age;
    uint8_t *fill;
};

const GuiRoundedCornerMask *gui_rounded_corner_mask_acquire(int radius, bool circular);

static inline uint8_t gui_rounded_corner_mask_alpha(const GuiRoundedCornerMask *mask, int local_x, int local_y)
{
    if (!mask || !mask->fill || local_x < 0 || local_y < 0 || local_x >= mask->radius || local_y >= mask->radius)
        return 0;
    return mask->fill[static_cast<size_t>(local_y) * static_cast<size_t>(mask->radius) + static_cast<size_t>(local_x)];
}
