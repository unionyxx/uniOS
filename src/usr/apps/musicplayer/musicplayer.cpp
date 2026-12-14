#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/event.h>

#include "../../libapp/app.h"
#include "../../libapp/widgets.h"
#include "../../libc/log.h"
#include "../../libc/path.h"
#include "../../libc/unistd.h"
#include "../../libmedia/media_player.h"

namespace {

// Live scrubbing: while the seek slider is dragged, the position is applied
// at most this often (each apply restarts the kernel stream at the offset).
constexpr uint64_t SCRUB_INTERVAL_MS = 200;
// Build-time system asset (staged like the wallpaper), not user data.
constexpr const char *DEMO_TRACK = "/usr/share/music/demo.wav";

// The transport (feeder thread, ownership, pause/seek/position) lives in
// libmedia's MediaPlayer; this app is only the control surface.
struct PlayerState
{
    MediaPlayer *player;

    // UI-only state (touched by the draw/event thread alone).
    bool seek_too_large_logged;
    uint64_t last_seen_played;        // idle poll: position at last repaint
    MediaPlayerPhase last_seen_phase; // idle poll: phase at last repaint
    uint64_t last_scrub_ticks;        // live scrub: last applied seek while dragging
    WidgetButton play;
    WidgetButton stop;
    WidgetButton demo;
    WidgetSlider seek;
    WidgetSlider volume;
};

void format_time(char *out, size_t cap, uint64_t seconds)
{
    snprintf(out, cap, "%u:%02u", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
}

uint64_t pcm_seconds(const media_audio_info *info, uint64_t payload_bytes)
{
    uint64_t frame = (uint64_t)info->sample_rate * info->channels * (info->bits_per_sample / 8);
    if (frame == 0)
        return 0;
    return payload_bytes / frame;
}

bool transport_available(const PlayerState *st)
{
    return media_player_has_card(st->player) && media_player_path(st->player)[0];
}

// Drawing ---------------------------------------------------------------------

void musicplayer_draw(App *app, Surface *canvas)
{
    PlayerState *st = (PlayerState *)app_user(app);
    const bool card_present = media_player_has_card(st->player);
    const char *path = media_player_path(st->player);

    gui_fill_surface(canvas, g_gui_style.app_bg);
    const int header_h = gui_headerbar_h();
    const int view_w = static_cast<int>(canvas->width);
    const int view_h = static_cast<int>(canvas->height) - header_h;
    const int pad = gui_space_3();
    const int content_x = pad;
    const int content_w = view_w - pad * 2;
    const int line_h = gui_line_height();
    const int title_h = gui_font_line_height(gui_font_title());
    const int control_h = gui_app_control_h();
    const int bar_h = gui_app_slider_compact_h();

    if (!path[0]) {
        // Compact empty state: art tile + message + demo action, centered.
        const int art = gui_scaled_metric(48);
        int rows = art + gui_space_2() + title_h + gui_space_0_5() + line_h;
        if (card_present)
            rows += gui_space_2() + control_h;
        int y = header_h + (view_h - rows) / 2;
        if (y < header_h + gui_space_1())
            y = header_h + gui_space_1();
        int art_x = content_x + (content_w - art) / 2;
        gui_fill_rounded_rect(canvas, art_x, y, art, art, gui_radius_sm(), g_gui_style.app_surface_alt);
        int gs = gui_scaled_metric(24);
        gui_draw_glyph(canvas, art_x + (art - gs) / 2, y + (art - gs) / 2, gs, GUI_GLYPH_MUSIC, g_gui_style.text_muted);
        y += art + gui_space_2();
        gui_draw_text_centered(canvas, gui_font_title(), y, "No track open", g_gui_style.text);
        y += title_h + gui_space_0_5();
        gui_draw_text_centered(canvas, gui_font_default(), y, "Open audio from Files, or play the demo.",
                               g_gui_style.text_muted);
        y += line_h + gui_space_2();
        if (card_present) {
            // The demo track is a system asset; playing it must not depend
            // on Files exposing a system path next to the user's Home.
            int demo_w = gui_scaled_metric(120);
            st->demo.rect = gui_rect_make(content_x + (content_w - demo_w) / 2, y, demo_w, control_h);
            widget_button_draw(canvas, &st->demo, "Play Demo", true, true);
        }
        return;
    }

    MediaPlayerSnapshot snap;
    media_player_snapshot(st->player, &snap);

    // The transport holds the last position across DONE/STOPPED and through
    // seek restarts; only a stream that is still ours clocks the display.
    uint64_t played_rel = 0;
    bool stream_clocking = false;
    media_player_position(st->player, &played_rel, &stream_clocking);

    // A track is only seekable while its payload fits the slider's uint32;
    // oversized tracks hide the bar and log once.
    bool seek_usable = snap.info_valid && snap.info.data_size > 0 && snap.info.data_size <= 0xFFFFFFFFu;
    if (snap.info_valid && snap.info.data_size > 0xFFFFFFFFu && !st->seek_too_large_logged) {
        st->seek_too_large_logged = true;
        LOG_INFO("musicplayer", "seek disabled: track too large");
    }

    // Format line (or the no-card notice: without a card there is no
    // transport to control, so the layout stops after the header).
    char meta_line[64];
    if (!card_present) {
        snprintf(meta_line, sizeof(meta_line), "No audio device detected");
    } else if (snap.info_valid) {
        snprintf(meta_line, sizeof(meta_line), "%u Hz, %s, 16-bit", snap.info.sample_rate,
                 snap.info.channels == 1 ? "mono" : "stereo");
    } else {
        meta_line[0] = '\0';
    }

    // Compact "now playing" card: art tile + name/meta header, a thin seek bar
    // flanked by elapsed/total, a centered transport cluster, then a thin
    // volume bar. The whole block is centered vertically in the view.
    const int art = gui_scaled_metric(44);
    int rows = art + gui_space_2();
    if (card_present) {
        if (seek_usable)
            rows += bar_h + gui_space_1();
        rows += control_h + gui_space_1();
        rows += bar_h + gui_space_1();
        rows += line_h;
    }
    int y = header_h + (view_h - rows) / 2;
    if (y < header_h + gui_space_1())
        y = header_h + gui_space_1();

    gui_fill_rounded_rect(canvas, content_x, y, art, art, gui_radius_sm(), g_gui_style.app_surface_alt);
    int gs = gui_scaled_metric(22);
    gui_draw_glyph(canvas, content_x + (art - gs) / 2, y + (art - gs) / 2, gs, GUI_GLYPH_MUSIC, g_gui_style.text_muted);
    int text_x = content_x + art + gui_space_2();
    int text_w = content_w - art - gui_space_2();
    gui_draw_text_clipped(canvas, gui_font_title(), text_x, y, text_w, path_basename(path), g_gui_style.text, 0);
    if (meta_line[0])
        gui_draw_text_clipped(canvas, gui_font_default(), text_x, y + title_h + gui_space_0_5(), text_w, meta_line,
                              g_gui_style.text_muted, 0);
    y += art + gui_space_2();

    if (!card_present)
        return; // no transport, nothing to control

    // Seek: elapsed / total flanking a thin draggable bar. While dragging, the
    // readout follows the dragged position (scrub preview), not the stream.
    if (seek_usable) {
        char cur[16], total[16];
        uint64_t shown_rel = st->seek.dragging ? st->seek.value : played_rel;
        format_time(cur, sizeof(cur), pcm_seconds(&snap.info, shown_rel));
        format_time(total, sizeof(total), pcm_seconds(&snap.info, snap.info.data_size));
        int cur_w = gui_measure_text(gui_font_default(), cur);
        int total_w = gui_measure_text(gui_font_default(), total);
        int bar_x = content_x + cur_w + gui_space_1();
        int bar_w = content_w - cur_w - total_w - gui_space_1() * 2;
        if (bar_w < gui_scaled_metric(40))
            bar_w = gui_scaled_metric(40);
        st->seek.rect = gui_rect_make(bar_x, y, bar_w, bar_h);
        if (!st->seek.dragging)
            st->seek.value = (uint32_t)played_rel;
        widget_slider_draw(canvas, &st->seek, nullptr, (uint32_t)snap.info.data_size);
        int ty = gui_align_text_y(gui_font_default(), y, bar_h);
        gui_draw_text(canvas, gui_font_default(), content_x, ty, cur, g_gui_style.text_muted, 0);
        gui_draw_text(canvas, gui_font_default(), content_x + content_w - total_w, ty, total, g_gui_style.text_muted,
                      0);
        y += bar_h + gui_space_1();
    }

    // Transport cluster: Play/Pause (primary) + Stop, centered.
    int play_w = gui_scaled_metric(96);
    int stop_w = gui_scaled_metric(72);
    int row_w = play_w + gui_space_1() + stop_w;
    int row_x = content_x + (content_w - row_w) / 2;
    st->play.rect = gui_rect_make(row_x, y, play_w, control_h);
    st->stop.rect = gui_rect_make(row_x + play_w + gui_space_1(), y, stop_w, control_h);
    bool active = transport_available(st) && snap.phase != MEDIA_PLAYER_EMPTY;
    widget_button_draw(canvas, &st->play, (snap.phase == MEDIA_PLAYER_PLAYING) ? "Pause" : "Play", true, active);
    widget_button_draw(canvas, &st->stop, "Stop", false, active);
    y += control_h + gui_space_1();

    // Volume: speaker glyph + thin bar + percent readout.
    {
        char pct[8];
        snprintf(pct, sizeof(pct), "%u%%", (unsigned)st->volume.value);
        int pct_w = gui_measure_text(gui_font_default(), pct);
        int vg = gui_scaled_metric(16);
        int bar_x = content_x + vg + gui_space_1();
        int bar_w = content_w - vg - gui_space_1() - pct_w - gui_space_1();
        if (bar_w < gui_scaled_metric(40))
            bar_w = gui_scaled_metric(40);
        st->volume.rect = gui_rect_make(bar_x, y, bar_w, bar_h);
        widget_slider_draw(canvas, &st->volume, nullptr, 100);
        int ty = gui_align_text_y(gui_font_default(), y, bar_h);
        gui_draw_glyph(canvas, content_x, y + (bar_h - vg) / 2, vg, GUI_GLYPH_VOLUME, g_gui_style.text_muted);
        gui_draw_text(canvas, gui_font_default(), content_x + content_w - pct_w, ty, pct, g_gui_style.text_muted, 0);
        y += bar_h + gui_space_1();
    }

    // Status line: transport state or the load/stream error.
    char status_line[96];
    uint32_t status_fg = g_gui_style.text_muted;
    if (snap.error[0]) {
        snprintf(status_line, sizeof(status_line), "%s", snap.error);
        status_fg = g_gui_style.text;
    } else {
        switch (snap.phase) {
            case MEDIA_PLAYER_PLAYING:
                if (!snap.info_valid)
                    snprintf(status_line, sizeof(status_line), "Opening...");
                else if (!stream_clocking)
                    snprintf(status_line, sizeof(status_line), "Buffering...");
                else
                    snprintf(status_line, sizeof(status_line), "Playing");
                break;
            case MEDIA_PLAYER_PAUSED:
                snprintf(status_line, sizeof(status_line), "Paused");
                break;
            case MEDIA_PLAYER_DONE:
                snprintf(status_line, sizeof(status_line), "Finished");
                break;
            case MEDIA_PLAYER_STOPPED:
                snprintf(status_line, sizeof(status_line), "Stopped");
                break;
            default:
                status_line[0] = '\0';
                break;
        }
    }
    if (status_line[0])
        gui_draw_text_centered(canvas, gui_font_default(), y, status_line, status_fg);
}

void musicplayer_idle(App *app)
{
    // The app draws only on invalidation, so playback progress would freeze
    // on the last input-driven frame. Repaint when the position advances (or
    // the transport flips phase with no input involved).
    PlayerState *st = (PlayerState *)app_user(app);
    if (!media_player_has_card(st->player))
        return;
    MediaPlayerSnapshot snap;
    media_player_snapshot(st->player, &snap);
    if (snap.phase != st->last_seen_phase) {
        st->last_seen_phase = snap.phase;
        app_invalidate_all(app);
    }
    if (snap.phase != MEDIA_PLAYER_PLAYING)
        return;
    uint64_t played_rel = 0;
    bool clocking = false;
    media_player_position(st->player, &played_rel, &clocking);
    if (played_rel != st->last_seen_played) {
        st->last_seen_played = played_rel;
        app_invalidate_all(app);
    }
}

void musicplayer_event(App *app, const Event *ev)
{
    PlayerState *st = (PlayerState *)app_user(app);
    MediaPlayerSnapshot snap;
    media_player_snapshot(st->player, &snap);
    if (!transport_available(st))
        snap.phase = MEDIA_PLAYER_EMPTY; // no path or card: widgets stay inert
    bool seek_enabled = snap.info_valid && snap.info.data_size > 0 && snap.info.data_size <= 0xFFFFFFFFu;

    switch (ev->type) {
        case EVT_MOUSE_MOVE: {
            // Slider drags are global: keep tracking after the pointer leaves
            // the slider rect until release. Otherwise feed the move for
            // hover tracking only.
            if (st->seek.dragging) {
                if (seek_enabled) {
                    widget_slider_event(&st->seek, ev, (uint32_t)snap.info.data_size);
                    // Live scrub: apply the dragged position while
                    // dragging, throttled - every apply restarts the
                    // kernel stream at the offset, and the release applies
                    // the final position. Paused playback has no audio to
                    // scrub: preview now, apply once on release.
                    if (snap.phase == MEDIA_PLAYER_PLAYING && get_ticks() - st->last_scrub_ticks >= SCRUB_INTERVAL_MS) {
                        st->last_scrub_ticks = get_ticks();
                        media_player_seek(st->player, st->seek.value);
                    }
                }
                app_invalidate_all(app);
            } else if (st->volume.dragging) {
                if (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED)
                    sound_volume(st->volume.value);
                app_invalidate_all(app);
            } else {
                bool changed = false;
                if (seek_enabled)
                    changed |=
                        (widget_slider_event(&st->seek, ev, (uint32_t)snap.info.data_size) & WIDGET_CHANGED) != 0;
                changed |= (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED) != 0;
                changed |= (widget_button_event(&st->play, ev) & WIDGET_CHANGED) != 0;
                changed |= (widget_button_event(&st->stop, ev) & WIDGET_CHANGED) != 0;
                if (!media_player_path(st->player)[0])
                    changed |= (widget_button_event(&st->demo, ev) & WIDGET_CHANGED) != 0;
                if (changed)
                    app_invalidate_all(app);
            }
            break;
        }

        case EVT_MOUSE_DOWN: {
            if (ev->mouse.button != 1)
                break;
            if (st->seek.dragging || st->volume.dragging)
                break;
            bool changed = false;
            if (seek_enabled)
                changed |= (widget_slider_event(&st->seek, ev, (uint32_t)snap.info.data_size) & WIDGET_CHANGED) != 0;
            changed |= (widget_slider_event(&st->volume, ev, 100) & WIDGET_CHANGED) != 0;
            // Buttons track the press here so release-to-apply can fire on UP.
            changed |= (widget_button_event(&st->play, ev) & WIDGET_CHANGED) != 0;
            changed |= (widget_button_event(&st->stop, ev) & WIDGET_CHANGED) != 0;
            if (!media_player_path(st->player)[0])
                changed |= (widget_button_event(&st->demo, ev) & WIDGET_CHANGED) != 0;
            if (changed)
                app_invalidate_all(app);
            break;
        }

        case EVT_MOUSE_UP: {
            if (ev->mouse.button != 1)
                break;
            int seek_ev = 0, vol_ev = 0;
            if (seek_enabled)
                seek_ev = widget_slider_event(&st->seek, ev, (uint32_t)snap.info.data_size);
            vol_ev = widget_slider_event(&st->volume, ev, 100);
            if ((seek_ev & WIDGET_CHANGED) || (vol_ev & WIDGET_CHANGED))
                app_invalidate_all(app);

            if (vol_ev & WIDGET_CLICKED)
                sound_volume(st->volume.value);

            if ((seek_ev & WIDGET_CLICKED) && seek_enabled) {
                // Slider max is the payload size, so value is already the
                // relative byte offset. Dead phases restart at the offset.
                media_player_seek(st->player, st->seek.value);
                app_invalidate_all(app);
            }

            if (widget_button_event(&st->play, ev) & WIDGET_CLICKED) {
                media_player_toggle(st->player);
                app_invalidate_all(app);
            }

            // The demo button exists only in the empty state: its rect
            // would otherwise stay stale after a track loads and silently
            // restart the demo on clicks in that area.
            if (!media_player_path(st->player)[0] && widget_button_event(&st->demo, ev) & WIDGET_CLICKED) {
                media_player_start(st->player, DEMO_TRACK, 0);
                app_invalidate_all(app);
            }

            if (widget_button_event(&st->stop, ev) & WIDGET_CLICKED) {
                media_player_stop(st->player);
                app_invalidate_all(app);
            }
            break;
        }

        case EVT_UNFOCUS:
        case EVT_MOUSE_LEAVE:
            // A drag that ended outside the window (the WM takes over the
            // pointer) would otherwise leave dragging stuck and swallow
            // every later MOUSE_DOWN (preferences.cpp does the same).
            widget_button_reset(&st->play);
            widget_button_reset(&st->stop);
            widget_button_reset(&st->demo);
            widget_slider_reset(&st->seek);
            widget_slider_reset(&st->volume);
            app_invalidate_all(app);
            break;

        default:
            break;
    }
}

void musicplayer_menus(App *app)
{
    (void)app;
    MenuModel model;
    gui_menu_model_reset(&model);
    app_menus_add_help(&model, 0);
    gui_menu_publish(&model);
}

} // namespace

extern "C" int main()
{
    static PlayerState st = {};
    st.player = media_player_create();
    if (!st.player)
        return 1;
    st.last_seen_played = ~(uint64_t)0;
    if (!media_player_has_card(st.player))
        LOG_INFO("musicplayer", "no audio device detected");

    char open_path[256];
    if (gui_open_request_take(open_path, sizeof(open_path))) {
        open_path[sizeof(open_path) - 1] = '\0';
        LOG_INFO("musicplayer", "open request: %s", open_path);
        media_player_start(st.player, open_path, 0);
    } else {
        LOG_INFO("musicplayer", "ready");
    }

    // Mirror the system volume into the slider; writes happen on user input.
    Registry *registry = gui_registry();
    st.volume.value = registry ? registry->volume_level : 100;
    if (st.volume.value > 100)
        st.volume.value = 100;
    // Media bars are slim label-less tracks, not the tall labeled settings rows.
    st.seek.compact = true;
    st.volume.compact = true;

    AppConfig config = {};
    config.title = "Music";
    config.width = gui_scaled_metric(360);
    config.height = gui_scaled_metric(240);
    // The min size guarantees the compact card (header + seek + transport +
    // volume + status) fits with margin; there is no narrow fallback layout.
    config.min_width = gui_scaled_metric(300);
    config.min_height = gui_scaled_metric(210);
    config.flags = WIN_FLAG_RESIZABLE;
    config.idle_ms = 33;
    config.on_draw = musicplayer_draw;
    config.on_event = musicplayer_event;
    config.on_idle = musicplayer_idle;
    config.on_menus = musicplayer_menus;

    int code = app_run(&config, &st);
    media_player_destroy(st.player);
    return code;
}
