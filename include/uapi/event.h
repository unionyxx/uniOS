#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    EVT_NONE = 0,
    EVT_MOUSE_MOVE,
    EVT_MOUSE_DOWN,
    EVT_MOUSE_UP,
    EVT_MOUSE_SCROLL,
    EVT_KEY_DOWN,
    EVT_KEY_UP,
    EVT_WINDOW_RESIZE,
    EVT_WINDOW_CLOSE,
    // Lifecycle events posted by the WM so clients can keep hover/focus state
    // consistent without polling the registry.
    EVT_FOCUS,       // window's owner became the keyboard focus
    EVT_UNFOCUS,     // window's owner lost the keyboard focus
    EVT_MOUSE_LEAVE, // pointer left the window's client area (or the WM took over a drag)
} EventType;

typedef struct EventMouseData
{
    int32_t x, y;
    uint8_t button;
    int8_t scroll_x;
    int8_t scroll_y;
    uint8_t reserved;
} EventMouseData;

// Modifier bits carried alongside every key (EventKeyData.mods). They let GUI
// apps distinguish combos that collapse to the same character (Ctrl+Shift+C
// vs Ctrl+C, Alt+Tab vs Tab) without re-decoding scancodes.
enum
{
    KEY_MOD_SHIFT = 1 << 0,
    KEY_MOD_CTRL = 1 << 1,
    KEY_MOD_ALT = 1 << 2,
};

typedef struct EventKeyData
{
    char c;
    uint8_t mods; // KEY_MOD_* bits
} EventKeyData;

// Virtual key codes the HID drivers emit in EventKeyData.c for keys that have no
// ASCII representation (arrows, navigation, and their Shift/Ctrl selection and
// word-movement variants). Shared ABI so every app and the shell decode special
// keys identically instead of re-declaring the values. Printable keys arrive as
// their ASCII character; Ctrl+letter arrives as the control character 1..26.
// Navigation combos use distinct codes (not just mods) because the terminal
// forwards keys to the shell as a plain byte stream with no modifier sideband.
enum
{
    KEY_UP_ARROW = 0x80,
    KEY_DOWN_ARROW = 0x81,
    KEY_LEFT_ARROW = 0x82,
    KEY_RIGHT_ARROW = 0x83,
    KEY_HOME = 0x84,
    KEY_END = 0x85,
    KEY_DELETE = 0x86,
    KEY_PAGEUP = 0x87,
    KEY_PAGEDOWN = 0x88,
    KEY_INSERT = 0x89,
    KEY_SHIFT_LEFT = 0x90,
    KEY_SHIFT_RIGHT = 0x91,
    KEY_SHIFT_UP = 0x92,
    KEY_SHIFT_DOWN = 0x93,
    KEY_SHIFT_HOME = 0x94,
    KEY_SHIFT_END = 0x95,
    KEY_CTRL_LEFT = 0x96,
    KEY_CTRL_RIGHT = 0x97,
    KEY_CTRL_SHIFT_LEFT = 0x98,
    KEY_CTRL_SHIFT_RIGHT = 0x99,
    KEY_CTRL_HOME = 0x9A,
    KEY_CTRL_END = 0x9B,
    KEY_CTRL_BACKSPACE = 0x9C,
    KEY_CTRL_DELETE = 0x9D,
    KEY_SHIFT_INSERT = 0x9E, // paste (CUA alternative to Ctrl+V)
    KEY_CTRL_INSERT = 0x9F,  // copy (CUA alternative to Ctrl+C)
    KEY_SHIFT_DELETE = 0xA0, // cut (CUA alternative to Ctrl+X)
};

typedef struct EventResizeData
{
    int32_t width, height;
    uint32_t serial;
} EventResizeData;

typedef struct EventWindowData
{
    int window_id;
} EventWindowData;

struct Event
{
    EventType type;
    union
    {
        EventMouseData mouse;
        EventKeyData key;
        EventResizeData resize;
        EventWindowData window;
    };
};

#ifdef __cplusplus
}
#endif
