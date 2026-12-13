# UOF Font Format

UOF is the uniOS runtime font format. It stores scalable outline font data (cubic contours + metrics + kerning + variation deltas) for the userspace GUI library, so no desktop font parsing happens at runtime. One file per family serves every pixel size and every variation instance (weight, optical size, ...).

## Identity

- Extension: `.uof`
- Magic: `0x4E464F55` (`UOFN`, little-endian)
- Version: 3
- Runtime users: libgui text rendering (apps, menubar, dock, window manager, terminal)

## File Layout

```c
typedef struct {              // 64 bytes, packed, little-endian
    uint32_t magic;           // 0x4E464F55
    uint16_t version;         // 3
    uint16_t flags;           // bit0: mono grid (integer positioning, no subpixel phases)
    uint16_t units_per_em;
    int16_t  ascent;          // font units, default instance
    int16_t  descent;         // font units, positive magnitude
    int16_t  line_gap;        // font units
    uint32_t glyph_count;
    uint32_t kerning_count;   // exception pairs
    uint16_t matrix_c1;       // kern class matrix dims (row = left glyph class)
    uint16_t matrix_c2;
    uint32_t fallback_index;
    uint16_t axis_count;      // variation axes (0 for static fonts)
    uint16_t delta_count;     // total variation delta sets
    uint32_t glyph_offset;
    uint32_t kerning_offset;
    uint32_t matrix_offset;
    uint32_t contour_offset;  // u16 point count per contour
    uint32_t point_offset;    // point stream
    uint32_t axis_offset;     // axis definitions + avar segments
    uint32_t delta_offset;    // variation delta sets, runs to end of file
} UofHeader3;

typedef struct {              // 28 bytes, sorted by codepoint
    uint32_t codepoint;
    int16_t  advance;         // font units, default instance
    int16_t  x_min, y_min, x_max, y_max; // ink bbox, font units
    uint16_t contour_start;   // index into the contour count table
    uint16_t contour_count;
    uint32_t point_start;     // index into the point stream
    uint16_t point_count;
    uint8_t  kern_left;       // class id when this glyph is the left pair member
    uint8_t  kern_right;      // class id when this glyph is the right pair member
    uint16_t delta_count;     // variation delta sets, in glyph order
} UofGlyph3;

typedef struct {              // 10 bytes, sorted by (left, right), unique
    uint32_t left_cp;
    uint32_t right_cp;
    int16_t  value;           // font units, additive with the class matrix
} UofKern3;

typedef struct {              // 5 bytes per point
    int16_t  x, y;            // font units
    uint8_t  flags;           // bit0: on-curve
} UofPoint3;

typedef struct {              // 18 bytes per axis, then seg_count pairs
    uint32_t tag;             // FourCC, little-endian ('wght' = 0x74686777)
    int32_t  min_value;       // 16.16 user units
    int32_t  default_value;   // 16.16
    int32_t  max_value;       // 16.16
    uint16_t seg_count;       // avar segment pairs (0 = identity map)
    // seg_count x { int16_t from, to; } in F2Dot14 (16384 = 1.0)
} UofAxis3;
```

Sections follow in order: glyph table, kerning exceptions, the `(matrix_c1+1) x (matrix_c2+1)` row-major `int16` class matrix (font units), contour counts, points, axes, delta sets.

Contours are cubic with the on-curve endpoints stored explicitly: every contour starts and ends with an on-curve point, and off-curve points come in pairs (the two controls of one cubic segment). TrueType quadratics are converted exactly (one cubic per quadratic) at bake time, so the point structure is identical across variation instances.

Variation delta sets are stored in glyph order, `delta_count` sets per glyph:

```c
typedef struct {              // variable length
    int16_t  advance_delta;   // font units
    uint8_t  axis_mask;       // bit per participating axis
    uint8_t  reserved;        // 0
    // popcount(axis_mask) x { int16_t lower, peak, upper; }  F2Dot14 support region
    // point_count x { int16_t dx, dy; }                      dense point deltas, font units
} UofDelta3;
```

Loaders validate every offset, count, range and contour pattern before trusting the file, and reject anything that is not version 3.

## Rasterization model

- The runtime rasterizes outlines at the exact requested pixel size with an exact-area scanline rasterizer (the same coverage model as FreeType's smooth renderer): edges are flattened to line segments in 26.6 fixed point, each pixel row accumulates signed cover and area moments, and a running sum yields exact fractional coverage. No supersampling grid, no resampling of baked atlases.
- Contour direction is not assumed: nonzero winding fills either sign (TrueType and CFF sources disagree), and holes cancel to zero.
- Subpixel positioning is real: the pen accumulates in 26.6 fixed point and the outline is shifted by the pen's fractional part (quantized to 1/16 px) before rasterizing. Mono fonts skip phases and round to the integer grid.
- Variation instances interpolate points and advances from the delta sets with per-region piecewise-linear support scalars (gvar/CFF2 semantics); user axis values are normalized through fvar ranges and the avar map first.
- Rasterized bitmaps are cached per (glyph, phase) under a 512 KiB byte budget with LRU eviction; instances of one family share the outline data.
- Kerning comes from GPOS pair positioning, flattened into the class matrix plus additive exception pairs; the runtime looks up `matrix[left->kern_left][right->kern_right] + exception(left_cp, right_cp)` between adjacent glyphs. Kerning is taken from the default instance.
- Advances and kerning are converted to 26.6 at the instance's pixel size, so spacing matches the scalable font metrics instead of rounded integers.
- The 8-bit coverage is linear pixel area. The runtime blitter blends in linear light with polarity-aware coverage shaping that is symmetric by construction: light-on-dark coverage is shaped with gamma 2.0, and dark-on-light coverage is shaped so the stored pixel mirrors the light-on-dark ramp (for pure black/white pairs, `v_dark + v_light = 255` within 8-bit LUT quantization). Transparent-background draws resolve polarity per pixel from the destination under the glyph; see `src/usr/libgui/font.cpp`.

## Runtime Use

At startup the GUI picks a pixel size from the framebuffer dimensions (11-15, clamped to 11..18) and loads one file per family from `/usr/share/fonts/`:

| File | Family | Use |
| --- | --- | --- |
| `inter.uof` | Inter Variable (opsz, wght) | Default UI text at wght 400; headings and emphasis at wght 600 from the same file |
| `geist-mono.uof` | Geist Mono Variable (wght) | Terminal and code, integer grid |

`gui_font_instance(base, pixel_size, axis_values)` returns a cached instance at any size and axis position (user-space 16.16 values, see `gui_font_axes`); `gui_font_mono_size` is the terminal-zoom wrapper over it. Text strings are decoded as UTF-8 (invalid bytes render the fallback glyph), and codepoints beyond the charset also render the fallback glyph. Measurement, truncation and drawing share one walker (`src/usr/libgui/font_internal.h`), so laid-out width always matches drawn width.

A debug self-test (`gui_font_self_test`, run by the WM at boot and gated into the smoke suite) checks coverage, subpixel phases, vertical ink completeness, exact-size zoom, monospace uniformity, variation weight, blend LUT integrity, cache budget and draw-vs-measure agreement.

## Generation

Font sources live under `assets/fonts_src/` (variable TTFs, SIL OFL). Regenerate every family:

```sh
pip install fonttools
python3 tools/uof_convert.py --all
```

Single file: `python3 tools/uof_convert.py --font <src> --output <out>.uof --charset ui|mono`. The `ui` charset covers printable ASCII, Latin-1, Latin Extended-A, Greek, Cyrillic and typographic punctuation; the `mono` charset covers ASCII, common Latin-1 punctuation/symbols and the box-drawing block. Codepoints the font lacks are skipped silently.

Variation deltas are recovered by instantiating the source at each support region's peak (fontTools instancer, avar removed and fvar rewritten to normalized ranges so design-space coordinates can be pinned directly) and solving the per-region deltas by topological subtraction of the already-known contributions. This handles composite glyphs and both gvar and CFF2 sources. Sources whose support regions form cyclic dependencies (shared peaks with differing intermediate regions) are rejected with a clear error.

The tool self-validates every emitted file (re-parses it, checks bounds, sort order, contour patterns and delta stream sizes). Generated font files are committed; keep binaries and sources in sync in the same change. UOF is not a general desktop font format — it exists to avoid parsing full desktop font formats inside the GUI runtime.
