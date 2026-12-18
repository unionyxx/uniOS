#include "gui_pixops.h"

#include <emmintrin.h>

#include "gui_canvas_utils.h"

void pix_copy_row(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    if (!dst || !src || count == 0)
        return;

    uint32_t i = 0;
    while (i + 4 <= count) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), v);
        i += 4;
    }
    for (; i < count; i++)
        dst[i] = src[i];
}

void pix_fill_row(uint32_t *dst, uint32_t count, uint32_t color)
{
    if (!dst || count == 0)
        return;

    __m128i v = _mm_set1_epi32(static_cast<int>(color));
    uint32_t i = 0;
    while (i + 4 <= count) {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), v);
        i += 4;
    }
    for (; i < count; i++)
        dst[i] = color;
}

static inline __m128i blend_premult_4(__m128i d, __m128i s)
{
    const __m128i zero = _mm_setzero_si128();
    const __m128i c255 = _mm_set1_epi16(255);
    const __m128i c128 = _mm_set1_epi16(128);

    __m128i d_lo = _mm_unpacklo_epi8(d, zero);
    __m128i d_hi = _mm_unpackhi_epi8(d, zero);
    __m128i s_lo = _mm_unpacklo_epi8(s, zero);
    __m128i s_hi = _mm_unpackhi_epi8(s, zero);

    // Each channel is a zero-extended 16-bit lane; a pixel's alpha sits in
    // lane 3 of its qword. Broadcast it across all four channel lanes.
    __m128i a_lo = _mm_shufflehi_epi16(_mm_shufflelo_epi16(s_lo, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
    __m128i a_hi = _mm_shufflehi_epi16(_mm_shufflelo_epi16(s_hi, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));

    __m128i inv_lo = _mm_sub_epi16(c255, a_lo);
    __m128i inv_hi = _mm_sub_epi16(c255, a_hi);

    // dst * (255 - a) with the /255 rounding approximation; max lane value
    // 255*255 + 128 fits in 16 bits.
    __m128i t_lo = _mm_add_epi16(_mm_mullo_epi16(d_lo, inv_lo), c128);
    t_lo = _mm_srli_epi16(_mm_add_epi16(t_lo, _mm_srli_epi16(t_lo, 8)), 8);
    __m128i t_hi = _mm_add_epi16(_mm_mullo_epi16(d_hi, inv_hi), c128);
    t_hi = _mm_srli_epi16(_mm_add_epi16(t_hi, _mm_srli_epi16(t_hi, 8)), 8);

    __m128i out_lo = _mm_add_epi16(s_lo, t_lo);
    __m128i out_hi = _mm_add_epi16(s_hi, t_hi);
    return _mm_packus_epi16(out_lo, out_hi);
}

void pix_blend_row_premultiplied(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    if (!dst || !src || count == 0)
        return;

    uint32_t i = 0;
    while (i + 4 <= count) {
        __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst + i));
        __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), blend_premult_4(d, s));
        i += 4;
    }
    for (; i < count; i++)
        dst[i] = gui_blend_premultiplied(dst[i], src[i]);
}

void pix_blend_row_premultiplied_opaque_dst(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    if (!dst || !src || count == 0)
        return;

    const __m128i opaque = _mm_set1_epi32(static_cast<int>(0xFF000000u));
    uint32_t i = 0;
    while (i + 4 <= count) {
        __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst + i));
        __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_or_si128(blend_premult_4(d, s), opaque));
        i += 4;
    }
    for (; i < count; i++)
        dst[i] = gui_blend_premultiplied_opaque_dst(dst[i], src[i]);
}

void pix_blend_row_premultiplied_ref(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    if (!dst || !src || count == 0)
        return;
    for (uint32_t i = 0; i < count; i++)
        dst[i] = gui_blend_premultiplied(dst[i], src[i]);
}

void pix_blend_row_premultiplied_opaque_dst_ref(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    if (!dst || !src || count == 0)
        return;
    for (uint32_t i = 0; i < count; i++)
        dst[i] = gui_blend_premultiplied_opaque_dst(dst[i], src[i]);
}

namespace {

constexpr int kGlassScratchEdge = 192;
constexpr int kGlassMaxBlurRadius = 32;
constexpr int kGlassMaxDownsample = 64;

uint32_t g_glass_small[kGlassScratchEdge * kGlassScratchEdge];
uint32_t g_glass_pass[kGlassScratchEdge * kGlassScratchEdge];

struct GlassArea
{
    int x, y, w, h;
};

static inline int glass_clamp_int(int value, int low, int high)
{
    return value < low ? low : (value > high ? high : value);
}

static inline uint8_t glass_clamp_channel(int value)
{
    return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

static bool glass_intersect(GlassArea a, GlassArea b, GlassArea &out)
{
    int64_t x1 = a.x > b.x ? a.x : b.x;
    int64_t y1 = a.y > b.y ? a.y : b.y;
    int64_t x2 = (int64_t)a.x + a.w < (int64_t)b.x + b.w ? (int64_t)a.x + a.w : (int64_t)b.x + b.w;
    int64_t y2 = (int64_t)a.y + a.h < (int64_t)b.y + b.h ? (int64_t)a.y + a.h : (int64_t)b.y + b.h;
    if (x2 <= x1 || y2 <= y1)
        return false;
    out = {static_cast<int>(x1), static_cast<int>(y1), static_cast<int>(x2 - x1), static_cast<int>(y2 - y1)};
    return true;
}

static inline void glass_accum(uint32_t pixel, int sign, int &r, int &g, int &b)
{
    r += sign * static_cast<int>((pixel >> 16) & 0xFFu);
    g += sign * static_cast<int>((pixel >> 8) & 0xFFu);
    b += sign * static_cast<int>(pixel & 0xFFu);
}

static void glass_downsample(const Surface *surface, const GlassArea &capture, int factor, int small_w, int small_h)
{
    const uint32_t stride = surface->pitch / 4u;
    for (int y = 0; y < small_h; ++y) {
        for (int x = 0; x < small_w; ++x) {
            const int left = capture.x + x * factor;
            const int top = capture.y + y * factor;
            const int right = glass_clamp_int(left + factor, left, capture.x + capture.w);
            const int bottom = glass_clamp_int(top + factor, top, capture.y + capture.h);
            uint32_t sum_r = 0, sum_g = 0, sum_b = 0, count = 0;
            for (int sy = top; sy < bottom; ++sy) {
                const uint32_t *row = &surface->buffer[static_cast<size_t>(sy) * stride];
                for (int sx = left; sx < right; ++sx) {
                    const uint32_t p = row[sx];
                    sum_r += (p >> 16) & 0xFFu;
                    sum_g += (p >> 8) & 0xFFu;
                    sum_b += p & 0xFFu;
                    ++count;
                }
            }
            if (count == 0)
                continue;
            g_glass_small[y * kGlassScratchEdge + x] = 0xFF000000u | (((sum_r + count / 2u) / count) << 16) |
                                                       (((sum_g + count / 2u) / count) << 8) |
                                                       ((sum_b + count / 2u) / count);
        }
    }
}

static void glass_blur_horizontal(const uint32_t *src, uint32_t *dst, int w, int h, int radius)
{
    for (int y = 0; y < h; ++y) {
        const uint32_t *srow = &src[y * kGlassScratchEdge];
        uint32_t *drow = &dst[y * kGlassScratchEdge];
        int sum_r = 0, sum_g = 0, sum_b = 0;
        for (int i = -radius; i <= radius; ++i)
            glass_accum(srow[glass_clamp_int(i, 0, w - 1)], 1, sum_r, sum_g, sum_b);
        const int window = radius * 2 + 1;
        for (int x = 0; x < w; ++x) {
            drow[x] = 0xFF000000u | (((sum_r + window / 2) / window) << 16) | (((sum_g + window / 2) / window) << 8) |
                      ((sum_b + window / 2) / window);
            glass_accum(srow[glass_clamp_int(x - radius, 0, w - 1)], -1, sum_r, sum_g, sum_b);
            glass_accum(srow[glass_clamp_int(x + radius + 1, 0, w - 1)], 1, sum_r, sum_g, sum_b);
        }
    }
}

static void glass_blur_vertical(const uint32_t *src, uint32_t *dst, int w, int h, int radius)
{
    for (int x = 0; x < w; ++x) {
        int sum_r = 0, sum_g = 0, sum_b = 0;
        for (int i = -radius; i <= radius; ++i)
            glass_accum(src[glass_clamp_int(i, 0, h - 1) * kGlassScratchEdge + x], 1, sum_r, sum_g, sum_b);
        const int window = radius * 2 + 1;
        for (int y = 0; y < h; ++y) {
            dst[y * kGlassScratchEdge + x] = 0xFF000000u | (((sum_r + window / 2) / window) << 16) |
                                             (((sum_g + window / 2) / window) << 8) | ((sum_b + window / 2) / window);
            glass_accum(src[glass_clamp_int(y - radius, 0, h - 1) * kGlassScratchEdge + x], -1, sum_r, sum_g, sum_b);
            glass_accum(src[glass_clamp_int(y + radius + 1, 0, h - 1) * kGlassScratchEdge + x], 1, sum_r, sum_g, sum_b);
        }
    }
}

static uint32_t glass_sample_small(int w, int h, int fx, int fy)
{
    fx = glass_clamp_int(fx, 0, (w - 1) * 256);
    fy = glass_clamp_int(fy, 0, (h - 1) * 256);
    const int x0 = fx >> 8;
    const int y0 = fy >> 8;
    const int x1 = x0 + 1 < w ? x0 + 1 : x0;
    const int y1 = y0 + 1 < h ? y0 + 1 : y0;
    const uint32_t tx = static_cast<uint32_t>(fx & 0xFF);
    const uint32_t ty = static_cast<uint32_t>(fy & 0xFF);
    const uint32_t w00 = (256u - tx) * (256u - ty);
    const uint32_t w10 = tx * (256u - ty);
    const uint32_t w01 = (256u - tx) * ty;
    const uint32_t w11 = tx * ty;
    const uint32_t p00 = g_glass_small[y0 * kGlassScratchEdge + x0];
    const uint32_t p10 = g_glass_small[y0 * kGlassScratchEdge + x1];
    const uint32_t p01 = g_glass_small[y1 * kGlassScratchEdge + x0];
    const uint32_t p11 = g_glass_small[y1 * kGlassScratchEdge + x1];
    uint32_t out = 0xFF000000u;
    for (int shift = 16; shift >= 0; shift -= 8) {
        const uint32_t value = (((p00 >> shift) & 0xFFu) * w00 + ((p10 >> shift) & 0xFFu) * w10 +
                                ((p01 >> shift) & 0xFFu) * w01 + ((p11 >> shift) & 0xFFu) * w11 + 32768u) >>
                               16;
        out |= value << shift;
    }
    return out;
}

static uint32_t glass_grade(uint32_t pixel, const GuiGlassPanelStyle *style)
{
    int r = static_cast<int>((pixel >> 16) & 0xFFu);
    int g = static_cast<int>((pixel >> 8) & 0xFFu);
    int b = static_cast<int>(pixel & 0xFFu);
    const int luma = (r * 54 + g * 183 + b * 19 + 128) >> 8;
    const int saturation = style->saturation_pct ? style->saturation_pct : 100;
    r = glass_clamp_channel(luma + (r - luma) * saturation / 100);
    g = glass_clamp_channel(luma + (g - luma) * saturation / 100);
    b = glass_clamp_channel(luma + (b - luma) * saturation / 100);

    const int tint_alpha = static_cast<int>(style->tint >> 24);
    const int tr = static_cast<int>((style->tint >> 16) & 0xFFu);
    const int tg = static_cast<int>((style->tint >> 8) & 0xFFu);
    const int tb = static_cast<int>(style->tint & 0xFFu);
    r = (r * (255 - tint_alpha) + tr * tint_alpha + 127) / 255;
    g = (g * (255 - tint_alpha) + tg * tint_alpha + 127) / 255;
    b = (b * (255 - tint_alpha) + tb * tint_alpha + 127) / 255;
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}

static void glass_emit_panel(Surface *surface, const GlassArea &panel, const GlassArea &visible,
                             const GlassArea &capture, int factor, const GuiGlassPanelStyle *style, bool solid)
{
    const uint32_t stride = surface->pitch / 4u;
    const int radius = glass_clamp_int(style->radius, 0, panel.w / 2 < panel.h / 2 ? panel.w / 2 : panel.h / 2);
    const uint16_t smoothing = gui_corner_smoothing_q15(panel.w, panel.h, radius, GUI_ROUNDED_EDGE_ALL);
    for (int y = visible.y; y < visible.y + visible.h; ++y) {
        uint32_t *row = &surface->buffer[static_cast<size_t>(y) * stride];
        for (int x = visible.x; x < visible.x + visible.w; ++x) {
            const int local_x = x - panel.x;
            const int local_y = y - panel.y;
            const uint8_t outer = gui_rounded_rect_coverage_ex(local_x, local_y, panel.w, panel.h, radius,
                                                               GUI_ROUNDED_EDGE_ALL, smoothing);
            if (outer == 0)
                continue;

            uint32_t body = style->tint;
            if (!solid) {
                const int fx = static_cast<int>(((int64_t)(x - capture.x) * 256 + 128) / factor - 128);
                const int fy = static_cast<int>(((int64_t)(y - capture.y) * 256 + 128) / factor - 128);
                body = glass_grade(
                    glass_sample_small((capture.w + factor - 1) / factor, (capture.h + factor - 1) / factor, fx, fy),
                    style);
            }
            body = 0xFF000000u | (body & 0x00FFFFFFu);
            const uint8_t body_alpha = static_cast<uint8_t>((outer * style->opacity + 127u) / 255u);
            row[x] = gui_blend_straight_opaque_dst_coverage(row[x], body, body_alpha);

            uint8_t inner = 0;
            if (panel.w > 2 && panel.h > 2) {
                inner = gui_rounded_rect_coverage_ex(local_x - 1, local_y - 1, panel.w - 2, panel.h - 2,
                                                     radius > 0 ? radius - 1 : 0, GUI_ROUNDED_EDGE_ALL, smoothing);
            }
            const uint8_t ring = outer >= inner ? static_cast<uint8_t>(outer - inner) : 0;
            uint32_t rim_alpha = ((style->rim_color >> 24) * ring + 127u) / 255u;
            rim_alpha = (rim_alpha * style->opacity + 127u) / 255u;
            if (rim_alpha > 0) {
                const uint32_t rim = (rim_alpha << 24) | (style->rim_color & 0x00FFFFFFu);
                row[x] = gui_blend_straight_opaque_dst_coverage(row[x], rim, 255);
            }
        }
    }
}

} // namespace

GuiGlassPanelStyle gui_glass_panel_style_for_ui(int radius, uint32_t transparency_level)
{
    const uint32_t level = transparency_level > 255 ? 255 : transparency_level;
    const bool light = gui_theme_is_light();
    GuiGlassPanelStyle style = {};
    style.radius = radius;
    style.blur_radius = gui_scaled_metric(4);
    const uint32_t tint_alpha = (light ? 34u : 42u) * 55u * level / 10000u;
    const uint32_t tint_rgb = light ? 0xF6F5F4u : 0x26262Bu;
    style.tint = (tint_alpha << 24) | tint_rgb;
    style.opacity = static_cast<uint8_t>(220u + (level * 35u + 127u) / 255u);
    style.saturation_pct = 125;
    const uint32_t rim = gui_window_outer_stroke_color();
    style.rim_color = (((rim >> 24) * 3u / 5u) << 24) | (rim & 0x00FFFFFFu);
    return style;
}

GuiGlassPanelStyle gui_glass_menu_style_for_ui(int radius, uint32_t transparency_level)
{
    GuiGlassPanelStyle style = gui_glass_panel_style_for_ui(radius, transparency_level);
    style.blur_radius = gui_scaled_metric(14);
    style.opacity =
        static_cast<uint8_t>(144u + ((transparency_level > 255 ? 255 : transparency_level) * 111u + 127u) / 255u);
    const uint32_t tint_alpha = gui_theme_is_light() ? 72u : 88u;
    style.tint = (tint_alpha << 24) | (g_gui_style.app_surface & 0x00FFFFFFu);
    return style;
}

bool gui_draw_glass_panel(Surface *surface, Rect panel_rect, Rect clip_rect, const GuiGlassPanelStyle *style)
{
    if (!surface || !surface->buffer || surface->pitch == 0 || !style || style->opacity == 0)
        return true;

    const GlassArea panel = {panel_rect.x, panel_rect.y, panel_rect.w, panel_rect.h};
    const GlassArea bounds = {0, 0, static_cast<int>(surface->width), static_cast<int>(surface->height)};
    const GlassArea clip =
        clip_rect.w > 0 && clip_rect.h > 0 ? GlassArea{clip_rect.x, clip_rect.y, clip_rect.w, clip_rect.h} : bounds;
    GlassArea visible = {};
    GlassArea clipped = {};
    if (panel.w <= 0 || panel.h <= 0 || !glass_intersect(panel, clip, clipped) ||
        !glass_intersect(clipped, bounds, visible))
        return true;

    if (style->opacity == 255) {
        glass_emit_panel(surface, panel, visible, visible, 1, style, true);
        return true;
    }

    const int blur_radius = glass_clamp_int(style->blur_radius, 0, kGlassMaxBlurRadius);
    GlassArea requested = {panel.x - blur_radius, panel.y - blur_radius, panel.w + blur_radius * 2,
                           panel.h + blur_radius * 2};
    GlassArea capture = {};
    if (!glass_intersect(requested, bounds, capture)) {
        glass_emit_panel(surface, panel, visible, visible, 1, style, true);
        return false;
    }

    int factor = 2;
    while ((capture.w + factor - 1) / factor > kGlassScratchEdge ||
           (capture.h + factor - 1) / factor > kGlassScratchEdge) {
        if (factor >= kGlassMaxDownsample) {
            glass_emit_panel(surface, panel, visible, visible, 1, style, true);
            return false;
        }
        factor *= 2;
    }
    const int small_w = (capture.w + factor - 1) / factor;
    const int small_h = (capture.h + factor - 1) / factor;
    glass_downsample(surface, capture, factor, small_w, small_h);
    if (blur_radius > 0) {
        const int small_radius = glass_clamp_int((blur_radius + factor / 2) / factor, 1, kGlassMaxBlurRadius);
        glass_blur_horizontal(g_glass_small, g_glass_pass, small_w, small_h, small_radius);
        glass_blur_vertical(g_glass_pass, g_glass_small, small_w, small_h, small_radius);
        glass_blur_horizontal(g_glass_small, g_glass_pass, small_w, small_h, small_radius);
        glass_blur_vertical(g_glass_pass, g_glass_small, small_w, small_h, small_radius);
    }
    glass_emit_panel(surface, panel, visible, capture, factor, style, false);
    return true;
}

uint32_t gui_glass_text_color(uint32_t backdrop, bool muted)
{
    const int r = static_cast<int>((backdrop >> 16) & 0xFFu);
    const int g = static_cast<int>((backdrop >> 8) & 0xFFu);
    const int b = static_cast<int>(backdrop & 0xFFu);
    const int luma = (r * 54 + g * 183 + b * 19 + 128) >> 8;
    if (luma >= 150)
        return muted ? 0xFF5E5E5Eu : 0xFF1C1C1Eu;
    return muted ? 0xFFDEDDDAu : 0xFFFFFFFFu;
}

namespace {

constexpr uint32_t kSelfTestMax = 512;

uint32_t pixops_lcg(uint32_t &state)
{
    state = state * 1664525u + 1013904223u;
    return state >> 16;
}

uint32_t make_premultiplied_pixel(uint32_t rnd)
{
    uint32_t alpha = rnd & 0xFFu;
    uint32_t r = (rnd >> 8) % (alpha + 1u);
    uint32_t g = (rnd >> 16) % (alpha + 1u);
    uint32_t b = (rnd >> 24) % (alpha + 1u);
    return (alpha << 24) | (r << 16) | (g << 8) | b;
}

bool run_blend_case(uint32_t width, bool opaque_dst, bool use_seed_dst)
{
    if (width == 0 || width > kSelfTestMax)
        return false;

    static uint32_t dst_a[kSelfTestMax];
    static uint32_t dst_b[kSelfTestMax];
    static uint32_t src[kSelfTestMax];

    uint32_t state =
        0xC0FFEEu ^ (static_cast<uint32_t>(width) << 3) ^ (opaque_dst ? 2u : 0u) ^ (use_seed_dst ? 4u : 0u);
    for (uint32_t i = 0; i < width; i++) {
        uint32_t rnd = pixops_lcg(state);
        src[i] = make_premultiplied_pixel(rnd);
        uint32_t d = pixops_lcg(state);
        if (opaque_dst)
            d = 0xFF000000u | (d & 0x00FFFFFFu);
        else if (!use_seed_dst)
            d |= 0xFF000000u;
        dst_a[i] = d;
        dst_b[i] = d;
    }

    if (opaque_dst) {
        pix_blend_row_premultiplied_opaque_dst(dst_a, src, width);
        pix_blend_row_premultiplied_opaque_dst_ref(dst_b, src, width);
    } else {
        pix_blend_row_premultiplied(dst_a, src, width);
        pix_blend_row_premultiplied_ref(dst_b, src, width);
    }

    for (uint32_t i = 0; i < width; i++) {
        if (dst_a[i] != dst_b[i])
            return false;
    }
    return true;
}

bool run_copy_case(uint32_t width)
{
    if (width == 0 || width > kSelfTestMax)
        return false;
    static uint32_t dst[kSelfTestMax];
    static uint32_t src[kSelfTestMax];
    uint32_t state = 0x5EEDu ^ width;
    for (uint32_t i = 0; i < width; i++)
        src[i] = pixops_lcg(state);
    pix_copy_row(dst, src, width);
    for (uint32_t i = 0; i < width; i++) {
        if (dst[i] != src[i])
            return false;
    }
    return true;
}

bool run_fill_case(uint32_t width, uint32_t color)
{
    if (width == 0 || width > kSelfTestMax)
        return false;
    static uint32_t dst[kSelfTestMax];
    for (uint32_t i = 0; i < width; i++)
        dst[i] = 0;
    pix_fill_row(dst, width, color);
    for (uint32_t i = 0; i < width; i++) {
        if (dst[i] != color)
            return false;
    }
    return true;
}

bool run_padded_blit_case()
{
    constexpr uint32_t width = 4;
    constexpr uint32_t height = 3;
    constexpr uint32_t src_stride = 8;
    constexpr uint32_t dst_stride = 11;
    constexpr uint32_t sentinel = 0xDEADBEEFu;
    static uint32_t src[src_stride * height];
    static uint32_t dst[dst_stride * height];

    for (uint32_t i = 0; i < src_stride * height; i++)
        src[i] = 0xFF000000u | (i * 0x00010203u);
    for (uint32_t i = 0; i < dst_stride * height; i++)
        dst[i] = sentinel;

    Surface src_surface = {};
    src_surface.buffer = src;
    src_surface.width = width;
    src_surface.height = height;
    src_surface.pitch = src_stride * sizeof(uint32_t);
    Surface dst_surface = {};
    dst_surface.buffer = dst;
    dst_surface.width = width;
    dst_surface.height = height;
    dst_surface.pitch = dst_stride * sizeof(uint32_t);

    gui_blit_rect(&dst_surface, &src_surface, 0, 0, 0, 0, width, height);
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            if (dst[y * dst_stride + x] != src[y * src_stride + x])
                return false;
        }
        for (uint32_t x = width; x < dst_stride; x++) {
            if (dst[y * dst_stride + x] != sentinel)
                return false;
        }
    }
    return true;
}

bool run_glass_panel_case()
{
    constexpr int stride = 24;
    constexpr int height = 20;
    constexpr int count = stride * height;
    static uint32_t pixels[count];
    static uint32_t before[count];
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < stride; ++x) {
            const uint32_t i = static_cast<uint32_t>(y * stride + x);
            pixels[i] = (x < 20 && y < 16) ? (0xFF000000u | (i * 0x000C2137u)) : 0xDEADBEEFu;
        }
    }
    memcpy(before, pixels, sizeof(pixels));
    Surface surface = {};
    surface.buffer = pixels;
    surface.width = 20;
    surface.height = 16;
    surface.pitch = stride * sizeof(uint32_t);

    GuiGlassPanelStyle style = {};
    style.radius = 4;
    style.blur_radius = 4;
    style.tint = 0xA0102030u;
    style.opacity = 180;
    style.saturation_pct = 112;
    style.rim_color = 0x40FFFFFFu;
    if (!gui_draw_glass_panel(&surface, gui_rect_make(2, 2, 14, 11), gui_rect_make(5, 4, 7, 6), &style))
        return false;

    const GlassArea panel = {2, 2, 14, 11};
    const GlassArea clip = {5, 4, 7, 6};
    const GlassArea bounds = {0, 0, 20, 16};
    GlassArea clipped = {}, visible = {};
    if (!glass_intersect(panel, clip, clipped) || !glass_intersect(clipped, bounds, visible))
        return false;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < stride; ++x) {
            const int i = y * stride + x;
            const bool inside =
                x >= visible.x && x < visible.x + visible.w && y >= visible.y && y < visible.y + visible.h;
            if (!inside && pixels[i] != before[i])
                return false;
            if (inside && (pixels[i] >> 24) != 0xFFu)
                return false;
        }
    }

    memcpy(before, pixels, sizeof(pixels));
    style.opacity = 0;
    if (!gui_draw_glass_panel(&surface, gui_rect_make(2, 2, 14, 11), gui_rect_make(0, 0, 20, 16), &style))
        return false;
    for (int i = 0; i < count; ++i)
        if (pixels[i] != before[i])
            return false;

    style.opacity = 255;
    style.radius = 0;
    style.tint = 0xFF102030u;
    style.rim_color = 0;
    if (!gui_draw_glass_panel(&surface, gui_rect_make(2, 2, 14, 11), gui_rect_make(0, 0, 20, 16), &style))
        return false;
    if (pixels[5 * stride + 6] != style.tint)
        return false;
    return gui_glass_text_color(0xFFFFFFFFu, false) == 0xFF1C1C1Eu &&
           gui_glass_text_color(0xFF000000u, true) == 0xFFDEDDDAu;
}

} // namespace

bool gui_pixops_self_test(void)
{
    static const uint32_t widths[] = {1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 33, 64, 100, 127, 128, 255, 257, 511, 512};
    for (uint32_t width : widths) {
        if (!run_blend_case(width, false, false))
            return false;
        if (!run_blend_case(width, false, true))
            return false;
        if (!run_blend_case(width, true, false))
            return false;
        if (!run_copy_case(width))
            return false;
        if (!run_fill_case(width, 0x12345678u))
            return false;
    }
    return run_padded_blit_case() && run_glass_panel_case();
}
