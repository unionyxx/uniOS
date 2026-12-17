#include "gui_shape.h"

#include <stddef.h>
#include <stdlib.h>

#include "gui_shape_internal.h"

namespace {
constexpr int kCornerMaskCacheEntries = 16;
constexpr int kCornerMaskMaxRadius = 128;
constexpr int kCoverageSamples = 8;
constexpr float kSuperellipseExponent = 5.0f;

GuiRoundedCornerMask g_corner_mask_cache[kCornerMaskCacheEntries] = {};
uint32_t g_corner_mask_cache_age = 1;

inline float shape_abs(float value)
{
    return value < 0.0f ? -value : value;
}

inline float shape_sqrt(float value)
{
    float result;
    asm("sqrtss %1, %0" : "=x"(result) : "x"(value));
    return result;
}

inline uint8_t coverage_from_distance(float distance)
{
    if (distance <= -0.5f)
        return 255;
    if (distance >= 0.5f)
        return 0;
    return static_cast<uint8_t>((0.5f - distance) * 255.0f + 0.5f);
}

inline bool radius_is_capsule(float half_w, float half_h, float radius)
{
    const float maximum = half_w < half_h ? half_w : half_h;
    return radius > 0.0f && radius >= maximum;
}

GuiShapeDistance circular_distance(float qx, float qy, float half_w, float half_h, float radius)
{
    const float ax = shape_abs(qx);
    const float ay = shape_abs(qy);
    const float sx = qx >= 0.0f ? 1.0f : -1.0f;
    const float sy = qy >= 0.0f ? 1.0f : -1.0f;
    const float dx = ax - (half_w - radius);
    const float dy = ay - (half_h - radius);
    const float mx = dx > 0.0f ? dx : 0.0f;
    const float my = dy > 0.0f ? dy : 0.0f;
    const float length = shape_sqrt(mx * mx + my * my);

    GuiShapeDistance out = {};
    out.distance = length + (dx > dy ? (dx < 0.0f ? dx : 0.0f) : (dy < 0.0f ? dy : 0.0f)) - radius;
    if (length > 0.000001f) {
        out.gradient_x = mx / length * sx;
        out.gradient_y = my / length * sy;
    } else if (dx > dy) {
        out.gradient_x = sx;
    } else {
        out.gradient_y = sy;
    }
    return out;
}

// dx/dy point from the corner center toward the outer corner. The boundary is
// u^5 + v^5 = 1 with u=dx/r and v=dy/r. At its straight-edge joins the first
// four derivatives vanish, so position, tangent, curvature and curvature
// derivatives join smoothly. Dividing the implicit value by its gradient
// magnitude gives a local signed-distance estimate with only one square root.
GuiShapeDistance continuous_corner_distance(float dx, float dy, float radius, float sx, float sy)
{
    if (dx <= 0.0f || dy <= 0.0f) {
        GuiShapeDistance straight = {};
        if (dx > dy) {
            straight.distance = dx - radius;
            straight.gradient_x = sx;
        } else {
            straight.distance = dy - radius;
            straight.gradient_y = sy;
        }
        return straight;
    }

    const float inverse_r = 1.0f / radius;
    const float u = dx * inverse_r;
    const float v = dy * inverse_r;
    const float u2 = u * u;
    const float v2 = v * v;
    const float u4 = u2 * u2;
    const float v4 = v2 * v2;
    const float normal_length = shape_sqrt(u4 * u4 + v4 * v4);

    GuiShapeDistance out = {};
    if (normal_length > 0.000001f) {
        const float implicit = u4 * u + v4 * v - 1.0f;
        out.distance = radius * implicit / (kSuperellipseExponent * normal_length);
        out.gradient_x = u4 / normal_length * sx;
        out.gradient_y = v4 / normal_length * sy;
    } else {
        out.distance = (dx > dy ? dx : dy) - radius;
        out.gradient_x = sx;
        out.gradient_y = sy;
    }
    return out;
}

GuiShapeDistance corner_distance(float dx, float dy, float radius, bool circular)
{
    if (circular) {
        const float length = shape_sqrt(dx * dx + dy * dy);
        GuiShapeDistance out = {};
        out.distance = length - radius;
        if (length > 0.000001f) {
            out.gradient_x = dx / length;
            out.gradient_y = dy / length;
        } else {
            out.gradient_x = 0.7071067812f;
            out.gradient_y = 0.7071067812f;
        }
        return out;
    }
    return continuous_corner_distance(dx, dy, radius, 1.0f, 1.0f);
}

bool continuous_corner_inside(float dx, float dy, float inverse_r)
{
    if (dx <= 0.0f || dy <= 0.0f)
        return true;
    const float u = dx * inverse_r;
    const float v = dy * inverse_r;
    const float u2 = u * u;
    const float v2 = v * v;
    return u2 * u2 * u + v2 * v2 * v <= 1.0f;
}

bool circular_corner_inside(float dx, float dy, float radius)
{
    return dx * dx + dy * dy <= radius * radius;
}

uint8_t build_corner_coverage(int col, int row, int radius, bool circular)
{
    const float rf = static_cast<float>(radius);
    const float center_dx = rf - (static_cast<float>(col) + 0.5f);
    const float center_dy = rf - (static_cast<float>(row) + 0.5f);
    const GuiShapeDistance center = corner_distance(center_dx, center_dy, rf, circular);

    // Most of a corner is unambiguously inside or outside. Supersample only
    // the narrow edge band; this gives stable 8x8 area coverage while keeping
    // cache construction cheap even for large, scaled surfaces.
    if (center.distance <= -0.75f)
        return 255;
    if (center.distance >= 0.75f)
        return 0;

    constexpr float sample_scale = 1.0f / static_cast<float>(kCoverageSamples);
    const float inverse_r = 1.0f / rf;
    unsigned inside = 0;
    for (int sy = 0; sy < kCoverageSamples; ++sy) {
        const float py = static_cast<float>(row) + (static_cast<float>(sy) + 0.5f) * sample_scale;
        const float dy = rf - py;
        for (int sx = 0; sx < kCoverageSamples; ++sx) {
            const float px = static_cast<float>(col) + (static_cast<float>(sx) + 0.5f) * sample_scale;
            const float dx = rf - px;
            inside += circular ? circular_corner_inside(dx, dy, rf) : continuous_corner_inside(dx, dy, inverse_r);
        }
    }
    constexpr unsigned sample_count = kCoverageSamples * kCoverageSamples;
    return static_cast<uint8_t>((inside * 255u + sample_count / 2u) / sample_count);
}

uint8_t direct_corner_coverage(int local_x, int local_y, int radius, bool circular)
{
    const float rf = static_cast<float>(radius);
    const float dx = rf - (static_cast<float>(local_x) + 0.5f);
    const float dy = rf - (static_cast<float>(local_y) + 0.5f);
    return coverage_from_distance(corner_distance(dx, dy, rf, circular).distance);
}
} // namespace

const GuiRoundedCornerMask *gui_rounded_corner_mask_acquire(int radius, bool circular)
{
    if (radius <= 0 || radius > kCornerMaskMaxRadius)
        return nullptr;

    GuiRoundedCornerMask *victim = &g_corner_mask_cache[0];
    for (int i = 0; i < kCornerMaskCacheEntries; ++i) {
        GuiRoundedCornerMask &entry = g_corner_mask_cache[i];
        if (entry.fill && entry.radius == radius && entry.circular == circular) {
            entry.age = ++g_corner_mask_cache_age;
            return &entry;
        }
        if (!entry.fill) {
            victim = &entry;
            break;
        }
        if (entry.age < victim->age)
            victim = &entry;
    }

    const size_t count = static_cast<size_t>(radius) * static_cast<size_t>(radius);
    uint8_t *mask = static_cast<uint8_t *>(malloc(count));
    if (!mask)
        return nullptr;
    for (int row = 0; row < radius; ++row) {
        for (int col = 0; col < radius; ++col)
            mask[static_cast<size_t>(row) * static_cast<size_t>(radius) + static_cast<size_t>(col)] =
                build_corner_coverage(col, row, radius, circular);
    }

    free(victim->fill);
    victim->radius = radius;
    victim->circular = circular;
    victim->age = ++g_corner_mask_cache_age;
    victim->fill = mask;
    return victim;
}

uint8_t gui_rounded_rect_coverage_local(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r,
                                        uint32_t rounded_edges)
{
    if (w <= 0 || h <= 0 || col < 0 || row < 0 || col >= w || row >= h)
        return 0;
    if ((rounded_edges & GUI_ROUNDED_EDGE_ALL) == 0)
        return 255;
    if (r < 0)
        r = 0;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;
    if (r <= 0)
        return 255;

    const bool top_band = (rounded_edges & GUI_ROUNDED_EDGE_TOP) && row < r;
    const bool bottom_band = (rounded_edges & GUI_ROUNDED_EDGE_BOTTOM) && row >= h - r;
    if (!top_band && !bottom_band)
        return 255;
    if (col >= r && col < w - r)
        return 255;

    const int local_x = col < r ? col : w - 1 - col;
    const int local_y = top_band ? row : h - 1 - row;
    // A partial-edge mask describes a clipped corner, not a complete capsule.
    // Keep it continuous even when a square lookup tile has r == size / 2.
    const bool circular = rounded_edges == GUI_ROUNDED_EDGE_ALL && r >= (w < h ? w : h) / 2;
    const GuiRoundedCornerMask *mask = gui_rounded_corner_mask_acquire(r, circular);
    return mask ? gui_rounded_corner_mask_alpha(mask, local_x, local_y)
                : direct_corner_coverage(local_x, local_y, r, circular);
}

GuiShapeDistance gui_rounded_rect_signed_distance(float qx, float qy, float half_w, float half_h, float radius)
{
    GuiShapeDistance invalid = {};
    if (half_w <= 0.0f || half_h <= 0.0f)
        return invalid;
    if (radius < 0.0f)
        radius = 0.0f;
    const float maximum = half_w < half_h ? half_w : half_h;
    if (radius > maximum)
        radius = maximum;
    if (radius <= 0.0f || radius_is_capsule(half_w, half_h, radius))
        return circular_distance(qx, qy, half_w, half_h, radius);

    const float ax = shape_abs(qx);
    const float ay = shape_abs(qy);
    const float dx = ax - (half_w - radius);
    const float dy = ay - (half_h - radius);
    return continuous_corner_distance(dx, dy, radius, qx >= 0.0f ? 1.0f : -1.0f, qy >= 0.0f ? 1.0f : -1.0f);
}

bool gui_shape_self_test(void)
{
    constexpr float epsilon = 0.0002f;
    constexpr float diagonal = 0.8705505632961241f; // 2^(-1/5)
    const GuiShapeDistance boundary = continuous_corner_distance(20.0f * diagonal, 20.0f * diagonal, 20.0f, 1.0f, 1.0f);
    if (shape_abs(boundary.distance) > epsilon || shape_abs(boundary.gradient_x - 0.7071067812f) > epsilon ||
        shape_abs(boundary.gradient_y - 0.7071067812f) > epsilon)
        return false;

    // The continuous diagonal reaches farther into the corner than a circle;
    // this guards against accidentally restoring circular rounded rectangles.
    const GuiShapeDistance smooth = continuous_corner_distance(17.0f, 17.0f, 20.0f, 1.0f, 1.0f);
    const GuiShapeDistance circular = corner_distance(17.0f, 17.0f, 20.0f, true);
    if (smooth.distance >= 0.0f || circular.distance <= 0.0f)
        return false;

    const GuiShapeDistance top_join = continuous_corner_distance(0.0f, 20.0f, 20.0f, -1.0f, -1.0f);
    const GuiShapeDistance side_join = continuous_corner_distance(20.0f, 0.0f, 20.0f, -1.0f, -1.0f);
    if (shape_abs(top_join.distance) > epsilon || shape_abs(side_join.distance) > epsilon ||
        shape_abs(top_join.gradient_y + 1.0f) > epsilon || shape_abs(side_join.gradient_x + 1.0f) > epsilon)
        return false;

    const GuiRoundedCornerMask *smooth_mask = gui_rounded_corner_mask_acquire(20, false);
    const GuiRoundedCornerMask *capsule_mask = gui_rounded_corner_mask_acquire(20, true);
    if (!smooth_mask || !capsule_mask || smooth_mask == capsule_mask ||
        gui_rounded_corner_mask_acquire(20, false) != smooth_mask ||
        gui_rounded_corner_mask_alpha(smooth_mask, 3, 3) == 0 || gui_rounded_corner_mask_alpha(capsule_mask, 3, 3) != 0)
        return false;

    for (int row = 0; row < 20; ++row) {
        for (int col = 0; col < 20; ++col) {
            const uint8_t top_left = gui_rounded_rect_coverage_local(col, row, 80, 60, 20, GUI_ROUNDED_EDGE_ALL);
            const uint8_t top_right = gui_rounded_rect_coverage_local(79 - col, row, 80, 60, 20, GUI_ROUNDED_EDGE_ALL);
            const uint8_t bottom_left =
                gui_rounded_rect_coverage_local(col, 59 - row, 80, 60, 20, GUI_ROUNDED_EDGE_ALL);
            const uint8_t bottom_right =
                gui_rounded_rect_coverage_local(79 - col, 59 - row, 80, 60, 20, GUI_ROUNDED_EDGE_ALL);
            if (top_left != top_right || top_left != bottom_left || top_left != bottom_right ||
                top_left != gui_rounded_corner_mask_alpha(smooth_mask, col, row))
                return false;

            const uint8_t capsule = gui_rounded_rect_coverage_local(col, row, 80, 40, 20, GUI_ROUNDED_EDGE_ALL);
            const uint8_t partial = gui_rounded_rect_coverage_local(col, row, 40, 40, 20, GUI_ROUNDED_EDGE_TOP);
            if (capsule != gui_rounded_corner_mask_alpha(capsule_mask, col, row) ||
                partial != gui_rounded_corner_mask_alpha(smooth_mask, col, row))
                return false;
        }
    }

    const GuiShapeDistance full = gui_rounded_rect_signed_distance(31.0f, 0.0f, 40.0f, 30.0f, 20.0f);
    const GuiShapeDistance mirrored = gui_rounded_rect_signed_distance(-31.0f, 0.0f, 40.0f, 30.0f, 20.0f);
    if (shape_abs(full.distance - mirrored.distance) > epsilon ||
        shape_abs(full.gradient_x + mirrored.gradient_x) > epsilon)
        return false;
    const GuiShapeDistance capsule = gui_rounded_rect_signed_distance(30.0f, 0.0f, 30.0f, 12.0f, 12.0f);
    if (shape_abs(capsule.distance) > epsilon || shape_abs(capsule.gradient_x - 1.0f) > epsilon)
        return false;
    return true;
}
