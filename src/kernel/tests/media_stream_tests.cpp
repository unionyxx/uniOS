#include <drivers/sound/sound.h>
#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/time/timer.h>
#include <libk/kstring.h>
#include <uapi/fs.h>
#include <uapi/sound.h>
#include <uapi/syscalls.h>

extern "C" int64_t sys_memfd_create(const char *name, unsigned int flags);
extern "C" int64_t sys_lseek(int fd, int64_t offset, int whence);

KTEST(media_lseek_syscall)
{
    Process *p = process_get_current();
    KTEST_EXPECT(p != nullptr);
    if (!p->page_table)
        p->page_table = vmm_get_kernel_pml4();

    // A closed descriptor is EBADF whatever the other arguments say.
    KTEST_EXPECT_EQ(sys_lseek(3, 0, 42), -9); // -EBADF
    KTEST_EXPECT_EQ(sys_lseek(-1, 0, SEEK_SET), -9);
    KTEST_EXPECT_EQ(sys_lseek(9999, 0, SEEK_CUR), -9);

    int64_t fd = sys_memfd_create(nullptr, 0);
    KTEST_EXPECT(fd >= 3);
    KTEST_EXPECT_EQ(sys_lseek(static_cast<int>(fd), 0, 42), -22); // -EINVAL: bad whence

    const char *data = "abcdefgh";
    KTEST_EXPECT_EQ(vfs_write(static_cast<int>(fd), data, 8), 8);

    SyscallFrame frame = {};
    KTEST_EXPECT_EQ(static_cast<int64_t>(syscall_handler(SYS_LSEEK, fd, 0, SEEK_SET, &frame)), 0);
    char buf[16] = {};
    KTEST_EXPECT_EQ(vfs_read(static_cast<int>(fd), buf, 4), 4);
    KTEST_EXPECT(kstring::strncmp(buf, "abcd", 4) == 0);

    KTEST_EXPECT_EQ(static_cast<int64_t>(syscall_handler(SYS_LSEEK, fd, 2, SEEK_CUR, &frame)), 6);
    kstring::zero_memory(buf, sizeof(buf));
    KTEST_EXPECT_EQ(vfs_read(static_cast<int>(fd), buf, 2), 2);
    KTEST_EXPECT(kstring::strncmp(buf, "gh", 2) == 0);

    KTEST_EXPECT_EQ(static_cast<int64_t>(syscall_handler(SYS_LSEEK, fd, -3, SEEK_END, &frame)), 5);
    kstring::zero_memory(buf, sizeof(buf));
    KTEST_EXPECT_EQ(vfs_read(static_cast<int>(fd), buf, 3), 3);
    KTEST_EXPECT(kstring::strncmp(buf, "fgh", 3) == 0);

    // Resulting offsets before the start of the file are rejected.
    KTEST_EXPECT_EQ(sys_lseek(static_cast<int>(fd), -100, SEEK_SET), -22);

    vfs_close(static_cast<int>(fd));
}

KTEST(media_sound_stream_api)
{
    // Invalid stream formats are rejected regardless of card presence.
    KTEST_EXPECT(!sound_stream_open(44100, 3, 16)); // bad channel count
    KTEST_EXPECT(!sound_stream_open(44100, 2, 8));  // bad bit depth
    KTEST_EXPECT(!sound_stream_open(0, 2, 16));     // bad sample rate

    // Writing without an open stream fails with -EPIPE.
    uint8_t pcm[64] = {};
    KTEST_EXPECT_EQ(sound_stream_write(pcm, sizeof(pcm)), -32);

    // With a card present (not guaranteed in every test VM), exercise the
    // open/write/status/stop lifecycle without ever starting DMA: the ring
    // stays far below the 1 MiB start threshold.
    if (sound_stream_open(44100, 2, 16)) {
        KTEST_EXPECT(sound_stream_active());
        KTEST_EXPECT_EQ(sound_stream_write(pcm, 3), -22); // partial sample frame
        KTEST_EXPECT_EQ(sound_stream_write(pcm, 64), 64);

        sound_status st = {};
        KTEST_EXPECT(sound_stream_status(&st));
        KTEST_EXPECT_EQ(st.active, 1);
        KTEST_EXPECT_EQ(st.channels, 2);
        KTEST_EXPECT_EQ(st.sample_rate, 44100u);
        KTEST_EXPECT_EQ(st.queued_bytes, 64u);

        // A pause requested during the pre-fill window (no DMA yet) must
        // latch instead of being dropped: the stream reports paused and
        // the deferred DMA start honors it after resume.
        sound_stream_pause();
        KTEST_EXPECT(sound_stream_status(&st));
        KTEST_EXPECT_EQ(st.active, 1);
        KTEST_EXPECT_EQ(st.paused, 1);
        KTEST_EXPECT_EQ(st.playing, 0);
        sound_stream_resume();
        KTEST_EXPECT(sound_stream_status(&st));
        KTEST_EXPECT_EQ(st.paused, 0);

        sound_stream_stop();
        KTEST_EXPECT(!sound_stream_active());
        KTEST_EXPECT_EQ(sound_stream_write(pcm, 64), -32);
        // An ended stream with nothing queued and DMA never started is
        // drained by definition: END closes it immediately instead of
        // leaving an open stream that no pump transition will ever close
        // (a zero-payload source used to hang the drain forever).
        KTEST_EXPECT(sound_stream_open(44100, 2, 16));
        sound_status st2 = {};
        KTEST_EXPECT(sound_stream_status(&st2));
        KTEST_EXPECT_EQ(st2.active, 1);
        // Kernel-context streams (owner 0) are never reported user-owned.
        KTEST_EXPECT_EQ(st2.owned, 0);
        sound_stream_end();
        KTEST_EXPECT(!sound_stream_active());

        // A second open takes the stream over: the old queue is discarded,
        // the new format applies, and the same owner may keep writing.
        KTEST_EXPECT(sound_stream_open(44100, 2, 16));
        KTEST_EXPECT_EQ(sound_stream_write(pcm, 64), 64);
        KTEST_EXPECT(sound_stream_open(48000, 1, 16));
        sound_status st3 = {};
        KTEST_EXPECT(sound_stream_status(&st3));
        KTEST_EXPECT_EQ(st3.active, 1);
        KTEST_EXPECT_EQ(st3.queued_bytes, 0u);
        KTEST_EXPECT_EQ(st3.sample_rate, 48000u);
        KTEST_EXPECT_EQ(sound_stream_write(pcm, 64), 64);
        sound_stream_stop();
        KTEST_EXPECT(!sound_stream_active());
        // The card-present branch ran: the smoke-audio suite matches this
        // marker to prove the sound assertions were not skipped.
        KLOG(LogModule::Kernel, LogLevel::Info, "soundstream ktest: PASS");
    }
}

KTEST(media_sound_stream_drain)
{
    // Real DMA drain, card required (plain smoke skips this branch): a small
    // ended stream must start the card, report playing while it drains,
    // advance played_bytes at the true byte rate, and auto-close at the end
    // of the payload.
    if (!sound_stream_open(44100, 2, 16))
        return;

    constexpr uint32_t payload = 128 * 1024; // ~0.74 s of 44100 Hz stereo 16-bit
    constexpr uint64_t bytes_per_ms = 44100ull * 2ull * 2ull / 1000ull;
    uint8_t *pcm = static_cast<uint8_t *>(malloc(payload));
    KTEST_EXPECT(pcm != nullptr);
    if (!pcm) {
        sound_stream_stop();
        return;
    }
    for (uint32_t i = 0; i < payload; i++)
        pcm[i] = static_cast<uint8_t>(i * 7);
    KTEST_EXPECT_EQ(sound_stream_write(pcm, payload), static_cast<int64_t>(payload));
    sound_stream_end();

    // Wait for DMA to start, then measure the position advance over a short
    // window inside the first BDL entry. The AC97 position register counts
    // remaining samples; treating it as bytes halves the rate (issue #41's
    // frozen/jerky timer).
    bool saw_playing = false;
    uint64_t played_at_start = 0;
    uint64_t start_ms = 0;
    for (uint32_t i = 0; i < 200 && !saw_playing; i++) {
        sound_poll();
        sound_status st = {};
        KTEST_EXPECT(sound_stream_status(&st));
        if (st.playing) {
            saw_playing = true;
            played_at_start = st.played_bytes;
            start_ms = timer_get_ticks();
        } else {
            scheduler_sleep_ms(5);
        }
    }
    KTEST_EXPECT(saw_playing);
    if (saw_playing) {
        scheduler_sleep_ms(50);
        sound_poll();
        sound_status mid = {};
        KTEST_EXPECT(sound_stream_status(&mid));
        const uint64_t elapsed_ms = timer_get_ticks() - start_ms;
        const uint64_t advanced = mid.played_bytes - played_at_start;
        const uint64_t expect = elapsed_ms * bytes_per_ms;
        KTEST_EXPECT(advanced >= expect * 3 / 4);
        KTEST_EXPECT(advanced <= expect * 3 / 2 + 4096);
    }

    // Drain to auto-close: progress stays monotonic and reaches the payload
    // (one entry of poll slack on either side).
    uint64_t last_played = 0;
    bool monotonic = true;
    bool closed = false;
    for (uint32_t i = 0; i < 400; i++) { // up to ~2 s
        sound_poll();
        sound_status st = {};
        KTEST_EXPECT(sound_stream_status(&st));
        if (!st.active) {
            closed = true;
            break;
        }
        if (st.played_bytes < last_played)
            monotonic = false;
        last_played = st.played_bytes;
        scheduler_sleep_ms(5);
    }
    KTEST_EXPECT(closed);
    KTEST_EXPECT(monotonic);
    KTEST_EXPECT(last_played >= payload - 0x8000u);
    KTEST_EXPECT(last_played <= payload + 0x8000u);
    free(pcm);
    if (closed && monotonic)
        KLOG(LogModule::Kernel, LogLevel::Info, "sounddrain ktest: PASS");
}

KTEST(media_sound_stream_mono_drain)
{
    // Mono source through the upmix (AC97 DMAs stereo pairs): the write
    // spans multiple locked copy spans, and played_bytes must come back in
    // source format. Card required; plain smoke skips this branch.
    if (!sound_stream_open(44100, 1, 16))
        return;

    constexpr uint32_t payload = 64 * 1024; // 128 KiB upmixed, ~0.74 s
    uint8_t *pcm = static_cast<uint8_t *>(malloc(payload));
    KTEST_EXPECT(pcm != nullptr);
    if (!pcm) {
        sound_stream_stop();
        return;
    }
    for (uint32_t i = 0; i < payload; i++)
        pcm[i] = static_cast<uint8_t>(i * 13);
    KTEST_EXPECT_EQ(sound_stream_write(pcm, payload), static_cast<int64_t>(payload));
    sound_stream_end();

    uint64_t last_played = 0;
    bool monotonic = true;
    bool closed = false;
    for (uint32_t i = 0; i < 400; i++) { // up to ~2 s
        sound_poll();
        sound_status st = {};
        KTEST_EXPECT(sound_stream_status(&st));
        if (!st.active) {
            closed = true;
            break;
        }
        if (st.played_bytes < last_played)
            monotonic = false;
        last_played = st.played_bytes;
        scheduler_sleep_ms(5);
    }
    KTEST_EXPECT(closed);
    KTEST_EXPECT(monotonic);
    KTEST_EXPECT(last_played >= payload - 0x8000u);
    KTEST_EXPECT(last_played <= payload + 0x8000u);
    free(pcm);
    if (closed && monotonic)
        KLOG(LogModule::Kernel, LogLevel::Info, "soundmono ktest: PASS");
}
