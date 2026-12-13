#!/usr/bin/env python3
# UOF v3 font converter: packs TTF/OTF sources (static or variable) into
# scalable outline fonts for the uniOS GUI runtime. One file per family serves
# every pixel size and every variation instance (weight, optical size, ...);
# the runtime rasterizes outlines at the exact requested size and axis
# position (see src/usr/libgui/font.cpp). Cross-platform via fontTools.
#
# What is stored:
#   - cubic contours in font units (TrueType quadratics are converted exactly,
#     one cubic per quadratic; CFF cubics pass through untouched)
#   - per-glyph advance and ink bounding box (default instance)
#   - hhea ascent/descent/line gap (font units)
#   - GPOS kerning as a class matrix plus additive exception pairs (font units)
#   - fvar axes (user-space 16.16 ranges) with their avar normalization maps
#   - variation delta sets: per-glyph point/advance deltas for each variation
#     support region, recovered by instantiating the source at each support
#     peak and solving the linear system by topological subtraction. This
#     handles composite glyphs and both gvar and CFF2 sources.
#
# No rasterization happens here: coverage is computed at runtime by an
# exact-area scanline rasterizer, so text is crisp at any size and weight.
from __future__ import annotations

import argparse
import copy
import os
import struct
import sys
from collections import defaultdict

try:
    from fontTools.ttLib import TTFont
    from fontTools.pens.basePen import BasePen
    from fontTools.pens.boundsPen import BoundsPen
    from fontTools.pens.recordingPen import DecomposingRecordingPen, RecordingPen
    from fontTools.varLib.instancer import instantiateVariableFont
except ImportError:
    print("uof_convert.py requires fontTools: pip install fonttools", file=sys.stderr)
    raise


MAGIC = b"UOFN"
VERSION = 3
FLAG_MONO = 0x0001  # integer grid: runtime skips subpixel phases
MAX_AXES = 4

HEADER_FORMAT = "<4sHHHhhhIIHHIHHIIIIIII"
GLYPH_FORMAT = "<IhhhhhHHIHBBH"
KERN_FORMAT = "<IIh"
POINT_FORMAT = "<hhB"
AXIS_FORMAT = "<IiiiH"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
GLYPH_SIZE = struct.calcsize(GLYPH_FORMAT)
KERN_SIZE = struct.calcsize(KERN_FORMAT)
POINT_SIZE = struct.calcsize(POINT_FORMAT)
V16_MAX = 32767
V16_MIN = -32768

# Charset presets. Codepoints are skipped when the source font lacks them.
UI_BLOCKS = [
    (0x0020, 0x007E),  # printable ASCII
    (0x00A0, 0x00FF),  # Latin-1 Supplement
    (0x0100, 0x017F),  # Latin Extended-A
    (0x0370, 0x03FF),  # Greek and Coptic
    (0x0400, 0x045F),  # Cyrillic
    (0x2013, 0x2026),  # dashes, quotes, bullet, ellipsis
    (0x20AC, 0x20AC),  # euro
    (0x2212, 0x2212),  # minus sign
]
MONO_BLOCKS = [
    (0x0020, 0x007E),  # printable ASCII
    (0x00A1, 0x00A1),  # inverted exclam
    (0x00A3, 0x00A4),  # pound, currency
    (0x00A7, 0x00B1),  # section .. plus-minus
    (0x00B5, 0x00B7),  # micro, middle dot
    (0x00BB, 0x00BB),  # guillemet close
    (0x00BF, 0x00BF),  # inverted question
    (0x00D7, 0x00D7),  # multiply
    (0x00F7, 0x00F7),  # divide
    (0x2500, 0x259F),  # box drawing + block elements
]

FALLBACK_CHAR = "?"
FAMILIES = [
    # (output prefix, source font, charset preset)
    ("inter", "InterVariable.ttf", "ui"),
    ("geist-mono", "GeistMonoVariable.ttf", "mono"),
]
FONT_SRC_DIR = "assets/fonts_src"
DEFAULT_OUTPUT_ROOT = "rootfs/usr/share/fonts"


def blocks_to_codepoints(blocks):
    cps = set()
    for lo, hi in blocks:
        cps.update(range(lo, hi + 1))
    return sorted(cps)


def clamp16(value):
    return max(V16_MIN, min(V16_MAX, int(value)))


def f2dot14(value):
    return clamp16(round(value * 16384))


def fixed16(value):
    return max(-2147483648, min(2147483647, round(value * 65536)))


def support_scalar(location, support):
    """Per-region interpolation scalar, matching the runtime (and FreeType /
    fontTools varLib.models.supportScalar): product of per-axis piecewise
    linear ramps through (lower, peak, upper). Axes with peak 0 do not
    participate."""
    scalar = 1.0
    for tag, (lower, peak, upper) in support.items():
        if peak == 0:
            continue
        v = location.get(tag, 0.0)
        if v == peak:
            continue
        if v < lower or v > upper:
            return 0.0
        if v < peak:
            scalar *= (v - lower) / (peak - lower)
        else:
            scalar *= (upper - v) / (upper - peak)
    return scalar


def support_peaks(support):
    return {tag: peak for tag, (_, peak, _) in support.items()}


class ExactCubicPen(BasePen):
    """Converts every quadratic segment to one exact cubic (a quadratic is a
    cubic with controls at 2/3 of the way to the control point); lines and
    cubics pass through. Unlike fontTools' Qu2CuPen the output structure
    depends only on the input flag pattern, never on geometry, so variation
    instances stay point-compatible."""

    def __init__(self, out):
        super().__init__(None)
        self.out = out

    def _moveTo(self, pt):
        self.out.moveTo(pt)

    def _lineTo(self, pt):
        self.out.lineTo(pt)

    def _curveToOne(self, *pts):
        self.out.curveTo(*pts)

    def _qCurveToOne(self, *pts):
        p0 = self._getCurrentPoint()
        q = pts[0]
        p2 = pts[-1]
        c1 = (p0[0] + (q[0] - p0[0]) * 2 / 3, p0[1] + (q[1] - p0[1]) * 2 / 3)
        c2 = (p2[0] + (q[0] - p2[0]) * 2 / 3, p2[1] + (q[1] - p2[1]) * 2 / 3)
        self.out.curveTo(c1, c2, p2)

    def _closePath(self):
        self.out.closePath()

    def _endPath(self):
        self.out.endPath()


class UofOutlinePen(BasePen):
    """Collects cubic contours as (x, y, on_curve) point lists. Off-curve
    points come in pairs (cubic controls); every contour starts and ends with
    an on-curve point so the runtime can walk it without midpoint logic."""

    def __init__(self):
        super().__init__(None)
        self.contours = []
        self._current = None

    def _moveTo(self, pt):
        self._current = [(int(pt[0]), int(pt[1]), 1)]

    def _lineTo(self, pt):
        self._current.append((int(pt[0]), int(pt[1]), 1))

    def _curveToOne(self, *pts):
        if len(pts) != 3:
            raise ValueError("expected cubic segments after Qu2CuPen")
        for pt in pts[:-1]:
            self._current.append((int(pt[0]), int(pt[1]), 0))
        self._current.append((int(pts[-1][0]), int(pts[-1][1]), 1))

    def _qCurveToOne(self, *pts):
        raise ValueError("quadratic segment survived Qu2CuPen")

    def _closePath(self):
        self._end_contour()

    def _endPath(self):
        self._end_contour()

    def _end_contour(self):
        pts = self._current
        self._current = None
        if not pts:
            return
        # Drop an explicit closing point duplicate, then rotate so the contour
        # starts on-curve.
        if len(pts) > 1 and pts[-1][:2] == pts[0][:2] and pts[-1][2] == pts[0][2]:
            pts = pts[:-1]
        first_on = next((i for i, p in enumerate(pts) if p[2]), None)
        if first_on is None or len(pts) < 3:
            return  # degenerate contour: no area
        pts = pts[first_on:] + pts[:first_on]
        # A rotated contour can end mid-cubic (the closing segment wraps past
        # the start). Close it explicitly so every contour starts and ends
        # on-curve and the runtime walk stays linear.
        if not pts[-1][2]:
            pts.append(pts[0])
        # Validate the cubic pattern: on-curve endpoints, off-curve pairs.
        i = 1
        while i < len(pts):
            if pts[i][2]:
                i += 1
            else:
                if i + 2 >= len(pts) or pts[i + 1][2] or not pts[i + 2][2]:
                    raise ValueError("invalid cubic contour pattern")
                i += 3
        if not pts[-1][2]:
            raise ValueError("contour does not end on-curve")
        self.contours.append(pts)


def extract_outline(glyph_set, name):
    """Cubic outline of one glyph: (contours, bounds). contours is a list of
    point lists; bounds is the exact ink bbox or None for blank glyphs."""
    rec = DecomposingRecordingPen(glyph_set)
    glyph_set[name].draw(rec)
    cubic = RecordingPen()
    rec.replay(ExactCubicPen(cubic))
    pen = UofOutlinePen()
    cubic.replay(pen)
    bounds = BoundsPen(None)
    cubic.replay(bounds)
    return pen.contours, bounds.bounds


class FontSource:
    """fontTools view of the font: metrics, cmap, outlines, GPOS kerning."""

    def __init__(self, path):
        self.tt = TTFont(path)
        self.upem = self.tt["head"].unitsPerEm
        hhea = self.tt["hhea"]
        self.ascender = hhea.ascent
        self.descender = -hhea.descent  # store as a positive magnitude
        self.line_gap = hhea.lineGap
        self.cmap = self.tt.getBestCmap()  # cp -> glyph name
        self.name_to_cps = defaultdict(set)
        for cp, name in self.cmap.items():
            self.name_to_cps[name].add(cp)
        self.hmtx = self.tt["hmtx"]
        self.glyph_set = self.tt.getGlyphSet()
        self.axes = []  # (tag, min, default, max, avar_segments)
        if "fvar" in self.tt:
            avar = self.tt["avar"].segments if "avar" in self.tt else {}
            for a in self.tt["fvar"].axes:
                segs = sorted(avar.get(a.axisTag, {}).items())
                if all(f == t for f, t in segs):
                    segs = []  # identity map
                self.axes.append((a.axisTag, a.minValue, a.defaultValue, a.maxValue, segs))
        if len(self.axes) > MAX_AXES:
            raise RuntimeError(f"font has {len(self.axes)} axes, format supports {MAX_AXES}")

    def kerning(self):
        """Extract GPOS pair kerning as (matrix, exceptions), in font units.

        Returns (class1_defs, class2_defs, matrix_units, exception_units) where
        class defs map glyph name -> class id (1..N, 0 = unclassed) for the
        dominant PairPos2 subtable, matrix_units is the row-major
        (c1+1)x(c2+1) XAdvance matrix, and exception_units maps
        (left_name, right_name) -> summed XAdvance of every non-dominant pair
        subtable (additive with the matrix, matching GPOS accumulation).
        Context-gated pair lookups are folded in unconditionally; values are
        small and unconditional application matches the visual result closely.
        """
        if "GPOS" not in self.tt:
            return {}, {}, [[0]], {}
        pairs = []  # every PairPos subtable reachable from the GPOS lookup tree
        seen_lookups = set()

        def visit_subtables(lookup):
            if id(lookup) in seen_lookups:
                return
            seen_lookups.add(id(lookup))
            kind = lookup.LookupType
            for st in lookup.SubTable:
                if kind == 9:  # ExtensionPos
                    inner = st.ExtensionLookupType
                    if inner == 2:
                        pairs.append(st.ExtSubTable)
                    elif inner == 6:
                        chain(st.ExtSubTable)
                elif kind == 2:
                    pairs.append(st)
                elif kind == 6:
                    chain(st)

        def chain(st):
            records = []
            if st.Format == 1:
                for ruleset in (getattr(st, "ChainPosRuleSet", None) or []):
                    if ruleset:
                        records.extend(ruleset.ChainPosRule.LookupListRecord)
            elif st.Format == 2:
                for ruleset in (getattr(st, "ChainPosClassSet", None) or []):
                    if not ruleset:
                        continue
                    records.extend(ruleset.ChainPosClassRule.LookupListRecord)
            elif st.Format == 3:
                records.extend(st.LookupListRecord)
            for rec in records:
                visit_subtables(rec.Lookup)

        for lookup in self.tt["GPOS"].table.LookupList.Lookup:
            visit_subtables(lookup)

        def nonzero_cells(st):
            return sum(1 for row in st.Class1Record for rec in row.Class2Record if rec.Value1 and rec.Value1.XAdvance)

        pair_pos2 = [st for st in pairs if st.Format == 2]
        dominant = max(pair_pos2, key=lambda st: (nonzero_cells(st), len(st.Coverage.glyphs))) if pair_pos2 else None

        exceptions = defaultdict(int)  # (left_name, right_name) -> units

        def add_exception(left, right, units):
            if units:
                exceptions[(left, right)] += units

        def collect_pairpos1(st):
            for left, pset in zip(st.Coverage.glyphs, st.PairSet):
                for rec in pset.PairValueRecord:
                    if rec.Value1:
                        add_exception(left, rec.SecondGlyph, rec.Value1.XAdvance)

        def collect_pairpos2(st):
            coverage = set(st.Coverage.glyphs)
            class1 = defaultdict(list)
            class2 = defaultdict(list)
            for glyph, cls in st.ClassDef1.classDefs.items():
                class1[cls].append(glyph)
            for glyph, cls in st.ClassDef2.classDefs.items():
                class2[cls].append(glyph)
            for c1, row in enumerate(st.Class1Record):
                for c2, rec in enumerate(row.Class2Record):
                    value = rec.Value1.XAdvance if rec.Value1 else 0
                    if not value:
                        continue
                    for left in class1.get(c1, []):
                        if left not in coverage:
                            continue
                        for right in class2.get(c2, []):
                            add_exception(left, right, value)

        for st in pairs:
            if st is dominant:
                continue
            if st.Format == 1:
                collect_pairpos1(st)
            else:
                collect_pairpos2(st)

        if dominant is None:
            return {}, {}, [[0]], exceptions

        class1_defs = dict(dominant.ClassDef1.classDefs)  # name -> class id (left)
        class2_defs = dict(dominant.ClassDef2.classDefs)  # name -> class id (right)
        n1 = max(class1_defs.values()) if class1_defs else 0
        n2 = max(class2_defs.values()) if class2_defs else 0
        if n1 > 255 or n2 > 255:
            raise RuntimeError(f"kern class ids exceed u8: {n1}x{n2}")
        matrix = [[0] * (n2 + 1) for _ in range(n1 + 1)]
        for c1, row in enumerate(dominant.Class1Record):
            if c1 > n1:
                continue
            for c2, rec in enumerate(row.Class2Record):
                if c2 > n2:
                    continue
                if rec.Value1 and rec.Value1.XAdvance:
                    matrix[c1][c2] = rec.Value1.XAdvance
        return class1_defs, class2_defs, matrix, exceptions


class OutlineGlyph:
    def __init__(self, codepoint, name, source):
        self.codepoint = codepoint
        self.name = name
        self.advance = clamp16(source.hmtx[name][0])
        contours, bounds = extract_outline(source.glyph_set, name)
        self.points = [p for c in contours for p in c]
        self.contour_counts = [len(c) for c in contours]
        if bounds is None:
            self.x_min = self.y_min = self.x_max = self.y_max = 0
        else:
            self.x_min, self.y_min, self.x_max, self.y_max = (clamp16(v) for v in bounds)
        self.kern_left = 0
        self.kern_right = 0
        self.contour_start = 0
        self.point_start = 0
        self.delta_sets = []  # (support_index, advance_delta, [(dx, dy)...])


def variation_supports(tt):
    """Distinct variation support regions: dict tag -> (lower, peak, upper),
    normalized coordinates. Read from gvar tuple headers or CFF2 VarStore
    regions; only the region geometry is needed, deltas are recovered by
    instantiation below."""
    supports = {}

    def add(d):
        d = {tag: tuple(float(v) for v in triple) for tag, triple in d.items() if triple[1] != 0}
        if d:
            key = tuple(sorted((tag, tuple(round(v, 6) for v in t)) for tag, t in d.items()))
            supports[key] = d

    if "gvar" in tt:
        for variations in tt["gvar"].variations.values():
            for entry in variations or []:
                add(entry.axes)
    elif "CFF2" in tt:
        top = tt["CFF2"].cff.topDictIndex[0]
        varstore = getattr(top, "VarStore", None)
        if varstore is not None:
            tags = [a.axisTag for a in tt["fvar"].axes]
            for region in varstore.VarRegionList.Region:
                add({tag: (ax.StartCoord, ax.PeakCoord, ax.EndCoord)
                     for tag, ax in zip(tags, region.VarRegionAxis)})
    return list(supports.values())


def order_supports(supports):
    """Topological order: a support S must come after every S' that
    contributes at S's peak location, so peak diffs can be solved by forward
    substitution. Cyclic dependencies (shared peaks with differing
    intermediate regions) cannot be sampled this way and are rejected."""
    order = []
    remaining = list(supports)
    while remaining:
        ready = [s for s in remaining
                 if all(support_scalar(support_peaks(s), other) == 0.0 for other in remaining if other is not s)]
        if not ready:
            raise RuntimeError("cyclic variation supports: intermediate regions with shared peaks are not supported")
        ready.sort(key=lambda s: sorted(s.items()))
        pick = ready[0]
        order.append(pick)
        remaining.remove(pick)
    return order


def normalized_instance(tt, location):
    """Static instance at a post-avar normalized location. fvar is rewritten
    to the normalized range and avar removed so the instancer pins design-space
    coordinates directly."""
    c = copy.deepcopy(tt)
    if "avar" in c:
        del c["avar"]
    tags = [a.axisTag for a in c["fvar"].axes]
    for a in c["fvar"].axes:
        a.minValue, a.defaultValue, a.maxValue = -1.0, 0.0, 1.0
    limits = {tag: float(location.get(tag, 0.0)) for tag in tags}
    instantiateVariableFont(c, limits, inplace=True, optimize=False)
    return c


def build_deltas(source, glyphs):
    """Recover per-support point/advance deltas for every glyph.

    At support S's peak location the outline diff against the default equals
    sum of scalar(S', loc_S) * delta(S') over all supports. Processing supports
    in topological order and subtracting the already-known contributions
    isolates delta(S). Works for composite glyphs because outlines are
    extracted decomposed, and for any variable flavor the instancer supports.
    """
    supports = order_supports(variation_supports(source.tt))
    if not supports:
        return supports
    solved = {}  # (support_index, name) -> (adv_delta, [(dx, dy)...])
    for si, support in enumerate(supports):
        inst = normalized_instance(source.tt, support_peaks(support))
        gs = inst.getGlyphSet()
        for glyph in glyphs:
            contours, _ = extract_outline(gs, glyph.name)
            points = [p for c in contours for p in c]
            if len(points) != len(glyph.points) or any(a[2] != b[2] for a, b in zip(points, glyph.points)):
                raise RuntimeError(f"variation structure mismatch for {glyph.name} at support {support}")
            adv_delta = float(inst["hmtx"][glyph.name][0] - glyph.advance)
            deltas = [(float(x - x0), float(y - y0)) for (x, y, _), (x0, y0, _) in zip(points, glyph.points)]
            for sj in range(si):
                scalar = support_scalar(support_peaks(support), supports[sj])
                if scalar == 0.0:
                    continue
                prev = solved.get((sj, glyph.name))
                if prev is None:
                    continue
                adv_delta -= scalar * prev[0]
                deltas = [(dx - scalar * pdx, dy - scalar * pdy) for (dx, dy), (pdx, pdy) in zip(deltas, prev[1])]
            adv_r = round(adv_delta)
            deltas_r = [(round(dx), round(dy)) for dx, dy in deltas]
            if adv_r or any(dx or dy for dx, dy in deltas_r):
                solved[(si, glyph.name)] = (adv_r, deltas_r)
                glyph.delta_sets.append((si, adv_r, deltas_r))
    return supports


def build_kerning(source, glyphs_by_cp):
    """Returns (records, matrix_flat, n1, n2) in font units."""
    class1_defs, class2_defs, matrix, exceptions = source.kerning()

    for glyph in glyphs_by_cp.values():
        name = source.cmap.get(glyph.codepoint)
        if name is None:
            continue
        glyph.kern_left = class1_defs.get(name, 0)
        glyph.kern_right = class2_defs.get(name, 0)

    n1 = len(matrix) - 1
    n2 = len(matrix[0]) - 1 if matrix else 0
    matrix_flat = [clamp16(matrix[c1][c2]) for c1 in range(n1 + 1) for c2 in range(n2 + 1)]

    # Each codepoint maps to exactly one glyph name in the cmap, so (cp, cp)
    # keys are unique once expanded; sorting makes the table binary-searchable.
    records = []
    for (left_name, right_name), units in sorted(exceptions.items()):
        value = clamp16(units)
        if not value:
            continue
        for left_cp in sorted(source.name_to_cps.get(left_name, ())):
            if left_cp not in glyphs_by_cp:
                continue
            for right_cp in sorted(source.name_to_cps.get(right_name, ())):
                if right_cp not in glyphs_by_cp:
                    continue
                records.append((left_cp, right_cp, value))
    records.sort(key=lambda r: (r[0], r[1]))
    return records, matrix_flat, n1, n2


def pack_deltas(glyphs, supports, axes):
    """Delta stream: sets in glyph order. Each set is advance_delta i16,
    axis_mask u8, reserved u8, one (lower, peak, upper) F2Dot14 triple per
    participating axis, then dense (dx, dy) i16 pairs for every outline point."""
    stream = bytearray()
    count = 0
    for glyph in glyphs:
        for si, adv_delta, deltas in glyph.delta_sets:
            support = supports[si]
            mask = 0
            for ai, (tag, _, _, _, _) in enumerate(axes):
                if tag in support:
                    mask |= 1 << ai
            stream += struct.pack("<hBB", clamp16(adv_delta), mask, 0)
            for ai, (tag, _, _, _, _) in enumerate(axes):
                if tag in support:
                    lo, pk, hi = support[tag]
                    stream += struct.pack("<hhh", f2dot14(lo), f2dot14(pk), f2dot14(hi))
            for dx, dy in deltas:
                stream += struct.pack("<hh", clamp16(dx), clamp16(dy))
            count += 1
    return bytes(stream), count


def write_uof(path, source, glyphs, kern_records, matrix_flat, n1, n2, flags, fallback_index, supports):
    contour_table = []
    point_stream = []
    glyph_records = []
    for glyph in glyphs:
        glyph.contour_start = len(contour_table)
        glyph.point_start = len(point_stream)
        contour_table.extend(glyph.contour_counts)
        point_stream.extend(glyph.points)
        glyph_records.append(
            (glyph.codepoint, glyph.advance, glyph.x_min, glyph.y_min, glyph.x_max, glyph.y_max,
             glyph.contour_start, len(glyph.contour_counts), glyph.point_start, len(glyph.points),
             glyph.kern_left, glyph.kern_right, len(glyph.delta_sets))
        )

    delta_stream, delta_count = pack_deltas(glyphs, supports, source.axes)

    axis_stream = bytearray()
    for tag, vmin, vdef, vmax, segs in source.axes:
        tag_bytes = tag.encode("ascii")
        axis_stream += struct.pack(AXIS_FORMAT, int.from_bytes(tag_bytes, "little"),
                                   fixed16(vmin), fixed16(vdef), fixed16(vmax), len(segs))
        for f, t in segs:
            axis_stream += struct.pack("<hh", f2dot14(f), f2dot14(t))

    glyph_offset = HEADER_SIZE
    kerning_offset = glyph_offset + len(glyph_records) * GLYPH_SIZE
    matrix_offset = kerning_offset + len(kern_records) * KERN_SIZE
    contour_offset = matrix_offset + len(matrix_flat) * 2
    point_offset = contour_offset + len(contour_table) * 2
    axis_offset = point_offset + len(point_stream) * POINT_SIZE
    delta_offset = axis_offset + len(axis_stream)

    header = struct.pack(
        HEADER_FORMAT, MAGIC, VERSION, flags, source.upem, source.ascender, source.descender, source.line_gap,
        len(glyph_records), len(kern_records), n1, n2, fallback_index, len(source.axes), delta_count,
        glyph_offset, kerning_offset, matrix_offset, contour_offset, point_offset, axis_offset, delta_offset,
    )
    with open(path, "wb") as handle:
        handle.write(header)
        for rec in glyph_records:
            handle.write(struct.pack(GLYPH_FORMAT, *rec))
        for rec in kern_records:
            handle.write(struct.pack(KERN_FORMAT, *rec))
        for value in matrix_flat:
            handle.write(struct.pack("<h", value))
        for count in contour_table:
            handle.write(struct.pack("<H", count))
        for x, y, on in point_stream:
            handle.write(struct.pack(POINT_FORMAT, x, y, on))
        handle.write(axis_stream)
        handle.write(delta_stream)


def validate_output(path, expected_glyphs):
    data = open(path, "rb").read()
    (magic, version, flags, upem, ascent, descent, line_gap, glyph_count, kern_count, c1, c2, fallback_index,
     axis_count, delta_count, glyph_off, kern_off, matrix_off, contour_off, point_off, axis_off,
     delta_off) = struct.unpack_from(HEADER_FORMAT, data, 0)
    if magic != MAGIC or version != VERSION:
        raise ValueError("bad magic/version")
    if upem == 0 or ascent <= 0:
        raise ValueError("bad metrics")
    if glyph_count != expected_glyphs or glyph_count == 0:
        raise ValueError("glyph count mismatch")
    if fallback_index >= glyph_count:
        raise ValueError("fallback index out of range")
    if axis_count > MAX_AXES:
        raise ValueError("too many axes")
    if glyph_off != HEADER_SIZE:
        raise ValueError("glyph offset mismatch")
    if kern_off != glyph_off + glyph_count * GLYPH_SIZE:
        raise ValueError("kerning offset mismatch")
    if matrix_off != kern_off + kern_count * KERN_SIZE:
        raise ValueError("matrix offset mismatch")
    if contour_off != matrix_off + (c1 + 1) * (c2 + 1) * 2:
        raise ValueError("contour offset mismatch")

    contour_total = 0
    point_total = 0
    prev_cp = 0
    glyph_meta = []
    for i in range(glyph_count):
        (cp, adv, x0, y0, x1, y1, cs, cc, ps, pc, kl, kr, dc) = struct.unpack_from(
            GLYPH_FORMAT, data, glyph_off + i * GLYPH_SIZE)
        if i > 0 and cp <= prev_cp:
            raise ValueError("glyph table not sorted by codepoint")
        prev_cp = cp
        if adv < 0:
            raise ValueError(f"U+{cp:04X}: negative advance")
        if x0 > x1 or y0 > y1:
            raise ValueError(f"U+{cp:04X}: inverted bbox")
        if kl > c1 or kr > c2:
            raise ValueError(f"U+{cp:04X}: kern class exceeds matrix dims")
        if cc == 0 and pc != 0:
            raise ValueError(f"U+{cp:04X}: points without contours")
        contour_total = max(contour_total, cs + cc)
        point_total = max(point_total, ps + pc)
        glyph_meta.append((cs, cc, ps, pc, dc))

    if point_off != contour_off + contour_total * 2:
        raise ValueError("point offset mismatch")
    if axis_off != point_off + point_total * POINT_SIZE:
        raise ValueError("axis offset mismatch")

    # Contour counts must sum to each glyph's point count, and every contour
    # must follow the cubic pattern (on-curve ends, off-curve control pairs).
    contours = struct.unpack_from(f"<{contour_total}H", data, contour_off) if contour_total else ()
    for i, (cs, cc, ps, pc, _) in enumerate(glyph_meta):
        if sum(contours[cs : cs + cc]) != pc:
            raise ValueError(f"glyph {i}: contour counts do not sum to point count")
        pos = ps
        for n in contours[cs : cs + cc]:
            if n < 3:
                raise ValueError(f"glyph {i}: degenerate contour")
            flags = [data[point_off + (pos + j) * POINT_SIZE + 4] & 1 for j in range(n)]
            if not flags[0] or not flags[-1]:
                raise ValueError(f"glyph {i}: contour must start and end on-curve")
            j = 1
            while j < n:
                if flags[j]:
                    j += 1
                else:
                    if j + 2 >= n or flags[j + 1] or not flags[j + 2]:
                        raise ValueError(f"glyph {i}: invalid cubic pattern")
                    j += 3
            pos += n

    # Axis section: fixed record plus avar segment pairs.
    apos = axis_off
    for _ in range(axis_count):
        if apos + struct.calcsize(AXIS_FORMAT) > delta_off:
            raise ValueError("axis record overflows section")
        _, vmin, vdef, vmax, nseg = struct.unpack_from(AXIS_FORMAT, data, apos)
        if not (vmin <= vdef <= vmax):
            raise ValueError("axis range invalid")
        apos += struct.calcsize(AXIS_FORMAT) + nseg * 4
    if apos != delta_off:
        raise ValueError("axis section size mismatch")

    # Delta stream: walk every set, check sizes against owning glyph points.
    dpos = delta_off
    sets_seen = 0
    for cs, cc, ps, pc, dc in glyph_meta:
        for _ in range(dc):
            if dpos + 4 > len(data):
                raise ValueError("delta set header overflows file")
            _, mask, _ = struct.unpack_from("<hBB", data, dpos)
            dpos += 4
            naxes = bin(mask).count("1")
            if mask >> axis_count:
                raise ValueError("delta mask exceeds axis count")
            dpos += naxes * 6 + pc * 4
            sets_seen += 1
    if dpos != len(data):
        raise ValueError("delta stream size mismatch")
    if sets_seen != delta_count:
        raise ValueError("delta count mismatch")

    prev_key = None
    for i in range(kern_count):
        left, right, _ = struct.unpack_from(KERN_FORMAT, data, kern_off + i * KERN_SIZE)
        key = (left, right)
        if prev_key is not None and key <= prev_key:
            raise ValueError("kerning table not sorted/unique")
        prev_key = key
    return glyph_count, kern_count, contour_total, point_total, sets_seen


def convert_one(font_path, output_path, charset, fallback, verbose):
    if not os.path.exists(font_path):
        print(f"font not found: {font_path}", file=sys.stderr)
        return 1
    if len(fallback) != 1:
        print("fallback must be a single character", file=sys.stderr)
        return 1

    blocks = UI_BLOCKS if charset == "ui" else MONO_BLOCKS
    flags = FLAG_MONO if charset == "mono" else 0

    source = FontSource(font_path)
    charset_cps = [cp for cp in blocks_to_codepoints(blocks) if cp in source.cmap]
    fallback_cp = ord(fallback)
    if fallback_cp not in charset_cps:
        charset_cps.append(fallback_cp)
        charset_cps.sort()

    glyphs = []
    for cp in charset_cps:
        name = source.cmap.get(cp)
        if name is None:
            continue
        glyphs.append(OutlineGlyph(cp, name, source))
    if not glyphs:
        print("no glyphs found", file=sys.stderr)
        return 1
    glyphs.sort(key=lambda g: g.codepoint)
    if fallback_cp not in {g.codepoint for g in glyphs}:
        print("fallback glyph missing from font", file=sys.stderr)
        return 1

    supports = build_deltas(source, glyphs)

    glyphs_by_cp = {g.codepoint: g for g in glyphs}
    kern_records, matrix_flat, n1, n2 = build_kerning(source, glyphs_by_cp)
    fallback_index = [g.codepoint for g in glyphs].index(fallback_cp)

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    write_uof(output_path, source, glyphs, kern_records, matrix_flat, n1, n2, flags, fallback_index, supports)
    count_g, count_k, contours, points, deltas = validate_output(output_path, len(glyphs))
    if verbose:
        size = os.path.getsize(output_path)
        axes = ",".join(a[0] for a in source.axes) or "none"
        print(
            f"wrote {output_path}: glyphs={count_g} contours={contours} points={points} "
            f"axes=[{axes}] supports={len(supports)} delta_sets={deltas} "
            f"kern_pairs={count_k} matrix={n1}x{n2} upem={source.upem} "
            f"asc={source.ascender} desc={source.descender} gap={source.line_gap} bytes={size}"
        )
    return 0


def build_all(args):
    root = os.path.abspath(args.output_root)
    for prefix, font_name, charset in FAMILIES:
        font_path = os.path.join(FONT_SRC_DIR, font_name)
        output = os.path.join(root, f"{prefix}.uof")
        status = convert_one(font_path, output, charset, args.fallback, True)
        if status != 0:
            return status
    return 0


def main():
    parser = argparse.ArgumentParser(description="Convert TTF/OTF fonts into scalable uniOS .uof v3 outline fonts")
    parser.add_argument("--font", help="Input TTF/OTF font file (static or variable)")
    parser.add_argument("--output", help="Output .uof file")
    parser.add_argument("--charset", default="ui", choices=["ui", "mono"], help="Character preset")
    parser.add_argument("--fallback", default=FALLBACK_CHAR, help="Fallback glyph character")
    parser.add_argument("--all", action="store_true", help="Regenerate every family (one file each)")
    parser.add_argument("--output-root", default=DEFAULT_OUTPUT_ROOT, help=f"Output dir for --all (default {DEFAULT_OUTPUT_ROOT})")
    parser.add_argument("--verbose", action="store_true", help="Print glyph/outline stats")
    args = parser.parse_args()

    if args.all:
        return build_all(args)
    if not args.font or not args.output:
        parser.error("--font and --output are required (or use --all)")
    return convert_one(args.font, args.output, args.charset, args.fallback, args.verbose)


if __name__ == "__main__":
    raise SystemExit(main())
