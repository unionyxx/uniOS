#include <drivers/sound/wav.h>
#include <kernel/debug.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/syscall.h>

bool wav_open(const char *filename, uint8_t **data, uint32_t *data_size, uint32_t *sample_rate, uint32_t *channels,
              uint8_t **buffer_out)
{
    struct stat st;
    if (vfs_stat(filename, &st) < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: failed to stat wav file", filename);
        return false;
    }

    if (st.st_size <= 0xFF) {
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: invalid or corrupted wav file", filename);
        return false;
    }

    int fd = vfs_open(filename, O_RDONLY);
    if (fd < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: vfs_open failed", filename);
        return false;
    }

    uint8_t *file_data = (uint8_t *)malloc(st.st_size);
    if (!file_data) {
        vfs_close(fd);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: out of memory", filename);
        return false;
    }

    int64_t bytes_read = vfs_read(fd, file_data, st.st_size);
    vfs_close(fd);

    if (bytes_read < (int64_t)st.st_size) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: failed to read wav file", filename);
        return false;
    }

    // Ensure the RIFF descriptor and a minimal fmt chunk are present before
    // dereferencing them; a truncated header must not be read past the buffer.
    if (st.st_size < static_cast<off_t>(sizeof(WavRiffDescriptor) + sizeof(WavFmtChunk))) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: wav file too small for header", filename);
        return false;
    }

    WavRiffDescriptor *riff = (WavRiffDescriptor *)file_data;
    if (riff->riff[0] != 'R' || riff->riff[1] != 'I' || riff->riff[2] != 'F' || riff->riff[3] != 'F' ||
        riff->wave[0] != 'W' || riff->wave[1] != 'A' || riff->wave[2] != 'V' || riff->wave[3] != 'E') {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: invalid wav header", filename);
        return false;
    }

    // Walk the RIFF chunk list: writers pad with JUNK/LIST chunks before fmt,
    // so fmt must not be assumed at offset 12, and a byte scan for the data
    // magic could match inside another chunk's payload.
    WavFmtChunk *fmt_chunk = nullptr;
    uint64_t data_offset = 0;
    uint32_t payload_size = 0;
    uint64_t off = sizeof(WavRiffDescriptor);
    while (off + 8 <= (uint64_t)st.st_size) {
        const uint8_t *ch = file_data + off;
        const uint32_t csz =
            (uint32_t)ch[4] | ((uint32_t)ch[5] << 8u) | ((uint32_t)ch[6] << 16u) | ((uint32_t)ch[7] << 24u);
        if (ch[0] == 'f' && ch[1] == 'm' && ch[2] == 't' && ch[3] == ' ') {
            if (csz < 16 || off + 8 + 16 > (uint64_t)st.st_size) {
                free(file_data);
                KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: fmt chunk too small", filename);
                return false;
            }
            fmt_chunk = (WavFmtChunk *)ch;
        } else if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' && ch[3] == 'a') {
            data_offset = off + 8;
            payload_size = csz;
            break; // the payload runs to the end of the file
        }
        // Chunks are word-aligned: an odd size carries one pad byte.
        off += 8 + (uint64_t)csz + (csz & 1u);
    }
    if (!fmt_chunk) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: failed to find fmt chunk", filename);
        return false;
    }
    if (payload_size == 0) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: failed to find data chunk", filename);
        return false;
    }

    if (fmt_chunk->audio_format == 0 || fmt_chunk->samples == 0 || fmt_chunk->channels == 0) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: invalid wav data", filename);
        return false;
    }

    // Only PCM format supported
    if (fmt_chunk->audio_format != 1) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: non-pcm format is not supported", filename);
        return false;
    }

    // Only 16-bit is supported
    if (fmt_chunk->bits_per_sample != 16) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: only 16-bit data is supported", filename);
        return false;
    }

    // Clamp the data size to what actually exists in the file: the data_size
    // field is attacker/file-controlled, and a truncated file claiming a large
    // size would otherwise make the audio driver read past the buffer.
    if (data_offset >= (uint64_t)st.st_size) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: data chunk offset beyond end of file", filename);
        return false;
    }
    uint64_t available = (uint64_t)st.st_size - data_offset;
    uint32_t clamped_size = payload_size;
    if ((uint64_t)clamped_size > available)
        clamped_size = (uint32_t)available;
    if (clamped_size == 0) {
        free(file_data);
        KLOG(LogModule::Audio, LogLevel::Error, "wav: %s: no audio data present", filename);
        return false;
    }

    // Set output data.
    *data = file_data + data_offset;
    *data_size = clamped_size;
    *sample_rate = fmt_chunk->samples;
    *channels = fmt_chunk->channels;
    *buffer_out = file_data;

    return true;
}
