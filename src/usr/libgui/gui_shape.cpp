#include "gui_shape.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>

#include "gui_shape_internal.h"

namespace {
constexpr int kCornerMaskCacheEntries = 16;
constexpr int kCornerMaskMaxRadius = 128;
constexpr int kCoverageSamples = 8;
constexpr int kCurveSegments = 16;
constexpr uint16_t kDefaultSmoothingQ15 = 19661; // 0.6
constexpr float kPi = 3.14159265358979323846f;

GuiRoundedCornerMask g_corner_mask_cache[kCornerMaskCacheEntries] = {};
GuiRoundedCornerMask *g_corner_mask_cache_mru = nullptr;
uint32_t g_corner_mask_cache_age = 1;

struct CornerSpec
{
    float extent;
    float circle_radius;
    float a;
    float b;
    float c;
    float d;
    float arc_length;
};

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

inline float shape_min(float a, float b)
{
    return a < b ? a : b;
}

inline float shape_max(float a, float b)
{
    return a > b ? a : b;
}

inline float degrees(float value)
{
    return value * (kPi / 180.0f);
}

inline uint8_t coverage_from_distance(float distance)
{
    if (distance <= -0.5f)
        return 255;
    if (distance >= 0.5f)
        return 0;
    return static_cast<uint8_t>((0.5f - distance) * 255.0f + 0.5f);
}

CornerSpec corner_spec(float extent, uint16_t smoothing_q15)
{
    const float smoothing = static_cast<float>(smoothing_q15) / 32768.0f;
    const float arc_measure = 90.0f * (1.0f - smoothing);
    const float alpha = (90.0f - arc_measure) * 0.5f;
    const float beta = 45.0f * smoothing;

    CornerSpec spec = {};
    spec.extent = extent;
    spec.circle_radius = extent / (1.0f + smoothing);
    spec.arc_length = sinf(degrees(arc_measure * 0.5f)) * spec.circle_radius * 1.41421356237f;
    const float arc_control = spec.circle_radius * tanf(degrees(alpha * 0.5f));
    spec.c = arc_control * cosf(degrees(beta));
    spec.d = spec.c * tanf(degrees(beta));
    spec.b = (extent - spec.arc_length - spec.c - spec.d) / 3.0f;
    spec.a = 2.0f * spec.b;
    return spec;
}

GuiCornerPoint cubic_point(GuiCornerPoint p0, GuiCornerPoint p1, GuiCornerPoint p2, GuiCornerPoint p3, float t)
{
    const float u = 1.0f - t;
    const float uu = u * u;
    const float tt = t * t;
    const float w0 = uu * u;
    const float w1 = 3.0f * uu * t;
    const float w2 = 3.0f * u * tt;
    const float w3 = tt * t;
    return {w0 * p0.x + w1 * p1.x + w2 * p2.x + w3 * p3.x, w0 * p0.y + w1 * p1.y + w2 * p2.y + w3 * p3.y};
}

void append_cubic(GuiCornerPath &path, GuiCornerPoint p1, GuiCornerPoint p2, GuiCornerPoint p3)
{
    const GuiCornerPoint p0 = path.points[path.count - 1];
    for (int i = 1; i <= kCurveSegments; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kCurveSegments);
        path.points[path.count++] = cubic_point(p0, p1, p2, p3, t);
    }
}

GuiCornerPath build_corner_path(const CornerSpec &spec)
{
    GuiCornerPath path = {};
    path.points[path.count++] = {spec.extent, 0.0f};

    // Straight top -> circular arc. The control-point relations make both
    // tangent and curvature continuous at the straight and arc joins.
    append_cubic(path, {spec.extent - spec.a, 0.0f}, {spec.extent - spec.a - spec.b, 0.0f},
                 {spec.extent - spec.a - spec.b - spec.c, spec.d});

    const float smoothing = (spec.extent / spec.circle_radius) - 1.0f;
    const float alpha = 45.0f * smoothing;
    const float start_angle = -90.0f - alpha;
    const float end_angle = -180.0f + alpha;
    for (int i = 1; i <= kCurveSegments; ++i) {
        const float angle = degrees(start_angle + (end_angle - start_angle) *
                                                      (static_cast<float>(i) / static_cast<float>(kCurveSegments)));
        path.points[path.count++] = {spec.circle_radius + spec.circle_radius * cosf(angle),
                                     spec.circle_radius + spec.circle_radius * sinf(angle)};
    }

    // Circular arc -> straight left. The closing point is exactly (0, extent),
    // including the zero-smoothing circular/capsule case.
    const GuiCornerPoint arc_end = path.points[path.count - 1];
    append_cubic(path, {arc_end.x - spec.d, arc_end.y + spec.c}, {arc_end.x - spec.d, arc_end.y + spec.b + spec.c},
                 {arc_end.x - spec.d, arc_end.y + spec.a + spec.b + spec.c});
    return path;
}

GuiShapeDistance circular_local_distance(float x, float y, float radius)
{
    const float vx = x - radius;
    const float vy = y - radius;
    const float length = shape_sqrt(vx * vx + vy * vy);
    GuiShapeDistance out = {};
    out.distance = length - radius;
    if (length > 0.000001f) {
        out.gradient_x = vx / length;
        out.gradient_y = vy / length;
    } else {
        out.gradient_x = -0.7071067812f;
        out.gradient_y = -0.7071067812f;
    }
    return out;
}

bool point_in_corner(const GuiCornerPath &path, float extent, float x, float y)
{
    bool inside = false;
    const GuiCornerPoint center = {extent, extent};
    const GuiCornerPoint *previous = &center;
    for (int i = 0; i <= path.count; ++i) {
        const GuiCornerPoint *current = i < path.count ? &path.points[i] : &center;
        if ((current->y > y) != (previous->y > y)) {
            const float crossing =
                previous->x + (current->x - previous->x) * (y - previous->y) / (current->y - previous->y);
            if (x < crossing)
                inside = !inside;
        }
        previous = current;
    }
    return inside;
}

GuiShapeDistance corner_path_distance(const GuiCornerPath &path, float extent, float x, float y)
{
    float best_x = path.points[0].x;
    float best_y = path.points[0].y;
    float best_dx = -1.0f;
    float best_dy = 0.0f;
    float best_length = 1.0f;
    float best_distance_sq = 1.0e30f;

    // Only the curved boundary participates here. The polygon's two closing
    // edges are construction lines for point-in-corner, not shape edges.
    for (int i = 0; i + 1 < path.count; ++i) {
        const GuiCornerPoint &a = path.points[i];
        const GuiCornerPoint &b = path.points[i + 1];
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float length_sq = dx * dx + dy * dy;
        if (length_sq <= 0.0000000001f)
            continue;
        float t = ((x - a.x) * dx + (y - a.y) * dy) / length_sq;
        t = shape_max(0.0f, shape_min(1.0f, t));
        const float px = a.x + dx * t;
        const float py = a.y + dy * t;
        const float ox = x - px;
        const float oy = y - py;
        const float distance_sq = ox * ox + oy * oy;
        if (distance_sq < best_distance_sq) {
            best_distance_sq = distance_sq;
            best_x = px;
            best_y = py;
            best_dx = dx;
            best_dy = dy;
            best_length = shape_sqrt(length_sq);
        }
    }

    const bool inside = point_in_corner(path, extent, x, y);
    const float distance = shape_sqrt(best_distance_sq);
    GuiShapeDistance out = {};
    out.distance = inside ? -distance : distance;
    if (distance > 0.000001f) {
        // Outside: away from the closest point. Inside: toward it. Both are
        // the outward gradient of the signed distance field.
        const float sign = inside ? -1.0f : 1.0f;
        out.gradient_x = sign * (x - best_x) / distance;
        out.gradient_y = sign * (y - best_y) / distance;
    } else {
        // The path is clockwise, so its left-hand normal points outward.
        out.gradient_x = -best_dy / best_length;
        out.gradient_y = best_dx / best_length;
    }
    return out;
}

uint8_t build_corner_coverage(int col, int row, int radius, uint16_t smoothing_q15, const GuiCornerPath &path,
                              GuiShapeDistance *center_out)
{
    const float x = static_cast<float>(col) + 0.5f;
    const float y = static_cast<float>(row) + 0.5f;
    const GuiShapeDistance center = smoothing_q15 == 0 ? circular_local_distance(x, y, static_cast<float>(radius))
                                                       : corner_path_distance(path, static_cast<float>(radius), x, y);
    if (center_out)
        *center_out = center;
    if (center.distance <= -0.75f)
        return 255;
    if (center.distance >= 0.75f)
        return 0;

    constexpr float sample_scale = 1.0f / static_cast<float>(kCoverageSamples);
    unsigned inside = 0;
    for (int sy = 0; sy < kCoverageSamples; ++sy) {
        const float py = static_cast<float>(row) + (static_cast<float>(sy) + 0.5f) * sample_scale;
        for (int sx = 0; sx < kCoverageSamples; ++sx) {
            const float px = static_cast<float>(col) + (static_cast<float>(sx) + 0.5f) * sample_scale;
            if (smoothing_q15 == 0) {
                const float dx = static_cast<float>(radius) - px;
                const float dy = static_cast<float>(radius) - py;
                inside += dx * dx + dy * dy <= static_cast<float>(radius * radius);
            } else {
                inside += point_in_corner(path, static_cast<float>(radius), px, py);
            }
        }
    }
    constexpr unsigned sample_count = kCoverageSamples * kCoverageSamples;
    return static_cast<uint8_t>((inside * 255u + sample_count / 2u) / sample_count);
}

int16_t distance_to_q8(float distance)
{
    const float scaled = distance * 256.0f;
    if (scaled >= 32767.0f)
        return 32767;
    if (scaled <= -32768.0f)
        return -32768;
    return static_cast<int16_t>(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

int8_t gradient_to_q7(float gradient)
{
    const float scaled = gradient * 127.0f;
    if (scaled >= 127.0f)
        return 127;
    if (scaled <= -127.0f)
        return -127;
    return static_cast<int8_t>(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

uint8_t direct_corner_coverage(int local_x, int local_y, int radius, uint16_t smoothing_q15)
{
    GuiCornerPath path = {};
    if (smoothing_q15 != 0) {
        const CornerSpec spec = corner_spec(static_cast<float>(radius), smoothing_q15);
        path = build_corner_path(spec);
    }
    return build_corner_coverage(local_x, local_y, radius, smoothing_q15, path, nullptr);
}

GuiShapeDistance sample_mask_distance(const GuiRoundedCornerMask *mask, float x, float y)
{
    if (!mask)
        return {};
    if (mask->smoothing_q15 == 0)
        return circular_local_distance(x, y, static_cast<float>(mask->radius));
    if (!mask->distance_q8 || x < 0.5f || y < 0.5f || x > static_cast<float>(mask->radius) - 0.5f ||
        y > static_cast<float>(mask->radius) - 0.5f)
        return corner_path_distance(mask->path, static_cast<float>(mask->radius), x, y);

    const float fx = x - 0.5f;
    const float fy = y - 0.5f;
    const int x0 = static_cast<int>(fx);
    const int y0 = static_cast<int>(fy);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const size_t i00 = static_cast<size_t>(y0) * mask->radius + x0;
    GuiShapeDistance out = {};
    if (tx == 0.0f && ty == 0.0f) {
        out.distance = mask->distance_q8[i00] * (1.0f / 256.0f);
        out.gradient_x = mask->gradient_x[i00] * (1.0f / 127.0f);
        out.gradient_y = mask->gradient_y[i00] * (1.0f / 127.0f);
    } else {
        const int x1 = x0 + 1 < mask->radius ? x0 + 1 : x0;
        const int y1 = y0 + 1 < mask->radius ? y0 + 1 : y0;
        const size_t i10 = static_cast<size_t>(y0) * mask->radius + x1;
        const size_t i01 = static_cast<size_t>(y1) * mask->radius + x0;
        const size_t i11 = static_cast<size_t>(y1) * mask->radius + x1;

        auto interpolate = [i00, i10, i01, i11, tx, ty](const auto *values) {
            const float top = values[i00] + (values[i10] - values[i00]) * tx;
            const float bottom = values[i01] + (values[i11] - values[i01]) * tx;
            return top + (bottom - top) * ty;
        };
        out.distance = interpolate(mask->distance_q8) * (1.0f / 256.0f);
        out.gradient_x = interpolate(mask->gradient_x) * (1.0f / 127.0f);
        out.gradient_y = interpolate(mask->gradient_y) * (1.0f / 127.0f);
    }
    const float length = shape_sqrt(out.gradient_x * out.gradient_x + out.gradient_y * out.gradient_y);
    if (length > 0.000001f) {
        out.gradient_x /= length;
        out.gradient_y /= length;
    }
    return out;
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

// Return 0 or 255 for trivial pixels, or -1 with a canonical corner lookup.
int classify_rounded_rect_pixel(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r, uint32_t rounded_edges,
                                int &local_x, int &local_y, int &clamped_radius)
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

    local_x = col < r ? col : w - 1 - col;
    local_y = top_band ? row : h - 1 - row;
    clamped_radius = r;
    return -1;
}

uint8_t corner_coverage(int local_x, int local_y, int radius, uint16_t smoothing_q15)
{
    const GuiRoundedCornerMask *mask = gui_rounded_corner_mask_acquire(radius, smoothing_q15);
    return mask ? gui_rounded_corner_mask_alpha(mask, local_x, local_y)
                : direct_corner_coverage(local_x, local_y, radius, smoothing_q15);
}
} // namespace

uint16_t gui_corner_smoothing_q15(int w, int h, int r, uint32_t rounded_edges)
{
    if (r <= 0)
        return 0;
    // Isolated lookup tiles are square by construction, not capsules. Actual
    // partial rectangles use their full bounds so outer and inner paths agree.
    if (rounded_edges != GUI_ROUNDED_EDGE_ALL && w == r * 2 && h == r * 2)
        return kDefaultSmoothingQ15;

    const float budget = static_cast<float>(w < h ? w : h) * 0.5f;
    if (static_cast<float>(r) >= budget)
        return rounded_edges == GUI_ROUNDED_EDGE_ALL ? 0 : kDefaultSmoothingQ15;
    float smoothing = budget / static_cast<float>(r) - 1.0f;
    smoothing = shape_max(0.0f, shape_min(0.6f, smoothing));
    const int quantized = static_cast<int>(smoothing * 32768.0f + 0.5f);
    return static_cast<uint16_t>(quantized > kDefaultSmoothingQ15 ? kDefaultSmoothingQ15 : quantized);
}

const GuiRoundedCornerMask *gui_rounded_corner_mask_acquire(int radius, uint16_t smoothing_q15)
{
    if (radius <= 0 || radius > kCornerMaskMaxRadius)
        return nullptr;

    if (g_corner_mask_cache_mru && g_corner_mask_cache_mru->fill && g_corner_mask_cache_mru->radius == radius &&
        g_corner_mask_cache_mru->smoothing_q15 == smoothing_q15) {
        g_corner_mask_cache_mru->age = ++g_corner_mask_cache_age;
        return g_corner_mask_cache_mru;
    }

    GuiRoundedCornerMask *victim = &g_corner_mask_cache[0];
    for (int i = 0; i < kCornerMaskCacheEntries; ++i) {
        GuiRoundedCornerMask &entry = g_corner_mask_cache[i];
        if (entry.fill && entry.radius == radius && entry.smoothing_q15 == smoothing_q15) {
            entry.age = ++g_corner_mask_cache_age;
            g_corner_mask_cache_mru = &entry;
            return &entry;
        }
        if (!entry.fill) {
            victim = &entry;
            break;
        }
        if (entry.age < victim->age)
            victim = &entry;
    }

    const bool smoothed = smoothing_q15 != 0;
    const size_t count = static_cast<size_t>(radius) * static_cast<size_t>(radius);
    uint8_t *fill = static_cast<uint8_t *>(malloc(count));
    int16_t *distance = nullptr;
    int8_t *gradient_x = nullptr;
    int8_t *gradient_y = nullptr;
    if (smoothed) {
        distance = static_cast<int16_t *>(malloc(count * sizeof(int16_t)));
        gradient_x = static_cast<int8_t *>(malloc(count));
        gradient_y = static_cast<int8_t *>(malloc(count));
    }
    if (!fill || (smoothed && (!distance || !gradient_x || !gradient_y))) {
        free(fill);
        free(distance);
        free(gradient_x);
        free(gradient_y);
        return nullptr;
    }

    GuiCornerPath path = {};
    if (smoothed) {
        const CornerSpec spec = corner_spec(static_cast<float>(radius), smoothing_q15);
        path = build_corner_path(spec);
    }
    for (int row = 0; row < radius; ++row) {
        for (int col = 0; col < radius; ++col) {
            const size_t index = static_cast<size_t>(row) * static_cast<size_t>(radius) + static_cast<size_t>(col);
            GuiShapeDistance shape = {};
            fill[index] = build_corner_coverage(col, row, radius, smoothing_q15, path, &shape);
            if (smoothed) {
                distance[index] = distance_to_q8(shape.distance);
                gradient_x[index] = gradient_to_q7(shape.gradient_x);
                gradient_y[index] = gradient_to_q7(shape.gradient_y);
            }
        }
    }

    free(victim->fill);
    free(victim->distance_q8);
    free(victim->gradient_x);
    free(victim->gradient_y);
    victim->radius = radius;
    victim->smoothing_q15 = smoothing_q15;
    victim->age = ++g_corner_mask_cache_age;
    victim->fill = fill;
    victim->distance_q8 = distance;
    victim->gradient_x = gradient_x;
    victim->gradient_y = gradient_y;
    victim->path = path;
    g_corner_mask_cache_mru = victim;
    return victim;
}

uint8_t gui_rounded_rect_coverage_ex(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r, uint32_t rounded_edges,
                                     uint16_t smoothing_q15)
{
    int local_x = 0;
    int local_y = 0;
    int clamped_radius = 0;
    const int trivial = classify_rounded_rect_pixel(col, row, w, h, r, rounded_edges, local_x, local_y, clamped_radius);
    return trivial >= 0 ? static_cast<uint8_t>(trivial)
                        : corner_coverage(local_x, local_y, clamped_radius, smoothing_q15);
}

uint8_t gui_rounded_rect_coverage_local(int32_t col, int32_t row, int32_t w, int32_t h, int32_t r,
                                        uint32_t rounded_edges)
{
    int local_x = 0;
    int local_y = 0;
    int clamped_radius = 0;
    const int trivial = classify_rounded_rect_pixel(col, row, w, h, r, rounded_edges, local_x, local_y, clamped_radius);
    if (trivial >= 0)
        return static_cast<uint8_t>(trivial);
    return corner_coverage(local_x, local_y, clamped_radius, gui_corner_smoothing_q15(w, h, r, rounded_edges));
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
        radius = static_cast<float>(static_cast<int>(maximum)); // Match integer coverage clamping on odd sizes.
    if (radius <= 0.0f)
        return circular_distance(qx, qy, half_w, half_h, 0.0f);

    const float ax = shape_abs(qx);
    const float ay = shape_abs(qy);
    const float dx = ax - (half_w - radius);
    const float dy = ay - (half_h - radius);
    if (dx <= 0.0f || dy <= 0.0f) {
        // This is exactly the straight-edge case of circular_distance too,
        // including full-height capsule ends.
        GuiShapeDistance straight = {};
        if (dx > dy) {
            straight.distance = dx - radius;
            straight.gradient_x = qx >= 0.0f ? 1.0f : -1.0f;
        } else {
            straight.distance = dy - radius;
            straight.gradient_y = qy >= 0.0f ? 1.0f : -1.0f;
        }
        return straight;
    }

    float smoothing = maximum / radius - 1.0f;
    smoothing = shape_max(0.0f, shape_min(0.6f, smoothing));
    const uint16_t smoothing_q15 =
        static_cast<uint16_t>(shape_min(static_cast<float>(kDefaultSmoothingQ15), smoothing * 32768.0f + 0.5f));
    if (smoothing_q15 == 0)
        return circular_distance(qx, qy, half_w, half_h, radius);

    const float local_x = radius - dx;
    const float local_y = radius - dy;
    const int rounded_radius = static_cast<int>(radius + 0.5f);
    const GuiRoundedCornerMask *mask = shape_abs(radius - static_cast<float>(rounded_radius)) < 0.0001f
                                           ? gui_rounded_corner_mask_acquire(rounded_radius, smoothing_q15)
                                           : nullptr;
    GuiShapeDistance out;
    if (mask) {
        out = sample_mask_distance(mask, local_x, local_y);
    } else {
        const CornerSpec spec = corner_spec(radius, smoothing_q15);
        const GuiCornerPath path = build_corner_path(spec);
        out = corner_path_distance(path, radius, local_x, local_y);
    }

    // Canonical coordinates describe the top-left corner. Mirror its outward
    // normal into the quadrant being evaluated.
    out.gradient_x *= qx >= 0.0f ? -1.0f : 1.0f;
    out.gradient_y *= qy >= 0.0f ? -1.0f : 1.0f;
    return out;
}

bool gui_shape_self_test(void)
{
    constexpr float epsilon = 0.002f;
    const CornerSpec spec = corner_spec(20.0f, kDefaultSmoothingQ15);
    const GuiCornerPath path = build_corner_path(spec);
    if (path.count != 3 * kCurveSegments + 1 || shape_abs(path.points[0].x - 20.0f) > epsilon ||
        shape_abs(path.points[path.count - 1].y - 20.0f) > epsilon || shape_abs(spec.circle_radius - 12.5f) > epsilon)
        return false;

    // Every arc sample lies on the same circle, and the central diagonal is a
    // true boundary point of the nearest-distance field.
    for (int i = kCurveSegments; i <= 2 * kCurveSegments; ++i) {
        const float dx = path.points[i].x - spec.circle_radius;
        const float dy = path.points[i].y - spec.circle_radius;
        if (shape_abs(shape_sqrt(dx * dx + dy * dy) - spec.circle_radius) > epsilon)
            return false;
    }
    const float diagonal = spec.circle_radius * (1.0f - 0.7071067812f);
    if (shape_abs(corner_path_distance(path, spec.extent, diagonal, diagonal).distance) > epsilon)
        return false;

    const GuiRoundedCornerMask *smooth_mask = gui_rounded_corner_mask_acquire(20, kDefaultSmoothingQ15);
    const GuiRoundedCornerMask *capsule_mask = gui_rounded_corner_mask_acquire(20, 0);
    const uint16_t surface_smoothing = gui_corner_smoothing_q15(80, 60, 20, GUI_ROUNDED_EDGE_ALL);
    const GuiRoundedCornerMask *surface_mask = gui_rounded_corner_mask_acquire(20, surface_smoothing);
    if (!smooth_mask || !capsule_mask || !surface_mask || smooth_mask == capsule_mask ||
        gui_rounded_corner_mask_acquire(20, kDefaultSmoothingQ15) != smooth_mask || !smooth_mask->distance_q8 ||
        !smooth_mask->gradient_x || !smooth_mask->gradient_y || capsule_mask->distance_q8 || capsule_mask->gradient_x ||
        capsule_mask->gradient_y || capsule_mask->path.count != 0)
        return false;

    // Capsule masks intentionally have no path or cached SDF planes. Sampling
    // one must remain safe both inside and outside the corner square.
    const GuiShapeDistance capsule_sample = sample_mask_distance(capsule_mask, -2.25f, 7.75f);
    const GuiShapeDistance capsule_expected = circular_local_distance(-2.25f, 7.75f, 20.0f);
    if (capsule_sample.distance != capsule_expected.distance ||
        capsule_sample.gradient_x != capsule_expected.gradient_x ||
        capsule_sample.gradient_y != capsule_expected.gradient_y)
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
                top_left != gui_rounded_corner_mask_alpha(surface_mask, col, row))
                return false;

            const uint8_t capsule = gui_rounded_rect_coverage_local(col, row, 80, 40, 20, GUI_ROUNDED_EDGE_ALL);
            const uint8_t partial = gui_rounded_rect_coverage_local(col, row, 40, 40, 20, GUI_ROUNDED_EDGE_TOP);
            if (capsule != gui_rounded_corner_mask_alpha(capsule_mask, col, row) ||
                partial != gui_rounded_corner_mask_alpha(smooth_mask, col, row))
                return false;

            const float x = static_cast<float>(col) + 0.5f;
            const float y = static_cast<float>(row) + 0.5f;
            const GuiShapeDistance direct = corner_path_distance(smooth_mask->path, 20.0f, x, y);
            const GuiShapeDistance cached = sample_mask_distance(smooth_mask, x, y);
            if (shape_abs(direct.distance - cached.distance) > 0.005f)
                return false;
        }
    }

    if (gui_rounded_rect_coverage_local(-1, 0, 80, 60, 20, GUI_ROUNDED_EDGE_ALL) != 0 ||
        gui_rounded_rect_coverage_local(0, 30, 80, 60, 20, GUI_ROUNDED_EDGE_ALL) != 255 ||
        gui_rounded_rect_coverage_local(20, 0, 80, 60, 20, GUI_ROUNDED_EDGE_ALL) != 255 ||
        gui_rounded_rect_coverage_local(0, 0, 80, 60, 0, GUI_ROUNDED_EDGE_ALL) != 255 ||
        gui_rounded_rect_coverage_local(0, 0, 80, 60, 20, 0) != 255)
        return false;

    // Exercise the general interpolation path independently of the exact-center
    // fast path used by the loop above.
    constexpr float fractional_points[][2] = {{4.25f, 6.75f}, {18.25f, 18.75f}, {19.5f, 18.25f}};
    for (const auto &point : fractional_points) {
        const float fx = point[0] - 0.5f;
        const float fy = point[1] - 0.5f;
        const int x0 = static_cast<int>(fx);
        const int y0 = static_cast<int>(fy);
        const int x1 = x0 + 1 < smooth_mask->radius ? x0 + 1 : x0;
        const int y1 = y0 + 1 < smooth_mask->radius ? y0 + 1 : y0;
        const float tx = fx - static_cast<float>(x0);
        const float ty = fy - static_cast<float>(y0);
        const size_t i00 = static_cast<size_t>(y0) * smooth_mask->radius + x0;
        const size_t i10 = static_cast<size_t>(y0) * smooth_mask->radius + x1;
        const size_t i01 = static_cast<size_t>(y1) * smooth_mask->radius + x0;
        const size_t i11 = static_cast<size_t>(y1) * smooth_mask->radius + x1;
        auto interpolate = [i00, i10, i01, i11, tx, ty](const auto *values) {
            const float top = values[i00] + (values[i10] - values[i00]) * tx;
            const float bottom = values[i01] + (values[i11] - values[i01]) * tx;
            return top + (bottom - top) * ty;
        };
        GuiShapeDistance expected = {};
        expected.distance = interpolate(smooth_mask->distance_q8) * (1.0f / 256.0f);
        expected.gradient_x = interpolate(smooth_mask->gradient_x) * (1.0f / 127.0f);
        expected.gradient_y = interpolate(smooth_mask->gradient_y) * (1.0f / 127.0f);
        const float length =
            shape_sqrt(expected.gradient_x * expected.gradient_x + expected.gradient_y * expected.gradient_y);
        if (length > 0.000001f) {
            expected.gradient_x /= length;
            expected.gradient_y /= length;
        }
        const GuiShapeDistance actual = sample_mask_distance(smooth_mask, point[0], point[1]);
        if (actual.distance != expected.distance || actual.gradient_x != expected.gradient_x ||
            actual.gradient_y != expected.gradient_y)
            return false;
    }

    // Outside the corner square, including the shadow rim, the sign must agree
    // with the actual path rather than forming a rectangular dark region.
    for (int y = -8; y < 30; ++y) {
        for (int x = -8; x < 30; ++x) {
            const GuiShapeDistance shape =
                corner_path_distance(path, 20.0f, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
            const bool inside =
                point_in_corner(path, 20.0f, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
            const float normal = shape_sqrt(shape.gradient_x * shape.gradient_x + shape.gradient_y * shape.gradient_y);
            if ((inside && shape.distance > epsilon) || (!inside && shape.distance < -epsilon) ||
                shape_abs(normal - 1.0f) > 0.01f)
                return false;
        }
    }

    const GuiShapeDistance full = gui_rounded_rect_signed_distance(31.0f, 0.0f, 40.0f, 30.0f, 20.0f);
    const GuiShapeDistance mirrored = gui_rounded_rect_signed_distance(-31.0f, 0.0f, 40.0f, 30.0f, 20.0f);
    if (shape_abs(full.distance - mirrored.distance) > epsilon ||
        shape_abs(full.gradient_x + mirrored.gradient_x) > epsilon)
        return false;
    const GuiShapeDistance capsule = gui_rounded_rect_signed_distance(30.0f, 0.0f, 30.0f, 12.0f, 12.0f);
    const GuiShapeDistance capsule_reference = circular_distance(30.0f, 0.0f, 30.0f, 12.0f, 12.0f);
    if (shape_abs(capsule.distance) > epsilon || shape_abs(capsule.gradient_x - 1.0f) > epsilon ||
        capsule.distance != capsule_reference.distance || capsule.gradient_x != capsule_reference.gradient_x ||
        capsule.gradient_y != capsule_reference.gradient_y)
        return false;

    // Fill the cache with cheap capsule masks, then prove the seventeenth key
    // evicts the first while linear and MRU hits remain stable.
    const GuiRoundedCornerMask *oldest = gui_rounded_corner_mask_acquire(1, 0);
    const GuiRoundedCornerMask *linear_hit = nullptr;
    if (!oldest)
        return false;
    for (int radius = 2; radius <= kCornerMaskCacheEntries + 1; ++radius) {
        const GuiRoundedCornerMask *entry = gui_rounded_corner_mask_acquire(radius, 0);
        if (!entry)
            return false;
        if (radius == 2)
            linear_hit = entry;
    }
    if ((oldest->radius == 1 && oldest->smoothing_q15 == 0) || !linear_hit ||
        gui_rounded_corner_mask_acquire(2, 0) != linear_hit || gui_rounded_corner_mask_acquire(2, 0) != linear_hit)
        return false;
    return true;
}
