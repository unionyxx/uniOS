#include <drivers/sound/ac97/ac97.h>
#include <drivers/sound/hda/hda.h>
#include <drivers/sound/mp3.h>
#include <drivers/sound/sound.h>
#include <drivers/sound/wav.h>
#include <kernel/debug.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/spinlock.h>
#include <kernel/syscall.h>
#include <libk/kstring.h>
#include <uapi/sound.h>

static bool sound_available = false;

static bool ac97_available = false;
static bool hda_available = false;

static uint8_t preferred_sound_card = SOUND_HD_AUDIO;
static uint8_t used_sound_card = SOUND_NONE;

bool sound_is_initialized()
{
    return sound_available;
}

uint8_t sound_get_card_type()
{
    return used_sound_card;
}

bool sound_is_paused()
{
    return used_sound_card == SOUND_HD_AUDIO ? hda_is_paused() : ac97_is_paused();
}

bool sound_is_playing()
{
    return used_sound_card == SOUND_HD_AUDIO ? hda_is_playing() : ac97_is_playing();
}

void sound_init()
{
    // Initialize AC97 sound driver
    ac97_init();

    // Initialize HD Audio sound driver
    hda_init();

    // Which ones are ready? HD Audio is always preferred.
    ac97_available = ac97_is_initialized();
    hda_available = hda_is_initialized();

    // Is any sound card available?
    sound_available = ac97_available || hda_available;

    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Info, "no compatible device detected; playback disabled");
        return;
    }

    // Determine which sound card to use based on preferred one and available ones.
    if (preferred_sound_card == SOUND_AC97 && ac97_available) {
        used_sound_card = SOUND_AC97;
    } else if (preferred_sound_card == SOUND_HD_AUDIO && hda_available) {
        used_sound_card = SOUND_HD_AUDIO;
    } else {
        used_sound_card = hda_available ? SOUND_HD_AUDIO : SOUND_AC97;
    }

    sound_stream_ring_init();

    KLOG(LogModule::Audio, LogLevel::Info, "using %s", used_sound_card == SOUND_HD_AUDIO ? "Intel HD Audio" : "AC97");
}

void sound_reset()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_reset() : ac97_reset();
}

void sound_set_volume(uint8_t volume)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_set_volume(volume) : ac97_set_volume(volume);
}

uint8_t sound_get_volume()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return 0;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_get_volume() : ac97_get_volume();
}

void sound_set_channels(uint8_t channels)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_set_channels(channels) : ac97_set_channels(channels);
}

void sound_set_bits_per_sample(uint8_t bits_per_sample)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    if (used_sound_card == SOUND_HD_AUDIO) {
        return hda_set_bits_per_sample(bits_per_sample);
    }

    // AC97 DMAs 16-bit frames, period: asking for the native value is a
    // silent no-op, anything else is genuinely ignored.
    if (bits_per_sample != 16)
        KLOG(LogModule::Audio, LogLevel::Warn, "operation not supported by AC97");
}

void sound_set_sample_rate(uint32_t sample_rate)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_set_sample_rate(sample_rate)
                                             : ac97_set_sample_rate((uint16_t)sample_rate);
}

void sound_play_mp3_file(const char *filename)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    uint8_t *data_ptr;
    uint32_t data_size;
    uint32_t sample_rate;
    uint32_t channels;

    if (!mp3_open(filename, &data_ptr, &data_size, &sample_rate, &channels)) {
        KLOG(LogModule::Audio, LogLevel::Error, "failed to open mp3 file: %s", filename);
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "playing mp3: %s (%lu Hz, %d channels, %lu bytes)", filename, sample_rate,
         channels, data_size);

    sound_set_bits_per_sample(16);
    sound_set_channels((uint8_t)channels);
    sound_set_sample_rate(sample_rate);
    sound_play(data_ptr, data_size);
}

void sound_play_wav_file(const char *filename)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    uint8_t *data_ptr;
    uint32_t data_size;
    uint32_t sample_rate;
    uint32_t channels;
    uint8_t *buffer_ptr;

    if (!wav_open(filename, &data_ptr, &data_size, &sample_rate, &channels, &buffer_ptr)) {
        KLOG(LogModule::Audio, LogLevel::Error, "failed to open wav file: %s", filename);
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "playing wav: %s (%lu Hz, %d channels, %lu bytes)", filename, sample_rate,
         channels, data_size);

    sound_set_bits_per_sample(16);
    sound_set_channels((uint8_t)channels);
    sound_set_sample_rate(sample_rate);
    sound_play(buffer_ptr, data_size);
}

void sound_play_pcm_file(const char *filename)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    struct stat st;
    if (vfs_stat(filename, &st) < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "failed to stat pcm file: %s", filename);
        return;
    }

    int fd = vfs_open(filename, O_RDONLY);
    if (fd < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "failed to open pcm file: %s", filename);
        return;
    }

    uint8_t *data_ptr = (uint8_t *)malloc(st.st_size);
    if (!data_ptr) {
        vfs_close(fd);
        KLOG(LogModule::Audio, LogLevel::Error, "out of memory for pcm file");
        return;
    }

    int64_t bytes_read = vfs_read(fd, data_ptr, st.st_size);
    vfs_close(fd);

    if (bytes_read < (int64_t)st.st_size) {
        free(data_ptr);
        KLOG(LogModule::Audio, LogLevel::Error, "failed to read pcm file");
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "playing raw pcm: %s (%lu bytes)", filename, st.st_size);

    sound_set_bits_per_sample(16);
    sound_set_channels(2);
    sound_set_sample_rate(22050);
    sound_play(data_ptr, (uint32_t)st.st_size);
}

void sound_play(uint8_t *data, uint32_t size)
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_play(data, size) : ac97_play(data, size);
}

void sound_resume()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_resume() : ac97_resume();
}

void sound_pause()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_pause() : ac97_pause();
}

void sound_stop()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_stop() : ac97_stop();
}

// ---------------------------------------------------------------------------
// Streaming playback
//
// Userspace decodes audio and pushes PCM through SYS_SOUND_WRITE. The
// dispatcher buffers it in a kernel ring, starts DMA once a full card ring is
// queued, and feeds the card's BDL refills from the ring until the stream is
// ended or stopped. Writers block while the ring is full, so playback never
// requires holding a whole decoded file in memory.
// ---------------------------------------------------------------------------

namespace {

constexpr uint32_t STREAM_RING_SIZE = 2u * 1024u * 1024u;
// Both cards use 32 BDL entries of 32 KiB = 1 MiB. DMA only starts once the
// ring can pre-fill the whole card buffer, so playback never begins with
// silence padding.
constexpr uint32_t STREAM_START_THRESHOLD = 32u * 0x8000u;
constexpr uint32_t STREAM_MAX_WRITE = 4u * 1024u * 1024u;
// One locked copy span is bounded so a large write never holds the IRQ-off
// spinlock for a whole ring at once; the loop re-checks state between spans.
constexpr uint32_t STREAM_WRITE_SPAN = 64u * 1024u;

struct SoundStreamState
{
    Spinlock lock;
    WaitQueue space_wait;
    bool open;        // stream accepted writes
    bool ended;       // writer promised no more data; drain then auto-close
    bool dma_started; // card is clocking data out of the ring
    bool start_requested;
    // Transport pause latched while the card is not clocking our ring yet
    // (pre-fill window, transient underrun stop). sound_poll honors it
    // before starting DMA so a pause issued during buffering is not lost.
    bool pause_requested;
    uint8_t *ring; // allocated once at boot, kept for the system lifetime
    uint32_t read_pos;
    uint32_t write_pos;
    uint32_t count;
    uint32_t rate;
    uint8_t src_channels;        // format the writer supplies
    uint8_t dst_channels;        // what the card DMAs (AC97 upmixes mono to stereo)
    uint64_t played_card_bytes;  // consumed by the card, card-format bytes
    uint32_t last_driver_played; // driver counter at previous poll
    uint64_t owner_leader;       // leader_pid of the group that opened the stream
};

SoundStreamState g_stream = {SPINLOCK_INIT, {nullptr, nullptr}};

inline uint32_t stream_src_frame()
{
    return (uint32_t)g_stream.src_channels * 2u;
}

inline uint32_t stream_dst_frame()
{
    return (uint32_t)g_stream.dst_channels * 2u;
}

// Ring write of `len` already-formatted bytes from `src`. Lock held.
void stream_push_bytes(const uint8_t *src, uint32_t len)
{
    uint32_t tail = STREAM_RING_SIZE - g_stream.write_pos;
    uint32_t first = tail < len ? tail : len;
    kstring::memcpy(g_stream.ring + g_stream.write_pos, src, first);
    if (len > first)
        kstring::memcpy(g_stream.ring, src + first, len - first);
    g_stream.write_pos = (g_stream.write_pos + len) % STREAM_RING_SIZE;
    g_stream.count += len;
}

// BDL refill callback handed to the card drivers. Runs from sound_poll().
// Copies what the ring holds and pads the rest with silence. *drained is
// set only when the writer promised EOF and the ring is now empty: a short
// return on a live stream is a transient underrun, not the end, and the
// card must keep clocking (the silence gap counts as supplied playback).
uint32_t stream_refill(uint8_t *dst, uint32_t len, bool *drained)
{
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    uint32_t take = 0;
    bool end_of_source = false;
    if (g_stream.open && g_stream.ring) {
        take = g_stream.count < len ? g_stream.count : len;
        uint32_t tail = STREAM_RING_SIZE - g_stream.read_pos;
        uint32_t first = tail < take ? tail : take;
        kstring::memcpy(dst, g_stream.ring + g_stream.read_pos, first);
        if (take > first)
            kstring::memcpy(dst + first, g_stream.ring, take - first);
        g_stream.read_pos = (g_stream.read_pos + take) % STREAM_RING_SIZE;
        g_stream.count -= take;
        end_of_source = g_stream.ended && g_stream.count == 0;
    }
    spinlock_release_irqrestore(&g_stream.lock, flags);
    if (take < len)
        kstring::memset(dst + take, 0, len - take);
    if (drained)
        *drained = end_of_source;
    // Consuming data frees ring space; unblock writers.
    if (take > 0)
        scheduler_wake_all(&g_stream.space_wait);
    return take;
}

// Lock held. A stream only accepts writes from the group that opened it:
// a foreign open resets the stream, and the displaced writer must observe
// the loss instead of queueing its PCM into someone else's playback.
// Owner 0 is the kernel's own (ktest/legacy) stream.
bool stream_write_owner_ok()
{
    if (g_stream.owner_leader == 0)
        return true;
    Process *p = process_get_current();
    return p && p->leader_pid == g_stream.owner_leader;
}

// Lock held. Does not release.
void stream_reset_locked()
{
    g_stream.open = false;
    g_stream.ended = false;
    g_stream.dma_started = false;
    g_stream.start_requested = false;
    g_stream.pause_requested = false;
    g_stream.read_pos = 0;
    g_stream.write_pos = 0;
    g_stream.count = 0;
    g_stream.played_card_bytes = 0;
    g_stream.last_driver_played = 0;
    g_stream.owner_leader = 0;
}

} // namespace

void sound_stream_ring_init()
{
    if (g_stream.ring)
        return;
    g_stream.ring = static_cast<uint8_t *>(malloc(STREAM_RING_SIZE));
    if (!g_stream.ring)
        KLOG(LogModule::Audio, LogLevel::Warn, "failed to allocate stream ring; streaming playback disabled");
}

bool sound_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample)
{
    if (!sound_available || !g_stream.ring)
        return false;
    if (bits_per_sample != 16 || (channels != 1 && channels != 2) || sample_rate == 0 || sample_rate > 192000)
        return false;

    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    bool was_open = g_stream.open;
    stream_reset_locked();
    spinlock_release_irqrestore(&g_stream.lock, flags);

    // A writer blocked on the displaced stream's full ring must observe the
    // reset instead of sleeping on: the new stream may never drain (or never
    // start), and nobody else would ever wake it.
    scheduler_wake_all(&g_stream.space_wait);

    // A fresh stream takes over the card: stop any previous stream or legacy
    // whole-buffer playback first.
    if (was_open || sound_is_playing())
        sound_stop();

    const uint8_t dst_channels = used_sound_card == SOUND_AC97 ? 2 : static_cast<uint8_t>(channels);
    sound_set_sample_rate(sample_rate);
    sound_set_channels(dst_channels);
    sound_set_bits_per_sample(16);

    flags = spinlock_acquire_irqsave(&g_stream.lock);
    g_stream.open = true;
    g_stream.rate = sample_rate;
    g_stream.src_channels = static_cast<uint8_t>(channels);
    g_stream.dst_channels = dst_channels;
    g_stream.owner_leader = process_get_current() ? process_get_current()->leader_pid : 0;
    spinlock_release_irqrestore(&g_stream.lock, flags);
    return true;
}

int64_t sound_stream_write(const void *data, uint32_t len)
{
    if (!data || len == 0 || len > STREAM_MAX_WRITE)
        return -22; // -EINVAL

    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    if (!g_stream.open || !g_stream.ring || !stream_write_owner_ok()) {
        spinlock_release_irqrestore(&g_stream.lock, flags);
        return -32; // -EPIPE: no stream open, or taken over by another group
    }

    const uint32_t src_frame = stream_src_frame();
    const uint32_t dst_frame = stream_dst_frame();
    if (len % src_frame != 0) {
        spinlock_release_irqrestore(&g_stream.lock, flags);
        return -22; // -EINVAL: partial sample frame
    }
    const uint64_t dst_bytes = (uint64_t)len / src_frame * dst_frame;

    const uint8_t *src = static_cast<const uint8_t *>(data);
    uint64_t produced = 0; // destination bytes queued
    uint64_t consumed = 0; // source bytes read (half of produced for the upmix)
    while (produced < dst_bytes) {
        // Ownership is re-checked after every wait: a foreign open while we
        // slept on the full ring resets the stream under us.
        if (!g_stream.open || !stream_write_owner_ok()) {
            spinlock_release_irqrestore(&g_stream.lock, flags);
            return -32; // -EPIPE: stream stopped or taken over while writing
        }
        if (scheduler_fatal_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&g_stream.lock, flags);
            return -4; // -EINTR: do not sleep through a fatal signal
        }

        uint32_t space = STREAM_RING_SIZE - g_stream.count;
        if (space == 0) {
            scheduler_wait(&g_stream.space_wait, &g_stream.lock);
            continue;
        }

        uint64_t remain = dst_bytes - produced;
        uint32_t chunk = remain < space ? static_cast<uint32_t>(remain) : space;
        if (chunk > STREAM_WRITE_SPAN)
            chunk = STREAM_WRITE_SPAN;
        chunk -= chunk % dst_frame;

        if (src_frame == dst_frame) {
            stream_push_bytes(src + consumed, chunk);
        } else {
            // Mono -> stereo upmix for cards that DMA stereo pairs: duplicate
            // each sample straight into the ring in two contiguous spans
            // (tail, then wrap) instead of a push call per 4-byte frame.
            const int16_t *samples = reinterpret_cast<const int16_t *>(src + consumed);
            uint32_t frames = chunk / dst_frame;
            uint32_t tail_frames = (STREAM_RING_SIZE - g_stream.write_pos) / dst_frame;
            uint32_t first = frames < tail_frames ? frames : tail_frames;
            int16_t *dst = reinterpret_cast<int16_t *>(g_stream.ring + g_stream.write_pos);
            for (uint32_t i = 0; i < first; i++) {
                dst[(size_t)i * 2] = samples[i];
                dst[(size_t)i * 2 + 1] = samples[i];
            }
            dst = reinterpret_cast<int16_t *>(g_stream.ring);
            for (uint32_t i = first; i < frames; i++) {
                uint32_t at = (i - first) * 2;
                dst[at] = samples[i];
                dst[at + 1] = samples[i];
            }
            g_stream.write_pos = (g_stream.write_pos + chunk) % STREAM_RING_SIZE;
            g_stream.count += chunk;
        }
        produced += chunk;
        consumed += (uint64_t)(chunk / dst_frame) * src_frame;
    }

    spinlock_release_irqrestore(&g_stream.lock, flags);
    return static_cast<int64_t>(len);
}

void sound_stream_end()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    if (g_stream.open) {
        g_stream.ended = true;
        // Nothing queued and DMA never started: fully drained by
        // definition (zero-payload sources), so close now instead of
        // leaving a stream open that no pump transition will ever close.
        if (!g_stream.dma_started && g_stream.count == 0) {
            stream_reset_locked();
            spinlock_release_irqrestore(&g_stream.lock, flags);
            scheduler_wake_all(&g_stream.space_wait);
            return;
        }
    }
    spinlock_release_irqrestore(&g_stream.lock, flags);
}

void sound_stream_stop()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    bool was_open = g_stream.open;
    stream_reset_locked();
    spinlock_release_irqrestore(&g_stream.lock, flags);

    if (was_open && sound_is_playing())
        sound_stop();
    // Blocked writers must observe the closed stream instead of sleeping on.
    scheduler_wake_all(&g_stream.space_wait);
}

void sound_stream_pause()
{
    bool pause_card = false;
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    if (g_stream.open) {
        if (g_stream.dma_started && sound_is_playing() && !sound_is_paused()) {
            pause_card = true;
        } else if (!sound_is_paused()) {
            // The card is not clocking our ring right now (pre-fill window
            // or a transient underrun stop): latch the request so the next
            // DMA start honors it. A pause that only ran the card path
            // would be silently lost here once playback begins.
            g_stream.pause_requested = true;
        }
        // Card already paused: idempotent no-op.
    }
    spinlock_release_irqrestore(&g_stream.lock, flags);

    if (pause_card)
        sound_pause();
}

void sound_stream_resume()
{
    bool resume_card = false;
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    if (g_stream.open) {
        g_stream.pause_requested = false;
        if (g_stream.dma_started && sound_is_paused())
            resume_card = true;
    }
    spinlock_release_irqrestore(&g_stream.lock, flags);

    if (resume_card)
        sound_resume();
}

bool sound_stream_active()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    bool active = g_stream.open;
    spinlock_release_irqrestore(&g_stream.lock, flags);
    return active;
}

void sound_release_group(uint64_t leader_pid)
{
    // Owner 0 is the kernel's own (ktest/legacy) stream: never released here.
    if (leader_pid == 0)
        return;
    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    bool stop = g_stream.open && g_stream.owner_leader == leader_pid;
    spinlock_release_irqrestore(&g_stream.lock, flags);
    if (!stop)
        return;
    KLOG(LogModule::Audio, LogLevel::Warn, "stopping stream left open by exited process");
    sound_stream_stop();
}

bool sound_stream_status(struct sound_status *out)
{
    if (!out)
        return false;

    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    const bool open = g_stream.open;
    const bool dma_started = g_stream.dma_started;
    const bool pause_latched = g_stream.pause_requested;
    const uint64_t owner = g_stream.owner_leader;
    const uint32_t src_frame = stream_src_frame();
    const uint32_t dst_frame = stream_dst_frame();
    const uint64_t played_card = g_stream.played_card_bytes;
    const uint64_t queued_card = g_stream.count;
    out->sample_rate = g_stream.rate;
    out->channels = g_stream.src_channels;
    out->bits_per_sample = 16;
    spinlock_release_irqrestore(&g_stream.lock, flags);

    out->played_bytes = dst_frame ? played_card * src_frame / dst_frame : 0;
    out->queued_bytes = dst_frame ? queued_card * src_frame / dst_frame : 0;
    out->active = open ? 1 : 0;
    // An ended stream is still playing while the card drains the ring:
    // "ended" only promises no further writes, it does not stop the card.
    out->playing = (open && dma_started && sound_is_playing() && !sound_is_paused()) ? 1 : 0;
    // A pause requested before DMA started is real state the caller must
    // see, not a transient to hide: report the latch.
    out->paused = (open && (dma_started ? sound_is_paused() : pause_latched)) ? 1 : 0;
    // Ownership is judged against the caller's thread group so a player
    // can tell its own stream from one another app opened (single stream:
    // a foreign open resets ours). Owner 0 is the kernel's own
    // (ktest/legacy) stream and is never user-owned.
    Process *caller = process_get_current();
    out->owned = (owner != 0 && caller && owner == caller->leader_pid) ? 1 : 0;
    out->card_present = sound_available ? 1 : 0;
    out->reserved[0] = out->reserved[1] = 0;
    return true;
}

void sound_poll()
{
    if (!sound_available) {
        return;
    }

    // Only one core pumps the card at a time (SMP idle loops).
    static volatile uint32_t pump_busy = 0;
    if (__sync_lock_test_and_set(&pump_busy, 1u))
        return;

    uint64_t flags = spinlock_acquire_irqsave(&g_stream.lock);
    const bool stream_open = g_stream.open;
    spinlock_release_irqrestore(&g_stream.lock, flags);

    if (!stream_open) {
        // Legacy whole-buffer playback pump.
        if (used_sound_card == SOUND_HD_AUDIO)
            hda_poll();
        else
            ac97_poll();
        __sync_lock_release(&pump_busy);
        return;
    }

    const bool was_playing = sound_is_playing();
    if (used_sound_card == SOUND_HD_AUDIO)
        hda_poll();
    else
        ac97_poll();

    bool start_now = false;
    flags = spinlock_acquire_irqsave(&g_stream.lock);
    if (g_stream.open) {
        const bool now_playing = sound_is_playing();
        if (g_stream.dma_started) {
            // Accumulate consumed bytes as deltas so driver-side resets on
            // stop never rewind the stream's progress counter.
            uint32_t drv_played = sound_get_played_bytes();
            if (drv_played >= g_stream.last_driver_played)
                g_stream.played_card_bytes += drv_played - g_stream.last_driver_played;
            g_stream.last_driver_played = now_playing ? drv_played : 0;

            if (was_playing && !now_playing) {
                g_stream.dma_started = false;
                // Only a fully drained ring may auto-close: a pause during
                // the final drain also stops the card transiently, and
                // closing then would kill playback with data still queued.
                if (g_stream.ended && g_stream.count == 0) {
                    // Fully drained: auto-close so waiters/players move on.
                    stream_reset_locked();
                    spinlock_release_irqrestore(&g_stream.lock, flags);
                    scheduler_wake_all(&g_stream.space_wait);
                    __sync_lock_release(&pump_busy);
                    return;
                }
            }
        }
        if (!g_stream.dma_started && !g_stream.start_requested && !g_stream.pause_requested &&
            (g_stream.count >= STREAM_START_THRESHOLD || (g_stream.ended && g_stream.count > 0))) {
            g_stream.start_requested = true;
            start_now = true;
        }
    }
    spinlock_release_irqrestore(&g_stream.lock, flags);

    if (start_now) {
        // Program the card outside the stream lock: reset sequences busy-wait.
        if (used_sound_card == SOUND_HD_AUDIO)
            hda_stream_start(stream_refill);
        else
            ac97_stream_start(stream_refill);

        flags = spinlock_acquire_irqsave(&g_stream.lock);
        g_stream.start_requested = false;
        bool pause_pending = false;
        if (g_stream.open) {
            g_stream.dma_started = true;
            g_stream.last_driver_played = 0;
            // A pause requested while the start sequence ran must not be
            // lost to the card flags the start just overwrote.
            pause_pending = g_stream.pause_requested;
        }
        spinlock_release_irqrestore(&g_stream.lock, flags);
        if (pause_pending)
            sound_pause();
    }

    __sync_lock_release(&pump_busy);
}

void sound_fill_dma_buffer(uint8_t *dst, uint8_t *src, uint32_t src_size, uint32_t offset, uint32_t chunk_size)
{
    if (offset < src_size) {
        uint32_t avail = src_size - offset;
        uint32_t copy_len = (avail < chunk_size) ? avail : chunk_size;
        kstring::memcpy(dst, src + offset, copy_len);
        if (copy_len < chunk_size) {
            kstring::memset(dst + copy_len, 0, chunk_size - copy_len);
        }
    } else {
        kstring::memset(dst, 0, chunk_size);
    }
}

uint32_t sound_get_played_bytes()
{
    if (!sound_available) {
        KLOG(LogModule::Audio, LogLevel::Error, "device unavailable");
        return 0;
    }

    return used_sound_card == SOUND_HD_AUDIO ? hda_get_played_bytes() : ac97_get_played_bytes();
}
