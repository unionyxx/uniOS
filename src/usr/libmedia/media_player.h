#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "media_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

// Threaded WAV transport over the single kernel sound stream. Owns the feeder
// thread, stream ownership, pause/resume/stop/seek and the played-position
// hold, so a player UI only draws snapshots and issues commands. The kernel
// stream is global: another app's open displaces ours, observed through
// sound_status, never guessed from phases.
//
// Threading contract: every command and query below runs on the UI thread;
// the feeder thread is internal. last-position state is UI-thread-only.

typedef enum MediaPlayerPhase
{
    MEDIA_PLAYER_EMPTY,   // no track ever started
    MEDIA_PLAYER_PLAYING, // feeder running, card clocking out samples
    MEDIA_PLAYER_PAUSED,  // feeder parked on the condvar, card paused
    MEDIA_PLAYER_DONE,    // feeder reached EOF and the card drained
    MEDIA_PLAYER_STOPPED, // stopped by the user or displaced by another app
    MEDIA_PLAYER_ERROR    // load or stream failed
} MediaPlayerPhase;

typedef struct MediaPlayer MediaPlayer;

typedef struct MediaPlayerSnapshot
{
    MediaPlayerPhase phase;
    struct media_audio_info info;
    bool info_valid; // feeder published info
    char error[128];
} MediaPlayerSnapshot;

MediaPlayer *media_player_create(void);
// Stops and joins the feeder, then releases the player.
void media_player_destroy(MediaPlayer *p);

// Card presence sampled at create (the transport is inert without one).
bool media_player_has_card(const MediaPlayer *p);
// Path of the loaded track ("" before the first start). UI-thread reads.
const char *media_player_path(const MediaPlayer *p);

// (Re)start playback of path at a relative payload offset (frame-aligned).
// Reaps or stops any previous feeder first. Inert without a card.
void media_player_start(MediaPlayer *p, const char *path, uint64_t start_rel);
// PLAYING -> PAUSED, PAUSED -> PLAYING, any other phase restarts from 0.
void media_player_toggle(MediaPlayer *p);
// Stop and return to the start of the track. A foreign stream is not ours
// to stop.
void media_player_stop(MediaPlayer *p);
// Seek to a relative payload offset; a dead phase restarts at the offset.
void media_player_seek(MediaPlayer *p, uint64_t rel_bytes);

// Consistent phase/info/error view for drawing.
void media_player_snapshot(MediaPlayer *p, MediaPlayerSnapshot *out);
// Played payload bytes, held across DONE/STOPPED and through seek restarts,
// plus whether the card is currently clocking. Only a stream that is still
// ours is a valid position source; otherwise the held position is returned.
void media_player_position(MediaPlayer *p, uint64_t *rel_bytes, bool *clocking);

#ifdef __cplusplus
}
#endif
