#include <drivers/video/font.h>
#include <drivers/video/framebuffer.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <libk/kstring.h>
#include <stddef.h>
#include <stdint.h>

// Pixel-exact reference blits straight from font8x16. The optimized renderer
// uses precomputed span/lane tables; these tests pin it to the naive result so
// a table or clipping regression cannot silently corrupt glyph output.

namespace {

constexpr uint32_t kSurfW = 64;
constexpr uint32_t kSurfH = 64;
constexpr size_t kSurfBytes = static_cast<size_t>(kSurfW) * kSurfH * sizeof(uint32_t);
constexpr uint32_t kBg = 0xFF203040;
constexpr uint32_t kFg = 0xFFE5C07B;

void fill_surface(uint32_t *buf, uint32_t color)
{
    for (uint32_t i = 0; i < kSurfW * kSurfH; i++)
        buf[i] = color;
}

void ref_char_fg(uint32_t *buf, int32_t x, int32_t y, char c, uint32_t color)
{
    const uint8_t *glyph = font8x16[static_cast<uint8_t>(c)];
    for (int row = 0; row < 16; row++) {
        int32_t py = y + row;
        if (py < 0 || py >= static_cast<int32_t>(kSurfH))
            continue;
        for (int col = 0; col < 8; col++) {
            int32_t px = x + col;
            if (px < 0 || px >= static_cast<int32_t>(kSurfW))
                continue;
            if (static_cast<unsigned>(glyph[row]) & (0x80u >> col))
                buf[static_cast<uint32_t>(py) * kSurfW + static_cast<uint32_t>(px)] = color;
        }
    }
}

void ref_char_fixed(uint32_t *buf, int32_t x, int32_t y, char c, uint32_t fg, uint32_t bg)
{
    const uint8_t *glyph = font8x16[static_cast<uint8_t>(c)];
    for (int row = 0; row < 16; row++) {
        int32_t py = y + row;
        if (py < 0 || py >= static_cast<int32_t>(kSurfH))
            continue;
        for (int col = 0; col < 8; col++) {
            int32_t px = x + col;
            if (px < 0 || px >= static_cast<int32_t>(kSurfW))
                continue;
            uint32_t color = (static_cast<unsigned>(glyph[row]) & (0x80u >> col)) ? fg : bg;
            buf[static_cast<uint32_t>(py) * kSurfW + static_cast<uint32_t>(px)] = color;
        }
    }
}

// Positions exercise the fully-in-bounds fast path plus every clipped edge.
const int32_t kPosX[] = {
    0,  10, 31, static_cast<int32_t>(kSurfW) - 8, static_cast<int32_t>(kSurfW) - 5, static_cast<int32_t>(kSurfW) - 2,
    -3, -7};
const int32_t kPosY[] = {0, 12, static_cast<int32_t>(kSurfH) - 16, static_cast<int32_t>(kSurfH) - 9, -5, -15};
const char kChars[] = {' ', 'A', '0', 'g', '@', '#', '|', '~', '.', '/', '\x7f', '\x80', '\xa5', '\xff', '\xaf'};

// Allocate the actual/expected pair, freeing both before any failure return so
// the KTEST_EXPECT early-exit cannot leak a half-allocated pair.
bool alloc_surfaces(uint32_t **actual, uint32_t **expected)
{
    *actual = static_cast<uint32_t *>(malloc(kSurfBytes));
    *expected = static_cast<uint32_t *>(malloc(kSurfBytes));
    if (!*actual || !*expected) {
        free(*actual);
        free(*expected);
        *actual = nullptr;
        *expected = nullptr;
        return false;
    }
    return true;
}

} // namespace

KTEST(framebuffer_char_fg_matches_reference)
{
    uint32_t *actual = nullptr;
    uint32_t *expected = nullptr;
    KTEST_EXPECT(alloc_surfaces(&actual, &expected));

    bool match = true;
    gfx_set_target_surface(actual, kSurfW, kSurfH);
    for (size_t ci = 0; ci < sizeof(kChars) && match; ci++) {
        for (size_t pi = 0; pi < sizeof(kPosX) / sizeof(kPosX[0]) && match; pi++) {
            for (size_t pj = 0; pj < sizeof(kPosY) / sizeof(kPosY[0]) && match; pj++) {
                fill_surface(actual, kBg);
                fill_surface(expected, kBg);
                gfx_draw_char_to_buffer(actual, kPosX[pi], kPosY[pj], kChars[ci], kFg);
                ref_char_fg(expected, kPosX[pi], kPosY[pj], kChars[ci], kFg);
                match = kstring::memcmp(actual, expected, kSurfBytes) == 0;
            }
        }
    }
    gfx_set_target_buffer(nullptr);
    free(actual);
    free(expected);
    KTEST_EXPECT(match);
}

KTEST(framebuffer_char_fixed_matches_reference)
{
    uint32_t *actual = nullptr;
    uint32_t *expected = nullptr;
    KTEST_EXPECT(alloc_surfaces(&actual, &expected));

    bool match = true;
    gfx_set_target_surface(actual, kSurfW, kSurfH);
    for (size_t ci = 0; ci < sizeof(kChars) && match; ci++) {
        for (size_t pi = 0; pi < sizeof(kPosX) / sizeof(kPosX[0]) && match; pi++) {
            for (size_t pj = 0; pj < sizeof(kPosY) / sizeof(kPosY[0]) && match; pj++) {
                fill_surface(actual, kBg);
                fill_surface(expected, kBg);
                gfx_draw_char_fixed(kPosX[pi], kPosY[pj], kChars[ci], kFg, kBg);
                ref_char_fixed(expected, kPosX[pi], kPosY[pj], kChars[ci], kFg, kBg);
                match = kstring::memcmp(actual, expected, kSurfBytes) == 0;
            }
        }
    }
    gfx_set_target_buffer(nullptr);
    free(actual);
    free(expected);
    KTEST_EXPECT(match);
}
