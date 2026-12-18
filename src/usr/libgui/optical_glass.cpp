#include "optical_glass.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static inline float wm_sqrtf(float value)
{
    float result;
    asm("sqrtss %1, %0" : "=x"(result) : "x"(value));
    return result;
}

// A rounded-box distance field describes the panel. A convex bezel turns its
// edge direction into a surface normal, Snell's law refracts the viewing ray,
// and a shared golden-spiral pattern samples the backdrop per colour channel.
// The GPU's mipmapped textureLod reads become a small CPU mip chain. Geometry,
// optics and lighting are cached per texel; a backdrop update runs the blur,
// the fixed 24-tap sampler and the colour grade, with no trigonometry or
// material exponentials in the pixel loop.

static constexpr int GLASS_TAPS = 24;
static constexpr int GLASS_ROTATIONS = 256;
static constexpr int GLASS_MIPS = 7;
static constexpr int GLASS_MAX_BLUR_RADIUS = 80;
static constexpr float GLASS_GOLDEN = 2.39996323f;
static constexpr float GLASS_PI = 3.14159265358979323846f;

struct GlassPatternTap
{
    int16_t x; // Unit disk offset, Q15.
    int16_t y;
};

struct GlassTexel
{
    int32_t base_x; // Green sample centre in the full-size source, Q8.
    int32_t base_y;
    int16_t red_x; // Chromatic offset from green, Q8.
    int16_t red_y;
    int16_t blue_x;
    int16_t blue_y;
    uint16_t radius; // Golden-spiral radius, Q8 pixels.
    uint16_t lod;    // Backdrop mip level, Q8.
    uint16_t edge;   // Pooled edge-light multiplier, Q12.
    uint16_t sheen;  // Lift and vertical sheen, Q8 channel levels.
    int16_t grain;   // Triangular grain, Q8 channel levels.
    uint8_t coverage;
    uint8_t rotation;
    uint8_t taps;
};

static GlassPatternTap g_pattern[GLASS_ROTATIONS][GLASS_TAPS];
static GlassPatternTap g_pattern12[GLASS_ROTATIONS][GLASS_TAPS / 2];
static GlassPatternTap g_pattern_single[1] = {};
static uint16_t g_tap_weight[GLASS_TAPS];
static uint16_t g_tap_weight12[GLASS_TAPS / 2];
static uint16_t g_tap_weight_single[1] = {65535};
static bool g_pattern_ready = false;

struct GlassMapCacheEntry
{
    GlassTexel *map;
    int width;
    int height;
    int margin_x;
    int margin_y;
    GlassStyle style;
    uint32_t age;
};

static constexpr int GLASS_MAP_CACHE_ENTRIES = 4;
static GlassMapCacheEntry g_glass_map_cache[GLASS_MAP_CACHE_ENTRIES] = {};
static uint32_t g_glass_map_cache_age = 0;

static Surface g_glass_levels[GLASS_MIPS] = {};
static Surface g_glass_pass = {};
static Surface g_glass_scratch = {};
static Surface g_glass_fused = {};
static int g_fused_lod = -1;
static int g_source_min_x = 0;
static int g_source_min_y = 0;
static int g_source_max_x = 0;
static int g_source_max_y = 0;

static inline float glass_absf(float value)
{
    return value < 0.0f ? -value : value;
}

static inline float glass_clampf(float value, float low, float high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return value;
}

static inline int glass_clampi(int value, int low, int high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return value;
}

static inline uint32_t glass_div255(uint32_t value)
{
    return static_cast<uint32_t>((static_cast<uint64_t>(value) * 0x8081u) >> 23);
}

static inline float glass_smooth(float t)
{
    t = glass_clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline uint8_t glass_byte(float value)
{
    float scaled = value * 255.0f + 0.5f;
    if (scaled <= 0.0f)
        return 0;
    if (scaled >= 255.0f)
        return 255;
    return (uint8_t)scaled;
}

static inline uint8_t glass_level(float value)
{
    if (value <= 0.0f)
        return 0;
    if (value >= 255.0f)
        return 255;
    return (uint8_t)(value + 0.5f);
}

static inline int16_t glass_fixed8(float value)
{
    float scaled = value * 256.0f;
    if (scaled > 32767.0f)
        scaled = 32767.0f;
    if (scaled < -32768.0f)
        scaled = -32768.0f;
    return (int16_t)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

static inline int32_t glass_source_fixed(float value)
{
    const float scaled = value * 256.0f;
    return (int32_t)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

static inline uint16_t glass_unsigned_fixed(float value, float scale)
{
    float scaled = value * scale;
    if (scaled <= 0.0f)
        return 0;
    if (scaled >= 65535.0f)
        return 65535;
    return (uint16_t)(scaled + 0.5f);
}

static float glass_exp2(float value)
{
    if (value <= -126.0f)
        return 0.0f;
    if (value >= 127.0f)
        return 1.0e30f;

    int exponent = (int)value;
    if ((float)exponent > value)
        --exponent;
    float fraction = value - (float)exponent;
    float poly =
        1.0f + fraction * (0.6931471805599453f +
                           fraction * (0.2402265069591007f +
                                       fraction * (0.0555041086648216f +
                                                   fraction * (0.0096181291076285f + fraction * 0.0013333558146428f))));
    uint32_t bits = (uint32_t)(exponent + 127) << 23;
    float scale;
    memcpy(&scale, &bits, sizeof(scale));
    return poly * scale;
}

static float glass_exp_neg(float x)
{
    if (!(x > 0.0f))
        return 1.0f;
    if (x >= 80.0f)
        return 0.0f;
    return glass_exp2(-x * 1.4426950408889634f);
}

// log2 for positive normal floats. Mantissa logs use the atanh series, whose
// worst-case |z| on [1, 2) is 1/3; the retained terms are well beyond UI
// precision. This is used only while building the cached material map.
static float glass_log2(float value)
{
    if (!(value > 0.0f))
        return -126.0f;
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    int exponent = (int)((bits >> 23) & 0xFFu) - 127;
    bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float mantissa;
    memcpy(&mantissa, &bits, sizeof(mantissa));
    const float z = (mantissa - 1.0f) / (mantissa + 1.0f);
    const float z2 = z * z;
    float term = z;
    float sum = z;
    for (int n = 3; n <= 17; n += 2) {
        term *= z2;
        sum += term / (float)n;
    }
    return (float)exponent + sum * (2.0f / 0.6931471805599453f);
}

static inline float glass_fract(float value)
{
    return value - (float)(int)value;
}

static float glass_ign(float x, float y)
{
    return glass_fract(52.9829189f * glass_fract(x * 0.06711056f + y * 0.00583715f));
}

static float glass_hash12(float x, float y)
{
    float px = glass_fract(x * 0.1031f);
    float py = glass_fract(y * 0.1031f);
    float pz = px;
    const float dot = px * (py + 33.33f) + py * (pz + 33.33f) + pz * (px + 33.33f);
    px += dot;
    py += dot;
    pz += dot;
    return glass_fract((px + py) * pz);
}

static void glass_prepare_patterns()
{
    if (g_pattern_ready)
        return;
    for (int set = 0; set < 2; ++set) {
        const int count = set == 0 ? GLASS_TAPS : GLASS_TAPS / 2;
        GlassPatternTap *pattern = set == 0 ? &g_pattern[0][0] : &g_pattern12[0][0];
        uint16_t *tap_weight = set == 0 ? g_tap_weight : g_tap_weight12;
        float weights[GLASS_TAPS];
        float total = 0.0f;
        for (int i = 0; i < count; ++i) {
            const float fi = (float)i + 0.5f;
            const float r = wm_sqrtf(fi / (float)count);
            weights[i] = glass_exp_neg(2.2f * r * r);
            total += weights[i];
        }
        uint32_t sum = 0;
        for (int i = 0; i < count; ++i) {
            tap_weight[i] = (uint16_t)(weights[i] / total * 65536.0f);
            sum += tap_weight[i];
        }
        tap_weight[0] = (uint16_t)(tap_weight[0] + (65536u - sum));

        for (int rotation = 0; rotation < GLASS_ROTATIONS; ++rotation) {
            const float angle0 = ((float)rotation + 0.5f) * (2.0f * GLASS_PI / (float)GLASS_ROTATIONS);
            for (int i = 0; i < count; ++i) {
                const float fi = (float)i + 0.5f;
                const float r = wm_sqrtf(fi / (float)count);
                const float angle = fi * GLASS_GOLDEN + angle0;
                pattern[rotation * count + i].x = (int16_t)(cosf(angle) * r * 32767.0f);
                pattern[rotation * count + i].y = (int16_t)(sinf(angle) * r * 32767.0f);
            }
        }
    }
    g_pattern_ready = true;
}

// --- Shared surface geometry -------------------------------------------------

struct GlassDistance
{
    float sd;
    float gx;
    float gy;
};

static GlassDistance glass_distance(float qx, float qy, float hx, float hy, float radius)
{
    const GuiShapeDistance shape = gui_rounded_rect_signed_distance(qx, qy, hx, hy, radius);
    return {shape.distance, shape.gradient_x, shape.gradient_y};
}

static bool glass_map_style_matches(const GlassStyle &cached, const GlassStyle &style)
{
    return cached.radius == style.radius && cached.scale_pct == style.scale_pct && cached.bezel == style.bezel &&
           cached.thickness == style.thickness && cached.dispersion == style.dispersion && cached.blur == style.blur &&
           cached.magnify == style.magnify && cached.rim == style.rim && cached.grain == style.grain &&
           cached.dark == style.dark;
}

static const GlassTexel *glass_build_map(int width, int height, int margin_x, int margin_y, const GlassStyle &style)
{
    GlassMapCacheEntry *victim = &g_glass_map_cache[0];
    for (GlassMapCacheEntry &entry : g_glass_map_cache) {
        if (entry.map && entry.width == width && entry.height == height && entry.margin_x == margin_x &&
            entry.margin_y == margin_y && glass_map_style_matches(entry.style, style)) {
            entry.age = ++g_glass_map_cache_age;
            return entry.map;
        }
        if (!entry.map || (victim->map && entry.age < victim->age))
            victim = &entry;
    }

    glass_prepare_patterns();
    const size_t count = (size_t)width * (size_t)height;
    if (count > SIZE_MAX / sizeof(GlassTexel))
        return nullptr;
    GlassTexel *map = static_cast<GlassTexel *>(calloc(count, sizeof(GlassTexel)));
    if (!map)
        return nullptr;

    const float hx = (float)width * 0.5f;
    const float hy = (float)height * 0.5f;
    const float bezel = glass_clampf(style.bezel, 0.0f, 256.0f);
    const float bz = (bezel > 1.0f ? bezel : 1.0f) * 1.45f;
    const float thickness = glass_clampf(style.thickness, 0.0f, 1024.0f);
    const float dispersion = glass_clampf(style.dispersion, 0.0f, 1.0f) * 0.6f;
    const float blur = glass_clampf(style.blur, 0.0f, 256.0f);
    const float magnification = 1.0f - glass_clampf(style.magnify, -0.5f, 0.5f) * 1.5f;
    const float rim = glass_clampf(style.rim, 0.0f, 4.0f);
    const float grain = glass_clampf(style.grain, 0.0f, 0.25f);
    const float dark = style.dark ? 1.0f : 0.0f;
    const float rim_scale = glass_clampf(rim * 11.111111f, 0.0f, 3.0f);
    const float scale = (float)glass_clampi(style.scale_pct, 50, 400) * 0.01f;
    const float detail_depth = 12.0f * scale;
    const float body_depth = 20.0f * scale;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            GlassTexel &texel = map[(size_t)y * width + x];
            texel.coverage = gui_rounded_rect_coverage_local(x, y, width, height, style.radius, GUI_ROUNDED_EDGE_ALL);
            if (texel.coverage == 0)
                continue;

            const float px = (float)x + 0.5f;
            const float py = (float)y + 0.5f;
            const float qx = px - hx;
            const float qy = py - hy;
            const GlassDistance distance = glass_distance(qx, qy, hx, hy, (float)style.radius);
            const float t = distance.sd < 0.0f ? -distance.sd : 0.0f;
            texel.taps = t < detail_depth ? GLASS_TAPS : (t < body_depth ? GLASS_TAPS / 2 : 1);
            const float u = glass_clampf(t / bz, 0.0f, 1.0f);
            const float om = 1.0f - u;
            const float om2 = om * om;
            const float om4 = om2 * om2;
            const float curve = 1.0f - om4 > 0.001f ? 1.0f - om4 : 0.001f;
            const float denominator = wm_sqrtf(curve * wm_sqrtf(curve));
            float slope = om2 * om / denominator;
            slope = slope < 7.0f ? slope : 7.0f;

            // GLSL refract((0, 0, -1), n, 1 / 1.5), expanded to avoid a
            // general vector package and evaluated only for this cached map.
            const float normal_length = wm_sqrtf(1.0f + slope * slope);
            const float nx = distance.gx * slope / normal_length;
            const float ny = distance.gy * slope / normal_length;
            const float nz = 1.0f / normal_length;
            constexpr float eta = 1.0f / 1.5f;
            const float k = 1.0f - eta * eta * (1.0f - nz * nz);
            const float root = wm_sqrtf(k > 0.0f ? k : 0.0f);
            const float bend = eta * nz - root;
            const float rdx = bend * nx;
            const float rdy = bend * ny;
            const float rdz = -eta - (root - eta * nz) * nz;
            const float divisor = -rdz > 0.2f ? -rdz : 0.2f;
            const float disp_x = rdx / divisor * thickness * 1.35f;
            const float disp_y = rdy / divisor * thickness * 1.35f;

            const float source_y = qy * magnification + hy;
            texel.base_x = glass_source_fixed(px + (float)margin_x + disp_x);
            texel.base_y = glass_source_fixed(source_y + (float)margin_y + disp_y);
            texel.red_x = glass_fixed8(disp_x * dispersion);
            texel.red_y = glass_fixed8(disp_y * dispersion);
            texel.blue_x = glass_fixed8(-disp_x * dispersion);
            texel.blue_y = glass_fixed8(-disp_y * dispersion);

            const float radius =
                (blur * (0.45f + 0.55f * glass_smooth(t / bz)) > 0.5f ? blur * (0.45f + 0.55f * glass_smooth(t / bz))
                                                                      : 0.5f) *
                1.5f;
            texel.radius = glass_unsigned_fixed(radius, 256.0f);
            const float gap = radius * wm_sqrtf(GLASS_PI / (float)GLASS_TAPS);
            const float lod = glass_clampf(glass_log2(gap > 1.0f ? gap : 1.0f) + 0.35f, 0.0f, 6.0f);
            texel.lod = glass_unsigned_fixed(lod, 256.0f);
            const float noise_coord_x = px + 10.0f;
            const float noise_coord_y = (float)height - py + 10.0f;
            texel.rotation = (uint8_t)glass_clampi((int)(glass_ign(noise_coord_x, noise_coord_y) * 256.0f), 0, 255);

            const float ty = glass_clampf(py / (float)height, 0.0f, 1.0f);
            const float lift = 0.055f + (0.020f - 0.055f) * dark;
            const float top = 0.040f + (0.034f - 0.040f) * dark;
            texel.sheen = glass_unsigned_fixed((lift + (1.0f - ty) * top) * 255.0f, 256.0f);

            // Dock edge light: a narrow line at 0.7 px, a pooled glow on the
            // horizontal edges, and only 2.5% on the straight sides.
            const float ay = glass_absf(distance.gy);
            const float vertical = ay * wm_sqrtf(ay);
            const float top_edge = glass_smooth((-distance.gy + 0.3f) / 0.6f);
            const float line = 0.025f + vertical * (0.275f + (0.155f - 0.275f) * top_edge);
            const float pool = vertical * (0.10f + (0.055f - 0.10f) * top_edge);
            const float kk = (t - 0.7f) / 0.55f;
            const float edge =
                (line * glass_exp_neg(kk * kk) + pool * glass_exp_neg(t / (3.0f + (4.5f - 3.0f) * top_edge))) *
                rim_scale;
            texel.edge = glass_unsigned_fixed(edge, 4096.0f);

            const float gn = glass_hash12(noise_coord_x, noise_coord_y) +
                             glass_hash12(noise_coord_x * 1.7f + 17.0f, noise_coord_y * 1.7f + 17.0f) - 1.0f;
            texel.grain = glass_fixed8(gn * grain * 255.0f);
        }
    }

    free(victim->map);
    victim->map = map;
    victim->width = width;
    victim->height = height;
    victim->margin_x = margin_x;
    victim->margin_y = margin_y;
    victim->style = style;
    victim->age = ++g_glass_map_cache_age;
    return map;
}

// --- Backdrop mip chain ------------------------------------------------------

static void glass_gaussian(const Surface &from, Surface &to, Surface &scratch, float half_sigma)
{
    const uint32_t width = from.width;
    const uint32_t height = from.height;
    const uint32_t from_stride = from.pitch / 4u;
    const uint32_t to_stride = to.pitch / 4u;
    const uint32_t scratch_stride = scratch.pitch / 4u;
    if (half_sigma < 0.05f) {
        for (uint32_t y = 0; y < height; ++y)
            memcpy(&to.buffer[(size_t)y * to_stride], &from.buffer[(size_t)y * from_stride], (size_t)width * 4u);
        return;
    }

    const int radius = glass_clampi((int)(half_sigma * 3.0f) + 1, 1, GLASS_MAX_BLUR_RADIUS);
    float weights[GLASS_MAX_BLUR_RADIUS + 1];
    float total = 1.0f;
    weights[0] = 1.0f;
    for (int i = 1; i <= radius; ++i) {
        weights[i] = glass_exp_neg((float)(i * i) / (2.0f * half_sigma * half_sigma));
        total += 2.0f * weights[i];
    }
    uint32_t taps[GLASS_MAX_BLUR_RADIUS + 1];
    uint32_t side = 0;
    for (int i = 1; i <= radius; ++i) {
        taps[i] = (uint32_t)(weights[i] / total * 65536.0f);
        side += taps[i];
    }
    taps[0] = 65536u - 2u * side;

    const int last_x = (int)width - 1;
    const int last_y = (int)height - 1;
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t *srow = &from.buffer[(size_t)y * from_stride];
        uint32_t *drow = &scratch.buffer[(size_t)y * scratch_stride];
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            for (int i = -radius; i <= radius; ++i) {
                const uint32_t p = srow[glass_clampi((int)x + i, 0, last_x)];
                const uint32_t q = taps[i < 0 ? -i : i];
                sum_r += ((p >> 16) & 0xFFu) * q;
                sum_g += ((p >> 8) & 0xFFu) * q;
                sum_b += (p & 0xFFu) * q;
            }
            drow[x] = 0xFF000000u | (((sum_r + 32768u) >> 16) << 16) | (((sum_g + 32768u) >> 16) << 8) |
                      ((sum_b + 32768u) >> 16);
        }
    }
    for (uint32_t y = 0; y < height; ++y) {
        uint32_t *drow = &to.buffer[(size_t)y * to_stride];
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            for (int i = -radius; i <= radius; ++i) {
                const uint32_t p = scratch.buffer[(size_t)glass_clampi((int)y + i, 0, last_y) * scratch_stride + x];
                const uint32_t q = taps[i < 0 ? -i : i];
                sum_r += ((p >> 16) & 0xFFu) * q;
                sum_g += ((p >> 8) & 0xFFu) * q;
                sum_b += (p & 0xFFu) * q;
            }
            drow[x] = 0xFF000000u | (((sum_r + 32768u) >> 16) << 16) | (((sum_g + 32768u) >> 16) << 8) |
                      ((sum_b + 32768u) >> 16);
        }
    }
}

static void glass_box_downsample(const Surface &from, Surface &to)
{
    const uint32_t from_stride = from.pitch / 4u;
    const uint32_t to_stride = to.pitch / 4u;
    for (uint32_t y = 0; y < to.height; ++y) {
        const uint32_t *row0 = &from.buffer[(size_t)(y * 2u) * from_stride];
        const uint32_t *row1 = y * 2u + 1u < from.height ? row0 + from_stride : row0;
        uint32_t *drow = &to.buffer[(size_t)y * to_stride];
        for (uint32_t x = 0; x < to.width; ++x) {
            const uint32_t x0 = x * 2u;
            const uint32_t x1 = x0 + 1u < from.width ? x0 + 1u : x0;
            const uint32_t p[4] = {row0[x0], row0[x1], row1[x0], row1[x1]};
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            for (int i = 0; i < 4; ++i) {
                sum_r += (p[i] >> 16) & 0xFFu;
                sum_g += (p[i] >> 8) & 0xFFu;
                sum_b += p[i] & 0xFFu;
            }
            drow[x] = 0xFF000000u | ((sum_r >> 2) << 16) | ((sum_g >> 2) << 8) | (sum_b >> 2);
        }
    }
}

static bool glass_build_mips(const Surface *src, float preblur)
{
    const uint32_t width = (src->width + 1u) / 2u;
    const uint32_t height = (src->height + 1u) / 2u;
    if (width == 0 || height == 0 || !ensure_surface_capacity(&g_glass_pass, width, height) ||
        !ensure_surface_capacity(&g_glass_scratch, width, height) ||
        !ensure_surface_capacity(&g_glass_levels[0], width, height))
        return false;

    // The reference dock captures and pre-blurs at half resolution for this
    // radius. The box downsample is the same footprint as its capture.
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t *row0 = &src->buffer[(size_t)(y * 2u) * (src->pitch / 4u)];
        const uint32_t *row1 = y * 2u + 1u < src->height ? row0 + src->pitch / 4u : row0;
        uint32_t *drow = &g_glass_pass.buffer[(size_t)y * (g_glass_pass.pitch / 4u)];
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t x0 = x * 2u;
            const uint32_t x1 = x0 + 1u < src->width ? x0 + 1u : x0;
            const uint32_t p[4] = {row0[x0], row0[x1], row1[x0], row1[x1]};
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            for (int i = 0; i < 4; ++i) {
                sum_r += (p[i] >> 16) & 0xFFu;
                sum_g += (p[i] >> 8) & 0xFFu;
                sum_b += p[i] & 0xFFu;
            }
            drow[x] = 0xFF000000u | ((sum_r >> 2) << 16) | ((sum_g >> 2) << 8) | (sum_b >> 2);
        }
    }
    glass_gaussian(g_glass_pass, g_glass_levels[0], g_glass_scratch, glass_clampf(preblur * 0.5f, 0.0f, 80.0f));

    for (int level = 1; level < GLASS_MIPS; ++level) {
        const Surface &from = g_glass_levels[level - 1];
        const uint32_t w = (from.width + 1u) / 2u;
        const uint32_t h = (from.height + 1u) / 2u;
        if (!ensure_surface_capacity(&g_glass_levels[level], w, h))
            return false;
        glass_box_downsample(from, g_glass_levels[level]);
    }

    // backdropLod clamps normalized coordinates to [0.001, 0.999].
    g_source_min_x = (int)(((uint64_t)src->width * 256u + 999u) / 1000u);
    g_source_min_y = (int)(((uint64_t)src->height * 256u + 999u) / 1000u);
    g_source_max_x = (int)((uint64_t)src->width * 256u * 999u / 1000u);
    g_source_max_y = (int)((uint64_t)src->height * 256u * 999u / 1000u);
    return true;
}

// --- Sampling ----------------------------------------------------------------

static inline int glass_bilinear_channel(const uint32_t *__restrict__ src, uint32_t stride, int width, int height,
                                         int fx, int fy, int shift)
{
    int ix = fx >> 8;
    int tx = fx & 0xFF;
    if (ix < 0) {
        ix = 0;
        tx = 0;
    } else if (ix >= width) {
        ix = width - 1;
        tx = 0;
    }
    int iy = fy >> 8;
    int ty = fy & 0xFF;
    if (iy < 0) {
        iy = 0;
        ty = 0;
    } else if (iy >= height) {
        iy = height - 1;
        ty = 0;
    }
    const int ix1 = ix + 1 < width ? ix + 1 : ix;
    const int iy1 = iy + 1 < height ? iy + 1 : iy;
    const uint32_t *row0 = &src[(size_t)iy * stride];
    const uint32_t *row1 = &src[(size_t)iy1 * stride];
    const uint32_t w00 = (uint32_t)((256 - tx) * (256 - ty));
    const uint32_t w10 = (uint32_t)(tx * (256 - ty));
    const uint32_t w01 = (uint32_t)((256 - tx) * ty);
    const uint32_t w11 = (uint32_t)(tx * ty);
    const uint32_t p00 = (row0[ix] >> shift) & 0xFFu;
    const uint32_t p10 = (row0[ix1] >> shift) & 0xFFu;
    const uint32_t p01 = (row1[ix] >> shift) & 0xFFu;
    const uint32_t p11 = (row1[ix1] >> shift) & 0xFFu;
    return (int)((p00 * w00 + p10 * w10 + p01 * w01 + p11 * w11 + 32768u) >> 16);
}

static inline uint32_t glass_bilinear_rgb(const uint32_t *__restrict__ src, uint32_t stride, int width, int height,
                                          int fx, int fy)
{
    int ix = fx >> 8;
    int tx = fx & 0xFF;
    if (ix < 0) {
        ix = 0;
        tx = 0;
    } else if (ix >= width) {
        ix = width - 1;
        tx = 0;
    }
    int iy = fy >> 8;
    int ty = fy & 0xFF;
    if (iy < 0) {
        iy = 0;
        ty = 0;
    } else if (iy >= height) {
        iy = height - 1;
        ty = 0;
    }
    const int ix1 = ix + 1 < width ? ix + 1 : ix;
    const int iy1 = iy + 1 < height ? iy + 1 : iy;
    const uint32_t *row0 = &src[(size_t)iy * stride];
    const uint32_t *row1 = &src[(size_t)iy1 * stride];
    const uint32_t w00 = (uint32_t)((256 - tx) * (256 - ty));
    const uint32_t w10 = (uint32_t)(tx * (256 - ty));
    const uint32_t w01 = (uint32_t)((256 - tx) * ty);
    const uint32_t w11 = (uint32_t)(tx * ty);
    const uint32_t p00 = row0[ix];
    const uint32_t p10 = row0[ix1];
    const uint32_t p01 = row1[ix];
    const uint32_t p11 = row1[ix1];
    const uint32_t r = ((((p00 >> 16) & 0xFFu) * w00 + ((p10 >> 16) & 0xFFu) * w10 + ((p01 >> 16) & 0xFFu) * w01 +
                         ((p11 >> 16) & 0xFFu) * w11 + 32768u) >>
                        16);
    const uint32_t g = ((((p00 >> 8) & 0xFFu) * w00 + ((p10 >> 8) & 0xFFu) * w10 + ((p01 >> 8) & 0xFFu) * w01 +
                         ((p11 >> 8) & 0xFFu) * w11 + 32768u) >>
                        16);
    const uint32_t b =
        (((p00 & 0xFFu) * w00 + (p10 & 0xFFu) * w10 + (p01 & 0xFFu) * w01 + (p11 & 0xFFu) * w11 + 32768u) >> 16);
    return (r << 16) | (g << 8) | b;
}

// At the dock's scale every texel uses the same sub-1 LOD. Fuse those two
// mip levels once per backdrop update instead of doing two bilinear reads for
// every tap. Higher and varying LODs keep the exact trilinear path below.
static bool glass_prepare_fused_lod(const GlassTexel *map, size_t count)
{
    int lod = -1;
    for (size_t i = 0; i < count; ++i) {
        if (!map[i].coverage)
            continue;
        if (lod < 0)
            lod = map[i].lod;
        else if (map[i].lod != lod || lod >= 256) {
            g_fused_lod = -1;
            return false;
        }
    }
    if (lod < 0 || lod >= 256) {
        g_fused_lod = -1;
        return false;
    }

    const Surface &level0 = g_glass_levels[0];
    const Surface &level1 = g_glass_levels[1];
    if (!ensure_surface_capacity(&g_glass_fused, level0.width, level0.height)) {
        g_fused_lod = -1;
        return false;
    }
    const uint32_t stride0 = level0.pitch / 4u;
    const uint32_t stride1 = level1.pitch / 4u;
    const uint32_t out_stride = g_glass_fused.pitch / 4u;
    const int fraction = lod & 0xFF;
    for (uint32_t y = 0; y < level0.height; ++y) {
        for (uint32_t x = 0; x < level0.width; ++x) {
            uint32_t out = 0xFF000000u;
            const uint32_t a = level0.buffer[(size_t)y * stride0 + x];
            const uint32_t b = glass_bilinear_rgb(level1.buffer, stride1, (int)level1.width, (int)level1.height,
                                                  (int)x * 128 - 64, (int)y * 128 - 64);
            for (int channel = 0; channel < 3; ++channel) {
                const int shift = 16 - channel * 8;
                const int av = (int)((a >> shift) & 0xFFu);
                const int bv = (int)((b >> shift) & 0xFFu);
                const int delta = (bv - av) * fraction;
                const int value = av + (delta >= 0 ? (delta + 127) / 255 : -((-delta + 127) / 255));
                out |= (uint32_t)value << shift;
            }
            g_glass_fused.buffer[(size_t)y * out_stride + x] = out;
        }
    }
    g_fused_lod = lod;
    return true;
}

static inline int glass_mip_channel(int level, int fx, int fy, int shift)
{
    fx = glass_clampi(fx, g_source_min_x, g_source_max_x);
    fy = glass_clampi(fy, g_source_min_y, g_source_max_y);
    const Surface &image = g_glass_levels[level];
    // Level zero is half source resolution. Texel zero of every successive
    // box mip is centred half a texel footprint from the source's top-left.
    const int bits = level + 1;
    return glass_bilinear_channel(image.buffer, image.pitch / 4u, (int)image.width, (int)image.height,
                                  (fx >> bits) - 128, (fy >> bits) - 128, shift);
}

static inline uint32_t glass_mip_rgb(int level, int fx, int fy)
{
    fx = glass_clampi(fx, g_source_min_x, g_source_max_x);
    fy = glass_clampi(fy, g_source_min_y, g_source_max_y);
    const Surface &image = g_glass_levels[level];
    const int bits = level + 1;
    return glass_bilinear_rgb(image.buffer, image.pitch / 4u, (int)image.width, (int)image.height, (fx >> bits) - 128,
                              (fy >> bits) - 128);
}

static inline int glass_sample_channel(int lod_q8, int fx, int fy, int shift)
{
    if (lod_q8 == g_fused_lod) {
        fx = glass_clampi(fx, g_source_min_x, g_source_max_x);
        fy = glass_clampi(fy, g_source_min_y, g_source_max_y);
        return glass_bilinear_channel(g_glass_fused.buffer, g_glass_fused.pitch / 4u, (int)g_glass_fused.width,
                                      (int)g_glass_fused.height, (fx >> 1) - 128, (fy >> 1) - 128, shift);
    }
    const int level = lod_q8 >> 8;
    const int fraction = lod_q8 & 0xFF;
    const int a = glass_mip_channel(level < GLASS_MIPS ? level : GLASS_MIPS - 1, fx, fy, shift);
    if (fraction == 0 || level >= GLASS_MIPS - 1)
        return a;
    const int b = glass_mip_channel(level + 1, fx, fy, shift);
    const int delta = (b - a) * fraction;
    return a + (delta >= 0 ? (delta + 127) / 255 : -((-delta + 127) / 255));
}

static inline uint32_t glass_sample_rgb(int lod_q8, int fx, int fy)
{
    if (lod_q8 == g_fused_lod) {
        fx = glass_clampi(fx, g_source_min_x, g_source_max_x);
        fy = glass_clampi(fy, g_source_min_y, g_source_max_y);
        return glass_bilinear_rgb(g_glass_fused.buffer, g_glass_fused.pitch / 4u, (int)g_glass_fused.width,
                                  (int)g_glass_fused.height, (fx >> 1) - 128, (fy >> 1) - 128);
    }
    const int level = lod_q8 >> 8;
    const int fraction = lod_q8 & 0xFF;
    const uint32_t a = glass_mip_rgb(level < GLASS_MIPS ? level : GLASS_MIPS - 1, fx, fy);
    if (fraction == 0 || level >= GLASS_MIPS - 1)
        return a;
    const uint32_t b = glass_mip_rgb(level + 1, fx, fy);
    uint32_t out = 0;
    for (int channel = 0; channel < 3; ++channel) {
        const int shift = 16 - channel * 8;
        const int av = (int)((a >> shift) & 0xFFu);
        const int bv = (int)((b >> shift) & 0xFFu);
        const int delta = (bv - av) * fraction;
        const int value = av + (delta >= 0 ? (delta + 127) / 255 : -((-delta + 127) / 255));
        out |= (uint32_t)value << shift;
    }
    return out;
}

static inline uint32_t glass_premultiplied(int r, int g, int b, int alpha)
{
    if (alpha == 255)
        return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    return ((uint32_t)alpha << 24) | (glass_div255((uint32_t)(r * alpha)) << 16) |
           (glass_div255((uint32_t)(g * alpha)) << 8) | glass_div255((uint32_t)(b * alpha));
}

// --- Glass --------------------------------------------------------------------

bool glass_surface(const Surface *src, Surface *dst, const GlassStyle &style)
{
    if (!src || !dst || !src->buffer || !dst->buffer || src->width == 0 || src->height == 0 || dst->width == 0 ||
        dst->height == 0 || src->width < dst->width || src->height < dst->height)
        return false;

    const int width = (int)dst->width;
    const int height = (int)dst->height;
    const int margin_x = ((int)src->width - width) / 2;
    const int margin_y = ((int)src->height - height) / 2;
    const GlassTexel *map = glass_build_map(width, height, margin_x, margin_y, style);
    if (!map || !glass_build_mips(src, glass_clampf(style.preblur, 0.0f, 160.0f)))
        return false;
    glass_prepare_fused_lod(map, (size_t)width * (size_t)height);

    const float saturation = glass_clampf(style.saturation == 0.0f ? 1.0f : style.saturation, 0.0f, 4.0f);
    const float tint_mix = glass_clampf(style.tint_mix, 0.0f, 1.0f);
    const float tint_r = 255.0f + (22.95f - 255.0f) * (style.dark ? 1.0f : 0.0f);
    const float tint_g = tint_r;
    const float tint_b = 255.0f + (25.5f - 255.0f) * (style.dark ? 1.0f : 0.0f);
    const uint32_t dst_stride = dst->pitch / 4u;

    for (int y = 0; y < height; ++y) {
        uint32_t *drow = &dst->buffer[(size_t)y * dst_stride];
        const GlassTexel *trow = &map[(size_t)y * width];
        for (int x = 0; x < width; ++x) {
            const GlassTexel &texel = trow[x];
            if (texel.coverage == 0) {
                drow[x] = 0;
                continue;
            }

            const bool packed_rgb = texel.red_x == 0 && texel.red_y == 0 && texel.blue_x == 0 && texel.blue_y == 0;
            int sample_r;
            int sample_g;
            int sample_b;
            if (texel.taps == 1) {
                // The sole weight is 65535, so the weighted rounding is the
                // identity for every 8-bit sample.
                if (packed_rgb) {
                    const uint32_t p = glass_sample_rgb(texel.lod, texel.base_x, texel.base_y);
                    sample_r = (int)((p >> 16) & 0xFFu);
                    sample_g = (int)((p >> 8) & 0xFFu);
                    sample_b = (int)(p & 0xFFu);
                } else {
                    sample_r =
                        glass_sample_channel(texel.lod, texel.base_x + texel.red_x, texel.base_y + texel.red_y, 16);
                    sample_g = glass_sample_channel(texel.lod, texel.base_x, texel.base_y, 8);
                    sample_b =
                        glass_sample_channel(texel.lod, texel.base_x + texel.blue_x, texel.base_y + texel.blue_y, 0);
                }
            } else {
                uint32_t sum_r = 0;
                uint32_t sum_g = 0;
                uint32_t sum_b = 0;
                const GlassPatternTap *pattern =
                    texel.taps == GLASS_TAPS
                        ? g_pattern[texel.rotation]
                        : (texel.taps == GLASS_TAPS / 2 ? g_pattern12[texel.rotation] : g_pattern_single);
                const uint16_t *weights = texel.taps == GLASS_TAPS
                                              ? g_tap_weight
                                              : (texel.taps == GLASS_TAPS / 2 ? g_tap_weight12 : g_tap_weight_single);
                if (packed_rgb) {
                    for (int i = 0; i < texel.taps; ++i) {
                        const int ox = ((int)pattern[i].x * (int)texel.radius) >> 15;
                        const int oy = ((int)pattern[i].y * (int)texel.radius) >> 15;
                        const int gx = texel.base_x + ox;
                        const int gy = texel.base_y + oy;
                        const uint32_t weight = weights[i];
                        const uint32_t p = glass_sample_rgb(texel.lod, gx, gy);
                        sum_r += ((p >> 16) & 0xFFu) * weight;
                        sum_g += ((p >> 8) & 0xFFu) * weight;
                        sum_b += (p & 0xFFu) * weight;
                    }
                } else {
                    for (int i = 0; i < texel.taps; ++i) {
                        const int ox = ((int)pattern[i].x * (int)texel.radius) >> 15;
                        const int oy = ((int)pattern[i].y * (int)texel.radius) >> 15;
                        const int gx = texel.base_x + ox;
                        const int gy = texel.base_y + oy;
                        const uint32_t weight = weights[i];
                        sum_r +=
                            (uint32_t)glass_sample_channel(texel.lod, gx + texel.red_x, gy + texel.red_y, 16) * weight;
                        sum_g += (uint32_t)glass_sample_channel(texel.lod, gx, gy, 8) * weight;
                        sum_b +=
                            (uint32_t)glass_sample_channel(texel.lod, gx + texel.blue_x, gy + texel.blue_y, 0) * weight;
                    }
                }
                sample_r = (int)((sum_r + 32768u) >> 16);
                sample_g = (int)((sum_g + 32768u) >> 16);
                sample_b = (int)((sum_b + 32768u) >> 16);
            }
            float r = (float)sample_r;
            float g = (float)sample_g;
            float b = (float)sample_b;

            const float luma = r * 0.2126f + g * 0.7152f + b * 0.0722f;
            r = luma + (r - luma) * saturation;
            g = luma + (g - luma) * saturation;
            b = luma + (b - luma) * saturation;
            const float lightness = glass_smooth((luma * (1.0f / 255.0f) - 0.30f) / 0.50f);
            const float adapt_mix = style.dark ? lightness : 1.0f - lightness;
            const float adapt = 0.78f + (1.28f - 0.78f) * adapt_mix;
            const float tint = glass_clampf(tint_mix * adapt, 0.0f, 1.0f);
            r += (tint_r - r) * tint;
            g += (tint_g - g) * tint;
            b += (tint_b - b) * tint;

            const float sheen = (float)texel.sheen * (1.0f / 256.0f);
            r += sheen;
            g += sheen;
            b += sheen;
            const float edge = (float)texel.edge * (1.0f / 4096.0f);
            r = r * (1.0f + edge) + edge * 25.5f;
            g = g * (1.0f + edge) + edge * 25.5f;
            b = b * (1.0f + edge) + edge * 25.5f;

            const float noise = (float)texel.grain * (1.0f / 256.0f);
            r = glass_clampf(r + noise, 0.0f, 255.0f);
            g = glass_clampf(g + noise, 0.0f, 255.0f);
            b = glass_clampf(b + noise, 0.0f, 255.0f);
            drow[x] = glass_premultiplied(glass_level(r), glass_level(g), glass_level(b), texel.coverage);
        }
    }
    return true;
}

void glass_solid(Surface *dst, const GlassStyle &style, uint32_t fill, uint32_t edge, uint32_t inner)
{
    if (!dst || !dst->buffer || dst->width == 0 || dst->height == 0)
        return;
    const int width = (int)dst->width;
    const int height = (int)dst->height;
    const float hx = (float)width * 0.5f;
    const float hy = (float)height * 0.5f;
    const uint32_t stride = dst->pitch / 4u;
    for (int y = 0; y < height; ++y) {
        uint32_t *row = &dst->buffer[(size_t)y * stride];
        for (int x = 0; x < width; ++x) {
            const int alpha = gui_rounded_rect_coverage_local(x, y, width, height, style.radius, GUI_ROUNDED_EDGE_ALL);
            if (alpha == 0) {
                row[x] = 0;
                continue;
            }
            const GlassDistance distance =
                glass_distance((float)x + 0.5f - hx, (float)y + 0.5f - hy, hx, hy, (float)style.radius);
            const float t = distance.sd < 0.0f ? -distance.sd : 0.0f;
            const uint32_t color = t < 1.0f ? edge : (t < 2.0f ? inner : fill);
            row[x] = glass_premultiplied((int)((color >> 16) & 0xFFu), (int)((color >> 8) & 0xFFu),
                                         (int)(color & 0xFFu), alpha);
        }
    }
}

void glass_shadow(Surface *mask, int panel_x, int panel_y, int panel_w, int panel_h, int radius, int offset_y,
                  int opacity)
{
    if (!mask || !mask->buffer || panel_w <= 0 || panel_h <= 0)
        return;
    const float hx = (float)panel_w * 0.5f;
    const float hy = (float)panel_h * 0.5f;
    const uint32_t stride = mask->pitch / 4u;
    opacity = glass_clampi(opacity, 0, 255);
    for (uint32_t y = 0; y < mask->height; ++y) {
        uint32_t *row = &mask->buffer[(size_t)y * stride];
        for (uint32_t x = 0; x < mask->width; ++x) {
            const float qx = (float)((int)x - panel_x) + 0.5f - hx;
            const float qy = (float)((int)y - panel_y - offset_y) + 0.5f - hy;
            const float sd = glass_distance(qx, qy, hx, hy, (float)radius).sd;
            const float falloff = 1.0f - glass_smooth((sd + 2.0f) / 11.0f);
            const uint8_t value = glass_level(255.0f - (float)opacity * falloff);
            row[x] = 0xFF000000u | ((uint32_t)value << 16) | ((uint32_t)value << 8) | value;
        }
    }
}

void glass_over_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ src, int count)
{
    for (int i = 0; i < count; ++i) {
        const uint32_t p = src[i];
        const uint32_t alpha = p >> 24;
        if (alpha == 0)
            continue;
        if (alpha == 255) {
            dst[i] = p;
            continue;
        }
        const uint32_t rest = 255u - alpha;
        const uint32_t d = dst[i];
        dst[i] = 0xFF000000u | ((((p >> 16) & 0xFFu) + glass_div255(((d >> 16) & 0xFFu) * rest)) << 16) |
                 ((((p >> 8) & 0xFFu) + glass_div255(((d >> 8) & 0xFFu) * rest)) << 8) |
                 (((p & 0xFFu) + glass_div255((d & 0xFFu) * rest)));
    }
}

void glass_shade_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ mask, int count)
{
    for (int i = 0; i < count; ++i) {
        const uint32_t m = mask[i] & 0xFFu;
        if (m == 255)
            continue;
        const uint32_t d = dst[i];
        dst[i] = 0xFF000000u | (glass_div255(((d >> 16) & 0xFFu) * m) << 16) |
                 (glass_div255(((d >> 8) & 0xFFu) * m) << 8) | glass_div255((d & 0xFFu) * m);
    }
}

// --- Self-test ---------------------------------------------------------------

bool glass_self_test(void)
{
    static constexpr int W = 128;
    static constexpr int H = 64;
    static constexpr int MARGIN = 48;
    static constexpr int SW = W + 2 * MARGIN;
    static constexpr int SH = H + 2 * MARGIN;
    static uint32_t source[SW * SH];
    static uint32_t output[W * H];

    Surface src = {};
    src.buffer = source;
    src.width = SW;
    src.height = SH;
    src.pitch = SW * 4u;
    Surface dst = {};
    dst.buffer = output;
    dst.width = W;
    dst.height = H;
    dst.pitch = W * 4u;

    for (int i = 0; i < SW * SH; ++i)
        source[i] = 0xFF5A82B4u;

    GlassStyle style = {};
    style.radius = 18;
    style.scale_pct = 100;
    style.bezel = 26.0f;
    style.thickness = 30.0f;
    style.dispersion = 0.06f;
    style.blur = 1.5f;
    style.preblur = 0.0f;
    style.tint_mix = 0.0f;
    style.saturation = 1.0f;
    style.rim = 0.09f;
    style.grain = 0.009f;
    style.magnify = 0.08f;
    style.dark = 1;
    if (!glass_surface(&src, &dst, style))
        return false;

    // Packed RGB must match the three scalar reads for fused and trilinear
    // sampling. One-tap weighted rounding is an identity for every byte.
    static constexpr int test_lods[] = {0, 90, 255, 256, 384, 511, 512, 1024, 1535, 1536, 1791, 1792};
    const int saved_fused_lod = g_fused_lod;
    bool sampling_ok = true;
    for (int pass = 0; pass < (saved_fused_lod < 0 ? 1 : 2) && sampling_ok; ++pass) {
        g_fused_lod = pass == 0 ? saved_fused_lod : -1;
        for (size_t l = 0; l < sizeof(test_lods) / sizeof(test_lods[0]) && sampling_ok; ++l) {
            for (int i = 0; i <= 8; ++i) {
                const int fx = g_source_min_x - 131 + i * (g_source_max_x - g_source_min_x + 262) / 8;
                const int fy = g_source_min_y - 131 + i * (g_source_max_y - g_source_min_y + 262) / 8;
                const uint32_t p = glass_sample_rgb(test_lods[l], fx, fy);
                if (((p >> 16) & 0xFFu) != (uint32_t)glass_sample_channel(test_lods[l], fx, fy, 16) ||
                    ((p >> 8) & 0xFFu) != (uint32_t)glass_sample_channel(test_lods[l], fx, fy, 8) ||
                    (p & 0xFFu) != (uint32_t)glass_sample_channel(test_lods[l], fx, fy, 0)) {
                    sampling_ok = false;
                    break;
                }
            }
        }
    }
    g_fused_lod = saved_fused_lod;
    if (!sampling_ok)
        return false;
    for (uint32_t value = 0; value < 256; ++value) {
        if (((value * g_tap_weight_single[0] + 32768u) >> 16) != value)
            return false;
    }

    if ((output[0] >> 24) != 0)
        return false;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint32_t p = output[(size_t)y * W + x];
            const uint32_t alpha = p >> 24;
            if (((p >> 16) & 0xFFu) > alpha || ((p >> 8) & 0xFFu) > alpha || (p & 0xFFu) > alpha)
                return false;
            const uint32_t mirror = output[(size_t)y * W + (W - 1 - x)];
            int delta = (int)alpha - (int)(mirror >> 24);
            if (delta < 0)
                delta = -delta;
            if (delta > 1)
                return false;
        }
    }

    // Refraction must move a stripe that lies inside the slab into its rim.
    for (int i = 0; i < SW * SH; ++i)
        source[i] = 0xFF203040u;
    for (int y = MARGIN + 20; y < MARGIN + 52; ++y)
        for (int x = 0; x < SW; ++x)
            source[(size_t)y * SW + x] = 0xFFE09040u;
    style.preblur = 0.0f;
    style.rim = 0.0f;
    style.grain = 0.0f;
    if (!glass_surface(&src, &dst, style))
        return false;
    const uint32_t rim = output[W / 2];
    if (((rim >> 16) & 0xFFu) <= ((rim >> 8) & 0xFFu))
        return false;

    // A tiny panel and mismatched source must remain safe.
    for (int i = 0; i < 16 * 16; ++i)
        source[i] = 0xFF203040u;
    Surface tiny_src = src;
    tiny_src.width = 16;
    tiny_src.height = 16;
    tiny_src.pitch = 16 * 4u;
    Surface tiny_dst = tiny_src;
    tiny_dst.buffer = output;
    if (!glass_surface(&tiny_src, &tiny_dst, style))
        return false;
    Surface tight = src;
    tight.width = W;
    tight.height = H;
    tight.pitch = W * 4u;
    Surface mismatch = dst;
    mismatch.width = W + 1;
    if (glass_surface(&tight, &mismatch, style))
        return false;

    style.scale_pct = 100;
    style.radius = 8;
    glass_solid(&dst, style, 0xFF112233u, 0xFF445566u, 0xFF778899u);
    if (output[(size_t)(H / 2) * W + W / 2] != 0xFF112233u || output[W / 2] != 0xFF445566u ||
        output[W + W / 2] != 0xFF778899u || (output[0] >> 24) != 0)
        return false;

    static uint32_t mask_buffer[128 * 128];
    Surface mask = {};
    mask.buffer = mask_buffer;
    mask.width = 128;
    mask.height = 128;
    mask.pitch = 128 * 4u;
    glass_shadow(&mask, 32, 48, 64, 32, 8, 0, 46);
    if ((mask_buffer[0] & 0xFFu) != 255 || (mask_buffer[64 * 128 + 120] & 0xFFu) != 255 ||
        (mask_buffer[64 * 128 + 32] & 0xFFu) >= (mask_buffer[64 * 128 + 31] & 0xFFu))
        return false;
    return true;
}

bool ensure_surface_capacity(Surface *surface, uint32_t width, uint32_t height)
{
    if (!surface)
        return false;
    if (surface->buffer && surface->capacity_w >= width && surface->capacity_h >= height) {
        surface->width = width;
        surface->height = height;
        return true;
    }

    gui_destroy_surface(surface);
    const uint32_t padded_w = (width + 255u) & ~255u;
    const uint32_t padded_h = (height + 255u) & ~255u;
    *surface = gui_create_surface(padded_w, padded_h);
    if (surface->buffer) {
        surface->width = width;
        surface->height = height;
        return true;
    }
    return false;
}

GlassStyle gui_optical_glass_style(int height, int radius, uint32_t transparency_level, bool light)
{
    GlassStyle style = {};
    style.radius = radius;
    style.scale_pct = gui_ui_scale_pct();
    const float scale = static_cast<float>(style.scale_pct) * 0.01f;
    const float bezel = static_cast<float>(height) * 0.36f;
    style.bezel = bezel < 26.0f * scale ? bezel : 26.0f * scale;
    style.thickness = 30.0f * scale;
    style.dispersion = 0.06f;
    style.blur = 1.5f * scale;
    style.preblur = 2.0f * scale;
    const float opacity = (transparency_level > 255 ? 255 : transparency_level) / 255.0f;
    style.tint_mix = (light ? 0.34f : 0.42f) * 0.55f * opacity;
    style.saturation = 1.25f;
    style.rim = 0.45f * 0.20f;
    style.grain = 0.03f * 0.3f;
    style.magnify = 0.08f;
    style.shadow_amount = 0.60f;
    style.dark = light ? 0 : 1;
    return style;
}
