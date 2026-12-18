#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../libmedia/media_image.h"
#include "gui.h"

static constexpr uint32_t UOWP_MAGIC = 0x50574F55u;
static constexpr uint16_t UOWP_VERSION = 1;
static constexpr uint16_t UOWP_CODEC_RAW = 4;
static constexpr uint16_t UOWP_COLOR_SPACE_SRGB = 1;
static constexpr uint16_t UOWP_TRANSFER_SDR = 1;
static constexpr uint32_t UOWP_MAX_DIRECTORY_BYTES = 64 * 1024;
static constexpr uint32_t UOWP_MAX_PREVIEW_BYTES = 16 * 1024 * 1024;

struct UowpHeader
{
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t entry_count;
    uint32_t directory_offset;
    uint32_t directory_size;
    uint32_t metadata_offset;
    uint32_t metadata_size;
};

struct UowpEntry
{
    uint32_t width;
    uint32_t height;
    uint16_t codec;
    uint16_t variant;
    uint16_t color_space;
    uint16_t transfer;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t preview_offset;
    uint32_t preview_size;
    uint32_t checksum;
};

static_assert(sizeof(UowpHeader) == 28);
static_assert(sizeof(UowpEntry) == 36);

static bool wallpaper_suffix_match(const char *name, const char *suffix)
{
    if (!name || !suffix)
        return false;
    const size_t name_len = strlen(name);
    const size_t suffix_len = strlen(suffix);
    if (name_len < suffix_len)
        return false;
    const char *tail = name + name_len - suffix_len;
    for (size_t i = 0; i < suffix_len; i++) {
        char c = tail[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != suffix[i])
            return false;
    }
    return true;
}

static bool wallpaper_is_uowp(const char *path)
{
    return wallpaper_suffix_match(path, ".uowp");
}

static bool wallpaper_read_exact(int fd, void *buffer, size_t size, off_t offset)
{
    uint8_t *out = static_cast<uint8_t *>(buffer);
    size_t done = 0;
    while (done < size) {
        const ssize_t amount = pread(fd, out + done, size - done, offset + static_cast<off_t>(done));
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount <= 0)
            return false;
        done += static_cast<size_t>(amount);
    }
    return true;
}

static bool wallpaper_range_valid(uint32_t offset, uint32_t size, uint64_t file_size)
{
    return offset <= file_size && static_cast<uint64_t>(offset) + size <= file_size;
}

static bool wallpaper_uowp_entry_supported(const UowpEntry &entry, uint64_t file_size)
{
    if (entry.width == 0 || entry.height == 0 || entry.codec != UOWP_CODEC_RAW ||
        entry.color_space != UOWP_COLOR_SPACE_SRGB || entry.transfer != UOWP_TRANSFER_SDR || entry.preview_size == 0 ||
        entry.preview_size > UOWP_MAX_PREVIEW_BYTES) {
        return false;
    }
    const uint64_t decoded_size = static_cast<uint64_t>(entry.width) * entry.height * 4u;
    return decoded_size == entry.data_size && wallpaper_range_valid(entry.data_offset, entry.data_size, file_size) &&
           wallpaper_range_valid(entry.preview_offset, entry.preview_size, file_size);
}

static const UowpEntry *wallpaper_select_uowp_variant(const UowpEntry *entries, uint32_t count, uint64_t file_size,
                                                      uint16_t variant, uint32_t target_width, uint32_t target_height)
{
    const UowpEntry *smallest_covering = nullptr;
    const UowpEntry *largest = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const UowpEntry &entry = entries[i];
        if (entry.variant != variant || !wallpaper_uowp_entry_supported(entry, file_size))
            continue;
        const uint64_t area = static_cast<uint64_t>(entry.width) * entry.height;
        if (!largest || area > static_cast<uint64_t>(largest->width) * largest->height)
            largest = &entry;
        if (entry.width >= target_width && entry.height >= target_height &&
            (!smallest_covering ||
             area < static_cast<uint64_t>(smallest_covering->width) * smallest_covering->height)) {
            smallest_covering = &entry;
        }
    }
    return smallest_covering ? smallest_covering : largest;
}

static const UowpEntry *wallpaper_select_uowp_entry(const UowpEntry *entries, uint32_t count, uint64_t file_size,
                                                    uint16_t preferred_variant, uint32_t target_width,
                                                    uint32_t target_height)
{
    if (const UowpEntry *entry =
            wallpaper_select_uowp_variant(entries, count, file_size, preferred_variant, target_width, target_height)) {
        return entry;
    }
    if (preferred_variant != GUI_UOWP_VARIANT_DEFAULT) {
        if (const UowpEntry *entry = wallpaper_select_uowp_variant(entries, count, file_size, GUI_UOWP_VARIANT_DEFAULT,
                                                                   target_width, target_height)) {
            return entry;
        }
    }

    const UowpEntry *smallest_covering = nullptr;
    const UowpEntry *largest = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const UowpEntry &entry = entries[i];
        if (!wallpaper_uowp_entry_supported(entry, file_size))
            continue;
        const uint64_t area = static_cast<uint64_t>(entry.width) * entry.height;
        if (!largest || area > static_cast<uint64_t>(largest->width) * largest->height)
            largest = &entry;
        if (entry.width >= target_width && entry.height >= target_height &&
            (!smallest_covering ||
             area < static_cast<uint64_t>(smallest_covering->width) * smallest_covering->height)) {
            smallest_covering = &entry;
        }
    }
    return smallest_covering ? smallest_covering : largest;
}

static bool wallpaper_surface_from_media(media_image &decoded, Surface *out)
{
    Surface image = gui_create_surface(static_cast<uint32_t>(decoded.width), static_cast<uint32_t>(decoded.height));
    if (!image.buffer)
        return false;
    const uint32_t stride = image.pitch / 4u;
    for (int32_t y = 0; y < decoded.height; ++y) {
        memcpy(image.buffer + static_cast<size_t>(y) * stride, decoded.pixels + static_cast<size_t>(y) * decoded.width,
               static_cast<size_t>(decoded.width) * sizeof(uint32_t));
    }
    *out = image;
    return true;
}

static bool wallpaper_load_uowp_preview(const char *path, uint16_t preferred_variant, uint32_t target_width,
                                        uint32_t target_height, Surface *out)
{
    // Small cards use the package's embedded PNG preview. In particular, do not
    // read tens of megabytes of raw desktop pixels on a blocking UI redraw.
    if (target_width == 0 || target_height == 0 || target_width > 512 || target_height > 512)
        return false;

    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    struct stat st = {};
    UowpHeader header = {};
    UowpEntry *entries = nullptr;
    const UowpEntry *entry = nullptr;
    uint8_t *preview = nullptr;
    media_image decoded = {};
    bool ok = false;

    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(header)) ||
        !wallpaper_read_exact(fd, &header, sizeof(header), 0) || header.magic != UOWP_MAGIC ||
        header.version != UOWP_VERSION || header.flags != 0 || header.entry_count == 0 ||
        header.directory_size != header.entry_count * sizeof(UowpEntry) ||
        header.directory_size > UOWP_MAX_DIRECTORY_BYTES || header.directory_offset < sizeof(header) ||
        !wallpaper_range_valid(header.directory_offset, header.directory_size, static_cast<uint64_t>(st.st_size)) ||
        !wallpaper_range_valid(header.metadata_offset, header.metadata_size, static_cast<uint64_t>(st.st_size))) {
        close(fd);
        return false;
    }

    entries = static_cast<UowpEntry *>(malloc(header.directory_size));
    if (!entries || !wallpaper_read_exact(fd, entries, header.directory_size, header.directory_offset))
        goto done;
    entry = wallpaper_select_uowp_entry(entries, header.entry_count, static_cast<uint64_t>(st.st_size),
                                        preferred_variant, target_width, target_height);
    if (!entry)
        goto done;
    preview = static_cast<uint8_t *>(malloc(entry->preview_size));
    if (!preview || !wallpaper_read_exact(fd, preview, entry->preview_size, entry->preview_offset))
        goto done;
    if (!media_image_decode(preview, entry->preview_size, &decoded))
        goto done;
    ok = wallpaper_surface_from_media(decoded, out);

done:
    media_image_free(&decoded);
    free(preview);
    free(entries);
    close(fd);
    return ok;
}

extern "C" {

bool gui_wallpaper_name_supported(const char *name)
{
    return wallpaper_is_uowp(name) || wallpaper_suffix_match(name, ".png") || wallpaper_suffix_match(name, ".jpg") ||
           wallpaper_suffix_match(name, ".jpeg") || wallpaper_suffix_match(name, ".bmp") ||
           wallpaper_suffix_match(name, ".gif") || wallpaper_suffix_match(name, ".qoi");
}

bool gui_load_wallpaper(const char *path, uint16_t preferred_variant, uint32_t target_width, uint32_t target_height,
                        uint32_t max_file_bytes, Surface *out)
{
    if (!path || !*path || !out)
        return false;
    memset(out, 0, sizeof(*out));

    if (max_file_bytes != 0) {
        struct stat st = {};
        if (stat(path, &st) != 0 || S_ISDIR(st.st_mode) || st.st_size <= 0 ||
            static_cast<uint64_t>(st.st_size) > max_file_bytes) {
            return false;
        }
    }

    if (wallpaper_is_uowp(path)) {
        if (wallpaper_load_uowp_preview(path, preferred_variant, target_width, target_height, out))
            return true;
        return gui_load_uowp(path, preferred_variant, target_width, target_height, out);
    }
    if (!gui_wallpaper_name_supported(path))
        return false;

    uint8_t *data = nullptr;
    uint32_t size = 0;
    if (!gui_load_file(path, &data, &size))
        return false;

    media_image decoded = {};
    const bool ok = media_image_decode(data, size, &decoded);
    free(data);
    if (!ok)
        return false;

    const bool surface_ok = wallpaper_surface_from_media(decoded, out);
    media_image_free(&decoded);
    return surface_ok;
}

} // extern "C"
