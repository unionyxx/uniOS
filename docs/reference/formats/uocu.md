# UOCU Cursor Format

UOCU is the uniOS runtime cursor package format. It stores cursor images with role and hotspot metadata.

## Identity

- Extension: `.uocu`
- Magic: `0x55434F55` (`UOCU`, little-endian)
- Byte order: little-endian
- Runtime pixel format: BGRA8888
- Origin: top-left

## Header

```c
#define UOCU_MAGIC 0x55434F55u // "UOCU", little-endian

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t entry_count;
    uint32_t directory_offset;
    uint32_t directory_size;
    uint32_t metadata_offset;
    uint32_t metadata_size;
} UocuHeader;
```

## Directory Entry

```c
typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t scale;
    uint16_t variant;
    uint16_t cursor_role;
    uint16_t codec;
    uint16_t hotspot_x;
    uint16_t hotspot_y;
    uint32_t frame_duration_ms;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t decoded_size;
    uint32_t checksum;
} UocuEntry;
```

- `cursor_role`: 0-11 (arrow through not-allowed, including text, busy, drag, resize, zoom roles).
- `variant`: 0-4 (default, dark, light, high contrast, large).
- `codec`: QOI = 1, RAW = 3.
- `frame_duration_ms` supports animated cursors.

## Runtime Use

The GUI image loader selects a cursor entry by role, display scale, and variant; the entry provides both image data and hotspot coordinates. The window manager caches cursor assets per kind (arrow, move, resize variants) across the size ladder 16/20/24/32/40/48/64 and uses a hardware cursor when the display backend supports page flips, otherwise a software cursor.

Cursor files are staged under:

```text
/usr/share/cursors/
```

## Generation

Cursor source SVG files and metadata live under `cursors/`, one directory per cursor. Each SVG uses a 256×256 `viewBox` and two colors: `#000000` for the base and `#FFFFFF` for the outline. Hotspots in `metadata.json` are in 24 px grid units and scale with the rendered size.

Shadows are ordinary SVG drop-shadow filters (the `feOffset`/`feGaussianBlur`/`feColorMatrix` chain Figma exports, or `feDropShadow`). Neither QtSvg nor CairoSVG renders filters, so `cursor_rasterize.py` rasterizes each shadow's source shape, blurs and offsets it, and composites it behind its layer in paint order. Any other filter is rejected.

```sh
python3 tools/cursor_rasterize.py \
    --source-root cursors \
    --output-root rootfs/usr/share/cursors \
    --sizes 16 20 24 32 40 48 64
```

Generated binaries are committed; keep binaries and sources in sync in the same change.
