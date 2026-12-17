#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum
{
    GUI_ROUNDED_EDGE_TOP = 1u,
    GUI_ROUNDED_EDGE_BOTTOM = 2u,
    GUI_ROUNDED_EDGE_ALL = GUI_ROUNDED_EDGE_TOP | GUI_ROUNDED_EDGE_BOTTOM,
};

typedef struct
{
    float distance;
    float gradient_x;
    float gradient_y;
} GuiShapeDistance;

// Coverage at a pixel center in a rounded rectangle. Non-capsule corners use
// the shared continuous curve; full-height radii retain circular capsule ends.
uint8_t gui_rounded_rect_coverage_local(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r,
                                        uint32_t rounded_edges);

// Signed distance and unit outward normal for the same silhouette. Coordinates
// are relative to the rectangle center; half_w/half_h and radius are in pixels.
// The quintic corner field is first-order in distance and exact at the edge,
// which keeps antialiasing, shadows and material normals consistent without
// evaluating fractional powers in render loops.
GuiShapeDistance gui_rounded_rect_signed_distance(float qx, float qy, float half_w, float half_h, float radius);

// Geometry, cache-key, symmetry and capsule-regression checks. Returns true on
// success; used by the compositor's boot-time rendering self-tests.
bool gui_shape_self_test(void);

#ifdef __cplusplus
}
#endif
