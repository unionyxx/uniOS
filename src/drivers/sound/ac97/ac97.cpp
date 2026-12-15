#include <drivers/sound/ac97/ac97.h>
#include <drivers/sound/sound.h>
#include <drivers/sound/wav.h>
#include <kernel/arch/x86_64/io.h>
#include <kernel/debug.h>
#include <kernel/fs/unifs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmm.h>
#include <kernel/syscall.h>
#include <libk/kstring.h>
using kstring::memcpy;
using kstring::memset;

static Ac97Device ac97_info;

bool ac97_is_initialized()
{
    return ac97_info.is_initialized;
}

bool ac97_is_paused()
{
    return ac97_info.is_paused;
}

bool ac97_is_playing()
{
    return ac97_info.is_playing;
}

void ac97_init()
{
    if (ac97_info.is_initialized)
        return;

    PciDevice pci_dev;
    if (!pci_find_ac97(&pci_dev)) {
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "ac97: controller found at %02x:%02x.%x", pci_dev.bus, pci_dev.device,
         pci_dev.function);

    pci_enable_io_space(&pci_dev);
    pci_enable_bus_mastering(&pci_dev);

    ac97_info.nam = pci_get_bar(&pci_dev, 0, nullptr);
    ac97_info.nabm = pci_get_bar(&pci_dev, 1, nullptr);

    // This driver drives the NAM/NABM through I/O-port instructions. If the
    // controller exposes them as memory-mapped BARs those instructions would
    // poke unrelated I/O ports, so refuse to drive such a controller.
    if (pci_bar_is_mmio(&pci_dev, 0) || pci_bar_is_mmio(&pci_dev, 1)) {
        KLOG(LogModule::Audio, LogLevel::Warn, "ac97: memory-mapped BARs are not supported by this driver");
        return;
    }

    outl(ac97_info.nabm + AC97_NABM_GLOBAL_CONTROL, (0b00 << AC97_NABM_GLOBAL_CONTROL_PCM_OUT_SAMPLES) |
                                                        (0b00 << AC97_NABM_GLOBAL_CONTROL_PCM_OUT_CHANNELS) |
                                                        (1 << AC97_NABM_GLOBAL_CONTROL_COLD_RESET));
    io_wait();

    outw(ac97_info.nam + AC97_NAM_RESET, 0x1);

    ac97_info.capabilities = inw(ac97_info.nam + AC97_NAM_EXTENDED_CAPABILITIES);
    if (ac97_info.capabilities & AC97_EXTENDED_CAPABILITY_VARIABLE_SAMPLE_RATE) {
        outw(ac97_info.nam + AC97_NAM_EXTENDED_FEATURES_CONTROL, AC97_EXTENDED_CAPABILITY_VARIABLE_SAMPLE_RATE);
        KLOG(LogModule::Audio, LogLevel::Info, "ac97: variable sample rate supported");
    }

    outw(ac97_info.nam + AC97_NAM_PCM_OUT_VOLUME, 0x0);

    size_t buffer_entries_alloc_size = sizeof(Ac97BufferEntry) * AC97_BUFFER_ENTRY_COUNT;
    // The ICH AC97 NABM engine is 32-bit-DMA-only: the BDL base register and
    // every buffer entry address are truncated to 32 bits on program, so both
    // allocations must come from ZONE_DMA32.
    ac97_info.buffer_entries_dma =
        vmm_alloc_dma_with_flags((buffer_entries_alloc_size + 4095) / 4096, PTE_UC | VMM_DMA_32BIT);
    ac97_info.buffer_entries = (Ac97BufferEntry *)ac97_info.buffer_entries_dma.virt;

    if (!ac97_info.buffer_entries_dma.virt) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: DMA allocation failed");
        return;
    }

    // Allocate memory for sound buffers.
    size_t sound_buffers_alloc_size = AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE * AC97_BUFFER_ENTRY_COUNT;
    ac97_info.sound_buffers_dma =
        vmm_alloc_dma_with_flags((sound_buffers_alloc_size + 4095) / 4096, PTE_UC | VMM_DMA_32BIT);

    if (!ac97_info.sound_buffers_dma.virt || !ac97_info.sound_buffers_dma.phys) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: failed to allocate audio buffers");
        return;
    }

    // Init complete.
    ac97_info.is_initialized = true;

    // Set default volume to 100%
    ac97_set_volume(100);

    KLOG(LogModule::Audio, LogLevel::Info, "ac97: initialized");
}

// Clean buffers and reset flags.
void ac97_reset()
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Reset buffer info.
    ac97_info.current_buffer_entry = 0;
    ac97_info.buffer_entry_offset = 0;

    // Reset flags.
    ac97_info.is_playing = false;
    ac97_info.is_paused = false;

    ac97_info.played_bytes = 0;

    // Clean buffer entries and sound buffer.
    memset((void *)ac97_info.buffer_entries_dma.virt, 0, ac97_info.buffer_entries_dma.size);
    memset((void *)ac97_info.sound_buffers_dma.virt, 0, ac97_info.sound_buffers_dma.size);

    if (ac97_info.free_sound_data_on_stop && ac97_info.buffer_to_free) {
        free(ac97_info.buffer_to_free);
    }
    ac97_info.free_sound_data_on_stop = false;
    ac97_info.buffer_to_free = nullptr;

    // Do not free this one! It's pointer to file system file data!
    ac97_info.sound_data = nullptr;
    ac97_info.sound_data_size = 0;

    ac97_info.stream_mode = false;
    ac97_info.stream_refill = nullptr;
    ac97_info.stream_valid_bytes = 0;
    ac97_info.stream_exhausted = false;
}

// Set master volume.
void ac97_set_volume(uint8_t volume)
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    ac97_info.sound_volume = volume;

    if (volume == 0)
        outw(ac97_info.nam + AC97_NAM_MASTER_VOLUME, 0x8000);
    else {
        volume = ((100 - volume) * AC97_NAM_PCM_OUT_VOLUME_STEPS / 100);
        outw(ac97_info.nam + AC97_NAM_MASTER_VOLUME, ((volume) | (volume << 8)));
    }
}

// Get master volume set previously.
uint8_t ac97_get_volume()
{
    return ac97_info.sound_volume;
}

void ac97_set_channels(uint8_t channels)
{
    (void)channels;
}

// Set sample rate. Most common ones are 44100 and 48000 Hz.
void ac97_set_sample_rate(uint16_t sample_rate)
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Set sample rate if supported by device.
    if (ac97_info.capabilities & AC97_EXTENDED_CAPABILITY_VARIABLE_SAMPLE_RATE) {
        outw(ac97_info.nam + AC97_NAM_VARIABLE_SAMPLE_RATE_FRONT_DAC, sample_rate);
        outw(ac97_info.nam + AC97_NAM_VARIABLE_SAMPLE_RATE_SURR_DAC, sample_rate);
        outw(ac97_info.nam + AC97_NAM_VARIABLE_SAMPLE_RATE_LFE_DAC, sample_rate);
        outw(ac97_info.nam + AC97_NAM_VARIABLE_SAMPLE_RATE_LR_ADC, sample_rate);
    }
}

// Play .wav audio file.
void ac97_play_wav_file(const char *filename)
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "ac97: playing %s", filename);

    uint8_t *data_ptr;
    uint32_t data_size;
    uint32_t sample_rate;
    uint32_t channels;
    uint8_t *wav_buffer;

    // Try to open WAV file.
    if (!wav_open(filename, &data_ptr, &data_size, &sample_rate, &channels, &wav_buffer)) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: failed to open wav file");
        return;
    }

    // Set sample rate to one retrieved from WAV header.
    ac97_set_sample_rate(sample_rate);

    // wav_open allocates memory for wav_buffer, so we should let the driver free it later
    ac97_info.free_sound_data_on_stop = true;
    ac97_info.buffer_to_free = wav_buffer;
    ac97_play(data_ptr, data_size);
}

// Play raw .pcm audio file.
void ac97_play_pcm_file(const char *filename)
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    KLOG(LogModule::Audio, LogLevel::Info, "ac97: playing %s", filename);

    struct stat st;
    if (vfs_stat(filename, &st) < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: failed to stat %s", filename);
        return;
    }

    int fd = vfs_open(filename, O_RDONLY);
    if (fd < 0) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: failed to open %s", filename);
        return;
    }

    uint8_t *data_ptr = (uint8_t *)malloc(st.st_size);
    if (!data_ptr) {
        vfs_close(fd);
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: out of memory");
        return;
    }

    if (vfs_read(fd, data_ptr, st.st_size) < (int64_t)st.st_size) {
        free(data_ptr);
        vfs_close(fd);
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: failed to read %s", filename);
        return;
    }
    vfs_close(fd);

    uint32_t data_size = (uint32_t)st.st_size;

    // PCM files don't have headers, so we assume a default rate if not already configured.
    // The user can change this via SYS_SOUND_CONFIG before calling play.
    extern uint32_t g_sound_sample_rate;
    if (g_sound_sample_rate == 0)
        g_sound_sample_rate = 44100;
    ac97_set_sample_rate(static_cast<uint16_t>(g_sound_sample_rate));

    // Play it!
    // ac97_play will use this data during polling, so let it free after stop
    ac97_info.free_sound_data_on_stop = true;
    ac97_info.buffer_to_free = data_ptr;
    ac97_play(data_ptr, data_size);
}

// Reset the PCM-out stream and wait for the hardware to acknowledge.
static void ac97_reset_stream_registers()
{
    // Reset stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_RESET);

    // Wait for reset.
    {
        // Bounded wait: a wedged codec must not hang playback/stop forever.
        uint32_t reset_tries = 100000;
        while ((inb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL) & AC97_NABM_PCM_OUT_CONTROL_RESET) && reset_tries > 0) {
            io_wait();
            reset_tries--;
        }
        if (reset_tries == 0)
            KLOG(LogModule::Audio, LogLevel::Warn, "ac97: stream reset timed out");
    }

    // Clear status.
    outw(ac97_info.nabm + AC97_NABM_PCM_OUT_STATUS, 0x1C);
}

// Program the BDL and start DMA. The DMA ring must already hold the initial
// audio data.
static void ac97_begin_playback()
{
    // Fill entries.
    uint64_t mem_offset = 0;
    for (uint32_t i = 0; i < AC97_BUFFER_ENTRY_COUNT; i++) {
        // Fill current entry.
        ac97_info.buffer_entries[i].buffer = (uint32_t)(ac97_info.sound_buffers_dma.phys + mem_offset);

        // Set sample count for buffer entry. AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE/2 because we use stereo sound data.
        ac97_info.buffer_entries[i].samples = AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE / 2;

        // Add offset to read next sound data for next buffer entry. We don't want to listen to same buffer 24/7.
        mem_offset += AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;
    }

    // Set buffer entry array base address.
    outl(ac97_info.nabm + AC97_NABM_PCM_OUT_BUFFER_BASE_ADDRESS, (uint32_t)ac97_info.buffer_entries_dma.phys);

    // Start stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_START);

    // Let everyone know audio is playing.
    ac97_info.is_paused = false;
    ac97_info.is_playing = true;
}

// Play PCM byte array.
void ac97_play(uint8_t *data, uint32_t size)
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Do not play if sound card is already busy. In future we may add sound mixing.
    if (ac97_info.is_playing) {
        KLOG(LogModule::Audio, LogLevel::Warn, "ac97: playback already active");
        return;
    }

    ac97_reset_stream_registers();

    // Set sound data source.
    ac97_info.sound_data = data;
    ac97_info.sound_data_size = size;
    ac97_info.stream_mode = false;
    ac97_info.stream_refill = nullptr;
    ac97_info.stream_valid_bytes = 0;
    ac97_info.stream_exhausted = false;
    ac97_info.current_buffer_entry = 0;
    ac97_info.buffer_entry_offset = 0;
    ac97_info.played_bytes = 0;

    // Copy new buffer data (bounded to avoid reading past source)
    size_t copy_size = (size < ac97_info.sound_buffers_dma.size) ? size : ac97_info.sound_buffers_dma.size;
    memcpy((void *)ac97_info.sound_buffers_dma.virt, data, copy_size);
    // Zero remaining buffer if source was smaller
    if (copy_size < ac97_info.sound_buffers_dma.size) {
        memset((void *)(ac97_info.sound_buffers_dma.virt + copy_size), 0, ac97_info.sound_buffers_dma.size - copy_size);
    }

    ac97_begin_playback();
}

void ac97_stream_start(uint32_t (*refill)(uint8_t *dst, uint32_t len, bool *drained))
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    if (ac97_info.is_playing) {
        KLOG(LogModule::Audio, LogLevel::Warn, "ac97: stream playback already active");
        return;
    }

    if (!refill) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: stream start requires a refill callback");
        return;
    }

    ac97_reset_stream_registers();

    ac97_info.sound_data = nullptr;
    ac97_info.sound_data_size = 0;
    ac97_info.stream_mode = true;
    ac97_info.stream_refill = refill;
    ac97_info.stream_valid_bytes = 0;
    ac97_info.stream_exhausted = false;
    ac97_info.current_buffer_entry = 0;
    ac97_info.buffer_entry_offset = 0;
    ac97_info.played_bytes = 0;

    // Pre-fill the whole DMA ring through the callback so playback starts
    // with real data instead of a ring of silence. Underrun gaps count as
    // supplied playback; only the trailing silence after a true drain does
    // not, so the stop position lands on the last real byte.
    uint8_t *ring = (uint8_t *)ac97_info.sound_buffers_dma.virt;
    for (uint32_t i = 0; i < AC97_BUFFER_ENTRY_COUNT; i++) {
        uint8_t *dst = ring + (uint64_t)i * AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;
        bool drained = false;
        uint32_t got = refill(dst, AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE, &drained);
        ac97_info.stream_valid_bytes += drained ? got : AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;
        if (drained)
            ac97_info.stream_exhausted = true;
    }

    ac97_begin_playback();
}

// Resume playback if we played something before.
void ac97_resume()
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Nothing to resume?
    if (!ac97_info.is_playing) {
        KLOG(LogModule::Audio, LogLevel::Warn, "ac97: cannot resume playback while stopped");
        return;
    }

    // Start stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_START);

    ac97_info.is_paused = false;
}

// Pause playback.
void ac97_pause()
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Nothing to pause?
    if (!ac97_info.is_playing) {
        KLOG(LogModule::Audio, LogLevel::Warn, "ac97: cannot pause playback while stopped");
        return;
    }

    // Stop stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_STOP);

    ac97_info.is_paused = true;
}

// Full stop.
void ac97_stop()
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return;
    }

    // Nothing to stop: a routine no-op (the seek path stops from both the
    // UI and the feeder), not a warning worth a serial line.
    if (!ac97_info.is_playing)
        return;

    // Stop stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_STOP);

    // Reset stream.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL, AC97_NABM_PCM_OUT_CONTROL_RESET);

    // Wait for reset.
    {
        // Bounded wait: a wedged codec must not hang playback/stop forever.
        uint32_t reset_tries = 100000;
        while ((inb(ac97_info.nabm + AC97_NABM_PCM_OUT_CONTROL) & AC97_NABM_PCM_OUT_CONTROL_RESET) && reset_tries > 0) {
            io_wait();
            reset_tries--;
        }
        if (reset_tries == 0)
            KLOG(LogModule::Audio, LogLevel::Warn, "ac97: stream reset timed out");
    }

    // Reset playback info.
    ac97_reset();
}

// Fill one just-consumed BDL slot. Legacy mode copies from the fixed
// sound_data buffer; stream mode pulls from the dispatcher's refill callback.
static void ac97_refill_entry(uint8_t *dst, uint32_t src_offset)
{
    if (ac97_info.stream_mode) {
        bool drained = false;
        uint32_t got =
            ac97_info.stream_refill ? ac97_info.stream_refill(dst, AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE, &drained) : 0;
        ac97_info.stream_valid_bytes += drained ? got : AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;
        if (drained)
            ac97_info.stream_exhausted = true;
        return;
    }
    sound_fill_dma_buffer(dst, ac97_info.sound_data, ac97_info.sound_data_size, src_offset,
                          AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE);
}

void ac97_poll()
{
    // Check if initialized and playing.
    if (!ac97_info.is_initialized || !ac97_info.is_playing || ac97_info.is_paused) {
        return;
    }

    if (ac97_info.stream_mode) {
        // Stop once every real byte supplied by the refill source has been
        // consumed (rest of the ring is silence padding).
        if (ac97_info.stream_exhausted && ac97_info.played_bytes >= ac97_info.stream_valid_bytes) {
            ac97_stop();
            return;
        }
    } else if (ac97_info.played_bytes >= ac97_info.sound_data_size) {
        // Do not play further than source sound data.
        ac97_stop();
        return;
    }

    // Get current stream position (between buffer entries) and buffer entry.
    // A garbage position must not run the refill loop past the ring.
    constexpr uint32_t ring_bytes = AC97_BUFFER_ENTRY_COUNT * AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;
    uint32_t stream_pos = ac97_get_stream_position();
    if (stream_pos >= ring_bytes)
        stream_pos %= ring_bytes;
    uint32_t hw_entry = stream_pos / AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE;

    // Keep the last valid index one behind the card so DMA never parks.
    outb(ac97_info.nabm + AC97_NABM_PCM_OUT_LAST_VALID_ENTRY, (hw_entry - 1) & (AC97_BUFFER_ENTRY_COUNT - 1u));

    // Refill every entry the card consumed since the previous poll, not just
    // one: a delayed poll (busy system) must catch up across the ring wrap
    // instead of leaving stale entries behind to be replayed.
    while (ac97_info.current_buffer_entry != hw_entry) {
        uint32_t entry = ac97_info.current_buffer_entry;
        uint32_t src_offset = AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE *
                              (AC97_BUFFER_ENTRY_COUNT * (ac97_info.buffer_entry_offset + 1) + entry);
        uint8_t *dst =
            (uint8_t *)(ac97_info.sound_buffers_dma.virt + ((uint64_t)AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE * entry));
        ac97_refill_entry(dst, src_offset);
        ac97_info.current_buffer_entry = (entry + 1) & (AC97_BUFFER_ENTRY_COUNT - 1u);
        if (ac97_info.current_buffer_entry == 0)
            ac97_info.buffer_entry_offset++;
    }

    ac97_info.played_bytes =
        (ac97_info.buffer_entry_offset * AC97_BUFFER_ENTRY_COUNT * AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE) + stream_pos;
}

uint32_t ac97_get_played_bytes()
{
    return ac97_info.played_bytes;
}

// Get stream position between buffer entries.
uint32_t ac97_get_stream_position()
{
    if (!ac97_info.is_initialized) {
        KLOG(LogModule::Audio, LogLevel::Error, "ac97: device not initialized");
        return 0;
    }

    uint8_t current_buffer = inb(ac97_info.nabm + AC97_NABM_PCM_OUT_CURRENTLY_PROCESSED_ENTRY);
    uint16_t buffer_offset = inw(ac97_info.nabm + AC97_NABM_PCM_OUT_CURRENT_ENTRY_POSITION);

    // The position register counts remaining 16-bit samples, not bytes
    // (the BDL entries are programmed with SIZE/2 samples for the same
    // reason): convert to bytes so the position advances linearly instead
    // of half-speed with a jump at every entry boundary.
    return current_buffer * AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE +
           (AC97_BUFFER_ENTRY_SOUND_BUFFER_SIZE / 2 - buffer_offset) * 2;
}
