#!/usr/bin/env python3

import argparse
import copy
import io
import json
import math
import os
import re
import shutil
import struct
import xml.etree.ElementTree as ET
from pathlib import Path

from PIL import Image, ImageFilter, ImageOps

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

try:
    from PySide6.QtCore import QByteArray, QRectF
    from PySide6.QtGui import QGuiApplication, QImage, QPainter
    from PySide6.QtSvg import QSvgRenderer
except Exception:
    QByteArray = None
    QRectF = None
    QGuiApplication = None
    QImage = None
    QPainter = None
    QSvgRenderer = None

try:
    import cairosvg
except Exception:
    cairosvg = None


UOCU_MAGIC = 0x55434F55  # "UOCU", little-endian
UOCU_VERSION = 1
UOCU_CODEC_QOI = 1
UOCU_VARIANT_DEFAULT = 0
UOCU_ROLE_ARROW = 0
UOCU_ROLE_IBEAM = 1
UOCU_ROLE_HAND = 2
UOCU_ROLE_CROSSHAIR = 3
UOCU_ROLE_WAIT = 4
UOCU_ROLE_PROGRESS = 5
UOCU_ROLE_MOVE = 6
UOCU_ROLE_RESIZE_NS = 7
UOCU_ROLE_RESIZE_EW = 8
UOCU_ROLE_RESIZE_NESW = 9
UOCU_ROLE_RESIZE_NWSE = 10
UOCU_ROLE_NOT_ALLOWED = 11
QOI_END_MARKER = b"\x00\x00\x00\x00\x00\x00\x00\x01"

SVG_NS = "http://www.w3.org/2000/svg"
ET.register_namespace("", SVG_NS)

# Elements that never paint directly.
NON_RENDERING = frozenset(
    {"defs", "filter", "clipPath", "mask", "linearGradient", "radialGradient", "pattern", "style", "title", "desc",
     "metadata", "symbol", "marker"}
)
# Filter primitives that fit the drop-shadow model (anything else is rejected instead of ignored).
SHADOW_PRIMITIVES = frozenset({"feFlood", "feColorMatrix", "feOffset", "feGaussianBlur", "feComposite", "feBlend",
                               "feDropShadow"})
# Drop shadows are rasterized once per source at canvas resolution and resampled for each cursor size.
SHADOW_RESOLUTION = 256


_qt_app = None


ROLE_BY_CURSOR_DIR = {
    "all-scroll": UOCU_ROLE_MOVE,
    "cell": UOCU_ROLE_CROSSHAIR,
    "copy": UOCU_ROLE_HAND,
    "crosshair": UOCU_ROLE_CROSSHAIR,
    "default": UOCU_ROLE_ARROW,
    "ew-resize": UOCU_ROLE_RESIZE_EW,
    "grab": UOCU_ROLE_HAND,
    "grabbing": UOCU_ROLE_HAND,
    "move": UOCU_ROLE_MOVE,
    "nesw-resize": UOCU_ROLE_RESIZE_NESW,
    "no-drop": UOCU_ROLE_NOT_ALLOWED,
    "not-allowed": UOCU_ROLE_NOT_ALLOWED,
    "ns-resize": UOCU_ROLE_RESIZE_NS,
    "nwse-resize": UOCU_ROLE_RESIZE_NWSE,
    "pointer": UOCU_ROLE_HAND,
    "progress": UOCU_ROLE_PROGRESS,
    "text": UOCU_ROLE_IBEAM,
    "vertical-text": UOCU_ROLE_IBEAM,
    "wait": UOCU_ROLE_WAIT,
}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Render SVG cursor sources into UOCU cursor packages.")
    parser.add_argument("--source-root", required=True, help="Directory containing cursor source folders.")
    parser.add_argument("--output-root", required=True, help="Directory to place generated .uocu cursor packages.")
    parser.add_argument("--sizes", required=True, nargs="+", type=int, help="Square cursor sizes to render.")
    return parser.parse_args()


def load_metadata(path: Path) -> list[dict]:
    with path.open("r", encoding="utf-8") as handle:
        data = json.load(handle)
    if not isinstance(data, list):
        raise ValueError(f"{path} must contain a JSON array")
    return data


def qimage_to_pillow_rgba(image: "QImage") -> Image.Image:
    image = image.convertToFormat(QImage.Format_RGBA8888)
    width = image.width()
    height = image.height()
    bytes_per_line = image.bytesPerLine()
    expected_stride = width * 4

    bits = image.constBits()
    try:
        bits.setsize(image.sizeInBytes())  # PyQt compatibility
    except AttributeError:
        pass
    data = bytes(bits)

    if bytes_per_line == expected_stride:
        return Image.frombytes("RGBA", (width, height), data)

    rows = bytearray()
    for y in range(height):
        start = y * bytes_per_line
        rows.extend(data[start : start + expected_stride])
    return Image.frombytes("RGBA", (width, height), bytes(rows))


def rasterize_qt(svg_bytes: bytes, size: int) -> Image.Image:
    global _qt_app

    if _qt_app is None:
        _qt_app = QGuiApplication.instance() or QGuiApplication([])
    renderer = QSvgRenderer(QByteArray(svg_bytes))
    if not renderer.isValid():
        raise ValueError("Invalid SVG")

    image = QImage(size, size, QImage.Format_ARGB32)
    image.fill(0)
    painter = QPainter(image)
    renderer.render(painter, QRectF(0, 0, size, size))
    painter.end()

    return qimage_to_pillow_rgba(image)


def rasterize_cairo(svg_bytes: bytes, size: int) -> Image.Image:
    # Pass the SVG as bytes: cairosvg's url= handling is fragile with
    # non-URI paths (especially Windows drive letters).
    png_bytes = cairosvg.svg2png(bytestring=svg_bytes, output_width=size, output_height=size)
    return Image.open(io.BytesIO(png_bytes)).convert("RGBA")


def rasterize_svg(svg_bytes: bytes, size: int) -> Image.Image:
    if QSvgRenderer is not None and QImage is not None and QPainter is not None:
        return rasterize_qt(svg_bytes, size)
    if cairosvg is None:
        raise RuntimeError("No SVG renderer is available. Install PySide6 QtSvg or CairoSVG with native Cairo.")
    return rasterize_cairo(svg_bytes, size)


def local_name(tag: str) -> str:
    return tag.rsplit("}", 1)[-1]


def filter_reference(node: ET.Element) -> str:
    ref = node.get("filter")
    if ref is None and node.get("style"):
        match = re.search(r"(?:^|;)\s*filter\s*:\s*([^;]+)", node.get("style", ""))
        if match:
            ref = match.group(1)
    if not ref or ref.strip() == "none":
        return None
    match = re.fullmatch(r"url\(\s*#([^)\s]+)\s*\)", ref.strip())
    if not match:
        raise ValueError(f"Unsupported filter reference: {ref}")
    return match.group(1)


class DropShadow:
    def __init__(self, dx: float, dy: float, std_deviation: float, opacity: float, color: tuple[int, int, int]):
        self.dx = dx
        self.dy = dy
        self.std_deviation = std_deviation
        self.opacity = opacity
        self.color = color


def parse_shadow(filter_node: ET.Element, label: str) -> DropShadow:
    """Read the drop-shadow filters the sources use: Figma's export chain or a plain feDropShadow."""
    shadow = DropShadow(0.0, 0.0, 0.0, 1.0, (0, 0, 0))
    colorized = False
    for child in filter_node:
        name = local_name(child.tag)
        if name not in SHADOW_PRIMITIVES:
            raise ValueError(f"Unsupported filter primitive <{name}> in {label}")
        if name == "feOffset":
            shadow.dx = float(child.get("dx", 0))
            shadow.dy = float(child.get("dy", 0))
        elif name == "feGaussianBlur":
            shadow.std_deviation = float(child.get("stdDeviation", 0).split()[0])
        elif name == "feDropShadow":
            shadow.dx = float(child.get("dx", 2))
            shadow.dy = float(child.get("dy", 2))
            shadow.std_deviation = float(child.get("stdDeviation", 0))
            shadow.opacity = float(child.get("flood-opacity", 1))
            color = child.get("flood-color", "#000000").strip()
            if not re.fullmatch(r"#[0-9A-Fa-f]{6}", color):
                raise ValueError(f"Unsupported flood-color {color} in {label}")
            shadow.color = tuple(int(color[i : i + 2], 16) for i in (1, 3, 5))
            colorized = True
        elif name == "feColorMatrix" and child.get("type", "matrix") == "matrix" and child.get("in") != "SourceAlpha":
            values = [float(value) for value in child.get("values", "").split()]
            if len(values) == 20:
                # The color matrix at the end of the chain tints the blurred
                # alpha: its RGB offsets are the color, its alpha row the strength.
                shadow.opacity = values[18]
                shadow.color = tuple(round(value * 255) for value in (values[4], values[9], values[14]))
                colorized = True
    if not colorized:
        # Anything else (a plain blur, for instance) is not a shadow and would render wrong.
        raise ValueError(f"Unsupported filter #{filter_node.get('id')} in {label}: only drop shadows are supported")
    return shadow


class SvgArtwork:
    """An SVG split into paint-ordered layers so every drop shadow lands behind its own layer.

    Neither QtSvg nor CairoSVG renders SVG filters (CairoSVG even shifts the
    filtered element by the feOffset), so filtered elements are rasterized
    without the filter and their shadow is composited here.
    """

    def __init__(self, svg_bytes: bytes, label: str):
        try:
            self.root = ET.fromstring(svg_bytes)
        except ET.ParseError as error:
            raise ValueError(f"Invalid SVG: {label}: {error}") from error
        self.label = label
        self.view_box_width = self._view_box_width()
        self.defs: list[ET.Element] = []
        self.filters: dict[str, DropShadow] = {}
        # Paint-ordered (elements, ancestor groups, shadow) layers; the shadow is None for plain layers.
        self.layers = []
        self._shadows: dict[int, Image.Image] = {}

        for node in self.root.iter():
            name = local_name(node.tag)
            if name == "filter":
                self.filters[node.get("id")] = parse_shadow(node, label)
            elif name == "defs":
                self.defs.extend(child for child in node if local_name(child.tag) != "filter")
        self._walk(self.root, [])

    def _view_box_width(self) -> float:
        view_box = self.root.get("viewBox")
        if view_box:
            widths = [float(value) for value in re.split(r"[,\s]+", view_box.strip())]
            if len(widths) == 4 and widths[2] > 0:
                return widths[2]
        return float(self.root.get("width") or SHADOW_RESOLUTION)

    def _walk(self, container: ET.Element, ancestors: list[ET.Element]) -> None:
        run: list[ET.Element] = []

        def flush() -> None:
            if run:
                self.layers.append((list(run), ancestors, None))
                run.clear()

        for child in container:
            name = local_name(child.tag)
            if name in NON_RENDERING:
                continue
            reference = filter_reference(child)
            if reference is not None:
                flush()
                if reference not in self.filters:
                    raise ValueError(f"Missing filter #{reference} in {self.label}")
                self.layers.append(([child], ancestors, self.filters[reference]))
            elif any(filter_reference(node) for node in child.iter()):
                # A plain group holding a filtered descendant: split inside it.
                if child.get("opacity") or child.get("mask"):
                    raise ValueError(f"Filtered element inside an opaque or masked group in {self.label}")
                flush()
                self._walk(child, ancestors + [child])
            else:
                run.append(child)
        flush()

    def _document(self, elements: list[ET.Element], ancestors: list[ET.Element], strip_filter: bool) -> bytes:
        root = ET.Element(self.root.tag, self.root.attrib)
        if self.defs:
            prefix = self.root.tag.rsplit("}", 1)[0] + "}" if "}" in self.root.tag else ""
            defs = ET.SubElement(root, prefix + "defs")
            for node in self.defs:
                defs.append(copy.deepcopy(node))
        parent = root
        for group in ancestors:
            parent = ET.SubElement(parent, group.tag, group.attrib)
        for element in elements:
            clone = copy.deepcopy(element)
            if strip_filter:
                for node in clone.iter():
                    node.attrib.pop("filter", None)
                    if node.get("style"):
                        node.set("style", re.sub(r"(^|;)\s*filter\s*:[^;]*", "", node.get("style", "")).lstrip(";"))
            parent.append(clone)
        return ET.tostring(root, encoding="utf-8")

    def _shadow(self, index: int, shadow: DropShadow, document: bytes, size: int) -> Image.Image:
        if index not in self._shadows:
            scale = SHADOW_RESOLUTION / self.view_box_width
            mask = rasterize_svg(document, SHADOW_RESOLUTION).getchannel("A")
            pad = math.ceil(3 * shadow.std_deviation * scale)
            if pad:
                # Everything outside the canvas is transparent, not an edge pixel copy.
                mask = ImageOps.expand(mask, border=pad, fill=0)
            if shadow.std_deviation:
                mask = mask.filter(ImageFilter.GaussianBlur(shadow.std_deviation * scale))
            if pad:
                mask = mask.crop((pad, pad, pad + SHADOW_RESOLUTION, pad + SHADOW_RESOLUTION))
            shifted = Image.new("L", mask.size, 0)
            shifted.paste(mask, (round(shadow.dx * scale), round(shadow.dy * scale)))
            if shadow.opacity != 1:
                shifted = shifted.point(lambda value: min(255, round(value * shadow.opacity)))
            layer = Image.new("RGBA", mask.size, shadow.color + (0,))
            layer.putalpha(shifted)
            self._shadows[index] = layer
        return self._shadows[index].resize((size, size), Image.LANCZOS)

    def render(self, size: int) -> Image.Image:
        canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        for index, (elements, ancestors, shadow) in enumerate(self.layers):
            document = self._document(elements, ancestors, strip_filter=shadow is not None)
            if shadow is not None:
                canvas.alpha_composite(self._shadow(index, shadow, document, size))
            canvas.alpha_composite(rasterize_svg(document, size))
        return canvas


_artwork_cache: dict[Path, SvgArtwork] = {}


def render_svg(svg_path: Path, size: int) -> Image.Image:
    artwork = _artwork_cache.get(svg_path)
    if artwork is None:
        artwork = SvgArtwork(svg_path.read_bytes(), str(svg_path))
        _artwork_cache[svg_path] = artwork
    return artwork.render(size)


def resolve_svg_path(cursor_dir: Path, filename: str) -> Path:
    direct = cursor_dir / filename
    if direct.is_file():
        return direct

    alternate = cursor_dir / filename.replace("-", "_")
    if alternate.is_file():
        return alternate

    raise FileNotFoundError(f"Missing cursor SVG: {direct}")


def premultiply_rgba(image: Image.Image) -> Image.Image:
    image = image.convert("RGBA")
    pixels = bytearray(image.tobytes())
    for i in range(0, len(pixels), 4):
        alpha = pixels[i + 3]
        if alpha == 0:
            pixels[i] = 0
            pixels[i + 1] = 0
            pixels[i + 2] = 0
        elif alpha < 255:
            pixels[i] = (pixels[i] * alpha + 127) // 255
            pixels[i + 1] = (pixels[i + 1] * alpha + 127) // 255
            pixels[i + 2] = (pixels[i + 2] * alpha + 127) // 255
    return Image.frombytes("RGBA", image.size, bytes(pixels))


def qoi_hash(px: tuple[int, int, int, int]) -> int:
    r, g, b, a = px
    return (r * 3 + g * 5 + b * 7 + a * 11) % 64


def qoi_encode_rgba(image: Image.Image) -> bytes:
    image = image.convert("RGBA")
    width, height = image.size
    pixels = image.tobytes()
    out = bytearray()
    out.extend(b"qoif")
    out.extend(struct.pack(">II", width, height))
    out.extend(bytes((4, 0)))

    index = [(0, 0, 0, 0)] * 64
    pr = pg = pb = 0
    pa = 255
    run = 0

    for i in range(0, len(pixels), 4):
        r = pixels[i]
        g = pixels[i + 1]
        b = pixels[i + 2]
        a = pixels[i + 3]

        if r == pr and g == pg and b == pb and a == pa:
            run += 1
            if run == 62:
                out.append(0xC0 | (run - 1))
                run = 0
            continue

        if run:
            out.append(0xC0 | (run - 1))
            run = 0

        idx = qoi_hash((r, g, b, a))
        if index[idx] == (r, g, b, a):
            out.append(idx)
        else:
            index[idx] = (r, g, b, a)
            if a == pa:
                dr = r - pr
                dg = g - pg
                db = b - pb
                dr_dg = dr - dg
                db_dg = db - dg
                if -2 <= dr <= 1 and -2 <= dg <= 1 and -2 <= db <= 1:
                    out.append(0x40 | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2))
                elif -32 <= dg <= 31 and -8 <= dr_dg <= 7 and -8 <= db_dg <= 7:
                    out.append(0x80 | (dg + 32))
                    out.append(((dr_dg + 8) << 4) | (db_dg + 8))
                else:
                    out.extend((0xFE, r, g, b))
            else:
                out.extend((0xFF, r, g, b, a))

        pr, pg, pb, pa = r, g, b, a

    if run:
        out.append(0xC0 | (run - 1))

    out.extend(QOI_END_MARKER)
    return bytes(out)


def scaled_hotspot(value: int, size: int, nominal_size: int) -> int:
    if nominal_size <= 0:
        return value
    return max(0, min(size - 1, (value * size + nominal_size // 2) // nominal_size))


def write_uocu(path: Path, role: int, rendered_entries: list[dict], metadata: dict) -> None:
    header_size = 28
    entry_size = 36
    entry_count = len(rendered_entries)
    directory_offset = header_size
    directory_size = entry_count * entry_size
    data_offset = header_size + directory_size

    entries = bytearray()
    blobs = bytearray()
    for rendered in rendered_entries:
        data = rendered["data"]
        width = rendered["width"]
        height = rendered["height"]
        decoded_size = width * height * 4
        entries.extend(
            struct.pack(
                "<HHHHHHHHIIIII",
                width,
                height,
                100,
                UOCU_VARIANT_DEFAULT,
                role,
                UOCU_CODEC_QOI,
                rendered["hotspot_x"],
                rendered["hotspot_y"],
                rendered["frame_duration_ms"],
                data_offset,
                len(data),
                decoded_size,
                0,
            )
        )
        blobs.extend(data)
        data_offset += len(data)

    metadata_blob = json.dumps(metadata, separators=(",", ":"), sort_keys=True).encode("utf-8")
    metadata_offset = data_offset if metadata_blob else 0

    header = struct.pack(
        "<IHHIIIII",
        UOCU_MAGIC,
        UOCU_VERSION,
        0,
        entry_count,
        directory_offset,
        directory_size,
        metadata_offset,
        len(metadata_blob),
    )
    path.write_bytes(header + entries + blobs + metadata_blob)


def main() -> int:
    args = parse_args()
    source_root = Path(args.source_root)
    output_root = Path(args.output_root)
    sizes = sorted({size for size in args.sizes if size > 0})

    if not source_root.is_dir():
        raise SystemExit(f"Cursor source root not found: {source_root}")
    if not sizes:
        raise SystemExit("At least one positive cursor size is required")

    shutil.rmtree(output_root, ignore_errors=True)
    output_root.mkdir(parents=True, exist_ok=True)

    for cursor_dir in sorted(path for path in source_root.iterdir() if path.is_dir()):
        metadata_path = cursor_dir / "metadata.json"
        if not metadata_path.is_file():
            continue

        role = ROLE_BY_CURSOR_DIR.get(cursor_dir.name, UOCU_ROLE_ARROW)
        source_entries = load_metadata(metadata_path)
        rendered_entries: list[dict] = []
        for size in sizes:
            for source_entry in source_entries:
                filename = source_entry.get("filename")
                if not filename:
                    continue
                svg_path = resolve_svg_path(cursor_dir, filename)
                nominal_size = int(source_entry.get("nominal_size", 24))
                image = premultiply_rgba(render_svg(svg_path, size))
                rendered_entries.append(
                    {
                        "width": size,
                        "height": size,
                        "hotspot_x": scaled_hotspot(int(source_entry.get("hotspot_x", 0)), size, nominal_size),
                        "hotspot_y": scaled_hotspot(int(source_entry.get("hotspot_y", 0)), size, nominal_size),
                        "frame_duration_ms": int(source_entry.get("delay", 0)),
                        "data": qoi_encode_rgba(image),
                    }
                )

        package_metadata = {
            "name": cursor_dir.name,
            "role": role,
            "codec": "qoi",
            "variant": "default",
        }
        write_uocu(output_root / f"{cursor_dir.name}.uocu", role, rendered_entries, package_metadata)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
