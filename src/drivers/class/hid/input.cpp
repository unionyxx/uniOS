#include <drivers/bus/usb/usb.h>
#include <drivers/bus/usb/xhci/xhci.h>
#include <drivers/class/hid/input.h>
#include <drivers/class/hid/ps2_keyboard.h>
#include <drivers/class/hid/ps2_mouse.h>
#include <drivers/class/hid/usb_hid.h>
#include <drivers/video/framebuffer.h>
#include <uapi/event.h>

// Input device settings (driven by SYS_INPUT_* syscalls). Reads happen from
// IRQ context, so these are volatile and setters issue a full barrier. USB
// device enable is a 16-bit bitmask (one bit per xHCI slot) defaulting to all
// enabled without a per-element initializer.
static volatile uint32_t g_pointer_speed = 256; // Q8: 256 == 1.0x
static volatile uint32_t g_repeat_delay_ms = 500;
static volatile uint32_t g_repeat_rate_ms = 33;
static volatile bool g_ps2_mouse_enabled = true;
static volatile bool g_ps2_keyboard_enabled = true;
static volatile uint16_t g_usb_enabled_mask = 0xFFFFu;

void input_poll()
{
    // Re-entrancy guard: a plain bool test-and-set can be passed by two cores
    // simultaneously, so entry must be an atomic exchange (single winner) and
    // exit a release store pairing with the acquire on entry.
    static bool in_input_poll = false;
    if (__atomic_exchange_n(&in_input_poll, true, __ATOMIC_ACQUIRE))
        return;

    // Full USB polling can sleep and enumerate devices, so it must not run
    // from timer/IRQ-driven input paths.
    usb_hid_update();

    __atomic_store_n(&in_input_poll, false, __ATOMIC_RELEASE);
}

bool input_keyboard_has_char()
{
    if (usb_hid_keyboard_preferred()) {
        return usb_hid_keyboard_has_char();
    }
    if (usb_hid_keyboard_has_char())
        return true;
    return ps2_keyboard_has_char();
}

bool input_keyboard_get_key(InputKey *out)
{
    if (!out)
        return false;
    if (usb_hid_keyboard_preferred())
        return usb_hid_keyboard_get_key(out);
    if (usb_hid_keyboard_has_char())
        return usb_hid_keyboard_get_key(out);
    return ps2_keyboard_get_key(out);
}

char input_keyboard_get_char()
{
    InputKey key = {};
    if (!input_keyboard_get_key(&key))
        return 0;
    return key.c;
}

// Shared navigation-key mapping: both keyboard drivers normalize their
// scancodes to InputNavKey and call this, so PS/2 and USB emit identical
// KEY_* virtual codes for every Shift/Ctrl combination.
char input_nav_char(InputNavKey key, uint8_t mods)
{
    const bool shift = (mods & KEY_MOD_SHIFT) != 0;
    const bool ctrl = (mods & KEY_MOD_CTRL) != 0;
    switch (key) {
        case INPUT_NAV_LEFT:
            if (ctrl)
                return shift ? KEY_CTRL_SHIFT_LEFT : KEY_CTRL_LEFT;
            return shift ? KEY_SHIFT_LEFT : KEY_LEFT_ARROW;
        case INPUT_NAV_RIGHT:
            if (ctrl)
                return shift ? KEY_CTRL_SHIFT_RIGHT : KEY_CTRL_RIGHT;
            return shift ? KEY_SHIFT_RIGHT : KEY_RIGHT_ARROW;
        case INPUT_NAV_UP:
            return shift ? KEY_SHIFT_UP : KEY_UP_ARROW;
        case INPUT_NAV_DOWN:
            return shift ? KEY_SHIFT_DOWN : KEY_DOWN_ARROW;
        case INPUT_NAV_HOME:
            if (ctrl)
                return KEY_CTRL_HOME;
            return shift ? KEY_SHIFT_HOME : KEY_HOME;
        case INPUT_NAV_END:
            if (ctrl)
                return KEY_CTRL_END;
            return shift ? KEY_SHIFT_END : KEY_END;
        case INPUT_NAV_DELETE:
            if (ctrl)
                return KEY_CTRL_DELETE;
            return shift ? KEY_SHIFT_DELETE : KEY_DELETE;
        case INPUT_NAV_INSERT:
            if (ctrl)
                return KEY_CTRL_INSERT;
            return shift ? KEY_SHIFT_INSERT : KEY_INSERT;
        case INPUT_NAV_PAGEUP:
            return KEY_PAGEUP;
        case INPUT_NAV_PAGEDOWN:
            return KEY_PAGEDOWN;
    }
    return 0;
}

char input_ctrl_char(char c)
{
    if (c >= 'a' && c <= 'z')
        return (char)(c - 'a' + 1);
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 1);
    if (c == '[' || c == '{')
        return 27; // Ctrl+[ is ESC
    return 0;
}

void input_mouse_get_state(InputMouseState *state)
{
    if (!state)
        return;
    state->scroll_delta = 0;

    MouseState ps2_mouse = ps2_mouse_get_state();
    state->x = ps2_mouse.x;
    state->y = ps2_mouse.y;
    state->left = ps2_mouse.left_button;
    state->right = ps2_mouse.right_button;
    state->middle = ps2_mouse.middle_button;
    state->scroll_delta = ps2_mouse_get_scroll();

    if (usb_hid_mouse_available()) {
        int32_t usb_x, usb_y;
        bool left, right, middle;
        usb_hid_mouse_get_state(&usb_x, &usb_y, &left, &right, &middle);
        state->x = usb_x;
        state->y = usb_y;
        state->left = left;
        state->right = right;
        state->middle = middle;
        int8_t usb_scroll = usb_hid_mouse_get_scroll();
        if (usb_scroll != 0)
            state->scroll_delta = usb_scroll;
    }
}

void input_set_screen_size(int32_t width, int32_t height)
{
    usb_hid_set_screen_size(width, height);
}

// --- Input device settings (driven by SYS_INPUT_* syscalls) -----------------
// Globals live at the top of the file so the merge functions can gate PS/2
// sources. Setters clamp + fence; getters return the volatile scalar.

void input_pointer_axis_init(InputPointerAxis *axis, int32_t position)
{
    if (axis)
        axis->position_q8 = static_cast<int64_t>(position) * 256;
}

int32_t input_pointer_axis_move(InputPointerAxis *axis, int32_t raw_delta, int32_t limit)
{
    if (!axis || limit <= 0)
        return 0;

    // position_q8 and the sensitivity multiplier have the same 1/256 unit, so
    // this is the exact linear transformation with no per-report truncation.
    axis->position_q8 += static_cast<int64_t>(raw_delta) * g_pointer_speed;
    const int64_t maximum = static_cast<int64_t>(limit - 1) * 256;
    if (axis->position_q8 < 0)
        axis->position_q8 = 0;
    else if (axis->position_q8 > maximum)
        axis->position_q8 = maximum;

    // Screen coordinates are integral, but the fractional position remains
    // stored for the next report. Ties-to-even avoids biasing exact half-pixel
    // steps in either direction.
    int64_t rounded = axis->position_q8 / 256;
    const uint8_t fraction = static_cast<uint8_t>(axis->position_q8 % 256);
    if (fraction > 128 || (fraction == 128 && rounded % 2 != 0))
        rounded++;
    return static_cast<int32_t>(rounded);
}

uint32_t input_pointer_speed(void)
{
    return g_pointer_speed;
}

uint32_t input_repeat_delay_ms(void)
{
    return g_repeat_delay_ms;
}

uint32_t input_repeat_rate_ms(void)
{
    return g_repeat_rate_ms;
}

bool input_usb_slot_enabled(uint8_t slot)
{
    if (slot == 0 || slot >= USB_MAX_DEVICES)
        return true; // unknown slot: never block input
    return (g_usb_enabled_mask >> slot) & 1u;
}

bool input_device_enabled(uint32_t id)
{
    if (id == INPUT_DEVICE_ID_PS2_MOUSE)
        return g_ps2_mouse_enabled;
    if (id == INPUT_DEVICE_ID_PS2_KEYBOARD)
        return g_ps2_keyboard_enabled;
    return input_usb_slot_enabled((uint8_t)id);
}

bool input_is_valid_device_id(uint32_t id)
{
    if (id == INPUT_DEVICE_ID_PS2_MOUSE || id == INPUT_DEVICE_ID_PS2_KEYBOARD)
        return true;
    return id >= 1 && id < USB_MAX_DEVICES;
}

void input_set_pointer_speed(uint32_t multiplier)
{
    if (multiplier < 16)
        multiplier = 16;
    if (multiplier > 1024)
        multiplier = 1024;
    g_pointer_speed = multiplier;
    __sync_synchronize();
}

void input_set_repeat_rate(uint32_t delay_ms, uint32_t rate_ms)
{
    if (delay_ms < 50)
        delay_ms = 50;
    if (delay_ms > 2000)
        delay_ms = 2000;
    if (rate_ms < 10)
        rate_ms = 10;
    if (rate_ms > 500)
        rate_ms = 500;
    g_repeat_delay_ms = delay_ms;
    g_repeat_rate_ms = rate_ms;
    __sync_synchronize();
}

void input_set_device_enabled(uint32_t id, bool enabled)
{
    if (id == INPUT_DEVICE_ID_PS2_MOUSE) {
        g_ps2_mouse_enabled = enabled;
    } else if (id == INPUT_DEVICE_ID_PS2_KEYBOARD) {
        g_ps2_keyboard_enabled = enabled;
    } else if (id >= 1 && id < USB_MAX_DEVICES) {
        if (enabled)
            g_usb_enabled_mask |= (uint16_t)(1u << id);
        else
            g_usb_enabled_mask &= (uint16_t)~(1u << id);
    }
    __sync_synchronize();
}

static void set_input_device_name(InputDeviceInfo &info, const char *name)
{
    size_t i = 0;
    if (name) {
        for (; i + 1 < INPUT_DEVICE_NAME_MAX && name[i]; i++)
            info.name[i] = name[i];
    }
    info.name[i] = '\0';
}

static size_t push_input_device(InputDeviceInfo *out, size_t max_count, size_t count, InputDeviceKind kind, uint32_t id,
                                uint16_t vendor, uint16_t product, const char *name, bool present, bool enabled)
{
    if (count < max_count && out) {
        InputDeviceInfo &info = out[count];
        info.id = id;
        info.kind = kind;
        info.vendor_id = vendor;
        info.product_id = product;
        info.present = present;
        info.enabled = enabled;
        set_input_device_name(info, name);
    }
    return count + 1;
}

size_t input_enum_devices(InputDeviceInfo *out, size_t max_count)
{
    size_t count = 0;
    count = push_input_device(out, max_count, count, INPUT_DEVICE_PS2_MOUSE, INPUT_DEVICE_ID_PS2_MOUSE, 0, 0,
                              "PS/2 Mouse", true, g_ps2_mouse_enabled);
    count = push_input_device(out, max_count, count, INPUT_DEVICE_PS2_KEYBOARD, INPUT_DEVICE_ID_PS2_KEYBOARD, 0, 0,
                              "PS/2 Keyboard", true, g_ps2_keyboard_enabled);

    int usb_count = usb_get_device_count();
    for (int i = 0; i < usb_count; i++) {
        UsbDeviceInfo *dev = usb_get_device(i);
        if (!dev)
            continue;
        bool present = dev->configured;
        if (dev->has_mouse)
            count = push_input_device(out, max_count, count, INPUT_DEVICE_USB_MOUSE, dev->slot_id, dev->vendor_id,
                                      dev->product_id, "USB Mouse", present, input_usb_slot_enabled(dev->slot_id));
        if (dev->has_keyboard)
            count = push_input_device(out, max_count, count, INPUT_DEVICE_USB_KEYBOARD, dev->slot_id, dev->vendor_id,
                                      dev->product_id, "USB Keyboard", present, input_usb_slot_enabled(dev->slot_id));
    }
    return count;
}
