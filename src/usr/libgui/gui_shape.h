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
// Explicit-smoothing variant for concentric outer/inner surfaces. The caller
// computes smoothing once from the outer rectangle and shares it with insets.
uint8_t gui_rounded_rect_coverage_ex(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r, uint32_t rounded_edges,
                                     uint16_t smoothing_q15);
uint16_t gui_corner_smoothing_q15(int w, int h, int r, uint32_t rounded_edges);

// Signed distance and unit outward normal for the same silhouette. Coordinates
// are relative to the rectangle center; half_w/half_h and radius are in pixels.
// Per-radius cached distance/normal fields keep shadows and material normals
// consistent with the antialiased fill without solving curves in render loops.
GuiShapeDistance gui_rounded_rect_signed_distance(float qx, float qy, float half_w, float half_h, float radius);

// Geometry, cache-key/LRU, symmetry, distance-field interpolation and capsule-regression checks.
// Returns true on success; used by the compositor's rendering self-tests.
bool gui_shape_self_test(void);

#ifdef __cplusplus
}
#endif
