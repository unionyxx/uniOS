#include "wm_damage.h"
#include "wm_desktop.h"
#include "wm_main.h"
#include "wm_metrics.h"
#include "wm_overlays.h"
#include "wm_present.h"
#include "wm_render.h"
#include "wm_settings.h"
#include "wm_window.h"

// Generation trackers: consume registry-side requests exactly once per
// generation bump so a restarting client cannot replay a stale request.
static uint32_t g_last_settings_gen = 0;
static uint32_t g_last_storage_gen = 0;
static uint32_t g_last_notify_gen = 0;
static GuiThemeMode g_applied_theme_mode = GUI_THEME_LIGHT;
static uint32_t g_applied_accent_color = GUI_ACCENT_DEFAULT;

void wm_registry_sync_init(Registry *registry, GuiThemeMode initial_theme)
{
    g_last_settings_gen = registry->settings_generation;
    g_last_storage_gen = registry->storage_request_generation;
    g_last_notify_gen = registry->notify_generation;
    g_applied_theme_mode = initial_theme;
    g_applied_accent_color = registry->accent_color & 0x00FFFFFFu;
}

void wm_sync_registry(Registry *registry)
{
    // Theme settle follow-up: the chrome tint only re-locks (and the shadow
    // re-renders) when a compose pass runs after the resample window ends.
    // Without this scheduled redraw the flat, shadowless chrome built during
    // the settle window stays on screen until a mouse move or window event.
    static uint64_t s_resample_redraw_at = 0;
    if (s_resample_redraw_at != 0 && get_ticks() >= s_resample_redraw_at) {
        s_resample_redraw_at = 0;
        enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
    }

    if (registry->settings_generation != g_last_settings_gen) {
        g_last_settings_gen = registry->settings_generation;
        GuiThemeMode next_theme = registry->theme_mode == GUI_THEME_LIGHT ? GUI_THEME_LIGHT : GUI_THEME_DARK;
        uint32_t next_accent = registry->accent_color & 0x00FFFFFFu;
        bool theme_changed = next_theme != g_applied_theme_mode;
        bool accent_changed = next_accent != g_applied_accent_color;
        bool flags_changed = registry->system_flags != g_system_flags;
        bool transparency_changed = registry->transparency_level != g_control_center.transparency_level;

        g_system_flags = registry->system_flags;
        sync_control_center_state_from_registry(registry);

        if (accent_changed) {
            g_applied_accent_color = next_accent;
            gui_apply_accent_color(next_accent);
            if (!theme_changed) {
                recapture_shell_glass_sources(registry);
                enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
            }
        }
        if (theme_changed) {
            g_applied_theme_mode = next_theme;
            gui_apply_theme(next_theme);
            refresh_wm_metrics();
            wm_desktop_layout();
            // Metrics feed the cached opaque-cover fragments; rebuild them
            // against the new theme before the full-screen repaint composes.
            invalidate_window_visibility_cache();
            // Release every window's locked chrome tint and keep re-sampling
            // the live buffer for a short window: the sampled app-background
            // color belongs to the old theme and must follow the app's
            // re-themed canvas before it locks again.
            uint64_t resample_until = get_ticks() + 750;
            s_resample_redraw_at = resample_until + 1;
            for (int i = WM_FIRST_USER_WINDOW; i < g_window_count; i++) {
                invalidate_window_decoration_cache(g_windows[i]);
                g_windows[i].decoration_resample_until = resample_until;
            }
            reload_wallpaper(registry, true);
            recapture_shell_glass_sources(registry);
            enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
        } else if (flags_changed) {
            // System flags drive the menubar clock, the debug-stats overlay and
            // other chrome; repaint the full screen so every flag-driven region
            // updates regardless of which flag changed.
            enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
        }
        if (transparency_changed) {
            recapture_shell_glass_sources(registry);
            enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
        }
    }

    if (registry->storage_request_generation != g_last_storage_gen) {
        g_last_storage_gen = registry->storage_request_generation;
        if (!apply_storage_mode_request(registry, registry->storage_request_mode)) {
            registry->storage_mode = get_storage_mode();
            smp_wmb();
        }
    }

    // No unconditional SYS_STORAGE_GET_MODE poll here: only the WM may call
    // SYS_STORAGE_SET_MODE, and apply_storage_mode_request above mirrors every
    // accepted change (and resyncs on failure) into the registry. Polling it
    // once per loop was a pure syscall in the idle path.
    if (registry->wallpaper_reload_requested) {
        registry->wallpaper_reload_requested = false;
        reload_wallpaper(registry, true);
        recapture_shell_glass_sources(registry);
        enqueue_damage_rect(0, 0, static_cast<int>(g_screen.width), static_cast<int>(g_screen.height));
    }

    if (registry->cp_toggle_requested) {
        registry->cp_toggle_requested = false;
        smp_wmb();
        toggle_control_center();
    }

    if (registry->notify_generation != g_last_notify_gen) {
        g_last_notify_gen = registry->notify_generation;
        char notify_title[sizeof(registry->notify_title)];
        char notify_message[sizeof(registry->notify_message)];
        memcpy(notify_title, (const void *)registry->notify_title, sizeof(notify_title));
        memcpy(notify_message, (const void *)registry->notify_message, sizeof(notify_message));
        notify_title[sizeof(notify_title) - 1] = '\0';
        notify_message[sizeof(notify_message) - 1] = '\0';
        if (notify_title[0] || notify_message[0])
            wm_push_notification(notify_title, notify_message);
    }
}
