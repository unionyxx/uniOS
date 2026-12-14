#include "media_audio.h"

#include "log.h"
#include "unistd.h"

// Canonical WAV prologue: a 12-byte RIFF descriptor, then the chunk list.
// The smallest header this parser accepts is 12 + 8 (fmt chunk header) + 16
// (fmt body) = 36 bytes; the data chunk is located by the walk below.
#define WAV_RIFF_BYTES 12
#define WAV_FMT_BODY_BYTES 16
#define WAV_PROBE_MIN (WAV_RIFF_BYTES + 8 + WAV_FMT_BODY_BYTES)

static uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static bool magic_is(const uint8_t *p, const char magic[4])
{
    return p[0] == (uint8_t)magic[0] && p[1] == (uint8_t)magic[1] && p[2] == (uint8_t)magic[2] &&
           p[3] == (uint8_t)magic[3];
}

bool media_audio_probe(const void *data, size_t size, uint64_t file_size, struct media_audio_info *out)
{
    const uint8_t *p = (const uint8_t *)data;

    if (size < WAV_PROBE_MIN) {
        LOG_ERROR("media_audio", "size: buffer holds %llu bytes, the parser must read %u", (unsigned long long)size,
                  WAV_PROBE_MIN);
        return false;
    }

    if (!magic_is(p, "RIFF")) {
        LOG_ERROR("media_audio", "riff: magic %02x%02x%02x%02x is not RIFF", p[0], p[1], p[2], p[3]);
        return false;
    }
    if (!magic_is(p + 8, "WAVE")) {
        LOG_ERROR("media_audio", "wave: magic %02x%02x%02x%02x is not WAVE", p[8], p[9], p[10], p[11]);
        return false;
    }

    // Walk the RIFF chunk list instead of assuming fmt sits at offset 12:
    // real writers pad with JUNK/LIST chunks before fmt, and data need not
    // follow fmt immediately. Reads stay inside the header window; chunk
    // sizes are attacker-controlled, so every step is bounds-checked.
    bool have_fmt = false;
    bool have_data = false;
    uint16_t audio_format = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    uint64_t data_start = 0;
    uint64_t data_size = 0;
    uint64_t off = WAV_RIFF_BYTES;
    while (off + 8 <= size) {
        const uint8_t *ch = p + off;
        const uint32_t csz = rd_u32le(ch + 4);
        if (magic_is(ch, "fmt ")) {
            if (csz < WAV_FMT_BODY_BYTES || off + 8 + WAV_FMT_BODY_BYTES > size) {
                LOG_ERROR("media_audio", "fmt: chunk holds %u bytes, the parser must read %u", csz, WAV_FMT_BODY_BYTES);
                return false;
            }
            audio_format = rd_u16le(ch + 8);
            channels = rd_u16le(ch + 10);
            sample_rate = rd_u32le(ch + 12);
            bits_per_sample = rd_u16le(ch + 22);
            have_fmt = true;
        } else if (magic_is(ch, "data")) {
            data_start = off + 8;
            data_size = csz;
            have_data = true;
            break; // the payload runs past the window; nothing after it matters
        }
        // Chunks are word-aligned: an odd size carries one pad byte.
        off += 8 + (uint64_t)csz + (csz & 1);
    }
    if (!have_fmt) {
        LOG_ERROR("media_audio", "fmt: no fmt chunk in the %llu-byte header window", (unsigned long long)size);
        return false;
    }
    if (!have_data) {
        LOG_ERROR("media_audio", "data: no data chunk in the %llu-byte header window", (unsigned long long)size);
        return false;
    }

    if (audio_format != 1) {
        LOG_ERROR("media_audio", "audio_format: %u is not PCM", audio_format);
        return false;
    }
    if (channels < 1 || channels > 2) {
        LOG_ERROR("media_audio", "channels: %u is not mono or stereo", channels);
        return false;
    }
    if (sample_rate < 8000 || sample_rate > 48000) {
        LOG_ERROR("media_audio", "sample_rate: %u is outside 8000-48000 Hz", sample_rate);
        return false;
    }
    if (bits_per_sample != 16) {
        LOG_ERROR("media_audio", "bits_per_sample: %u is not 16", bits_per_sample);
        return false;
    }

    // data_size is attacker-controlled and the payload is not part of the
    // header window, so the bounds check runs against the file size.
    if (data_start + data_size > file_size) {
        LOG_ERROR("media_audio", "data_size: %llu payload bytes at offset %llu run past the %llu-byte file",
                  (unsigned long long)data_size, (unsigned long long)data_start, (unsigned long long)file_size);
        return false;
    }

    out->sample_rate = sample_rate;
    out->channels = channels;
    out->bits_per_sample = bits_per_sample;
    out->data_start = data_start;
    out->data_size = data_size;
    return true;
}

uint64_t media_audio_align_to_frame(const struct media_audio_info *info, uint64_t rel_bytes)
{
    const uint64_t frame = (uint64_t)info->channels * (info->bits_per_sample / 8);
    if (frame == 0)
        return rel_bytes;
    return rel_bytes - rel_bytes % frame;
}

int64_t media_audio_queue_payload(const struct media_audio_info *info, const uint8_t *payload)
{
    uint64_t left = media_audio_align_to_frame(info, info->data_size);
    uint64_t queued = 0;
    while (left > 0) {
        uint32_t chunk = left > 0x100000u ? 0x100000u : (uint32_t)left;
        int64_t written = sound_write(payload + queued, chunk);
        if (written < 0)
            return written;
        queued += (uint64_t)written;
        left -= (uint64_t)written;
    }
    return (int64_t)queued;
}
