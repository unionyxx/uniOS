#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <uapi/input.h>

void input_poll();
bool input_keyboard_has_char();
char input_keyboard_get_char();

// One decoded keystroke: the character (ASCII, control code, or KEY_* virtual
// code from uapi/event.h) plus the modifier state at press time.
struct InputKey
{
    char c;
    uint8_t mods; // KEY_MOD_* bits
};
// Pops the next keystroke from the merged keyboard stream (USB preferred).
// Returns false when no key is pending. input_keyboard_get_char() is the
// mods-discarding variant for raw byte consumers (serial-style stdin).
bool input_keyboard_get_key(InputKey *out);

// Navigation keys normalized across the PS/2 set-1 and USB HID scancode spaces.
// Both drivers translate their own scancodes into this enum and share the
// modifier mapping below, so the two keyboards emit identical virtual codes.
enum InputNavKey
{
    INPUT_NAV_LEFT,
    INPUT_NAV_RIGHT,
    INPUT_NAV_UP,
    INPUT_NAV_DOWN,
    INPUT_NAV_HOME,
    INPUT_NAV_END,
    INPUT_NAV_DELETE,
    INPUT_NAV_INSERT,
    INPUT_NAV_PAGEUP,
    INPUT_NAV_PAGEDOWN,
};
// Virtual KEY_* code for a navigation key under the given KEY_MOD_* state.
char input_nav_char(InputNavKey key, uint8_t mods);
// Control code for Ctrl+<char> (a-z/A-Z -> 1..26, '['/'{' -> ESC), or 0 when
// the character has no Ctrl mapping.
char input_ctrl_char(char c);
struct InputMouseState
{
    int32_t x;
    int32_t y;
    bool left;
    bool right;
    bool middle;
    int8_t scroll_delta;
};

void input_mouse_get_state(InputMouseState *state);
void input_set_screen_size(int32_t width, int32_t height);

// --- Input device settings (kernel-internal; driven by SYS_INPUT_* syscalls) ---
//
// Pointer speed is a Q8 multiplier (units of 1/256): 256 == 1.0x. It scales raw
// mouse deltas before position accumulation, orthogonal to the per-driver
// acceleration curve. Repeat delay/rate drive the USB HID software key-repeat
// path. Per-device enable flags gate whether a source contributes events; a
// disabled device is enumerated but its movement/keys are dropped at the merge
// layer.
struct InputPointerAxis
{
    int64_t position_q8;
};
void input_pointer_axis_init(InputPointerAxis *axis, int32_t position);
// Linear sensitivity only. Fractional deltas stay in position_q8 instead of
// being truncated, and no speed- or time-dependent acceleration is applied.
int32_t input_pointer_axis_move(InputPointerAxis *axis, int32_t raw_delta, int32_t limit);
uint32_t input_pointer_speed(void);
uint32_t input_repeat_delay_ms(void);
uint32_t input_repeat_rate_ms(void);
bool input_usb_slot_enabled(uint8_t slot);
bool input_device_enabled(uint32_t id);
bool input_is_valid_device_id(uint32_t id);
void input_set_pointer_speed(uint32_t multiplier);
void input_set_repeat_rate(uint32_t delay_ms, uint32_t rate_ms);
void input_set_device_enabled(uint32_t id, bool enabled);
size_t input_enum_devices(InputDeviceInfo *out, size_t max_count);
