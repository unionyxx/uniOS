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

typedef struct EventKeyData
{
    char c;
    uint8_t scancode;
} EventKeyData;

// Virtual key codes the HID drivers emit in EventKeyData.c for keys that have no
// ASCII representation (arrows, navigation, and Shift+arrow selection variants).
// Shared ABI so every app and the shell decode special keys identically instead
// of re-declaring the values. Printable keys arrive as their ASCII character.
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
    KEY_SHIFT_LEFT = 0x90,
    KEY_SHIFT_RIGHT = 0x91,
    KEY_SHIFT_UP = 0x92,
    KEY_SHIFT_DOWN = 0x93,
    KEY_SHIFT_HOME = 0x94,
    KEY_SHIFT_END = 0x95,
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
