#include <stdlib.h>
#include <string.h>

#include "wm_rect.h"
#include "wm_render.h"

// Glass renders the dock backdrop through a rounded-rectangle lens. The lens
// shape is constant for a given panel, so the expensive optics are solved once
// into a per-pixel map:
//
//   * a superellipse surface profile over a bevel band,
//   * the rounded-rectangle outward normal and refracting surface normal,
//   * four jittered refracted sample positions plus the chromatic split,
//   * the thin line-rim highlight and glow weights.
//
// Regenerating the dock then only filters the backdrop and samples that map.
// Only the dock panel is captured and processed, not the whole dock window.
//
// A straight-down ray is refracted through the superellipse normal; four
// subpixel rays keep the lip from aliasing. The rim is a single specular line
// with a soft glow, followed by saturation and tint.

struct GlassTap
{
    int16_t gx;
    int16_t gy;
    int16_t chroma_x;
    int16_t chroma_y;
};

struct GlassTexel
{
    GlassTap taps[4];
    uint8_t edge;
    uint8_t alpha;
    uint8_t glow;
    uint8_t hairline;
};

static GlassTexel *g_glass_map = nullptr;
static int g_glass_map_w = 0;
static int g_glass_map_h = 0;
static int g_glass_map_radius = -1;
static int g_glass_map_scale = -1;
static Surface g_glass_soft = {};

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

static inline uint8_t glass_byte(float value)
{
    float scaled = value * 255.0f + 0.5f;
    if (scaled <= 0.0f)
        return 0;
    if (scaled >= 255.0f)
        return 255;
    return (uint8_t)scaled;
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

static float glass_log2_pos(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    int exponent = (int)((bits >> 23) & 0xFFu) - 127;
    bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float mantissa;
    memcpy(&mantissa, &bits, sizeof(mantissa));

    float u = (mantissa - 1.0f) / (mantissa + 1.0f);
    float u2 = u * u;
    float ln = 2.0f * u * (1.0f + u2 * (1.0f / 3.0f + u2 * (1.0f / 5.0f + u2 * (1.0f / 7.0f))));
    return (float)exponent + ln * 1.4426950408889634f;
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

static inline float glass_pow_pos(float value, float power)
{
    if (value <= 0.0f)
        return 0.0f;
    return glass_exp2(power * glass_log2_pos(value));
}

// e^-x for x >= 0.
static float glass_exp_neg(float x)
{
    if (!(x > 0.0f))
        return 1.0f;
    if (x >= 80.0f)
        return 0.0f;
    return glass_exp2(-x * 1.4426950408889634f);
}

static inline float glass_rounded_sd(float px, float py, float inner_w, float inner_h, float radius)
{
    float qx = glass_absf(px) - inner_w;
    float qy = glass_absf(py) - inner_h;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f)
        inside = 0.0f;
    return wm_sqrtf(ox * ox + oy * oy) + inside - radius;
}

static inline void glass_outward_at(float px, float py, float qx, float qy, float &nx, float &ny)
{
    nx = 0.0f;
    ny = 0.0f;
    if (qx > 0.0f && qy > 0.0f) {
        float length = wm_sqrtf(qx * qx + qy * qy);
        if (length > 0.0f) {
            nx = (px < 0.0f ? -1.0f : 1.0f) * (qx / length);
            ny = (py < 0.0f ? -1.0f : 1.0f) * (qy / length);
        }
    } else if (qx > qy) {
        nx = px < 0.0f ? -1.0f : 1.0f;
    } else {
        ny = py < 0.0f ? -1.0f : 1.0f;
    }
}

// Superellipse height over the bevel band: flat on top, rolling off to
// nothing at the silhouette.
static inline float glass_height(float sd, float band, float depth, float profile)
{
    float t = glass_clampf(-sd / band, 0.0f, 1.0f);
    float shaped = glass_pow_pos(1.0f - t, profile);
    float value = 1.0f - shaped;
    if (value < 0.0f)
        value = 0.0f;
    return glass_pow_pos(value, 1.0f / profile) * depth;
}

struct GlassOptics
{
    float bend_x;
    float bend_y;
    float lens_sd;
    float out_x;
    float out_y;
};

// Solve the superellipse surface normal and the refracted ray at one point.
static GlassOptics glass_solve_optics(float px, float py, float inner_w, float inner_h, float r, float band,
                                      float depth, float profile, float eta, float displacement, float reach,
                                      float slope_limit)
{
    GlassOptics optics = {};
    const float qx = glass_absf(px) - inner_w;
    const float qy = glass_absf(py) - inner_h;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f)
        inside = 0.0f;
    const float ox = qx > 0.0f ? qx : 0.0f;
    const float oy = qy > 0.0f ? qy : 0.0f;
    const float sd = wm_sqrtf(ox * ox + oy * oy) + inside - r;

    float out_x = 0.0f;
    float out_y = 0.0f;
    glass_outward_at(px, py, qx, qy, out_x, out_y);

    float lens_x = px;
    float lens_y = py;
    float lens_sd = sd;
    if (sd > 0.0f) {
        lens_x -= out_x * (sd + 0.5f);
        lens_y -= out_y * (sd + 0.5f);
        float lens_qx = glass_absf(lens_x) - inner_w;
        float lens_qy = glass_absf(lens_y) - inner_h;
        float lens_inside = lens_qx > lens_qy ? lens_qx : lens_qy;
        if (lens_inside > 0.0f)
            lens_inside = 0.0f;
        float lox = lens_qx > 0.0f ? lens_qx : 0.0f;
        float loy = lens_qy > 0.0f ? lens_qy : 0.0f;
        lens_sd = wm_sqrtf(lox * lox + loy * loy) + lens_inside - r;
        glass_outward_at(lens_x, lens_y, lens_qx, lens_qy, out_x, out_y);
    }

    const float height0 = glass_height(lens_sd, band, depth, profile);
    const float sd_ahead = glass_rounded_sd(lens_x + out_x, lens_y + out_y, inner_w, inner_h, r);
    const float height1 = glass_height(sd_ahead, band, depth, profile);
    const float slope = glass_clampf(height1 - height0, -slope_limit, slope_limit);

    float nx = -out_x * slope;
    float ny = -out_y * slope;
    float nz = 1.0f;
    const float inv_length = 1.0f / wm_sqrtf(nx * nx + ny * ny + 1.0f);
    nx *= inv_length;
    ny *= inv_length;
    nz *= inv_length;

    const float dot = -nz;
    float k = 1.0f - eta * eta * (1.0f - dot * dot);
    if (k >= 0.0f) {
        const float factor = eta * dot + wm_sqrtf(k);
        const float tx = -factor * nx;
        const float ty = -factor * ny;
        const float tz = -eta - factor * nz;
        float denominator = -tz;
        if (denominator < 0.45f)
            denominator = 0.45f;
        optics.bend_x = tx / denominator * displacement;
        optics.bend_y = ty / denominator * displacement;
        const float length = wm_sqrtf(optics.bend_x * optics.bend_x + optics.bend_y * optics.bend_y);
        if (length > reach) {
            const float scale_to = reach / length;
            optics.bend_x *= scale_to;
            optics.bend_y *= scale_to;
        }
    }

    optics.lens_sd = lens_sd;
    optics.out_x = out_x;
    optics.out_y = out_y;
    return optics;
}

static void glass_build_map(GlassTexel *map, int width, int height, int radius, int scale_pct)
{
    const float scale = glass_clampf((float)scale_pct / 100.0f, 0.5f, 4.0f);
    const float half_w = (float)width * 0.5f;
    const float half_h = (float)height * 0.5f;
    const float cx = half_w;
    const float cy = half_h;
    float r = (float)radius;
    if (r < 0.0f)
        r = 0.0f;
    if (r > half_w)
        r = half_w;
    if (r > half_h)
        r = half_h;

    const float inner_w = half_w - r;
    const float inner_h = half_h - r;
    const float half_min = half_w < half_h ? half_w : half_h;
    const float band = glass_clampf(16.0f * scale, 1.0f, half_min);
    const float depth = 12.0f * scale;
    const float profile = 2.5f;
    const float eta = 1.0f / 1.7f;
    const float displacement = 24.0f * scale;
    const float chroma = 0.025f;
    const float reach = half_min * 0.7f;
    const float lit_width = scale * 0.75f > 1.0f ? scale * 0.75f : 1.0f;
    const float shade_width = scale * 0.5f > 1.0f ? scale * 0.5f : 1.0f;
    const float half_pixel = 0.5f * scale;
    const float slope_limit = depth / (band * 0.7f > 1.0f ? band * 0.7f : 1.0f);

    static const float kTapX[4] = {0.375f, 0.125f, -0.375f, -0.125f};
    static const float kTapY[4] = {-0.125f, 0.375f, 0.125f, -0.375f};

    for (int y = 0; y < height; ++y) {
        const float py = (float)y + 0.5f - cy;
        const float ay = glass_absf(py);
        const float qy = ay - inner_h;
        GlassTexel *row = &map[(size_t)y * (size_t)width];

        for (int x = 0; x < width; ++x) {
            const float px = (float)x + 0.5f - cx;
            const float qx = glass_absf(px) - inner_w;
            float inside = qx > qy ? qx : qy;
            if (inside > 0.0f)
                inside = 0.0f;
            float ox = qx > 0.0f ? qx : 0.0f;
            float oy = qy > 0.0f ? qy : 0.0f;
            const float sd = wm_sqrtf(ox * ox + oy * oy) + inside - r;

            GlassTexel texel = {};

            float coverage = 0.5f - sd;
            if (coverage <= 0.0f) {
                row[x] = texel;
                continue;
            }
            if (coverage > 1.0f)
                coverage = 1.0f;
            texel.alpha = glass_byte(coverage);

            GlassOptics center = glass_solve_optics(px, py, inner_w, inner_h, r, band, depth, profile, eta,
                                                    displacement, reach, slope_limit);
            const float out_y = center.out_y;
            const float lens_sd = center.lens_sd;

            const float bend_length = wm_sqrtf(center.bend_x * center.bend_x + center.bend_y * center.bend_y);
            if (bend_length > 0.35f * scale) {
                texel.edge = 1;
                // Widen the sampling footprint over the lip, as the shader's
                // texel footprint does, and solve each ray at its own point
                // before averaging.
                float footprint_t = glass_clampf(1.0f + center.lens_sd / band, 0.0f, 1.0f);
                float footprint = (0.75f + 1.75f * footprint_t) * scale;
                for (int tap = 0; tap < 4; ++tap) {
                    float tap_px = px + kTapX[tap] * footprint;
                    float tap_py = py + kTapY[tap] * footprint;
                    GlassOptics tap_optics = glass_solve_optics(tap_px, tap_py, inner_w, inner_h, r, band, depth,
                                                                profile, eta, displacement, reach, slope_limit);
                    texel.taps[tap].gx = glass_fixed8(kTapX[tap] * footprint + tap_optics.bend_x);
                    texel.taps[tap].gy = glass_fixed8(kTapY[tap] * footprint + tap_optics.bend_y);
                    texel.taps[tap].chroma_x = glass_fixed8(tap_optics.bend_x * chroma);
                    texel.taps[tap].chroma_y = glass_fixed8(tap_optics.bend_y * chroma);
                }
            }

            // Thin line rim: bright along the top, dimmer along the bottom,
            // falling off towards the sides. One hairline plus a short glow,
            // never a wide mirrored band.
            const float facing = glass_absf(out_y);
            const float lit = facing * (1.0f - 0.65f * (0.5f + 0.5f * out_y));
            const float inset = -lens_sd;
            const float lit_start = shade_width;
            const float hairline =
                glass_clampf((inset + half_pixel < lit_start + lit_width ? inset + half_pixel : lit_start + lit_width) -
                                 (inset - half_pixel > lit_start ? inset - half_pixel : lit_start),
                             0.0f, 1.0f);
            const float glow =
                glass_exp_neg((inset - lit_start - lit_width > 0.0f ? inset - lit_start - lit_width : 0.0f) /
                              (1.2f * scale)) *
                glass_clampf(inset + half_pixel - lit_start, 0.0f, 1.0f);

            texel.glow = glass_byte(lit * 0.08f * glow);
            texel.hairline = glass_byte(lit * hairline);
            row[x] = texel;
        }
    }
}

static const GlassTexel *ensure_glass_map(int width, int height, int radius, int scale_pct)
{
    if (width <= 0 || height <= 0)
        return nullptr;
    if (radius < 0)
        radius = 0;
    int max_radius = (width < height ? width : height) / 2;
    if (radius > max_radius)
        radius = max_radius;
    scale_pct = glass_clampi(scale_pct, 50, 400);

    if (g_glass_map && g_glass_map_w == width && g_glass_map_h == height && g_glass_map_radius == radius &&
        g_glass_map_scale == scale_pct)
        return g_glass_map;

    free(g_glass_map);
    g_glass_map = nullptr;
    g_glass_map_w = 0;
    g_glass_map_h = 0;
    g_glass_map_radius = -1;
    g_glass_map_scale = -1;

    size_t count = (size_t)width * (size_t)height;
    if (count > SIZE_MAX / sizeof(GlassTexel))
        return nullptr;
    GlassTexel *map = static_cast<GlassTexel *>(malloc(count * sizeof(GlassTexel)));
    if (!map)
        return nullptr;

    glass_build_map(map, width, height, radius, scale_pct);
    g_glass_map = map;
    g_glass_map_w = width;
    g_glass_map_h = height;
    g_glass_map_radius = radius;
    g_glass_map_scale = scale_pct;
    return g_glass_map;
}

// Frosted backdrop prefilter: each quarter-resolution texel averages an 8x8
// source neighbourhood centred on its 4x4 block. Bilinear reads then give a
// soft frost while keeping the lens offsets and the rim crisp.
static void glass_build_soft(const Surface *src)
{
    const uint32_t soft_w = (src->width + 3u) / 4u;
    const uint32_t soft_h = (src->height + 3u) / 4u;
    if (soft_w == 0 || soft_h == 0 || !ensure_surface_capacity(&g_glass_soft, soft_w, soft_h))
        return;

    const uint32_t src_stride = src->pitch / 4u;
    const uint32_t dst_stride = g_glass_soft.pitch / 4u;
    for (uint32_t y = 0; y < soft_h; ++y) {
        int y0 = (int)(y * 4u) - 2;
        uint32_t *drow = &g_glass_soft.buffer[(size_t)y * dst_stride];
        for (uint32_t x = 0; x < soft_w; ++x) {
            int x0 = (int)(x * 4u) - 2;
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            for (int ky = 0; ky < 8; ++ky) {
                int sy = glass_clampi(y0 + ky, 0, (int)src->height - 1);
                const uint32_t *srow = &src->buffer[(size_t)sy * src_stride];
                for (int kx = 0; kx < 8; ++kx) {
                    int sx = glass_clampi(x0 + kx, 0, (int)src->width - 1);
                    uint32_t pixel = srow[sx];
                    sum_r += (pixel >> 16) & 0xFFu;
                    sum_g += (pixel >> 8) & 0xFFu;
                    sum_b += pixel & 0xFFu;
                }
            }
            drow[x] = 0xFF000000u | ((sum_r / 64u) << 16) | ((sum_g / 64u) << 8) | (sum_b / 64u);
        }
    }
}

// Bilinear sample of one channel. Coordinates are Q8 pixel indices.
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

    int ix1 = ix + 1 < width ? ix + 1 : ix;
    int iy1 = iy + 1 < height ? iy + 1 : iy;
    const uint32_t *row0 = &src[(size_t)iy * stride];
    const uint32_t *row1 = &src[(size_t)iy1 * stride];

    int w00 = (256 - tx) * (256 - ty);
    int w10 = tx * (256 - ty);
    int w01 = (256 - tx) * ty;
    int w11 = tx * ty;

    uint32_t p00 = (row0[ix] >> shift) & 0xFFu;
    uint32_t p10 = (row0[ix1] >> shift) & 0xFFu;
    uint32_t p01 = (row1[ix] >> shift) & 0xFFu;
    uint32_t p11 = (row1[ix1] >> shift) & 0xFFu;
    return (int)((p00 * (uint32_t)w00 + p10 * (uint32_t)w10 + p01 * (uint32_t)w01 + p11 * (uint32_t)w11 + 32768u) >>
                 16);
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

    int ix1 = ix + 1 < width ? ix + 1 : ix;
    int iy1 = iy + 1 < height ? iy + 1 : iy;
    const uint32_t *row0 = &src[(size_t)iy * stride];
    const uint32_t *row1 = &src[(size_t)iy1 * stride];

    uint32_t w00 = (uint32_t)((256 - tx) * (256 - ty));
    uint32_t w10 = (uint32_t)(tx * (256 - ty));
    uint32_t w01 = (uint32_t)((256 - tx) * ty);
    uint32_t w11 = (uint32_t)(tx * ty);

    uint32_t p00 = row0[ix];
    uint32_t p10 = row0[ix1];
    uint32_t p01 = row1[ix];
    uint32_t p11 = row1[ix1];

    uint32_t r = ((((p00 >> 16) & 0xFFu) * w00 + ((p10 >> 16) & 0xFFu) * w10 + ((p01 >> 16) & 0xFFu) * w01 +
                   ((p11 >> 16) & 0xFFu) * w11 + 32768u) >>
                  16);
    uint32_t g = ((((p00 >> 8) & 0xFFu) * w00 + ((p10 >> 8) & 0xFFu) * w10 + ((p01 >> 8) & 0xFFu) * w01 +
                   ((p11 >> 8) & 0xFFu) * w11 + 32768u) >>
                  16);
    uint32_t b =
        (((p00 & 0xFFu) * w00 + (p10 & 0xFFu) * w10 + (p01 & 0xFFu) * w01 + (p11 & 0xFFu) * w11 + 32768u) >> 16);
    return (r << 16) | (g << 8) | b;
}

// Q8 full-resolution coordinate -> half-resolution sample.
static inline int glass_soft_channel(const Surface *soft, int fx, int fy, int shift)
{
    return glass_bilinear_channel(soft->buffer, soft->pitch / 4u, (int)soft->width, (int)soft->height, fx >> 2, fy >> 2,
                                  shift);
}

static inline int glass_mix_channel(int from, int to, int amount)
{
    if (amount <= 0)
        return from;
    if (amount >= 255)
        return to;
    return from + ((to - from) * amount + (to >= from ? 127 : -127)) / 255;
}

bool glass_surface(const Surface *src, Surface *dst, const GlassStyle &style)
{
    if (!src || !dst || !src->buffer || !dst->buffer || src->width == 0 || src->height == 0 ||
        src->width != dst->width || src->height != dst->height)
        return false;

    const int width = (int)src->width;
    const int height = (int)src->height;
    const GlassTexel *map = ensure_glass_map(width, height, style.radius, style.scale_pct);
    if (!map)
        return false;

    glass_build_soft(src);
    if (!g_glass_soft.buffer || g_glass_soft.width == 0 || g_glass_soft.height == 0)
        return false;

    const int saturation = glass_clampi(style.saturation_pct, 0, 300);
    const int saturation_q8 = (saturation * 256) / 100;
    const int tint_amount = glass_clampi(style.tint_amount, 0, 255);
    const int rim_amount = glass_clampi(style.rim, 0, 255);
    const int tint_r = (int)((style.tint_color >> 16) & 0xFFu);
    const int tint_g = (int)((style.tint_color >> 8) & 0xFFu);
    const int tint_b = (int)(style.tint_color & 0xFFu);

    const uint32_t dst_stride = dst->pitch / 4u;
    const uint32_t soft_stride = g_glass_soft.pitch / 4u;
    const int soft_w = (int)g_glass_soft.width;
    const int soft_h = (int)g_glass_soft.height;

    for (int y = 0; y < height; ++y) {
        uint32_t *drow = &dst->buffer[(size_t)y * dst_stride];
        const GlassTexel *trow = &map[(size_t)y * (size_t)width];

        for (int x = 0; x < width; ++x) {
            const GlassTexel &texel = trow[x];
            if (texel.alpha == 0) {
                drow[x] = 0;
                continue;
            }

            int r;
            int g;
            int b;
            if (texel.edge) {
                int sum_r = 0;
                int sum_g = 0;
                int sum_b = 0;
                for (int tap = 0; tap < 4; ++tap) {
                    int tx = (x << 8) + texel.taps[tap].gx;
                    int ty = (y << 8) + texel.taps[tap].gy;
                    sum_r += glass_soft_channel(&g_glass_soft, tx + texel.taps[tap].chroma_x,
                                                ty + texel.taps[tap].chroma_y, 16);
                    sum_g += glass_soft_channel(&g_glass_soft, tx, ty, 8);
                    sum_b += glass_soft_channel(&g_glass_soft, tx - texel.taps[tap].chroma_x,
                                                ty - texel.taps[tap].chroma_y, 0);
                }
                r = (sum_r + 2) >> 2;
                g = (sum_g + 2) >> 2;
                b = (sum_b + 2) >> 2;
            } else {
                uint32_t color = glass_bilinear_rgb(g_glass_soft.buffer, soft_stride, soft_w, soft_h, x << 6, y << 6);
                r = (int)((color >> 16) & 0xFFu);
                g = (int)((color >> 8) & 0xFFu);
                b = (int)(color & 0xFFu);
            }

            if (saturation_q8 != 256) {
                int luma = (r * 54 + g * 183 + b * 19 + 128) >> 8;
                r = luma + ((r - luma) * saturation_q8) / 256;
                g = luma + ((g - luma) * saturation_q8) / 256;
                b = luma + ((b - luma) * saturation_q8) / 256;
            }

            if (tint_amount > 0) {
                r = glass_mix_channel(r, tint_r, tint_amount);
                g = glass_mix_channel(g, tint_g, tint_amount);
                b = glass_mix_channel(b, tint_b, tint_amount);
            }

            // Thin specular rim: a soft glow under a single bright hairline.
            int rim_glow = (int)div255((uint32_t)(texel.glow * rim_amount));
            if (rim_glow > 0) {
                int luma = (r * 54 + g * 183 + b * 19 + 128) >> 8;
                int headroom = luma <= 224 ? 255 : (luma >= 255 ? 0 : ((255 - luma) * 255) / 31);
                int add = (int)div255((uint32_t)(rim_glow * headroom));
                r += add;
                g += add;
                b += add;
            }

            int hairline_weight = (int)div255((uint32_t)(texel.hairline * rim_amount));
            if (hairline_weight > 0) {
                uint32_t under_color =
                    glass_bilinear_rgb(g_glass_soft.buffer, soft_stride, soft_w, soft_h, x << 6, y << 6);
                int under = ((int)((under_color >> 16) & 0xFFu) * 54 + (int)((under_color >> 8) & 0xFFu) * 183 +
                             (int)(under_color & 0xFFu) * 19 + 128) >>
                            8;
                int add = (64 * (255 - under) + 127) / 255;
                r = glass_mix_channel(r, glass_clampi(r + add, 0, 255), hairline_weight);
                g = glass_mix_channel(g, glass_clampi(g + add, 0, 255), hairline_weight);
                b = glass_mix_channel(b, glass_clampi(b + add, 0, 255), hairline_weight);
            }

            r = glass_clampi(r, 0, 255);
            g = glass_clampi(g, 0, 255);
            b = glass_clampi(b, 0, 255);

            const uint32_t alpha = texel.alpha;
            if (alpha == 255) {
                drow[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            } else {
                drow[x] = (alpha << 24) | (div255((uint32_t)(r * (int)alpha)) << 16) |
                          (div255((uint32_t)(g * (int)alpha)) << 8) | div255((uint32_t)(b * (int)alpha));
            }
        }
    }

    return true;
}

// --- Self-test ------------------------------------------------------------

bool glass_self_test(void)
{
    static constexpr int TEST_W = 128;
    static constexpr int TEST_H = 64;
    static uint32_t src_buf[TEST_W * TEST_H];
    static uint32_t dst_buf[TEST_W * TEST_H];

    Surface src = {};
    src.buffer = src_buf;
    src.width = TEST_W;
    src.height = TEST_H;
    src.pitch = TEST_W * 4u;

    Surface dst = {};
    dst.buffer = dst_buf;
    dst.width = TEST_W;
    dst.height = TEST_H;
    dst.pitch = TEST_W * 4u;

    for (int i = 0; i < TEST_W * TEST_H; ++i)
        src_buf[i] = 0xFF5A82B4u;
    memset(dst_buf, 0, sizeof(dst_buf));

    GlassStyle style = {};
    style.radius = 8;
    style.scale_pct = 100;
    style.saturation_pct = 100;
    style.tint_color = 0;
    style.tint_amount = 0;
    style.rim = 0;

    if (!glass_surface(&src, &dst, style))
        return false;

    // Corners are outside the rounded silhouette; the panel centre is a calm,
    // fully opaque sample of the flat backdrop.
    if ((dst_buf[0] >> 24) != 0)
        return false;
    if (dst_buf[(size_t)(TEST_H / 2) * TEST_W + TEST_W / 2] != 0xFF5A82B4u)
        return false;

    // The silhouette must be symmetric and every stored pixel must remain a
    // valid premultiplied color.
    for (int y = 0; y < TEST_H; ++y) {
        for (int x = 0; x < TEST_W; ++x) {
            uint32_t left = dst_buf[(size_t)y * TEST_W + x];
            uint32_t right = dst_buf[(size_t)y * TEST_W + (TEST_W - 1 - x)];
            int alpha_delta = (int)(left >> 24) - (int)(right >> 24);
            if (alpha_delta < 0)
                alpha_delta = -alpha_delta;
            if (alpha_delta > 1)
                return false;

            uint32_t alpha = left >> 24;
            if (((left >> 16) & 0xFFu) > alpha || ((left >> 8) & 0xFFu) > alpha || (left & 0xFFu) > alpha)
                return false;
        }
    }

    // A different geometry rebuilds the map; a tiny panel must still be safe
    // at every edge pixel.
    for (int i = 0; i < 16 * 16; ++i)
        src_buf[i] = 0xFF203040u;
    Surface tiny_src = src;
    tiny_src.width = 16;
    tiny_src.height = 16;
    tiny_src.pitch = 16 * 4u;
    Surface tiny_dst = tiny_src;
    tiny_dst.buffer = dst_buf;
    style.radius = 8;
    if (!glass_surface(&tiny_src, &tiny_dst, style))
        return false;

    Surface mismatch = dst;
    mismatch.width = TEST_W - 1;
    if (glass_surface(&src, &mismatch, style))
        return false;

    return true;
}
