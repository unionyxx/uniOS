#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../libc/log.h"
#include "font_internal.h"
#include "gui.h"

// UOF v3 loader and text rasterizer. The format is produced by
// tools/uof_convert.py: cubic outlines, metrics, GPOS kerning and variation
// deltas in font units, one file per family. Glyphs are rasterized at the
// exact requested pixel size and axis position by an exact-area scanline
// rasterizer (the same coverage model as FreeType's smooth renderer), so text
// is crisp at any size and weight instead of being resampled from a
// nearest-size baked atlas.
//
// Subpixel positioning is real: the pen accumulates in 26.6 fixed point and
// the glyph outline is shifted by the pen's fractional part (quantized to
// 1/16 px) *before* rasterizing. No reconstruction filter is involved, so
// fractional placement costs no sharpness. Rasterized bitmaps are cached per
// (glyph, phase) under a byte budget with LRU eviction. Mono fonts stay on an
// integer grid (one phase).
//
// Variation instances interpolate outline points and advances between the
// stored per-region delta sets (gvar/CFF2 semantics: piecewise-linear support
// scalars over normalized axis coordinates, avar applied to user values).
// Instances are cached per family; the outline data is shared.
//
// Coverage is linear pixel area. The blitter composites in linear light with
// polarity-aware coverage shaping (see the LUT comments below).

static constexpr uint32_t UOF_MAGIC = 0x4E464F55u; // "UOFN", little-endian
static constexpr uint16_t UOF_VERSION = 3;
static constexpr uint32_t TAG_WGHT = 0x74686777u; // 'wght', little-endian

struct UofHeader
{
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint16_t units_per_em;
    int16_t ascent;   // font units
    int16_t descent;  // font units, positive magnitude
    int16_t line_gap; // font units
    uint32_t glyph_count;
    uint32_t kerning_count;
    uint16_t matrix_c1;
    uint16_t matrix_c2;
    uint32_t fallback_index;
    uint16_t axis_count;
    uint16_t delta_count;
    uint32_t glyph_offset;
    uint32_t kerning_offset;
    uint32_t matrix_offset;
    uint32_t contour_offset; // u16 point count per contour
    uint32_t point_offset;   // {x i16, y i16, flags u8} stream
    uint32_t axis_offset;    // axis definitions + avar segments
    uint32_t delta_offset;   // variation delta sets, runs to EOF
} __attribute__((packed));

struct UofGlyphRecord
{
    uint32_t codepoint;
    int16_t advance; // font units, default instance
    int16_t x_min, y_min, x_max, y_max;
    uint16_t contour_start;
    uint16_t contour_count;
    uint32_t point_start;
    uint16_t point_count;
    uint8_t kern_left;
    uint8_t kern_right;
    uint16_t delta_count;
} __attribute__((packed));

struct UofKernRecord
{
    uint32_t left;
    uint32_t right;
    int16_t value; // font units
} __attribute__((packed));

static_assert(sizeof(UofHeader) == 64, "UOF v3 header size");
static_assert(sizeof(UofGlyphRecord) == 28, "UOF v3 glyph record size");
static_assert(sizeof(UofKernRecord) == 10, "UOF v3 kern record size");

// ---------------------------------------------------------------------------
// Internal font data (shared between instances of one family)
// ---------------------------------------------------------------------------

struct GuiOutlinePoint
{
    int16_t x, y;  // font units
    uint8_t flags; // bit0: on-curve
} __attribute__((packed));

static_assert(sizeof(GuiOutlinePoint) == 5, "UOF v3 point record size");

struct AxisRuntime
{
    GuiFontAxisDef def;
    uint16_t seg_count;  // avar segment pairs (0 = identity)
    const int16_t *segs; // F2Dot14 (from, to) pairs into the axis blob
};

struct DeltaSet
{
    int16_t advance_delta; // font units
    uint8_t axis_mask;     // bit per participating axis
    int16_t lower[GUI_FONT_MAX_AXES];
    int16_t peak[GUI_FONT_MAX_AXES];
    int16_t upper[GUI_FONT_MAX_AXES]; // F2Dot14 support region
    const int16_t *deltas;            // 2 * point_count (dx, dy) into the delta blob
};

struct GuiFontData
{
    uint16_t upem;
    uint16_t flags;
    int16_t ascent_units;
    int16_t descent_units;
    int16_t line_gap_units;
    uint32_t glyph_count;
    uint32_t fallback_index;
    UofGlyphRecord *glyphs; // sorted by codepoint
    uint16_t *contours;     // point count per contour
    uint32_t contour_count;
    GuiOutlinePoint *points;
    uint32_t point_count;
    UofKernRecord *kern_pairs; // sorted by (left, right), font units
    uint32_t kern_count;
    int16_t *kern_matrix; // (c1+1) x (c2+1), font units
    uint16_t matrix_c1;
    uint16_t matrix_c2;
    uint16_t axis_count;
    GuiFontAxisDef axis_defs[GUI_FONT_MAX_AXES]; // public contiguous view
    AxisRuntime axes[GUI_FONT_MAX_AXES];
    int16_t *axis_blob; // owned copy of the axis section
    uint16_t delta_count;
    DeltaSet *deltas;    // parsed sets, in glyph order
    int16_t *delta_blob; // owned copy of the delta stream
};

// ---------------------------------------------------------------------------
// Rasterized glyph cache
// ---------------------------------------------------------------------------

struct GlyphBitmap
{
    GlyphBitmap *lru_prev, *lru_next;
    uint32_t slot; // cache slot that owns this bitmap (cleared on eviction)
    uint16_t w, h;
    int16_t left;      // bitmap left edge relative to floor(pen / 64), px
    int16_t bearing_y; // bitmap top row relative to the baseline, px (up +)
    uint32_t bytes;    // w * h coverage bytes (follow the struct)
};

struct GuiGlyphCache
{
    GlyphBitmap **slots; // glyph_count * phases entries, null = not rasterized
    uint32_t phases;     // 1 (mono grid) or 16 (1/16 px subpixel steps)
    uint32_t used_bytes;
    uint32_t budget;
    GlyphBitmap *head, *tail; // LRU list, head = most recently used
};

static constexpr uint32_t k_cache_budget_bytes = 512u * 1024u;
static constexpr int k_max_bitmap_dim = 256;
static constexpr int k_phase_count = 16;

static GuiFont g_ui_font = {};
static GuiFont g_title_font = {};
static GuiFont g_mono_font = {};
static bool g_fonts_initialized = false;
static bool g_fonts_ready = false;

// Additional instances (terminal zoom sizes, weight variants). Entries are
// never evicted: apps hold the returned pointers across frames.
struct FontInstance
{
    const GuiFontData *data;
    GuiFont font;
    bool used;
};
static FontInstance g_instances[24];

static constexpr int k_font_size_min = 6;
static constexpr int k_font_size_max = 96;
static constexpr size_t k_gui_text_scan_limit = 1024;

static bool gui_font_load_from_file(GuiFont *font, const char *path, int pixel_size);
static bool font_init_from_data(GuiFont *font, const GuiFontData *data, int pixel_size, const int16_t *axis_norm);
static const GuiGlyph *gui_font_fallback_glyph(const GuiFont *font);
static size_t gui_bounded_line_length(const char *str, size_t limit);

// ---------------------------------------------------------------------------
// Fixed-point helpers. Geometry is 26.6 (1/64 px); font-unit conversion rounds
// half up, matching tools/uof_convert.py and tools/uof_preview.py exactly.
// ---------------------------------------------------------------------------

static inline int32_t units_to_26(int32_t units, int32_t size, int32_t upem)
{
    return (int32_t)(((int64_t)units * size * 64 + upem / 2) / upem);
}

static inline int32_t floor64(int32_t v)
{
    return v >= 0 ? v >> 6 : -((-v + 63) >> 6);
}

static inline int32_t ceil64(int32_t v)
{
    return v >= 0 ? (v + 63) >> 6 : -((-v) >> 6);
}

static inline int32_t round26(int32_t v26)
{
    return (v26 + 32) >> 6;
}

static int clamp_font_target(int target)
{
    if (target < 11)
        return 11;
    if (target > 18)
        return 18;
    return target;
}

static int choose_font_pixel_size()
{
    uint32_t info[4] = {};
    if (fb_info(info) != 0)
        return 12;
    uint32_t width = info[0];
    uint32_t height = info[1];
    uint32_t min_dim = width < height ? width : height;
    uint32_t max_dim = width > height ? width : height;

    int target = 12;
    if (min_dim < 800)
        target = 11;
    else if (min_dim < 1050)
        target = 12;
    else if (min_dim < 1600)
        target = 13;
    else if (min_dim < 2100)
        target = 14;
    else
        target = 15;

    if (max_dim >= 3200 && min_dim >= 1800 && target < 15)
        target++;
    return clamp_font_target(target);
}

static int choose_title_font_pixel_size(int ui_size)
{
    if (ui_size <= 12)
        return ui_size;
    if (ui_size >= 16)
        return ui_size + 1;
    return ui_size;
}

static size_t gui_bounded_line_length(const char *str, size_t limit)
{
    if (!str)
        return 0;
    size_t len = 0;
    while (len < limit && str[len] && str[len] != '\n')
        len++;
    return len;
}

// ---------------------------------------------------------------------------
// Variation support
// ---------------------------------------------------------------------------

// User-space 16.16 axis value -> normalized F2Dot14, with the avar
// piecewise-linear map applied (gvar/CFF2 deltas live in post-avar space).
static int16_t axis_normalize(const AxisRuntime &ax, int32_t user16)
{
    int32_t d = user16 - ax.def.default_value;
    int32_t span = d >= 0 ? ax.def.max_value - ax.def.default_value : ax.def.default_value - ax.def.min_value;
    int32_t n = span > 0 ? (int32_t)(((int64_t)d * 16384) / span) : 0;
    if (n > 16384)
        n = 16384;
    if (n < -16384)
        n = -16384;
    if (ax.seg_count >= 2) {
        const int16_t *s = ax.segs;
        if (n <= s[0])
            return s[1];
        for (uint16_t i = 0; i + 1 < ax.seg_count; i++) {
            int32_t f0 = s[i * 2], t0 = s[i * 2 + 1];
            int32_t f1 = s[(i + 1) * 2], t1 = s[(i + 1) * 2 + 1];
            if (n >= f0 && n <= f1) {
                if (f1 == f0)
                    return (int16_t)t1;
                return (int16_t)(t0 + (int32_t)(((int64_t)(n - f0) * (t1 - t0)) / (f1 - f0)));
            }
        }
        return s[(ax.seg_count - 1) * 2 + 1];
    }
    return (int16_t)n;
}

// Per-region interpolation scalar in F2Dot14: product of per-axis piecewise
// linear ramps through (lower, peak, upper). Axes with peak 0 do not
// participate. Mirrors fontTools varLib.models.supportScalar.
static int32_t support_scalar(const int16_t *norm, const DeltaSet &ds)
{
    int32_t scalar = 16384;
    for (int a = 0; a < GUI_FONT_MAX_AXES; a++) {
        if (!(ds.axis_mask & (1u << a)))
            continue;
        int32_t peak = ds.peak[a];
        if (peak == 0)
            continue;
        int32_t v = norm[a];
        if (v == peak)
            continue;
        int32_t lo = ds.lower[a], hi = ds.upper[a];
        if (v < lo || v > hi)
            return 0;
        if (v < peak)
            scalar = (int32_t)(((int64_t)scalar * (v - lo)) / (peak - lo));
        else
            scalar = (int32_t)(((int64_t)scalar * (hi - v)) / (hi - peak));
    }
    return scalar;
}

static bool font_axis_is_default(const GuiFont *font)
{
    for (int a = 0; a < GUI_FONT_MAX_AXES; a++) {
        if (font->axis_norm[a] != 0)
            return false;
    }
    return true;
}

// Interpolate one glyph's outline into out (font units). Accumulation is in
// 1/16384 unit so rounding happens once, after all regions contribute.
static void interpolate_points(const GuiFont *font, const GuiGlyph &g, GuiOutlinePoint *out)
{
    const GuiFontData *d = font->data;
    const GuiOutlinePoint *base = d->points + g.point_start;
    int n = g.point_count;
    if (font_axis_is_default(font)) {
        memcpy(out, base, (size_t)n * sizeof(GuiOutlinePoint));
        return;
    }
    int64_t *acc = static_cast<int64_t *>(malloc((size_t)n * 2 * sizeof(int64_t)));
    if (!acc) {
        memcpy(out, base, (size_t)n * sizeof(GuiOutlinePoint));
        return;
    }
    int64_t *acc_x = acc;
    int64_t *acc_y = acc + n;
    for (int i = 0; i < n; i++) {
        acc_x[i] = (int64_t)base[i].x * 16384;
        acc_y[i] = (int64_t)base[i].y * 16384;
        out[i].flags = base[i].flags;
    }
    for (uint16_t s = 0; s < g.delta_count; s++) {
        const DeltaSet &ds = d->deltas[g.delta_start + s];
        int32_t scalar = support_scalar(font->axis_norm, ds);
        if (scalar == 0)
            continue;
        for (int i = 0; i < n; i++) {
            acc_x[i] += (int64_t)scalar * ds.deltas[i * 2];
            acc_y[i] += (int64_t)scalar * ds.deltas[i * 2 + 1];
        }
    }
    for (int i = 0; i < n; i++) {
        out[i].x = (int16_t)((acc_x[i] + 8192) >> 14);
        out[i].y = (int16_t)((acc_y[i] + 8192) >> 14);
    }
    free(acc);
}

// Interpolated advance in font units for one glyph.
static int32_t interpolate_advance(const GuiFont *font, const UofGlyphRecord &rec, uint16_t delta_start)
{
    if (font_axis_is_default(font))
        return rec.advance;
    const GuiFontData *d = font->data;
    int64_t acc = (int64_t)rec.advance * 16384;
    for (uint16_t s = 0; s < rec.delta_count; s++) {
        const DeltaSet &ds = d->deltas[delta_start + s];
        int32_t scalar = support_scalar(font->axis_norm, ds);
        if (scalar)
            acc += (int64_t)scalar * ds.advance_delta;
    }
    return (int32_t)((acc + 8192) >> 14);
}

// ---------------------------------------------------------------------------
// Exact-area scanline rasterizer
//
// Contours are flattened to line segments in 26.6 bitmap-local coordinates
// (y down). For each pixel row, every edge crossing the row band contributes
// signed area to the pixels it passes through: a full-height "cover" term and
// a first-moment "area" term. A left-to-right running sum of cover minus the
// per-pixel area moment yields exact fractional pixel coverage (nonzero
// winding), quantized to 8 bits at the end. This is the same coverage model
// as FreeType's smooth rasterizer: no supersampling grid, no box blur.
// ---------------------------------------------------------------------------

struct RasterEdge
{
    int32_t y0, y1; // 26.6, y0 < y1
    int32_t x0, x1; // x at y0 / y1, 26.6
    int32_t dir;    // +1 when the contour edge runs downward, -1 upward
};

struct Rasterizer
{
    RasterEdge *edges;
    int count;
    int cap;
};

static inline int32_t edge_x_at(const RasterEdge &e, int32_t y)
{
    return e.x0 + (int32_t)(((int64_t)(y - e.y0) * (e.x1 - e.x0)) / (e.y1 - e.y0));
}

static bool raster_add_edge(Rasterizer *r, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    if (y0 == y1)
        return true; // horizontal edges contribute no coverage
    int32_t dir = 1;
    if (y0 > y1) {
        int32_t tx = x0, ty = y0;
        x0 = x1;
        y0 = y1;
        x1 = tx;
        y1 = ty;
        dir = -1;
    }
    if (r->count == r->cap) {
        int cap = r->cap ? r->cap * 2 : 256;
        RasterEdge *edges = static_cast<RasterEdge *>(realloc(r->edges, (size_t)cap * sizeof(RasterEdge)));
        if (!edges)
            return false;
        r->edges = edges;
        r->cap = cap;
    }
    r->edges[r->count++] = {y0, y1, x0, x1, dir};
    return true;
}

// Flatten one cubic into line segments. The deviation from the chord is
// bounded per axis by (|3c1 - 2a - b| + |3c2 - a - 2b|) / 4, so splitting
// stops once that is under 1/16 px (tol = 4 in 26.6). Depth is capped for
// degenerate input.
static bool raster_cubic(Rasterizer *r, int32_t ax, int32_t ay, int32_t c1x, int32_t c1y, int32_t c2x, int32_t c2y,
                         int32_t bx, int32_t by, int depth)
{
    int32_t d1x = 3 * c1x - 2 * ax - bx;
    int32_t d2x = 3 * c2x - ax - 2 * bx;
    int32_t d1y = 3 * c1y - 2 * ay - by;
    int32_t d2y = 3 * c2y - ay - 2 * by;
    if (d1x < 0)
        d1x = -d1x;
    if (d2x < 0)
        d2x = -d2x;
    if (d1y < 0)
        d1y = -d1y;
    if (d2y < 0)
        d2y = -d2y;
    if (depth >= 12 || (d1x + d2x <= 16 && d1y + d2y <= 16))
        return raster_add_edge(r, ax, ay, bx, by);
    int32_t m01x = (ax + c1x) / 2, m01y = (ay + c1y) / 2;
    int32_t m12x = (c1x + c2x) / 2, m12y = (c1y + c2y) / 2;
    int32_t m2bx = (c2x + bx) / 2, m2by = (c2y + by) / 2;
    int32_t m012x = (m01x + m12x) / 2, m012y = (m01y + m12y) / 2;
    int32_t m12bx = (m12x + m2bx) / 2, m12by = (m12y + m2by) / 2;
    int32_t mx = (m012x + m12bx) / 2, my = (m012y + m12by) / 2;
    return raster_cubic(r, ax, ay, m01x, m01y, m012x, m012y, mx, my, depth + 1) &&
           raster_cubic(r, mx, my, m12bx, m12by, m2bx, m2by, bx, by, depth + 1);
}

// One contour in bitmap-local 26.6 coordinates. UOF cubic convention: the
// contour starts and ends on-curve; off-curve points come in pairs (the two
// controls of one cubic segment).
struct ContourTransform
{
    int32_t size, upem;
    int32_t shift_x; // phase26 - left * 64
    int32_t top;     // bitmap top row in px above the baseline

    int32_t x(int32_t units) const
    {
        return units_to_26(units, size, upem) + shift_x;
    }
    int32_t y(int32_t units) const
    {
        return top * 64 - units_to_26(units, size, upem);
    }
};

static bool raster_contour(Rasterizer *r, const GuiOutlinePoint *pts, int n, const ContourTransform &tf)
{
    if (n < 3)
        return true;
    int32_t start_x = tf.x(pts[0].x);
    int32_t start_y = tf.y(pts[0].y);
    int32_t cur_x = start_x;
    int32_t cur_y = start_y;
    int i = 1;
    while (i < n) {
        int32_t px = tf.x(pts[i].x);
        int32_t py = tf.y(pts[i].y);
        if (pts[i].flags & 1u) {
            if (!raster_add_edge(r, cur_x, cur_y, px, py))
                return false;
            cur_x = px;
            cur_y = py;
            i++;
        } else {
            int32_t c1x = px, c1y = py;
            int32_t c2x = tf.x(pts[i + 1].x), c2y = tf.y(pts[i + 1].y);
            int32_t ex = tf.x(pts[i + 2].x), ey = tf.y(pts[i + 2].y);
            if (!raster_cubic(r, cur_x, cur_y, c1x, c1y, c2x, c2y, ex, ey, 0))
                return false;
            cur_x = ex;
            cur_y = ey;
            i += 3;
        }
    }
    return raster_add_edge(r, cur_x, cur_y, start_x, start_y);
}

// Accumulate one edge's contribution to a row band. The edge enters the band
// at (xa, ya) and exits at (xb, yb); it is walked column by column, splitting
// at pixel boundaries so each pixel gets its exact share of the signed area.
static void raster_edge_row(const RasterEdge &e, int32_t band0, int32_t band1, int32_t w, int32_t *cover, int64_t *area)
{
    int32_t ya = e.y0 > band0 ? e.y0 : band0;
    int32_t yb = e.y1 < band1 ? e.y1 : band1;
    int32_t xa = edge_x_at(e, ya);
    int32_t xb = edge_x_at(e, yb);
    int32_t limit = w * 64;
    if (xa < 0)
        xa = 0;
    if (xa > limit)
        xa = limit;
    if (xb < 0)
        xb = 0;
    if (xb > limit)
        xb = limit;

    if (xa == xb) {
        int32_t col = xa >> 6;
        if (col >= w)
            return; // right-boundary edge: affects only columns past the bitmap
        int32_t dy = yb - ya;
        cover[col] += e.dir * dy;
        area[col] += (int64_t)e.dir * dy * 2 * (xa - col * 64);
        return;
    }

    int32_t step = xb > xa ? 1 : -1;
    int32_t x = xa, y = ya;
    int32_t col = x >> 6;
    if (col >= w)
        col = w - 1;
    while (col >= 0 && col < w) {
        int32_t boundary = step > 0 ? (col + 1) * 64 : col * 64;
        int32_t x_exit, y_exit;
        if ((step > 0 && xb <= boundary) || (step < 0 && xb >= boundary)) {
            x_exit = xb;
            y_exit = yb;
        } else {
            x_exit = boundary;
            y_exit = ya + (int32_t)(((int64_t)(x_exit - xa) * (yb - ya)) / (xb - xa));
        }
        int32_t dy = y_exit - y;
        cover[col] += e.dir * dy;
        area[col] += (int64_t)e.dir * dy * ((x - col * 64) + (x_exit - col * 64));
        if (x_exit == xb)
            break;
        x = x_exit;
        y = y_exit;
        col += step;
    }
}

static GlyphBitmap *rasterize_glyph(const GuiFont *font, uint32_t glyph_index, uint32_t phase26)
{
    const GuiFontData *data = font->data;
    const GuiGlyph &g = font->glyphs[glyph_index];
    int32_t size = font->pixel_size;
    int32_t upem = data->upem;

    int32_t xmin26 = units_to_26(g.x_min, size, upem) + (int32_t)phase26;
    int32_t xmax26 = units_to_26(g.x_max, size, upem) + (int32_t)phase26;
    int32_t ymin26 = units_to_26(g.y_min, size, upem);
    int32_t ymax26 = units_to_26(g.y_max, size, upem);
    int32_t left = floor64(xmin26);
    // Row 0 must contain the ink top: y grows downward in bitmap space, so
    // the top edge rounds up (a floor here would slice the top pixel row off
    // every glyph).
    int32_t top = ceil64(ymax26);
    int32_t w = ceil64(xmax26) - left;
    int32_t h = top - floor64(ymin26);
    if (w <= 0 || h <= 0 || w > k_max_bitmap_dim || h > k_max_bitmap_dim)
        return nullptr;

    GlyphBitmap *bm = static_cast<GlyphBitmap *>(malloc(sizeof(GlyphBitmap) + (size_t)(w * h)));
    if (!bm)
        return nullptr;
    bm->w = (uint16_t)w;
    bm->h = (uint16_t)h;
    bm->left = (int16_t)left;
    bm->bearing_y = (int16_t)top;
    bm->bytes = (uint32_t)(w * h);
    bm->lru_prev = bm->lru_next = nullptr;
    uint8_t *cov = reinterpret_cast<uint8_t *>(bm + 1);

    GuiOutlinePoint *pts = static_cast<GuiOutlinePoint *>(malloc((size_t)g.point_count * sizeof(GuiOutlinePoint)));
    if (!pts) {
        free(bm);
        return nullptr;
    }
    interpolate_points(font, g, pts);

    Rasterizer r = {nullptr, 0, 0};
    ContourTransform tf = {size, upem, (int32_t)phase26 - left * 64, top};
    bool ok = true;
    uint32_t contour = g.contour_start;
    uint32_t point = 0;
    for (uint16_t c = 0; c < g.contour_count && ok; c++) {
        uint16_t n = data->contours[contour + c];
        ok = raster_contour(&r, pts + point, n, tf);
        point += n;
    }
    free(pts);

    if (ok) {
        int32_t cover[k_max_bitmap_dim];
        int64_t area[k_max_bitmap_dim];
        for (int32_t row = 0; row < h; row++) {
            int32_t band0 = row * 64;
            int32_t band1 = band0 + 64;
            memset(cover, 0, (size_t)w * sizeof(cover[0]));
            memset(area, 0, (size_t)w * sizeof(area[0]));
            for (int i = 0; i < r.count; i++) {
                const RasterEdge &e = r.edges[i];
                if (e.y1 <= band0 || e.y0 >= band1)
                    continue;
                raster_edge_row(e, band0, band1, w, cover, area);
            }
            int64_t running = 0;
            uint8_t *out = cov + (size_t)row * w;
            for (int32_t col = 0; col < w; col++) {
                running += cover[col];
                int64_t cov_area = running * 64 - area[col] / 2;
                // Nonzero winding fills either sign: fonts disagree on
                // contour direction (TrueType CW, CFF CCW). Holes carry the
                // opposite winding and still cancel to zero.
                if (cov_area < 0)
                    cov_area = -cov_area;
                int32_t c = (int32_t)((cov_area * 255 + 2048) / 4096);
                out[col] = (uint8_t)(c > 255 ? 255 : c);
            }
        }
    }
    free(r.edges);
    if (!ok) {
        free(bm);
        return nullptr;
    }
    return bm;
}

// ---------------------------------------------------------------------------
// Cache management. Fonts are libgui-owned singletons, so the draw path
// memoizes through the const GuiFont* it is handed.
// ---------------------------------------------------------------------------

static void cache_unlink(GuiGlyphCache *c, GlyphBitmap *bm)
{
    if (bm->lru_prev)
        bm->lru_prev->lru_next = bm->lru_next;
    else
        c->head = bm->lru_next;
    if (bm->lru_next)
        bm->lru_next->lru_prev = bm->lru_prev;
    else
        c->tail = bm->lru_prev;
    bm->lru_prev = bm->lru_next = nullptr;
}

static void cache_push_head(GuiGlyphCache *c, GlyphBitmap *bm)
{
    bm->lru_prev = nullptr;
    bm->lru_next = c->head;
    if (c->head)
        c->head->lru_prev = bm;
    c->head = bm;
    if (!c->tail)
        c->tail = bm;
}

static void cache_evict_tail(GuiGlyphCache *c)
{
    GlyphBitmap *bm = c->tail;
    if (!bm)
        return;
    cache_unlink(c, bm);
    c->slots[bm->slot] = nullptr;
    c->used_bytes -= bm->bytes;
    free(bm);
}

static const GlyphBitmap *cache_get(const GuiFont *font, uint32_t glyph_index, uint32_t phase_idx)
{
    GuiGlyphCache *c = font->cache;
    if (!c || !c->slots)
        return nullptr;
    uint32_t slot = glyph_index * c->phases + phase_idx;
    GlyphBitmap *bm = c->slots[slot];
    if (bm) {
        cache_unlink(c, bm);
        cache_push_head(c, bm);
        return bm;
    }
    bm = rasterize_glyph(font, glyph_index, phase_idx << 2);
    if (!bm)
        return nullptr;
    if (bm->bytes > c->budget) {
        free(bm);
        return nullptr;
    }
    while (c->used_bytes + bm->bytes > c->budget && c->tail)
        cache_evict_tail(c);
    bm->slot = slot;
    c->slots[slot] = bm;
    c->used_bytes += bm->bytes;
    cache_push_head(c, bm);
    return bm;
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

static void font_data_free(GuiFontData *data)
{
    if (!data)
        return;
    free(data->glyphs);
    free(data->contours);
    free(data->points);
    free(data->kern_pairs);
    free(data->kern_matrix);
    free(data->axis_blob);
    free(data->deltas);
    free(data->delta_blob);
    free(data);
}

// Build a size/axis-specific instance over shared outline data: interpolated
// advances and bboxes, 26.6 kerning, pixel metrics, and an empty raster cache.
static bool font_init_from_data(GuiFont *font, const GuiFontData *data, int pixel_size, const int16_t *axis_norm)
{
    if (!font || !data || pixel_size <= 0)
        return false;
    memset(font, 0, sizeof(*font));
    font->axis_count = data->axis_count;
    if (axis_norm)
        memcpy(font->axis_norm, axis_norm, sizeof(font->axis_norm));

    uint32_t count = data->glyph_count;
    GuiGlyph *glyphs = static_cast<GuiGlyph *>(malloc((size_t)count * sizeof(GuiGlyph)));
    uint32_t matrix_count = ((uint32_t)data->matrix_c1 + 1u) * ((uint32_t)data->matrix_c2 + 1u);
    int16_t *matrix = static_cast<int16_t *>(malloc((size_t)matrix_count * sizeof(int16_t)));
    GuiKern *kern =
        data->kern_count ? static_cast<GuiKern *>(malloc((size_t)data->kern_count * sizeof(GuiKern))) : nullptr;
    GuiGlyphCache *cache = static_cast<GuiGlyphCache *>(malloc(sizeof(GuiGlyphCache)));
    if (!glyphs || !matrix || !cache || (data->kern_count && !kern)) {
        free(glyphs);
        free(matrix);
        free(kern);
        free(cache);
        return false;
    }
    uint32_t phases = (data->flags & GUI_FONT_FLAG_MONO) ? 1u : (uint32_t)k_phase_count;
    cache->slots = static_cast<GlyphBitmap **>(calloc((size_t)count * phases, sizeof(GlyphBitmap *)));
    if (!cache->slots) {
        free(glyphs);
        free(matrix);
        free(kern);
        free(cache);
        return false;
    }
    cache->phases = phases;
    cache->used_bytes = 0;
    cache->budget = k_cache_budget_bytes;
    cache->head = cache->tail = nullptr;

    font->magic = UOF_MAGIC;
    font->glyph_count = count;
    font->fallback_index = data->fallback_index;
    font->pixel_size = (uint16_t)pixel_size;
    font->units_per_em = data->upem;
    font->flags = data->flags;
    font->data = data;
    font->cache = cache;
    font->glyphs = glyphs;
    font->kern_pairs = kern;
    font->kern_count = data->kern_count;
    font->kern_matrix = matrix;
    font->matrix_c1 = data->matrix_c1;
    font->matrix_c2 = data->matrix_c2;

    int32_t size = pixel_size;
    int32_t upem = data->upem;
    int32_t max_advance = 0;
    int32_t max_ink = 0;
    uint16_t delta_start = 0;
    for (uint32_t i = 0; i < count; i++) {
        const UofGlyphRecord &rec = data->glyphs[i];
        GuiGlyph &g = glyphs[i];
        g.codepoint = rec.codepoint;
        g.contour_start = rec.contour_start;
        g.contour_count = rec.contour_count;
        g.point_start = rec.point_start;
        g.point_count = rec.point_count;
        g.kern_left = rec.kern_left;
        g.kern_right = rec.kern_right;
        g.delta_start = delta_start;
        g.delta_count = rec.delta_count;
        delta_start = (uint16_t)(delta_start + rec.delta_count);

        int32_t adv_units = interpolate_advance(font, rec, g.delta_start);
        g.advance_x26 = (int16_t)units_to_26(adv_units, size, upem);
        int32_t adv = round26(g.advance_x26);
        if (adv > max_advance)
            max_advance = adv;

        if (font_axis_is_default(font) || g.point_count == 0) {
            g.x_min = rec.x_min;
            g.y_min = rec.y_min;
            g.x_max = rec.x_max;
            g.y_max = rec.y_max;
        } else {
            // Interpolated bbox from the moved points (control-point bounds
            // are a superset of the ink, which is all the raster window needs).
            GuiOutlinePoint *scratch =
                static_cast<GuiOutlinePoint *>(malloc((size_t)g.point_count * sizeof(GuiOutlinePoint)));
            if (!scratch) {
                g.x_min = rec.x_min;
                g.y_min = rec.y_min;
                g.x_max = rec.x_max;
                g.y_max = rec.y_max;
            } else {
                interpolate_points(font, g, scratch);
                int16_t x0 = scratch[0].x, y0 = scratch[0].y, x1 = x0, y1 = y0;
                for (int p = 1; p < g.point_count; p++) {
                    if (scratch[p].x < x0)
                        x0 = scratch[p].x;
                    if (scratch[p].x > x1)
                        x1 = scratch[p].x;
                    if (scratch[p].y < y0)
                        y0 = scratch[p].y;
                    if (scratch[p].y > y1)
                        y1 = scratch[p].y;
                }
                g.x_min = x0;
                g.y_min = y0;
                g.x_max = x1;
                g.y_max = y1;
                free(scratch);
            }
        }
        int32_t ink = ceil64(units_to_26(g.x_max, size, upem)) - floor64(units_to_26(g.x_min, size, upem));
        if (ink > max_ink)
            max_ink = ink;
    }
    for (uint32_t i = 0; i < matrix_count; i++)
        matrix[i] = (int16_t)units_to_26(data->kern_matrix[i], size, upem);
    for (uint32_t i = 0; i < data->kern_count; i++) {
        kern[i].left = data->kern_pairs[i].left;
        kern[i].right = data->kern_pairs[i].right;
        kern[i].value = (int16_t)units_to_26(data->kern_pairs[i].value, size, upem);
    }

    font->ascent = (int16_t)round26(units_to_26(data->ascent_units, size, upem));
    font->descent = (int16_t)round26(units_to_26(data->descent_units, size, upem));
    font->line_gap = (int16_t)round26(units_to_26(data->line_gap_units, size, upem));
    font->line_height = (int16_t)(font->ascent + font->descent + font->line_gap);
    if (font->line_height <= 0)
        font->line_height = (int16_t)pixel_size;
    font->max_advance = (int16_t)(max_advance > 0 ? max_advance : 8);
    font->max_ink_width = (int16_t)(max_ink > 0 ? max_ink : font->max_advance);

    int32_t fallback_advance26 = font->max_advance * 64;
    if (const GuiGlyph *fallback = gui_font_fallback_glyph(font)) {
        if (fallback->advance_x26 > 0)
            fallback_advance26 = fallback->advance_x26;
    }
    for (int i = 0; i < 128; i++) {
        font->ascii_index[i] = -1;
        font->ascii_advance26[i] = (int16_t)fallback_advance26;
    }
    for (uint32_t i = 0; i < count; i++) {
        const GuiGlyph &g = glyphs[i];
        if (g.codepoint < 128u) {
            font->ascii_index[g.codepoint] = (int16_t)i;
            font->ascii_advance26[g.codepoint] = g.advance_x26 > 0 ? g.advance_x26 : (int16_t)fallback_advance26;
        }
    }
    return true;
}

// Parse the axis section: fixed records plus avar segment pairs.
static bool parse_axes(GuiFontData *fd, const uint8_t *data, const UofHeader *header)
{
    uint32_t pos = header->axis_offset;
    uint32_t end = header->delta_offset;
    for (uint16_t a = 0; a < fd->axis_count; a++) {
        if (pos + 18 > end)
            return false;
        AxisRuntime &ax = fd->axes[a];
        memcpy(&ax.def, data + pos, sizeof(GuiFontAxisDef));
        fd->axis_defs[a] = ax.def;
        uint16_t seg_count;
        memcpy(&seg_count, data + pos + 16, 2);
        pos += 18;
        if (pos + (uint32_t)seg_count * 4 > end)
            return false;
        ax.seg_count = seg_count;
        ax.segs = seg_count ? fd->axis_blob + (pos - header->axis_offset) / 2 : nullptr;
        pos += (uint32_t)seg_count * 4;
        if (!(ax.def.min_value <= ax.def.default_value && ax.def.default_value <= ax.def.max_value))
            return false;
    }
    return pos == end;
}

// Parse the delta stream: sets in glyph order, dense point deltas.
static bool parse_deltas(GuiFontData *fd, const uint8_t *data, uint32_t size, const UofHeader *header)
{
    uint32_t pos = header->delta_offset;
    uint32_t set_index = 0;
    for (uint32_t i = 0; i < fd->glyph_count; i++) {
        const UofGlyphRecord &g = fd->glyphs[i];
        for (uint16_t s = 0; s < g.delta_count; s++) {
            if (set_index >= fd->delta_count || pos + 4 > size)
                return false;
            DeltaSet &ds = fd->deltas[set_index++];
            memcpy(&ds.advance_delta, data + pos, 2);
            ds.axis_mask = data[pos + 2];
            pos += 4;
            if (ds.axis_mask >> fd->axis_count)
                return false;
            for (int a = 0; a < GUI_FONT_MAX_AXES; a++) {
                ds.lower[a] = ds.peak[a] = ds.upper[a] = 0;
                if (ds.axis_mask & (1u << a)) {
                    if (pos + 6 > size)
                        return false;
                    memcpy(&ds.lower[a], data + pos, 2);
                    memcpy(&ds.peak[a], data + pos + 2, 2);
                    memcpy(&ds.upper[a], data + pos + 4, 2);
                    pos += 6;
                }
            }
            uint32_t delta_bytes = (uint32_t)g.point_count * 4u;
            if (pos + delta_bytes > size)
                return false;
            ds.deltas = fd->delta_blob + (pos - header->delta_offset) / 2;
            pos += delta_bytes;
        }
    }
    return pos == size && set_index == fd->delta_count;
}

static bool gui_font_load_from_file(GuiFont *font, const char *path, int pixel_size)
{
    if (!font || !path)
        return false;

    uint8_t *data = nullptr;
    uint32_t size = 0;
    if (!gui_load_file(path, &data, &size))
        return false;

    bool ok = false;
    GuiFontData *fd = nullptr;
    do {
        if (size < sizeof(UofHeader)) {
            break;
        }
        const UofHeader *header = reinterpret_cast<const UofHeader *>(data);
        if (header->magic != UOF_MAGIC || header->version != UOF_VERSION) {
            break;
        }
        if (header->units_per_em == 0 || header->ascent <= 0) {
            break;
        }
        if (header->flags & ~(uint16_t)GUI_FONT_FLAG_MONO) {
            break;
        }
        if (header->glyph_count == 0 || header->glyph_count > 32767u || header->fallback_index >= header->glyph_count) {
            break;
        }
        if (header->matrix_c1 > 255u || header->matrix_c2 > 255u) {
            break;
        }
        if (header->axis_count > GUI_FONT_MAX_AXES) {
            break;
        }

        uint64_t glyph_bytes = (uint64_t)header->glyph_count * sizeof(UofGlyphRecord);
        uint64_t kern_bytes = (uint64_t)header->kerning_count * sizeof(UofKernRecord);
        uint64_t matrix_count = ((uint64_t)header->matrix_c1 + 1u) * ((uint64_t)header->matrix_c2 + 1u);
        uint64_t matrix_bytes = matrix_count * 2u;
        uint64_t glyph_end = (uint64_t)header->glyph_offset + glyph_bytes;
        uint64_t kern_end = (uint64_t)header->kerning_offset + kern_bytes;
        uint64_t matrix_end = (uint64_t)header->matrix_offset + matrix_bytes;

        if (header->glyph_offset != sizeof(UofHeader) || glyph_end > size) {
            break;
        }
        if (header->kerning_offset != glyph_end || kern_end > size) {
            break;
        }
        if (header->matrix_offset != kern_end || matrix_end > size) {
            break;
        }
        if (header->contour_offset != matrix_end || header->contour_offset > size) {
            break;
        }
        if (header->point_offset < header->contour_offset || header->point_offset > size) {
            break;
        }
        if ((header->point_offset - header->contour_offset) % 2 != 0) {
            break;
        }
        if (header->axis_offset < header->point_offset || header->axis_offset > size) {
            break;
        }
        if ((header->axis_offset - header->point_offset) % sizeof(GuiOutlinePoint) != 0) {
            break;
        }
        if (header->delta_offset < header->axis_offset || header->delta_offset > size) {
            break;
        }
        uint32_t contour_count = (header->point_offset - header->contour_offset) / 2;
        uint32_t point_count = (header->axis_offset - header->point_offset) / sizeof(GuiOutlinePoint);
        if (glyph_bytes > 0xFFFFFFFFu || kern_bytes > 0xFFFFFFFFu || matrix_bytes > 0xFFFFFFFFu) {
            break;
        }

        fd = static_cast<GuiFontData *>(malloc(sizeof(GuiFontData)));
        if (!fd) {
            break;
        }
        memset(fd, 0, sizeof(*fd));
        fd->glyphs = static_cast<UofGlyphRecord *>(malloc((size_t)glyph_bytes));
        fd->contours = contour_count ? static_cast<uint16_t *>(malloc((size_t)contour_count * 2)) : nullptr;
        fd->points = point_count ? static_cast<GuiOutlinePoint *>(malloc((size_t)point_count * sizeof(GuiOutlinePoint)))
                                 : nullptr;
        fd->kern_pairs = header->kerning_count ? static_cast<UofKernRecord *>(malloc((size_t)kern_bytes)) : nullptr;
        fd->kern_matrix = static_cast<int16_t *>(malloc((size_t)matrix_bytes));
        uint32_t axis_bytes = header->delta_offset - header->axis_offset;
        uint32_t delta_bytes = size - header->delta_offset;
        fd->axis_blob = axis_bytes ? static_cast<int16_t *>(malloc(axis_bytes)) : nullptr;
        fd->deltas = header->delta_count
                         ? static_cast<DeltaSet *>(malloc((size_t)header->delta_count * sizeof(DeltaSet)))
                         : nullptr;
        fd->delta_blob = delta_bytes ? static_cast<int16_t *>(malloc(delta_bytes)) : nullptr;
        if (!fd->glyphs || !fd->kern_matrix || (contour_count && !fd->contours) || (point_count && !fd->points) ||
            (header->kerning_count && !fd->kern_pairs) || (axis_bytes && !fd->axis_blob) ||
            (header->delta_count && !fd->deltas) || (delta_bytes && !fd->delta_blob)) {
            break;
        }

        memcpy(fd->glyphs, data + header->glyph_offset, (size_t)glyph_bytes);
        if (contour_count)
            memcpy(fd->contours, data + header->contour_offset, (size_t)contour_count * 2);
        if (point_count)
            memcpy(fd->points, data + header->point_offset, (size_t)point_count * sizeof(GuiOutlinePoint));
        if (header->kerning_count)
            memcpy(fd->kern_pairs, data + header->kerning_offset, (size_t)kern_bytes);
        memcpy(fd->kern_matrix, data + header->matrix_offset, (size_t)matrix_bytes);
        if (axis_bytes)
            memcpy(fd->axis_blob, data + header->axis_offset, axis_bytes);
        if (delta_bytes)
            memcpy(fd->delta_blob, data + header->delta_offset, delta_bytes);

        fd->upem = header->units_per_em;
        fd->flags = header->flags;
        fd->ascent_units = header->ascent;
        fd->descent_units = header->descent;
        fd->line_gap_units = header->line_gap;
        fd->glyph_count = header->glyph_count;
        fd->fallback_index = header->fallback_index;
        fd->contour_count = contour_count;
        fd->point_count = point_count;
        fd->kern_count = header->kerning_count;
        fd->matrix_c1 = header->matrix_c1;
        fd->matrix_c2 = header->matrix_c2;
        fd->axis_count = header->axis_count;
        fd->delta_count = header->delta_count;

        // Validate every record before trusting the file: sorted unique
        // codepoints, in-bounds outline ranges whose contour counts sum to the
        // point count, cubic contour patterns, sane bboxes and kern classes,
        // sorted kern pairs.
        bool valid = true;
        uint32_t prev_cp = 0;
        uint32_t delta_total = 0;
        for (uint32_t i = 0; i < fd->glyph_count && valid; i++) {
            const UofGlyphRecord &g = fd->glyphs[i];
            if (i > 0 && g.codepoint <= prev_cp)
                valid = false;
            prev_cp = g.codepoint;
            if (g.advance < 0 || g.x_min > g.x_max || g.y_min > g.y_max)
                valid = false;
            if (g.kern_left > fd->matrix_c1 || g.kern_right > fd->matrix_c2)
                valid = false;
            if ((uint32_t)g.contour_start + g.contour_count > contour_count)
                valid = false;
            if ((uint64_t)g.point_start + g.point_count > point_count)
                valid = false;
            if (g.contour_count == 0 && g.point_count != 0)
                valid = false;
            delta_total += g.delta_count;
            uint32_t sum = 0;
            uint32_t point = g.point_start;
            for (uint16_t c = 0; c < g.contour_count && valid; c++) {
                uint16_t n = fd->contours[g.contour_start + c];
                if (n < 3)
                    valid = false;
                const GuiOutlinePoint *pts = fd->points + point;
                if (!(pts[0].flags & 1u) || !(pts[n - 1].flags & 1u))
                    valid = false;
                uint16_t j = 1;
                while (j < n && valid) {
                    if (pts[j].flags & 1u) {
                        j++;
                    } else {
                        if (j + 2 >= n || (pts[j + 1].flags & 1u) || !(pts[j + 2].flags & 1u))
                            valid = false;
                        j += 3;
                    }
                }
                sum += n;
                point += n;
            }
            if (sum != g.point_count)
                valid = false;
        }
        if (delta_total != fd->delta_count)
            valid = false;
        for (uint32_t i = 1; i < fd->kern_count && valid; i++) {
            const UofKernRecord &a = fd->kern_pairs[i - 1];
            const UofKernRecord &b = fd->kern_pairs[i];
            if (a.left > b.left || (a.left == b.left && a.right >= b.right))
                valid = false;
        }
        if (!valid) {
            break;
        }
        if (!parse_axes(fd, data, header)) {
            break;
        }
        if (!parse_deltas(fd, data, size, header)) {
            break;
        }

        ok = font_init_from_data(font, fd, pixel_size, nullptr);
    } while (false);

    if (!ok) {
        font_data_free(fd);
        memset(font, 0, sizeof(*font));
    }
    free(data);
    return ok;
}

// ---------------------------------------------------------------------------
// Glyph lookup, kerning, UTF-8 walking
// ---------------------------------------------------------------------------

static const GuiGlyph *gui_font_find_glyph(const GuiFont *font, uint32_t codepoint)
{
    if (!font || !font->glyphs || font->glyph_count == 0)
        return nullptr;
    if (codepoint < 128u) {
        int16_t idx = font->ascii_index[codepoint];
        if (idx >= 0 && (uint32_t)idx < font->glyph_count)
            return &font->glyphs[idx];
        // Non-ASCII-mapped control chars fall through to the table search,
        // then the fallback glyph.
    }
    // Glyphs are stored sorted by codepoint: binary search.
    uint32_t lo = 0;
    uint32_t hi = font->glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t cp = font->glyphs[mid].codepoint;
        if (cp == codepoint)
            return &font->glyphs[mid];
        if (cp < codepoint)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (font->fallback_index < font->glyph_count)
        return &font->glyphs[font->fallback_index];
    return &font->glyphs[0];
}

static const GuiGlyph *gui_font_fallback_glyph(const GuiFont *font)
{
    if (!font || !font->glyphs || font->glyph_count == 0)
        return nullptr;
    if (font->fallback_index < font->glyph_count)
        return &font->glyphs[font->fallback_index];
    return &font->glyphs[0];
}

// Kern between two adjacent glyphs: class matrix hit plus an additive
// exception pair (kept sorted for binary search). Both contributions are
// 26.6 at the font's current size; missing entries contribute nothing.
static int32_t gui_font_kern26(const GuiFont *font, const GuiGlyph *left, const GuiGlyph *right, uint32_t left_cp,
                               uint32_t right_cp)
{
    if (!font || !left || !right)
        return 0;
    int32_t total = 0;
    if (left->kern_left && right->kern_right)
        total = font->kern_matrix[(uint32_t)left->kern_left * (uint32_t)(font->matrix_c2 + 1) + right->kern_right];
    if (font->kern_count) {
        uint32_t lo = 0;
        uint32_t hi = font->kern_count;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            const GuiKern &pair = font->kern_pairs[mid];
            if (pair.left == left_cp && pair.right == right_cp)
                return total + pair.value;
            if (pair.left < left_cp || (pair.left == left_cp && pair.right < right_cp))
                lo = mid + 1;
            else
                hi = mid;
        }
    }
    return total;
}

// Decode one UTF-8 codepoint. Invalid sequences (including overlong encodings
// and truncated input) decode to U+FFFD and consume a single byte, matching
// the fallback-glyph tolerance of the byte-oriented built-in renderer.
static uint32_t utf8_decode(const char *str, const char *end, size_t *consumed)
{
    *consumed = 1;
    uint8_t first = (uint8_t)str[0];
    if (first < 0x80u)
        return first;
    size_t len = 0;
    uint32_t cp = 0;
    if ((first & 0xE0u) == 0xC0u) {
        len = 2;
        cp = first & 0x1Fu;
    } else if ((first & 0xF0u) == 0xE0u) {
        len = 3;
        cp = first & 0x0Fu;
    } else if ((first & 0xF8u) == 0xF0u) {
        len = 4;
        cp = first & 0x07u;
    } else {
        return 0xFFFDu;
    }
    if (str + len > end)
        return 0xFFFDu;
    for (size_t i = 1; i < len; i++) {
        uint8_t cont = (uint8_t)str[i];
        if ((cont & 0xC0u) != 0x80u)
            return 0xFFFDu;
        cp = (cp << 6) | (cont & 0x3Fu);
    }
    // Reject overlong encodings, surrogates and out-of-range codepoints.
    static const uint32_t k_min_cp[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < k_min_cp[len] || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
        return 0xFFFDu;
    *consumed = len;
    return cp;
}

size_t gui_text_walk_init(GuiTextWalk *w, const GuiFont *font, const char *str, size_t len)
{
    if (!w)
        return 0;
    w->font = font;
    w->it = str;
    w->prev_glyph = nullptr;
    w->prev_cp = 0;
    w->pen26 = 0;
    size_t run = gui_bounded_line_length(str, len);
    w->end = str ? str + run : nullptr;
    return run;
}

const GuiGlyph *gui_text_walk_next(GuiTextWalk *w, uint32_t *codepoint, int32_t *pos26, size_t *consumed)
{
    if (!w || !w->it || w->it >= w->end)
        return nullptr;

    size_t len = 1;
    uint32_t cp = utf8_decode(w->it, w->end, &len);
    const GuiGlyph *glyph = w->font ? gui_font_find_glyph(w->font, cp) : nullptr;
    if (glyph && w->prev_glyph)
        w->pen26 += gui_font_kern26(w->font, w->prev_glyph, glyph, w->prev_cp, cp);

    if (codepoint)
        *codepoint = cp;
    if (pos26)
        *pos26 = w->pen26;
    if (consumed)
        *consumed = len;

    if (glyph)
        w->pen26 += glyph->advance_x26;
    else
        w->pen26 += 8 * 64; // null font: built-in 8x8 cell per byte
    w->it += len;
    w->prev_glyph = glyph;
    w->prev_cp = cp;
    return glyph;
}

int32_t gui_text_advance26(const GuiFont *font, const char *str, size_t len)
{
    GuiTextWalk walk;
    gui_text_walk_init(&walk, font, str, len);
    uint32_t cp = 0;
    int32_t pos26 = 0;
    size_t consumed = 0;
    while (gui_text_walk_next(&walk, &cp, &pos26, &consumed) != nullptr) {
    }
    return walk.pen26;
}

// ---------------------------------------------------------------------------
// Blending
// ---------------------------------------------------------------------------

static inline uint8_t effective_color_alpha(uint32_t color)
{
    uint8_t alpha = (uint8_t)(color >> 24);
    if (alpha != 0)
        return alpha;
    return color == 0 ? 0u : 255u;
}

// sRGB <-> linear-light lookup tables (8-bit). Blending is performed in linear
// light so anti-aliased glyph edges composite with correct perceptual weights,
// eliminating the gamma-blend asymmetry (text rendering too thin on dark
// backgrounds, too heavy on light ones). Derived from the IEC 61966-2-1 sRGB
// transfer function: for v in [0,255], u = v/255, lin = u<=0.04045 ? u/12.92 :
// ((u+0.055)/1.055)^2.4; and the inverse for linear->sRGB. 8-bit resolution is
// exact at the 0/255 endpoints and loses only sub-percent detail in the deep
// shadows, imperceptible for text edges.
static const uint8_t s_srgb_to_linear[256] = {
    0,   0,   0,   0,   0,   0,   0,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   2,   2,   2,   2,
    2,   2,   2,   2,   3,   3,   3,   3,   3,   3,   4,   4,   4,   4,   4,   5,   5,   5,   5,   6,   6,   6,
    6,   7,   7,   7,   8,   8,   8,   8,   9,   9,   9,   10,  10,  10,  11,  11,  12,  12,  12,  13,  13,  13,
    14,  14,  15,  15,  16,  16,  17,  17,  17,  18,  18,  19,  19,  20,  20,  21,  22,  22,  23,  23,  24,  24,
    25,  25,  26,  27,  27,  28,  29,  29,  30,  30,  31,  32,  32,  33,  34,  35,  35,  36,  37,  37,  38,  39,
    40,  41,  41,  42,  43,  44,  45,  45,  46,  47,  48,  49,  50,  51,  51,  52,  53,  54,  55,  56,  57,  58,
    59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  76,  77,  78,  79,  80,  81,
    82,  84,  85,  86,  87,  88,  90,  91,  92,  93,  95,  96,  97,  99,  100, 101, 103, 104, 105, 107, 108, 109,
    111, 112, 114, 115, 116, 118, 119, 121, 122, 124, 125, 127, 128, 130, 131, 133, 134, 136, 138, 139, 141, 142,
    144, 146, 147, 149, 151, 152, 154, 156, 157, 159, 161, 163, 164, 166, 168, 170, 171, 173, 175, 177, 179, 181,
    183, 184, 186, 188, 190, 192, 194, 196, 198, 200, 202, 204, 206, 208, 210, 212, 214, 216, 218, 220, 222, 224,
    226, 229, 231, 233, 235, 237, 239, 242, 244, 246, 248, 250, 253, 255};
static const uint8_t s_linear_to_srgb[256] = {
    0,   13,  22,  28,  34,  38,  42,  46,  50,  53,  56,  59,  61,  64,  66,  69,  71,  73,  75,  77,  79,  81,
    83,  85,  86,  88,  90,  92,  93,  95,  96,  98,  99,  101, 102, 104, 105, 106, 108, 109, 110, 112, 113, 114,
    115, 117, 118, 119, 120, 121, 122, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138,
    139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 148, 149, 150, 151, 152, 153, 154, 155, 155, 156, 157, 158,
    159, 159, 160, 161, 162, 163, 163, 164, 165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 173, 173, 174, 175,
    175, 176, 177, 178, 178, 179, 180, 180, 181, 182, 182, 183, 184, 185, 185, 186, 187, 187, 188, 189, 189, 190,
    190, 191, 192, 192, 193, 194, 194, 195, 196, 196, 197, 197, 198, 199, 199, 200, 200, 201, 202, 202, 203, 203,
    204, 205, 205, 206, 206, 207, 208, 208, 209, 209, 210, 210, 211, 212, 212, 213, 213, 214, 214, 215, 215, 216,
    216, 217, 218, 218, 219, 219, 220, 220, 221, 221, 222, 222, 223, 223, 224, 224, 225, 226, 226, 227, 227, 228,
    228, 229, 229, 230, 230, 231, 231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238, 238,
    239, 239, 240, 240, 241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 246, 246, 246, 247, 247, 248, 248, 249,
    249, 250, 250, 251, 251, 251, 252, 252, 253, 253, 254, 254, 255, 255};

// Polarity-aware coverage shaping, unified by mirror symmetry. Linear-light
// blending alone biases edges toward the lighter color: light text on a dark
// backdrop gains a bold/blurry halo while dark text on a light backdrop
// renders faint and thin. The fix is one shaping ramp applied in both
// directions: light-on-dark coverage is shaped with gamma 2.0
// (round(pow(c/255, 2.0) * 255), pulling bright fringes toward the
// background), and dark-on-light coverage is shaped so the resulting stored
// pixel is the exact mirror of the light-on-dark ramp: for pure black/white
// foreground/background pairs, rendered values satisfy v_dark + v_light = 255
// at every coverage level, so both themes show the same glyph shape and
// weight. Both tables are exact at the 0/255 endpoints.
static const uint8_t s_gamma_light_on_dark[256] = {
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   1,   1,   1,   1,   1,   1,   1,   1,   2,   2,
    2,   2,   2,   2,   3,   3,   3,   3,   4,   4,   4,   4,   5,   5,   5,   5,   6,   6,   6,   7,   7,   7,
    8,   8,   8,   9,   9,   9,   10,  10,  11,  11,  11,  12,  12,  13,  13,  14,  14,  15,  15,  16,  16,  17,
    17,  18,  18,  19,  19,  20,  20,  21,  21,  22,  23,  23,  24,  24,  25,  26,  26,  27,  28,  28,  29,  30,
    30,  31,  32,  32,  33,  34,  35,  35,  36,  37,  38,  38,  39,  40,  41,  42,  42,  43,  44,  45,  46,  47,
    47,  48,  49,  50,  51,  52,  53,  54,  55,  56,  56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,
    68,  69,  70,  71,  73,  74,  75,  76,  77,  78,  79,  80,  81,  82,  84,  85,  86,  87,  88,  89,  91,  92,
    93,  94,  95,  97,  98,  99,  100, 102, 103, 104, 105, 107, 108, 109, 111, 112, 113, 115, 116, 117, 119, 120,
    121, 123, 124, 126, 127, 128, 130, 131, 133, 134, 136, 137, 139, 140, 142, 143, 145, 146, 148, 149, 151, 152,
    154, 155, 157, 158, 160, 162, 163, 165, 166, 168, 170, 171, 173, 175, 176, 178, 180, 181, 183, 185, 186, 188,
    190, 192, 193, 195, 197, 199, 200, 202, 204, 206, 207, 209, 211, 213, 215, 217, 218, 220, 222, 224, 226, 228,
    230, 232, 233, 235, 237, 239, 241, 243, 245, 247, 249, 251, 253, 255};

// Dark-on-light shaping: the pixel-mirror of the ramp above. Derived by
// pushing the light-on-dark ramp through the same linear->sRGB encode the
// blitter applies and inverting it, so a black-on-white glyph stores exactly
// 255 minus what the white-on-black glyph stores at the same coverage.
static const uint8_t s_gamma_dark_on_light[256] = {
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   28,  28,  28,  28,  28,  28,  28,  28,  47,  47,
    47,  47,  47,  47,  59,  59,  59,  59,  70,  70,  70,  70,  78,  78,  78,  78,  85,  85,  85,  92,  92,  92,
    99,  99,  99,  104, 104, 104, 109, 109, 114, 114, 114, 117, 117, 122, 122, 125, 125, 130, 130, 133, 133, 135,
    135, 138, 138, 141, 141, 144, 144, 147, 147, 150, 152, 152, 154, 154, 156, 159, 159, 161, 163, 163, 165, 166,
    166, 169, 170, 170, 173, 174, 176, 176, 177, 178, 181, 181, 182, 183, 185, 186, 186, 187, 188, 190, 191, 192,
    192, 193, 194, 195, 197, 198, 199, 200, 201, 202, 202, 203, 204, 205, 205, 206, 207, 208, 209, 210, 211, 211,
    212, 213, 214, 215, 216, 217, 218, 218, 218, 219, 220, 221, 221, 222, 223, 223, 224, 225, 225, 225, 227, 227,
    228, 228, 229, 230, 230, 230, 231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 237, 237, 237, 238, 238,
    239, 240, 240, 241, 241, 241, 241, 242, 242, 243, 243, 243, 244, 244, 245, 245, 245, 245, 246, 246, 246, 247,
    247, 247, 248, 248, 248, 248, 248, 249, 249, 249, 249, 250, 250, 250, 250, 251, 251, 251, 251, 251, 252, 252,
    252, 252, 252, 252, 253, 253, 253, 253, 253, 253, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};

static inline uint32_t color_luma(uint32_t c)
{
    uint32_t r = (c >> 16) & 0xFFu;
    uint32_t g = (c >> 8) & 0xFFu;
    uint32_t b = c & 0xFFu;
    return (r * 54u + g * 183u + b * 19u + 128u) >> 8;
}

// Pick the shaping ramp by polarity. Equal luminance has no direction to
// shape toward, so it stays unshaped. Callers pass an explicit background
// color (opaque fast path) or a destination pixel read at draw time
// (transparent-background draws: glass canvases, WM overlays), which is what
// finally lets menubar and dock text share the same ramp as everything else.
static inline const uint8_t *select_gamma_lut(uint32_t fg_luma, uint32_t bg_luma)
{
    if (fg_luma > bg_luma)
        return s_gamma_light_on_dark;
    if (fg_luma < bg_luma)
        return s_gamma_dark_on_light;
    return nullptr;
}

// Luma of the backdrop a glyph edge is shaped against on a translucent
// destination pixel: the pixel's own colour where it has alpha, the theme's
// desktop colour where the wallpaper shows through. The raw pixel reads as
// black wherever the canvas is clear and as the wash colour under a
// translucent hover pill, which picks the wrong ramp in both cases.
static inline uint32_t glyph_backdrop_luma(uint32_t pixel)
{
    uint32_t alpha = pixel >> 24;
    if (alpha == 255u)
        return color_luma(pixel);
    return (color_luma(pixel) * alpha + color_luma(g_gui_chrome.desktop_bg) * (255u - alpha) + 127u) / 255u;
}

// Coverage for the share of a see-through pixel that the compositor blends.
// The compositor works in gamma space (rgb * a + desktop * (1 - a)), with
// none of the linear-light gain the polarity ramps compensate for, so this
// share takes the light-on-dark ramp's stored value instead: for
// black-on-white and white-on-black it lands on the same screen value an
// opaque draw would produce.
static inline uint8_t composited_coverage(uint8_t raw_coverage)
{
    return s_linear_to_srgb[s_gamma_light_on_dark[raw_coverage]];
}

static void draw_single_glyph(Surface *s, const GuiFont *font, int32_t pen26, int32_t top_y, const GuiGlyph *glyph,
                              uint32_t fg, uint32_t bg, int32_t clip_x = 0, int32_t clip_y = 0, int32_t clip_w = -1,
                              int32_t clip_h = -1)
{
    if (!s || !s->buffer || !font || !glyph || !font->data || !font->cache)
        return;
    if (glyph->point_count == 0)
        return; // blank glyph (space): advance only

    uint32_t fg_alpha = effective_color_alpha(fg);
    if (fg_alpha == 0)
        return;

    // The pen's fractional part becomes the rasterization phase: the outline
    // is shifted before rasterizing, so subpixel placement stays sharp. Mono
    // fonts round to the nearest pixel and use the single phase-0 bitmap.
    int32_t dest_base;
    uint32_t phase_idx = 0;
    if (font->flags & GUI_FONT_FLAG_MONO) {
        dest_base = round26(pen26);
    } else {
        dest_base = pen26 >> 6;
        phase_idx = (uint32_t)(pen26 & 63u) >> 2; // 0..15, 1/16 px steps
    }
    uint32_t glyph_index = (uint32_t)(glyph - font->glyphs);
    const GlyphBitmap *bm = cache_get(font, glyph_index, phase_idx);
    if (!bm || bm->w == 0 || bm->h == 0)
        return;
    const uint8_t *cov = reinterpret_cast<const uint8_t *>(bm + 1);

    int32_t dest_x = dest_base + bm->left;
    int32_t dest_y = top_y + font->ascent - bm->bearing_y;
    int32_t start_col = 0;
    int32_t start_row = 0;
    int32_t end_col = bm->w;
    int32_t end_row = bm->h;

    // Evaluate standard rect clips relative to glyph origin
    if (clip_w >= 0 && clip_h >= 0) {
        if (dest_x < clip_x)
            start_col = clip_x - dest_x;
        if (dest_y < clip_y)
            start_row = clip_y - dest_y;
        if (dest_x + end_col > clip_x + clip_w)
            end_col = clip_x + clip_w - dest_x;
        if (dest_y + end_row > clip_y + clip_h)
            end_row = clip_y + clip_h - dest_y;
    }

    // Bounds limit relative to surface
    if (dest_x < 0)
        start_col = dest_x < -start_col ? -dest_x : start_col;
    if (dest_y < 0)
        start_row = dest_y < -start_row ? -dest_y : start_row;
    if (dest_x + end_col > (int32_t)s->width)
        end_col = (int32_t)s->width - dest_x;
    if (dest_y + end_row > (int32_t)s->height)
        end_row = (int32_t)s->height - dest_y;

    if (start_col >= end_col || start_row >= end_row)
        return;

    uint32_t stride = s->pitch / 4;

    // Linear-light alpha blending. fg/bg are sRGB-encoded; lift channels to
    // linear via LUT, blend by the shaped coverage fraction, encode back.
    // When bg is fully opaque the destination is assumed to already equal bg
    // (callers pre-fill), so the blend is write-only -- no dst read, no cache
    // pollution. This is the fast path for terminal cells and filled labels.
    bool opaque_bg = (effective_color_alpha(bg) == 255u);
    uint8_t fr = s_srgb_to_linear[(fg >> 16) & 0xFFu];
    uint8_t fg_g = s_srgb_to_linear[(fg >> 8) & 0xFFu];
    uint8_t fb = s_srgb_to_linear[fg & 0xFFu];
    uint8_t br = 0, bg_g = 0, bb = 0;
    if (opaque_bg) {
        br = s_srgb_to_linear[(bg >> 16) & 0xFFu];
        bg_g = s_srgb_to_linear[(bg >> 8) & 0xFFu];
        bb = s_srgb_to_linear[bg & 0xFFu];
    }
    uint32_t fg_opaque = 0xFF000000u | (fg & 0x00FFFFFFu);
    // The opaque fast path knows the backdrop up front; the transparent path
    // reads each destination pixel anyway, so its polarity is resolved per
    // pixel from the actual color under the glyph.
    uint32_t fg_luma = color_luma(fg);
    const uint8_t *gamma = opaque_bg ? select_gamma_lut(fg_luma, color_luma(bg)) : nullptr;

    for (int32_t row = start_row; row < end_row; row++) {
        uint32_t *dst = &s->buffer[(uint32_t)(dest_y + row) * stride + (uint32_t)(dest_x + start_col)];
        const uint8_t *src = cov + (uint32_t)row * bm->w + start_col;
        for (int32_t col = start_col; col < end_col; col++) {
            uint8_t raw_coverage = *src++;
            if (raw_coverage == 0) {
                dst++;
                continue;
            }

            // `coverage` shapes the share of the pixel libgui blends itself.
            // A see-through destination pixel (menubar, dock tooltips: clear
            // canvases the compositor blends over the desktop) paints only
            // part of its backdrop; the rest shows the desktop and takes
            // `composited` coverage instead.
            uint8_t coverage = raw_coverage;
            uint32_t d = 0;
            bool see_through = false;
            uint32_t composited = 0;
            if (gamma) {
                coverage = gamma[raw_coverage];
            } else if (!opaque_bg) {
                d = *dst;
                uint32_t dst_alpha = d >> 24;
                see_through = dst_alpha != 255u;
                coverage = 0;
                if (dst_alpha != 0u) {
                    const uint8_t *px_gamma = select_gamma_lut(fg_luma, glyph_backdrop_luma(d));
                    if (px_gamma)
                        coverage = px_gamma[raw_coverage];
                }
                if (see_through)
                    composited = (fg_alpha * composited_coverage(raw_coverage) + 255u) >> 8;
            }

            // Composite linear alpha: fg_alpha * coverage (both linear).
            uint32_t alpha = (fg_alpha * coverage + 255u) >> 8;

            if (alpha >= 254u && (!see_through || composited >= 254u)) {
                *dst++ = fg_opaque;
                continue;
            }
            if (alpha == 0u && (!see_through || composited == 0u)) {
                dst++;
                continue;
            }
            if (!opaque_bg && (d >> 24) == 0u) {
                // Clear pixel: nothing of the backdrop to blend with, so the
                // glyph colour goes out at the coverage the compositor takes.
                *dst++ = (composited << 24) | (fg & 0x00FFFFFFu);
                continue;
            }

            uint32_t inv = 255u - alpha;
            uint32_t dr_lin = br;
            uint32_t dg_lin = bg_g;
            uint32_t db_lin = bb;
            if (!opaque_bg) {
                dr_lin = s_srgb_to_linear[(d >> 16) & 0xFFu];
                dg_lin = s_srgb_to_linear[(d >> 8) & 0xFFu];
                db_lin = s_srgb_to_linear[d & 0xFFu];
            }
            uint32_t blend_r = s_linear_to_srgb[(fr * alpha + dr_lin * inv + 127u) / 255u];
            uint32_t blend_g = s_linear_to_srgb[(fg_g * alpha + dg_lin * inv + 127u) / 255u];
            uint32_t blend_b = s_linear_to_srgb[(fb * alpha + db_lin * inv + 127u) / 255u];

            if (!see_through) {
                *dst++ = 0xFF000000u | (blend_r << 16) | (blend_g << 8) | blend_b;
                continue;
            }

            // See-through pixels stay straight alpha so the compositor can
            // blend them over the desktop. The share the pixel paints itself
            // keeps the linear-light blend above; the see-through share adds
            // the glyph colour at `composited` coverage. Writing an opaque
            // pixel here ringed the glyphs against the wallpaper, and storing
            // a premultiplied one made the compositor apply the coverage a
            // second time, which starved every stroke.
            uint32_t w_blend = (d >> 24) * 255u;
            uint32_t w_glyph = composited * (255u - (d >> 24));
            uint32_t w_sum = w_blend + w_glyph;
            uint32_t out_alpha = (w_sum + 127u) / 255u;
            uint32_t out_r = (w_blend * blend_r + w_glyph * ((fg >> 16) & 0xFFu) + w_sum / 2u) / w_sum;
            uint32_t out_g = (w_blend * blend_g + w_glyph * ((fg >> 8) & 0xFFu) + w_sum / 2u) / w_sum;
            uint32_t out_b = (w_blend * blend_b + w_glyph * (fg & 0xFFu) + w_sum / 2u) / w_sum;
            *dst++ = (out_alpha << 24) | (out_r << 16) | (out_g << 8) | out_b;
        }
    }
}

static void draw_text_run_clipped(Surface *s, const GuiFont *font, int32_t x, int32_t y, const char *str, uint32_t fg,
                                  uint32_t bg, int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h)
{
    if (!s || !s->buffer || !font || !str)
        return;

    GuiTextWalk walk;
    gui_text_walk_init(&walk, font, str, k_gui_text_scan_limit);
    uint32_t cp = 0;
    int32_t pos26 = 0;
    size_t consumed = 0;
    const GuiGlyph *glyph;
    while ((glyph = gui_text_walk_next(&walk, &cp, &pos26, &consumed)) != nullptr) {
        draw_single_glyph(s, font, x * 64 + pos26, y, glyph, fg, bg, clip_x, clip_y, clip_w, clip_h);
        if (clip_w >= 0 && (walk.pen26 >> 6) + x >= clip_x + clip_w)
            break;
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

extern "C" {

bool gui_fonts_init(void)
{
    if (g_fonts_initialized)
        return g_fonts_ready;
    g_fonts_initialized = true;

    int ui_size = choose_font_pixel_size();
    bool ui_ok = gui_font_load_from_file(&g_ui_font, "/usr/share/fonts/inter.uof", ui_size);

    // Title is the same variable family at semibold: one file, two instances.
    bool title_ok = false;
    if (ui_ok) {
        int16_t norm[GUI_FONT_MAX_AXES] = {};
        for (uint16_t a = 0; a < g_ui_font.data->axis_count; a++) {
            if (g_ui_font.data->axes[a].def.tag == TAG_WGHT)
                norm[a] = axis_normalize(g_ui_font.data->axes[a], 600 * 65536);
        }
        title_ok = font_init_from_data(&g_title_font, g_ui_font.data, choose_title_font_pixel_size(ui_size), norm);
    }
    bool mono_ok = gui_font_load_from_file(&g_mono_font, "/usr/share/fonts/geist-mono.uof", ui_size);

    // Family fallbacks share the UI outline data but get their own cache:
    // caches are instance-specific and must never be shared.
    if (!title_ok && ui_ok)
        font_init_from_data(&g_title_font, g_ui_font.data, g_ui_font.pixel_size, nullptr);
    if (!mono_ok && ui_ok)
        font_init_from_data(&g_mono_font, g_ui_font.data, g_ui_font.pixel_size, nullptr);

    g_fonts_ready = ui_ok;
    if (!g_fonts_ready) {
        LOG_WARN("gui.font", "font load fallback: using built-in bitmap renderer");
    }
#ifdef DEBUG
    LOG_INFO("gui.font", "families: ui=%d title=%d mono=%d (mono glyphs=%u flags=%u upem=%u)", ui_ok, title_ok, mono_ok,
             g_mono_font.glyph_count, g_mono_font.flags, g_mono_font.units_per_em);
#endif
    return g_fonts_ready;
}

const GuiFont *gui_font_default(void)
{
    gui_fonts_init();
    return g_fonts_ready ? &g_ui_font : nullptr;
}

const GuiFont *gui_font_title(void)
{
    gui_fonts_init();
    return g_fonts_ready ? &g_title_font : nullptr;
}

const GuiFont *gui_font_mono(void)
{
    gui_fonts_init();
    return g_fonts_ready ? &g_mono_font : nullptr;
}

const GuiFontAxisDef *gui_font_axes(const GuiFont *font, int *count)
{
    if (count)
        *count = 0;
    if (!font || !font->data || font->data->axis_count == 0)
        return nullptr;
    if (count)
        *count = font->data->axis_count;
    return font->data->axis_defs;
}

const GuiFont *gui_font_instance(const GuiFont *base, int pixel_size, const int32_t *axis_values)
{
    gui_fonts_init();
    if (!g_fonts_ready || !base || !base->data)
        return nullptr;
    if (pixel_size < k_font_size_min)
        pixel_size = k_font_size_min;
    if (pixel_size > k_font_size_max)
        pixel_size = k_font_size_max;

    const GuiFontData *data = base->data;
    int16_t norm[GUI_FONT_MAX_AXES] = {};
    for (uint16_t a = 0; a < data->axis_count; a++) {
        int32_t user = axis_values ? axis_values[a] : data->axes[a].def.default_value;
        norm[a] = axis_normalize(data->axes[a], user);
    }

    for (FontInstance &inst : g_instances) {
        if (inst.used && inst.data == data && inst.font.pixel_size == pixel_size &&
            memcmp(inst.font.axis_norm, norm, sizeof(norm)) == 0)
            return &inst.font;
    }
    for (FontInstance &inst : g_instances) {
        if (!inst.used) {
            if (!font_init_from_data(&inst.font, data, pixel_size, norm))
                return base;
            inst.data = data;
            inst.used = true;
            return &inst.font;
        }
    }
    return base; // table full: degrade to the base instance
}

// Mono font at an exact pixel size (terminal zoom). One outline file serves
// every size; instances are created on first use and cached, so repeated zoom
// steps never re-read the file.
const GuiFont *gui_font_mono_size(int pixel_size)
{
    const GuiFont *mono = gui_font_mono();
    if (!mono)
        return nullptr;
    const GuiFont *sized = gui_font_instance(mono, pixel_size, nullptr);
    return sized ? sized : mono;
}

int gui_font_line_height(const GuiFont *font)
{
    if (!font)
        return 16;
    return font->line_height > 0 ? font->line_height : (font->pixel_size > 0 ? font->pixel_size : 16);
}

int gui_font_ascent(const GuiFont *font)
{
    if (!font || font->ascent <= 0)
        return 12;
    return font->ascent;
}

int gui_font_max_advance(const GuiFont *font)
{
    if (!font || font->max_advance <= 0)
        return 8;
    return font->max_advance;
}

int gui_font_mono_cell_width(const GuiFont *font)
{
    if (!font || font->max_advance <= 0)
        return 8;
    return font->max_advance;
}

int gui_measure_text(const GuiFont *font, const char *str)
{
    if (!str)
        return 0;

    size_t len = gui_bounded_line_length(str, k_gui_text_scan_limit);
    if (!font)
        return (int)(len * 8u);

    return round26(gui_text_advance26(font, str, len));
}

void gui_draw_text(Surface *s, const GuiFont *font, int32_t x, int32_t y, const char *str, uint32_t fg, uint32_t bg)
{
    if (!s || !s->buffer || !str || !font)
        return;

    const char *line_start = str;
    int32_t pen_y = y;
    int line_height = gui_font_line_height(font);
    bool paint_bg = effective_color_alpha(bg) != 0;
    size_t remaining = k_gui_text_scan_limit;

    while (remaining > 0 && *line_start) {
        size_t line_len = gui_bounded_line_length(line_start, remaining);

        if (line_len > 0) {
            if (paint_bg) {
                int line_width = round26(gui_text_advance26(font, line_start, line_len));
                if (line_width > 0)
                    gui_fill_rect(s, x, pen_y, line_width, line_height, bg);
            }

            GuiTextWalk walk;
            gui_text_walk_init(&walk, font, line_start, line_len);
            uint32_t cp = 0;
            int32_t pos26 = 0;
            size_t consumed = 0;
            const GuiGlyph *glyph;
            while ((glyph = gui_text_walk_next(&walk, &cp, &pos26, &consumed)) != nullptr)
                draw_single_glyph(s, font, x * 64 + pos26, pen_y, glyph, fg, bg);
        }

        if (line_len >= remaining || line_start[line_len] == '\0')
            break;
        line_start += line_len + 1;
        remaining -= line_len + 1u;
        pen_y += line_height;
    }
}

void gui_draw_text_rect_clipped(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t max_width,
                                int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h, const char *str,
                                uint32_t fg, uint32_t bg)
{
    if (!s || !s->buffer || !str || max_width <= 0 || clip_w <= 0 || clip_h <= 0 || !font)
        return;

    char safe_text[512] = {};
    size_t safe_len = gui_bounded_line_length(str, sizeof(safe_text) - 1u);
    for (size_t i = 0; i < safe_len; i++)
        safe_text[i] = str[i];
    safe_text[safe_len] = '\0';

    char clipped[512];
    const char *text = safe_text;
    if (gui_measure_text(font, safe_text) > max_width) {
        size_t len = gui_truncate_text(font, safe_text, max_width, clipped, sizeof(clipped));
        if (len == 0)
            return;
        text = clipped;
    }

    draw_text_run_clipped(s, font, x, y, text, fg, bg, clip_x, clip_y, clip_w, clip_h);
}

void gui_draw_mono_cell(Surface *s, const GuiFont *font, int32_t x, int32_t y, int32_t cell_w, int32_t cell_h, char c,
                        uint32_t fg, uint32_t bg)
{
    if (!s || !s->buffer || cell_w <= 0 || cell_h <= 0)
        return;
    if (!font) {
        gui_draw_char(s, x, y, c, fg, bg);
        return;
    }

    const GuiGlyph *glyph = gui_font_find_glyph(font, (uint8_t)c);
    if (!glyph)
        return;

    int32_t line_h = gui_font_line_height(font);
    int32_t top_y = y + (cell_h - line_h) / 2;
    draw_single_glyph(s, font, x * 64, top_y, glyph, fg, bg, x, y, cell_w, cell_h);
}

// Debug self-test: exercises the outline rasterizer, subpixel phases,
// exact-size zoom, variation instances, kerning, cache budget and
// draw-vs-measure agreement. Returns true when every check passes.
#define FONT_CHECK(cond, label)                                                                                        \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            LOG_WARN("gui.font", "font self-test failed: %s", label);                                                  \
            return false;                                                                                              \
        }                                                                                                              \
    } while (0)

bool gui_font_self_test(void)
{
    FONT_CHECK(gui_fonts_init(), "fonts init");
    const GuiFont *ui = gui_font_default();
    const GuiFont *title = gui_font_title();
    const GuiFont *mono = gui_font_mono();
    FONT_CHECK(ui && title && mono, "family accessors");
    FONT_CHECK(ui->pixel_size >= 8 && ui->ascent > 0 && ui->line_height > 0 && ui->glyph_count > 0, "ui metrics");
    FONT_CHECK(title->pixel_size >= 8 && mono->pixel_size >= 8, "title/mono metrics");

    // Blend LUT integrity: endpoints, monotonic ramps, and the black/white
    // mirror symmetry between the two polarity ramps. The mirror holds only
    // within 8-bit LUT quantization (the linear->sRGB table is coarse in the
    // deep shadows), but a truncated or shifted table breaks it by ~255 and
    // renders moth-eaten text, which this catches.
    FONT_CHECK(s_srgb_to_linear[0] == 0 && s_srgb_to_linear[255] == 255, "srgb->linear endpoints");
    FONT_CHECK(s_linear_to_srgb[0] == 0 && s_linear_to_srgb[255] == 255, "linear->srgb endpoints");
    FONT_CHECK(s_gamma_light_on_dark[255] == 255 && s_gamma_dark_on_light[255] == 255, "ramp endpoints");
    for (int i = 1; i < 256; i++) {
        FONT_CHECK(s_linear_to_srgb[i] >= s_linear_to_srgb[i - 1], "linear->srgb monotonic");
        FONT_CHECK(s_gamma_light_on_dark[i] >= s_gamma_light_on_dark[i - 1], "light ramp monotonic");
        FONT_CHECK(s_gamma_dark_on_light[i] >= s_gamma_dark_on_light[i - 1], "dark ramp monotonic");
    }
    for (int c = 0; c < 256; c++) {
        int light_stored = s_linear_to_srgb[s_gamma_light_on_dark[c]];
        int dark_stored = s_linear_to_srgb[255 - s_gamma_dark_on_light[c]];
        int sum = light_stored + dark_stored;
        FONT_CHECK(sum >= 243 && sum <= 256, "polarity mirror symmetry");
    }

    // Exact-size zoom: no nearest-size snapping.
    int base = mono->pixel_size;
    const GuiFont *zoom_in = gui_font_mono_size(base + 3);
    const GuiFont *zoom_out = gui_font_mono_size(base - 2);
    FONT_CHECK(zoom_in && zoom_in->pixel_size == base + 3, "zoom in exact size");
    FONT_CHECK(zoom_out && zoom_out->pixel_size == base - 2, "zoom out exact size");

    // The mono family must really be monospace: a proportional fallback
    // would space the terminal grid by its widest advance.
    int16_t mono_adv = mono->ascii_advance26['x'];
    for (int c = 32; c < 127; c++)
        FONT_CHECK(mono->ascii_advance26[c] == mono_adv, "mono uniform advance");

    // Kerning must not widen a classic negative pair.
    int w_a = gui_measure_text(ui, "A");
    int w_v = gui_measure_text(ui, "V");
    int w_av = gui_measure_text(ui, "AV");
    FONT_CHECK(w_a > 0 && w_v > 0 && w_av > 0 && w_av <= w_a + w_v, "kerning AV");

    // Rasterize 'A': ink present, solid core, deterministic cache hit.
    const GuiGlyph *ga = gui_font_find_glyph(ui, 'A');
    FONT_CHECK(ga && ga->point_count > 0, "glyph A");
    uint32_t ia = (uint32_t)(ga - ui->glyphs);
    const GlyphBitmap *a0 = cache_get(ui, ia, 0);
    const GlyphBitmap *a0b = cache_get(ui, ia, 0);
    FONT_CHECK(a0 && a0 == a0b && a0->w > 0 && a0->h > 0, "A cache hit");
    const uint8_t *cov_a = reinterpret_cast<const uint8_t *>(a0 + 1);
    uint8_t max_cov = 0;
    uint32_t ink = 0;
    for (uint32_t i = 0; i < a0->bytes; i++) {
        if (cov_a[i] > max_cov)
            max_cov = cov_a[i];
        if (cov_a[i])
            ink++;
    }
    FONT_CHECK(ink > 0 && max_cov >= 160, "A ink coverage");

    // A half-pixel phase must produce a different bitmap (true subpixel
    // positioning, not a post-shift of the same pixels). The shifted window
    // may be one pixel wider or narrower, so compare the common prefix.
    const GlyphBitmap *a8 = cache_get(ui, ia, 8);
    FONT_CHECK(a8 != nullptr, "A phase bitmap");
    uint32_t common = a8->bytes < a0->bytes ? a8->bytes : a0->bytes;
    FONT_CHECK(a8->bytes != a0->bytes || memcmp(cov_a, reinterpret_cast<const uint8_t *>(a8 + 1), common) != 0,
               "A phase differs");

    // 'o' keeps its counter at UI sizes: the center pixel stays empty.
    const GuiGlyph *go = gui_font_find_glyph(ui, 'o');
    FONT_CHECK(go && go->point_count > 0, "glyph o");
    const GlyphBitmap *o0 = cache_get(ui, (uint32_t)(go - ui->glyphs), 0);
    FONT_CHECK(o0 && o0->w >= 3 && o0->h >= 3, "o bitmap");
    const uint8_t *cov_o = reinterpret_cast<const uint8_t *>(o0 + 1);
    FONT_CHECK(cov_o[(o0->h / 2) * o0->w + o0->w / 2] == 0, "o counter");

    // Vertical completeness: the raster window must cover the whole ink.
    // 'H' keeps its cap bar in row 0 and its feet in the last row; 'p' keeps
    // a descender below the baseline.
    const GuiGlyph *ghh = gui_font_find_glyph(ui, 'H');
    FONT_CHECK(ghh && ghh->point_count > 0, "glyph H (extent)");
    const GlyphBitmap *hb = cache_get(ui, (uint32_t)(ghh - ui->glyphs), 0);
    FONT_CHECK(hb && hb->h >= 4, "H bitmap extent");
    const uint8_t *cov_h = reinterpret_cast<const uint8_t *>(hb + 1);
    uint32_t h_top = 0, h_bot = 0;
    for (uint16_t c = 0; c < hb->w; c++) {
        h_top += cov_h[c];
        h_bot += cov_h[(hb->h - 1) * hb->w + c];
    }
    FONT_CHECK(h_top > 0 && h_bot > 0, "H top and bottom rows");
    const GuiGlyph *gp = gui_font_find_glyph(ui, 'p');
    FONT_CHECK(gp && gp->point_count > 0, "glyph p");
    const GlyphBitmap *pb = cache_get(ui, (uint32_t)(gp - ui->glyphs), 0);
    FONT_CHECK(pb && pb->bearing_y < (int)pb->h, "p descender window");
    const uint8_t *cov_p = reinterpret_cast<const uint8_t *>(pb + 1);
    uint32_t p_bot = 0;
    for (uint16_t c = 0; c < pb->w; c++)
        p_bot += cov_p[(pb->h - 1) * pb->w + c];
    FONT_CHECK(p_bot > 0, "p descender row");

    // Variation: a heavier instance of the same family must render heavier
    // ink and cache as a distinct, stable instance.
    int axis_count = 0;
    const GuiFontAxisDef *axes = gui_font_axes(ui, &axis_count);
    int wght = -1;
    for (int a = 0; a < axis_count; a++) {
        if (axes[a].tag == TAG_WGHT)
            wght = a;
    }
    if (wght >= 0) {
        int32_t values[GUI_FONT_MAX_AXES] = {};
        for (int a = 0; a < axis_count; a++)
            values[a] = axes[a].default_value;
        values[wght] = 700 * 65536;
        if (values[wght] > axes[wght].max_value)
            values[wght] = axes[wght].max_value;
        const GuiFont *bold = gui_font_instance(ui, ui->pixel_size, values);
        const GuiFont *bold2 = gui_font_instance(ui, ui->pixel_size, values);
        FONT_CHECK(bold && bold == bold2 && bold->pixel_size == ui->pixel_size, "bold instance cache");
        FONT_CHECK(bold->axis_norm[wght] > ui->axis_norm[wght], "bold axis norm");
        const GuiGlyph *gh = gui_font_find_glyph(bold, 'H');
        const GuiGlyph *gh0 = gui_font_find_glyph(ui, 'H');
        FONT_CHECK(gh && gh0 && gh->point_count > 0, "glyph H");
        const GlyphBitmap *h_bold = cache_get(bold, (uint32_t)(gh - bold->glyphs), 0);
        const GlyphBitmap *h_reg = cache_get(ui, (uint32_t)(gh0 - ui->glyphs), 0);
        FONT_CHECK(h_bold && h_reg, "H bitmaps");
        uint32_t ink_bold = 0, ink_reg = 0;
        const uint8_t *cb = reinterpret_cast<const uint8_t *>(h_bold + 1);
        const uint8_t *cr = reinterpret_cast<const uint8_t *>(h_reg + 1);
        for (uint32_t i = 0; i < h_bold->bytes; i++)
            ink_bold += cb[i];
        for (uint32_t i = 0; i < h_reg->bytes; i++)
            ink_reg += cr[i];
        FONT_CHECK(ink_bold > ink_reg, "bold ink heavier");
        FONT_CHECK(gh->advance_x26 >= gh0->advance_x26, "bold advance");
    }

    // Fill the cache past its budget with ASCII at every phase; eviction must
    // keep usage bounded and lookups must stay consistent afterwards.
    for (uint32_t cp = 32; cp < 127; cp++) {
        const GuiGlyph *g = gui_font_find_glyph(ui, cp);
        if (!g || g->point_count == 0)
            continue;
        uint32_t gi = (uint32_t)(g - ui->glyphs);
        for (uint32_t p = 0; p < (uint32_t)k_phase_count; p++)
            cache_get(ui, gi, p);
    }
    FONT_CHECK(ui->cache->used_bytes <= ui->cache->budget, "cache budget");
    FONT_CHECK(cache_get(ui, ia, 0) != nullptr, "cache lookup after eviction");

    // Draw-vs-measure: ink of a drawn run stays inside the measured advance.
    Surface s = gui_create_surface(240, 48);
    FONT_CHECK(s.buffer != nullptr, "test surface");
    const uint32_t bg = 0xFF202020u, fg = 0xFFE0E0E0u;
    gui_fill_rect(&s, 0, 0, (int32_t)s.width, (int32_t)s.height, bg);
    const char *sample = "Hamburgefonstiv";
    int width = gui_measure_text(ui, sample);
    gui_draw_text(&s, ui, 4, 4, sample, fg, bg);
    int min_x = (int)s.width, max_x = -1;
    int min_y = (int)s.height, max_y = -1;
    for (uint32_t y = 0; y < s.height; y++) {
        for (uint32_t x = 0; x < s.width; x++) {
            if (s.buffer[y * (s.pitch / 4) + x] != bg) {
                if ((int)x < min_x)
                    min_x = (int)x;
                if ((int)x > max_x)
                    max_x = (int)x;
                if ((int)y < min_y)
                    min_y = (int)y;
                if ((int)y > max_y)
                    max_y = (int)y;
            }
        }
    }
    gui_destroy_surface(&s);
    FONT_CHECK(max_x >= 0 && min_x >= 4 && max_x <= 4 + width + 1, "draw vs measure");
    FONT_CHECK(min_y >= 4 && max_y <= 4 + ui->ascent + ui->descent + 1, "draw vertical extent");

    // Transparent canvases (menubar, dock tooltips) carry straight alpha and
    // the compositor blends them in gamma space as rgb * a + desktop * (1 - a).
    // White text drawn onto a clear surface must therefore vanish over a
    // white desktop and composite over black exactly like the same text
    // drawn straight onto black. An opaque write rings the glyphs against
    // the wallpaper; a premultiplied one makes the compositor apply the
    // coverage twice and starves the strokes.
    Surface clear = gui_create_surface(240, 48);
    Surface black = gui_create_surface(240, 48);
    FONT_CHECK(clear.buffer && black.buffer, "transparent canvas surfaces");
    gui_fill_rect(&black, 0, 0, 240, 48, 0xFF000000u);
    gui_draw_text(&clear, ui, 4, 4, sample, 0xFFFFFFFFu, 0);
    gui_draw_text(&black, ui, 4, 4, sample, 0xFFFFFFFFu, 0xFF000000u);
    for (uint32_t y = 0; y < clear.height; y++) {
        for (uint32_t x = 0; x < clear.width; x++) {
            uint32_t c = clear.buffer[y * (clear.pitch / 4) + x];
            uint32_t a = c >> 24;
            int over_white = (int)(((c & 0xFFu) * a + 255u * (255u - a) + 127u) / 255u);
            int over_black = (int)(((c & 0xFFu) * a + 127u) / 255u);
            int direct = (int)(black.buffer[y * (black.pitch / 4) + x] & 0xFFu);
            FONT_CHECK(over_white == 255, "transparent text over white");
            FONT_CHECK(over_black == direct, "transparent text over black");
        }
    }
    gui_destroy_surface(&clear);
    gui_destroy_surface(&black);

    // Soft text shadows: the blurred coverage reaches past the ink on every
    // side and composites as straight alpha in the shadow colour, never
    // above the colour's own alpha.
    Surface shadow = gui_create_surface(240, 64);
    FONT_CHECK(shadow.buffer != nullptr, "shadow surface");
    gui_draw_text_shadow(&shadow, ui, 4, 4, 0, sample, 0xA6000000u, 2);
    int shadow_min_x = 240, shadow_max_x = -1, shadow_min_y = 64, shadow_max_y = -1;
    uint32_t peak = 0;
    for (uint32_t y = 0; y < shadow.height; y++) {
        for (uint32_t x = 0; x < shadow.width; x++) {
            uint32_t c = shadow.buffer[y * (shadow.pitch / 4) + x];
            uint32_t a = c >> 24;
            FONT_CHECK(a <= 0xA6u && (a == 0u || (c & 0x00FFFFFFu) == 0u), "shadow is straight black");
            if (a == 0u)
                continue;
            if (a > peak)
                peak = a;
            if ((int)x < shadow_min_x)
                shadow_min_x = (int)x;
            if ((int)x > shadow_max_x)
                shadow_max_x = (int)x;
            if ((int)y < shadow_min_y)
                shadow_min_y = (int)y;
            if ((int)y > shadow_max_y)
                shadow_max_y = (int)y;
        }
    }
    gui_destroy_surface(&shadow);
    FONT_CHECK(peak >= 0xA6u / 3u, "shadow strength");
    FONT_CHECK(shadow_min_x <= min_x - 3 && shadow_max_x >= max_x + 3, "shadow horizontal spread");
    FONT_CHECK(shadow_min_y <= min_y - 3 && shadow_max_y >= max_y + 3, "shadow vertical spread");
    return true;
}
#undef FONT_CHECK
}
