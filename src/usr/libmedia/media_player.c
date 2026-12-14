#include "media_player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "log.h"
#include "pthread.h"
#include "unistd.h"

#define PLAYER_SEEK_NONE UINT64_MAX
#define FEEDER_CHUNK 65536

struct MediaPlayer
{
    // Feeder contract: phase/info/stream_base/seek_to are guarded by lock.
    pthread_mutex_t lock;
    pthread_cond_t cv;
    MediaPlayerPhase phase;
    char path[256];
    struct media_audio_info info;
    char error_msg[128];
    uint64_t seek_to;      // absolute file offset, PLAYER_SEEK_NONE = none
    uint64_t stream_base;  // file offset of the first byte queued in the open stream
    uint64_t start_offset; // relative payload offset a fresh feeder starts from
    bool info_valid;       // feeder published info under lock
    bool feeder_alive;
    pthread_t feeder;
    bool card_present; // sampled at create

    // UI-thread-only: played payload bytes, kept across DONE/STOPPED and
    // held through a seek restart so the display does not snap back.
    uint64_t last_pos;
    uint64_t last_seek_applied; // last seek offset applied (scrub or release)
};

// The kernel stream is single and global: another app's stream_open resets
// ours. Ownership is observed through sound_status, never guessed from
// phases - only our own stream may be torn down or polled for position.
static bool stream_owned(void)
{
    struct sound_status status;
    return sound_status(&status) == 0 && status.active && status.owned;
}

static uint64_t pcm_seconds(const struct media_audio_info *info, uint64_t payload_bytes)
{
    uint64_t frame = (uint64_t)info->sample_rate * info->channels * (info->bits_per_sample / 8);
    if (frame == 0)
        return 0;
    return payload_bytes / frame;
}

// Feeder-side helpers (the feeder owns stream_open/write/end; nothing else).

static void feeder_set_error(MediaPlayer *p, const char *msg)
{
    pthread_mutex_lock(&p->lock);
    p->phase = MEDIA_PLAYER_ERROR;
    snprintf(p->error_msg, sizeof(p->error_msg), "%s", msg);
    pthread_mutex_unlock(&p->lock);
    LOG_INFO("media", "error: %s", msg);
}

static void *feeder_thread(void *arg)
{
    MediaPlayer *p = (MediaPlayer *)arg;

    int fd = open(p->path, O_RDONLY);
    if (fd < 0) {
        feeder_set_error(p, "open failed");
        return NULL;
    }

    uint8_t *hdr = (uint8_t *)malloc(1024);
    uint8_t *chunk = (uint8_t *)malloc(FEEDER_CHUNK);
    if (!hdr || !chunk) {
        free(hdr);
        free(chunk);
        close(fd);
        feeder_set_error(p, "out of memory");
        return NULL;
    }

    int64_t nread = read(fd, hdr, 1024);
    struct stat st = {0};
    int64_t file_size = fstat(fd, &st) == 0 ? st.st_size : -1;
    struct media_audio_info local = {0};
    if (nread <= 0 || file_size <= 0 || !media_audio_probe(hdr, (size_t)nread, (uint64_t)file_size, &local)) {
        free(hdr);
        free(chunk);
        close(fd);
        feeder_set_error(p, "not a playable wav");
        return NULL;
    }

    pthread_mutex_lock(&p->lock);
    p->info = local;
    p->info_valid = true;
    uint64_t offset = local.data_start + p->start_offset;
    pthread_mutex_unlock(&p->lock);

    uint64_t payload_end = local.data_start + local.data_size;
    if (offset > payload_end)
        offset = payload_end;
    bool stream_mine = false;
    bool eof_signalled = false;
    bool first_open = true;

reopen:
    if (sound_stream_open(local.sample_rate, local.channels, local.bits_per_sample) != 0) {
        free(hdr);
        free(chunk);
        close(fd);
        feeder_set_error(p, "no audio device or bad format");
        return NULL;
    }
    stream_mine = true;
    eof_signalled = false;
    lseek(fd, (int64_t)offset, SEEK_SET);
    pthread_mutex_lock(&p->lock);
    p->stream_base = offset;
    pthread_mutex_unlock(&p->lock);
    // Seek restarts are already logged by the seek branch; repeating the
    // play line on every scrub step would spam the serial mid-drag.
    if (first_open) {
        first_open = false;
        LOG_INFO("media", "play: %s (%u Hz, %u ch)", p->path, local.sample_rate, local.channels);
    }

    for (;;) {
        pthread_mutex_lock(&p->lock);
        while (p->phase == MEDIA_PLAYER_PAUSED && p->seek_to == PLAYER_SEEK_NONE)
            pthread_cond_wait(&p->cv, &p->lock);
        if (p->phase != MEDIA_PLAYER_PLAYING && p->phase != MEDIA_PLAYER_PAUSED) {
            pthread_mutex_unlock(&p->lock);
            goto out;
        }
        if (p->seek_to != PLAYER_SEEK_NONE) {
            uint64_t target = p->seek_to;
            p->seek_to = PLAYER_SEEK_NONE;
            pthread_mutex_unlock(&p->lock);
            if (target < local.data_start)
                target = local.data_start;
            if (target > payload_end)
                target = payload_end;
            offset = target;
            LOG_INFO("media", "seek: %u s", (unsigned)pcm_seconds(&local, target - local.data_start));
            // sound_stop is global (single kernel stream): only when the
            // stream is still ours may we tear it down for the restart.
            if (stream_mine)
                sound_stop();
            goto reopen;
        }
        pthread_mutex_unlock(&p->lock);

        if (offset >= payload_end) {
            if (!eof_signalled) {
                eof_signalled = true;
                if (stream_mine) {
                    sound_stream_end();
                    stream_mine = false;
                }
            }
            // The kernel ring holds more than most tracks: EOF of the reads
            // is not the end of the audio. Poll the drain so the transport
            // stays live (pause, seek) until the card has actually played
            // everything - the kernel auto-closes an ended, fully drained
            // stream (and closes a never-started empty one immediately),
            // which is the completion signal here.
            struct sound_status status;
            const bool have_status = sound_status(&status) == 0;
            const bool displaced = have_status && status.active && !status.owned;
            const bool drained = !have_status || !status.active;
            if (displaced || drained) {
                pthread_mutex_lock(&p->lock);
                // A seek that raced the drain completion must not be lost
                // to the terminal phase: re-check under the lock, and let
                // the loop top consume the pending seek instead.
                if (p->seek_to != PLAYER_SEEK_NONE) {
                    pthread_mutex_unlock(&p->lock);
                    continue;
                }
                p->phase = displaced ? MEDIA_PLAYER_STOPPED : MEDIA_PLAYER_DONE;
                pthread_mutex_unlock(&p->lock);
                LOG_INFO("media", "%s", displaced ? "stream taken over" : "done");
                goto out;
            }
            sleep_ms(40);
            continue;
        }

        uint64_t want = payload_end - offset;
        if (want > FEEDER_CHUNK)
            want = FEEDER_CHUNK;
        nread = read(fd, chunk, (size_t)want);
        if (nread <= 0) {
            feeder_set_error(p, "read failed");
            goto out;
        }

        // Streaming writes fail only when the stream was closed under us
        // (stop/seek restart, another opener, owner teardown).
        int64_t written = sound_write(chunk, (uint32_t)nread);
        if (written < 0) {
            pthread_mutex_lock(&p->lock);
            bool seek_pending = (p->seek_to != PLAYER_SEEK_NONE);
            // A seek carries its own restart; a bare loss demotes the
            // phase, or a respawned feeder would exit immediately.
            if (!seek_pending && (p->phase == MEDIA_PLAYER_PLAYING || p->phase == MEDIA_PLAYER_PAUSED))
                p->phase = MEDIA_PLAYER_STOPPED;
            pthread_mutex_unlock(&p->lock);
            stream_mine = false;
            if (seek_pending)
                continue; // the seek branch above reopens the stream
            LOG_INFO("media", "%s", "stream stopped");
            goto out;
        }
        offset += (uint64_t)nread;
    }

out:
    if (stream_mine)
        sound_stop();
    free(hdr);
    free(chunk);
    close(fd);
    return NULL;
}

// UI-side actions. Every action decides under one lock hold at action time -
// a phase snapshot taken at event entry could be stale by the time it fires.

MediaPlayer *media_player_create(void)
{
    MediaPlayer *p = (MediaPlayer *)malloc(sizeof(MediaPlayer));
    if (!p)
        return NULL;
    memset(p, 0, sizeof(*p));
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->seek_to = PLAYER_SEEK_NONE;
    p->last_seek_applied = PLAYER_SEEK_NONE;
    struct sound_status status;
    p->card_present = sound_status(&status) == 0 && status.card_present;
    return p;
}

void media_player_destroy(MediaPlayer *p)
{
    if (!p)
        return;
    if (p->feeder_alive) {
        pthread_mutex_lock(&p->lock);
        p->phase = MEDIA_PLAYER_STOPPED;
        pthread_mutex_unlock(&p->lock);
        if (stream_owned())
            sound_stop();
        pthread_cond_signal(&p->cv);
        pthread_join(p->feeder, NULL);
        p->feeder_alive = false;
    }
    free(p);
}

bool media_player_has_card(const MediaPlayer *p)
{
    return p && p->card_present;
}

const char *media_player_path(const MediaPlayer *p)
{
    return p ? p->path : "";
}

void media_player_start(MediaPlayer *p, const char *path, uint64_t start_rel)
{
    if (!p || !path || !path[0] || !p->card_present)
        return;

    // Reap a feeder that exited on its own (DONE/ERROR); stop one that is
    // still running. The phase flip plus signal also unparks a feeder
    // condvar-waiting in PAUSED, or the join hangs; a write-blocked one
    // observes the closed stream instead. Only our own stream may be
    // stopped - after DONE/ERROR another app may already be playing.
    if (p->feeder_alive) {
        pthread_mutex_lock(&p->lock);
        p->phase = MEDIA_PLAYER_STOPPED;
        p->seek_to = PLAYER_SEEK_NONE;
        pthread_mutex_unlock(&p->lock);
        if (stream_owned())
            sound_stop();
        pthread_cond_signal(&p->cv);
        pthread_join(p->feeder, NULL);
        p->feeder_alive = false;
    }

    pthread_mutex_lock(&p->lock);
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->phase = MEDIA_PLAYER_PLAYING;
    p->seek_to = PLAYER_SEEK_NONE;
    p->start_offset = media_audio_align_to_frame(&p->info, start_rel);
    p->info_valid = false;
    p->error_msg[0] = '\0';
    pthread_mutex_unlock(&p->lock);
    p->last_pos = p->start_offset; // UI-only: the new track starts here
    p->last_seek_applied = PLAYER_SEEK_NONE;

    if (pthread_create(&p->feeder, NULL, feeder_thread, p) == 0) {
        p->feeder_alive = true;
    } else {
        pthread_mutex_lock(&p->lock);
        p->phase = MEDIA_PLAYER_ERROR;
        snprintf(p->error_msg, sizeof(p->error_msg), "thread create failed");
        pthread_mutex_unlock(&p->lock);
        LOG_INFO("media", "%s", "error: thread create failed");
    }
}

void media_player_toggle(MediaPlayer *p)
{
    if (!p || !p->path[0] || !p->card_present)
        return;

    enum ToggleAction
    {
        TOGGLE_PAUSE,
        TOGGLE_RESUME,
        TOGGLE_START,
    } action;

    pthread_mutex_lock(&p->lock);
    if (p->phase == MEDIA_PLAYER_PLAYING) {
        p->phase = MEDIA_PLAYER_PAUSED;
        action = TOGGLE_PAUSE;
    } else if (p->phase == MEDIA_PLAYER_PAUSED) {
        p->phase = MEDIA_PLAYER_PLAYING;
        action = TOGGLE_RESUME;
    } else {
        // EMPTY/DONE/STOPPED/ERROR: (re)start from the beginning.
        action = TOGGLE_START;
    }
    pthread_mutex_unlock(&p->lock);

    if (action == TOGGLE_PAUSE) {
        sound_pause();
        LOG_INFO("media", "%s", "pause");
    } else if (action == TOGGLE_RESUME) {
        sound_resume();
        pthread_cond_signal(&p->cv);
        LOG_INFO("media", "%s", "resume");
    } else {
        media_player_start(p, p->path, 0);
    }
}

void media_player_stop(MediaPlayer *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->lock);
    const bool live = (p->phase == MEDIA_PLAYER_PLAYING || p->phase == MEDIA_PLAYER_PAUSED);
    p->phase = MEDIA_PLAYER_STOPPED;
    p->seek_to = PLAYER_SEEK_NONE;
    pthread_mutex_unlock(&p->lock);

    if (p->feeder_alive) {
        // Unpark a feeder waiting in PAUSED; one blocked in sound_write
        // wakes on the closed stream and exits through the same phase
        // check. A foreign stream (another app took the card) is not ours
        // to stop.
        if (live && stream_owned())
            sound_stop();
        pthread_cond_signal(&p->cv);
        pthread_join(p->feeder, NULL);
        p->feeder_alive = false;
    }
    // A stopped player returns to the start of the track.
    p->last_pos = 0;
    p->last_seek_applied = PLAYER_SEEK_NONE;
    LOG_INFO("media", "%s", "stop");
}

void media_player_seek(MediaPlayer *p, uint64_t rel_bytes)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->lock);
    if (!p->info_valid) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    rel_bytes = media_audio_align_to_frame(&p->info, rel_bytes);
    if (rel_bytes > p->info.data_size)
        rel_bytes = p->info.data_size;
    const bool feeder_live = p->feeder_alive && (p->phase == MEDIA_PLAYER_PLAYING || p->phase == MEDIA_PLAYER_PAUSED);
    // A live scrub already applied this exact offset: a release on the same
    // spot must not restart the stream a second time (another audible gap).
    if (feeder_live && rel_bytes == p->last_seek_applied) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    p->seek_to = p->info.data_start + rel_bytes;
    pthread_mutex_unlock(&p->lock);
    p->last_seek_applied = rel_bytes;

    if (!feeder_live) {
        // Finished, stopped or failed: a seek restarts playback at the
        // offset instead of being a dead control.
        media_player_start(p, p->path, rel_bytes);
        return;
    }

    // Break a write blocked on a full ring; the feeder re-reads the state
    // after the failed write and takes the seek branch. Only our own
    // stream may be torn down for the restart.
    if (stream_owned())
        sound_stop();
    pthread_cond_signal(&p->cv);
    // Hold the target during the restart so the position display does not
    // snap back to the pre-seek spot while the ring refills.
    p->last_pos = rel_bytes;
}

void media_player_snapshot(MediaPlayer *p, MediaPlayerSnapshot *out)
{
    if (!p || !out)
        return;
    pthread_mutex_lock(&p->lock);
    out->phase = p->phase;
    out->info_valid = p->info_valid;
    if (out->info_valid)
        out->info = p->info;
    else
        memset(&out->info, 0, sizeof(out->info));
    snprintf(out->error, sizeof(out->error), "%s", p->error_msg);
    pthread_mutex_unlock(&p->lock);
}

void media_player_position(MediaPlayer *p, uint64_t *rel_bytes, bool *clocking)
{
    if (!p || !rel_bytes || !clocking)
        return;
    MediaPlayerSnapshot snap;
    media_player_snapshot(p, &snap);

    uint64_t played = p->last_pos;
    bool clock = false;
    if (snap.phase == MEDIA_PLAYER_PLAYING || snap.phase == MEDIA_PLAYER_PAUSED) {
        struct sound_status status;
        if (sound_status(&status) == 0 && status.active && status.owned && snap.info_valid) {
            pthread_mutex_lock(&p->lock);
            uint64_t base = p->stream_base;
            pthread_mutex_unlock(&p->lock);
            if (base >= snap.info.data_start)
                played = base + status.played_bytes - snap.info.data_start;
            p->last_pos = played;
            clock = status.playing != 0;
        }
    }
    if (snap.phase == MEDIA_PLAYER_DONE && snap.info_valid) {
        // The ring drained fully: show the whole track, not the last polled
        // position (the final poll can lag the true end by a few ms).
        played = snap.info.data_size;
        p->last_pos = played;
    }
    if (snap.info_valid && played > snap.info.data_size)
        played = snap.info.data_size;
    *rel_bytes = played;
    *clocking = clock;
}
