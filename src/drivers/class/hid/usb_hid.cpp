/**
 * @file usb_hid.cpp
 * @brief USB HID (Human Interface Device) driver for uniOS
 */

#include <drivers/bus/usb/usb.h>
#include <drivers/bus/usb/xhci/xhci.h>
#include <drivers/class/hid/hid_report_parser.h>
#include <drivers/class/hid/input.h>
#include <drivers/class/hid/usb_hid.h>
#include <kernel/debug.h>
#include <kernel/scheduler.h>
#include <kernel/sync/spinlock.h>
#include <kernel/time/timer.h>
#include <libk/kstd.h>
#include <libk/kstring.h>
#include <stddef.h>
#include <uapi/event.h>

// Keyboard state
static bool keyboard_available = false;
static bool keyboard_preferred = false;
static UsbDeviceInfo *keyboard_device = nullptr;
static HidKeyboardReport last_kbd_report = {0, 0, {0}};
static HidKeyboardReportSet keyboard_report_set = {};
static HidDecodedKeyboardReport last_decoded_report = {};
static bool keyboard_boot_protocol = false;
static bool keyboard_warned_unsupported = false;
static uint64_t keyboard_last_valid_report_tick = 0;
static bool caps_lock = false;

// Keyboard buffer
#define KB_BUFFER_SIZE 256
static InputKey kb_buffer[KB_BUFFER_SIZE];
static volatile uint8_t kb_head = 0;
static volatile uint8_t kb_tail = 0;

// Mouse state
static bool mouse_available = false;
static bool mouse_data_received = false;
static UsbDeviceInfo *mouse_device = nullptr;
static int32_t mouse_x = 0;
static int32_t mouse_y = 0;
static InputPointerAxis mouse_x_axis = {};
static InputPointerAxis mouse_y_axis = {};
static bool mouse_left = false;
static bool mouse_right = false;
static bool mouse_middle = false;
static int8_t mouse_scroll = 0;
static HidMouseReportSet mouse_report_set = {};
static bool mouse_boot_protocol = false;

// Screen dimensions
static int32_t screen_width = 1024;
static int32_t screen_height = 768;

// Key repeat (delay/rate come from the input settings layer so the Settings
// app can tune them via SYS_INPUT_SET_REPEAT_RATE). The held key's modifiers
// are stored so a repeat re-decodes exactly what the original press produced
// (arrows, Backspace and Ctrl combos included).
static uint8_t repeat_key = 0;
static uint8_t repeat_mods = 0;
static uint64_t repeat_start = 0;
static uint64_t repeat_last = 0;

static Spinlock g_kb_lock = SPINLOCK_INIT;
static Spinlock g_mouse_lock = SPINLOCK_INIT;

// Special key codes (KEY_UP_ARROW, KEY_HOME, ...) come from uapi/event.h, the
// shared ABI, so PS/2 and USB HID emit identical values.

// HID keycode to ASCII (lowercase)
static const char hid_to_ascii[128] = {
    0, 0, 0, 0, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u',
    'v', 'w', 'x', 'y', 'z', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '\n', 27, '\b', '\t', ' ', '-', '=', '[',
    ']', '\\', '#', ';', '\'', '`', ',', '.', '/', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // Navigation usages 0x4A..0x52 decode through
    // hid_nav_key() + input_nav_char(), not this table.
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '/', '*', '-', '+', '\n', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '.', 0, 0,
    0, '=', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

// HID keycode to ASCII (shifted)
static const char hid_to_ascii_shift[128] = {
    0,    0,   0,   0,   'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',  'P', 'Q',  'R',
    'S',  'T', 'U', 'V', 'W', 'X', 'Y', 'Z', '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '\n', 27,  '\b', '\t',
    ' ',  '_', '+', '{', '}', '|', '~', ':', '"', '~', '<', '>', '?', 0,   0,   0,   0,   0,   0,    0,   0,    0,
    0,    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   '/',  '*', '-',  '+',
    '\n', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '.', 0,   0,   0,   '=', 0,   0,   0,    0,   0,    0,
    0,    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0};

static bool key_was_pressed(uint8_t keycode)
{
    for (int i = 0; i < 6; i++) {
        if (last_kbd_report.keys[i] == keycode)
            return true;
    }
    return false;
}

static void kb_push(char c, uint8_t mods)
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_kb_lock);
    const uint8_t next = static_cast<uint8_t>((kb_tail + 1) % KB_BUFFER_SIZE);
    if (next != kb_head) {
        kb_buffer[kb_tail] = {c, mods};
        kb_tail = next;
    }
    spinlock_release_irqrestore(&g_kb_lock, sl_flags);
}

static void clear_repeat_state()
{
    repeat_key = 0;
    repeat_mods = 0;
    repeat_start = 0;
    repeat_last = 0;
}

static void reset_keyboard_decoder_state()
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_kb_lock);
    kb_head = 0;
    kb_tail = 0;
    spinlock_release_irqrestore(&g_kb_lock, sl_flags);

    last_kbd_report = {0, 0, {0}};
    hid_reset_keyboard_report_set(&keyboard_report_set);
    hid_reset_decoded_keyboard_report(&last_decoded_report);
    keyboard_boot_protocol = false;
    keyboard_warned_unsupported = false;
    keyboard_preferred = false;
    keyboard_last_valid_report_tick = 0;
    caps_lock = false;
    clear_repeat_state();
}

// HID navigation usages (Insert, Home..Up) normalized for the shared mapper.
static bool hid_nav_key(uint8_t key, InputNavKey *out)
{
    switch (key) {
        case 0x49:
            *out = INPUT_NAV_INSERT;
            return true;
        case 0x4A:
            *out = INPUT_NAV_HOME;
            return true;
        case 0x4B:
            *out = INPUT_NAV_PAGEUP;
            return true;
        case 0x4C:
            *out = INPUT_NAV_DELETE;
            return true;
        case 0x4D:
            *out = INPUT_NAV_END;
            return true;
        case 0x4E:
            *out = INPUT_NAV_PAGEDOWN;
            return true;
        case 0x4F:
            *out = INPUT_NAV_RIGHT;
            return true;
        case 0x50:
            *out = INPUT_NAV_LEFT;
            return true;
        case 0x51:
            *out = INPUT_NAV_DOWN;
            return true;
        case 0x52:
            *out = INPUT_NAV_UP;
            return true;
        default:
            return false;
    }
}

// Decode one HID usage under a KEY_MOD_* state into the character to enqueue
// (0 = nothing). Caps Lock flips Shift for letters only. Shared by the press
// path and key repeat so a held key repeats exactly what it first produced.
static char hid_decode_key(uint8_t key, uint8_t mods)
{
    InputNavKey nav;
    if (hid_nav_key(key, &nav))
        return input_nav_char(nav, mods);

    const bool ctrl = (mods & KEY_MOD_CTRL) != 0;
    const bool alt = (mods & KEY_MOD_ALT) != 0;
    bool use_shift = (mods & KEY_MOD_SHIFT) != 0;
    const char base = hid_to_ascii[key];
    if (caps_lock && base >= 'a' && base <= 'z')
        use_shift = !use_shift;
    const char c = use_shift ? hid_to_ascii_shift[key] : base;
    if (c == 0)
        return 0;
    if (alt && c == ' ')
        return 29; // Index launcher trigger (same as PS/2 Alt+Space)
    if (ctrl) {
        if (c == '\b')
            return KEY_CTRL_BACKSPACE;
        const char cc = input_ctrl_char(c);
        if (cc != 0)
            return cc;
    }
    return c;
}

static void handle_key_repeat()
{
    if (repeat_key == 0)
        return;
    // If the active keyboard was disabled mid-repeat, stop repeating.
    if (keyboard_device && !input_usb_slot_enabled(keyboard_device->slot_id)) {
        clear_repeat_state();
        return;
    }
    const uint64_t now = timer_get_ticks();
    if (now - repeat_start < input_repeat_delay_ms())
        return;
    if (now - repeat_last < input_repeat_rate_ms())
        return;

    const char c = hid_decode_key(repeat_key, repeat_mods);
    if (c)
        kb_push(c, repeat_mods);
    repeat_last = now;
}

static void queue_key_press(uint8_t key, uint8_t mods)
{
    if (key == 0 || key == 1 || key == 2 || key == 3 || key >= 128)
        return;

    if (key == 0x39) {
        caps_lock = !caps_lock;
        return;
    }

    const char c = hid_decode_key(key, mods);
    if (c == 0)
        return;
    kb_push(c, mods);
    // The launcher trigger is one-shot: repeating it would flap the Index.
    if (c == 29)
        return;
    repeat_key = key;
    repeat_mods = mods;
    repeat_start = timer_get_ticks();
    repeat_last = repeat_start;
}

static uint8_t hid_report_mods(uint8_t modifiers)
{
    uint8_t mods = 0;
    if (modifiers & (HID_MOD_LEFT_SHIFT | HID_MOD_RIGHT_SHIFT))
        mods |= KEY_MOD_SHIFT;
    if (modifiers & (HID_MOD_LEFT_CTRL | HID_MOD_RIGHT_CTRL))
        mods |= KEY_MOD_CTRL;
    if (modifiers & (HID_MOD_LEFT_ALT | HID_MOD_RIGHT_ALT))
        mods |= KEY_MOD_ALT;
    return mods;
}

static void process_boot_keyboard_report(const HidKeyboardReport *report)
{
    if (!report)
        return;

    bool has_rollover = false;
    for (int i = 0; i < 6; i++) {
        if (report->keys[i] == 1 || report->keys[i] == 2 || report->keys[i] == 3) {
            has_rollover = true;
            break;
        }
    }

    const uint8_t mods = hid_report_mods(report->modifiers);

    if (!has_rollover) {
        for (int i = 0; i < 6; i++) {
            const uint8_t key = report->keys[i];
            if (key == 0 || key >= 128 || key <= 3)
                continue;
            if (key_was_pressed(key))
                continue;
            queue_key_press(key, mods);
        }
    } else {
        clear_repeat_state();
    }

    bool repeat_key_held = false;
    if (repeat_key != 0) {
        for (int i = 0; i < 6; i++) {
            if (report->keys[i] == repeat_key) {
                repeat_key_held = true;
                break;
            }
        }
    }
    if (!repeat_key_held)
        repeat_key = 0;

    last_kbd_report = *report;
    keyboard_preferred = true;
    keyboard_last_valid_report_tick = timer_get_ticks();
}

static void process_decoded_keyboard_report(const HidDecodedKeyboardReport *report)
{
    if (!report)
        return;

    const uint8_t mods = hid_report_mods(report->modifiers);

    for (uint8_t i = 0; i < report->usage_count; i++) {
        const uint8_t usage = report->usages[i];
        if (usage <= 3 || usage >= 128)
            continue;
        if (hid_keyboard_report_has_usage(&last_decoded_report, usage))
            continue;
        queue_key_press(usage, mods);
    }

    if (repeat_key != 0 && !hid_keyboard_report_has_usage(report, repeat_key)) {
        repeat_key = 0;
    }

    last_decoded_report = *report;
    keyboard_preferred = true;
    keyboard_last_valid_report_tick = timer_get_ticks();
}

static bool hid_set_protocol(UsbDeviceInfo *dev, uint8_t iface, uint8_t protocol)
{
    if (!dev)
        return false;
    uint16_t transferred = 0;
    return xhci_control_transfer(dev->slot_id, 0x21, HID_REQ_SET_PROTOCOL, protocol, iface, 0, nullptr, &transferred,
                                 false);
}

static bool hid_set_idle(UsbDeviceInfo *dev, uint8_t iface, uint8_t duration)
{
    if (!dev)
        return false;
    uint16_t transferred = 0;
    return xhci_control_transfer(dev->slot_id, 0x21, HID_REQ_SET_IDLE, static_cast<uint16_t>(duration) << 8, iface, 0,
                                 nullptr, &transferred, false);
}

static bool fetch_hid_report_descriptor(UsbDeviceInfo *dev, uint8_t interface, uint16_t length,
                                        kstd::unique_ptr<uint8_t[]> &descriptor, uint16_t *transferred)
{
    if (!dev || length == 0 || length > 1024 || !transferred)
        return false;
    descriptor.reset(new uint8_t[length]);
    if (!descriptor)
        return false;
    *transferred = 0;
    return usb_get_hid_report_descriptor(dev->slot_id, interface, descriptor.get(), length, transferred) &&
           *transferred != 0;
}

static bool load_keyboard_report_layout(UsbDeviceInfo *dev)
{
    kstd::unique_ptr<uint8_t[]> descriptor;
    uint16_t transferred = 0;
    if (!fetch_hid_report_descriptor(dev, dev->kbd_interface, dev->kbd_report_desc_length, descriptor, &transferred))
        return false;

    hid_reset_keyboard_report_set(&keyboard_report_set);
    if (!hid_parse_keyboard_report_descriptor(descriptor.get(), transferred, &keyboard_report_set)) {
        hid_reset_keyboard_report_set(&keyboard_report_set);
        return false;
    }
    return true;
}

static bool load_mouse_report_layout(UsbDeviceInfo *dev)
{
    kstd::unique_ptr<uint8_t[]> descriptor;
    uint16_t transferred = 0;
    if (!fetch_hid_report_descriptor(dev, dev->mouse_interface, dev->mouse_report_desc_length, descriptor,
                                     &transferred))
        return false;

    hid_reset_mouse_report_set(&mouse_report_set);
    if (!hid_parse_mouse_report_descriptor(descriptor.get(), transferred, &mouse_report_set)) {
        hid_reset_mouse_report_set(&mouse_report_set);
        return false;
    }
    return true;
}

static void keyboard_interrupt_cb(uint8_t slot_id, uint8_t ep_num, void *data, uint16_t length)
{
    (void)ep_num;

    // Disabled via Settings: drop the report and stop any in-flight repeat so
    // the device freezes without buffering chars that spill on re-enable.
    if (!input_usb_slot_enabled(slot_id)) {
        clear_repeat_state();
        return;
    }

    if (!data || length == 0) {
        clear_repeat_state();
        scheduler_notify_input_waiters();
        return;
    }

    if (keyboard_boot_protocol) {
        if (length >= sizeof(HidKeyboardReport)) {
            process_boot_keyboard_report(reinterpret_cast<const HidKeyboardReport *>(data));
        } else {
            clear_repeat_state();
        }
        scheduler_notify_input_waiters();
        return;
    }

    if (keyboard_report_set.count == 0) {
        if (!keyboard_warned_unsupported) {
            KLOG(LogModule::Usb, LogLevel::Warn, "hid: unsupported keyboard report format, ignoring input safely");
            keyboard_warned_unsupported = true;
        }
        clear_repeat_state();
        scheduler_notify_input_waiters();
        return;
    }

    HidDecodedKeyboardReport decoded = {};
    switch (
        hid_decode_keyboard_report(&keyboard_report_set, reinterpret_cast<const uint8_t *>(data), length, &decoded)) {
        case HidDecodeStatus::Match:
            process_decoded_keyboard_report(&decoded);
            break;
        case HidDecodeStatus::Ignore:
            break;
        case HidDecodeStatus::Invalid:
        default:
            clear_repeat_state();
            break;
    }

    scheduler_notify_input_waiters();
}

static void apply_mouse_report(uint8_t buttons, int32_t dx, int32_t dy, int32_t wheel)
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_mouse_lock);
    mouse_left = (buttons & HID_MOUSE_LEFT) != 0;
    mouse_right = (buttons & HID_MOUSE_RIGHT) != 0;
    mouse_middle = (buttons & HID_MOUSE_MIDDLE) != 0;
    const int64_t scroll = static_cast<int64_t>(mouse_scroll) + wheel;
    mouse_scroll = static_cast<int8_t>(scroll > INT8_MAX ? INT8_MAX : (scroll < INT8_MIN ? INT8_MIN : scroll));
    mouse_x = input_pointer_axis_move(&mouse_x_axis, dx, screen_width);
    mouse_y = input_pointer_axis_move(&mouse_y_axis, dy, screen_height);

    mouse_available = true;
    mouse_data_received = true;
    spinlock_release_irqrestore(&g_mouse_lock, sl_flags);
}

static void process_mouse_report(const uint8_t *data, uint16_t length)
{
    if (!data || length == 0)
        return;

    if (mouse_report_set.count != 0) {
        HidDecodedMouseReport decoded = {};
        if (hid_decode_mouse_report(&mouse_report_set, data, length, &decoded) == HidDecodeStatus::Match)
            apply_mouse_report(decoded.buttons, decoded.x, decoded.y, decoded.wheel);
        return;
    }

    // Boot protocol has no report ID and guarantees buttons/X/Y. The fourth
    // byte is the widely implemented wheel extension, not a layout heuristic.
    if (mouse_boot_protocol && length >= 3) {
        apply_mouse_report(data[0], static_cast<int8_t>(data[1]), static_cast<int8_t>(data[2]),
                           length >= 4 ? static_cast<int8_t>(data[3]) : 0);
    }
}

static void mouse_interrupt_cb(uint8_t slot_id, uint8_t ep_num, void *data, uint16_t length)
{
    (void)ep_num;
    // Disabled via Settings: freeze this device's accumulated position by
    // dropping the report (do not zero the merged state, which would snap the
    // cursor to the origin).
    if (!input_usb_slot_enabled(slot_id))
        return;
    if (data && length != 0)
        process_mouse_report(static_cast<const uint8_t *>(data), length);
    scheduler_notify_input_waiters();
}

static void attach_keyboard(UsbDeviceInfo *dev)
{
    if (!dev || !dev->configured || !dev->has_keyboard || dev->kbd_endpoint == 0)
        return;

    keyboard_available = true;
    keyboard_device = dev;
    reset_keyboard_decoder_state();

    // Report protocol covers NKRO bitmaps, report IDs, and combo devices. Boot
    // protocol remains a fallback for devices with an unusable descriptor.
    if (!load_keyboard_report_layout(dev)) {
        if (dev->kbd_is_boot)
            keyboard_boot_protocol = hid_set_protocol(dev, dev->kbd_interface, HID_PROTOCOL_BOOT);
        if (!keyboard_boot_protocol) {
            KLOG(LogModule::Usb, LogLevel::Warn,
                 "hid: failed to parse keyboard report descriptor, ignoring unsupported input safely");
        }
    } else if (dev->kbd_is_boot && !hid_set_protocol(dev, dev->kbd_interface, HID_PROTOCOL_REPORT)) {
        hid_reset_keyboard_report_set(&keyboard_report_set);
        keyboard_boot_protocol = hid_set_protocol(dev, dev->kbd_interface, HID_PROTOCOL_BOOT);
        if (!keyboard_boot_protocol) {
            KLOG(LogModule::Usb, LogLevel::Warn, "hid: keyboard report protocol unavailable and boot fallback failed");
        }
    }

    hid_set_idle(dev, dev->kbd_interface, 0);
    xhci_register_interrupt_callback(dev->slot_id, dev->kbd_endpoint, keyboard_interrupt_cb);

    uint16_t packet_size = dev->kbd_max_packet ? dev->kbd_max_packet : sizeof(HidKeyboardReport);
    if (!keyboard_boot_protocol && keyboard_report_set.count != 0) {
        packet_size = 0;
        for (uint8_t i = 0; i < keyboard_report_set.count; i++) {
            const uint16_t size = static_cast<uint16_t>(keyboard_report_set.layouts[i].report_bytes +
                                                        (keyboard_report_set.uses_report_id ? 1u : 0u));
            if (size > packet_size)
                packet_size = size;
        }
    }
    if (packet_size > 64)
        packet_size = 64;
    if (!xhci_submit_interrupt_transfer(dev->slot_id, dev->kbd_endpoint, packet_size)) {
        KLOG(LogModule::Usb, LogLevel::Error, "hid: failed to arm keyboard interrupt endpoint (slot %d, EP %d)",
             dev->slot_id, dev->kbd_endpoint);
        keyboard_available = false;
        keyboard_device = nullptr;
        reset_keyboard_decoder_state();
        return;
    }
    KLOG(LogModule::Usb, LogLevel::Info, "hid: keyboard initialized (slot %d, EP %d)", dev->slot_id, dev->kbd_endpoint);
}

static void attach_mouse(UsbDeviceInfo *dev)
{
    if (!dev || !dev->configured || !dev->has_mouse || dev->mouse_endpoint == 0)
        return;

    mouse_available = true;
    mouse_device = dev;
    mouse_data_received = false;
    mouse_boot_protocol = false;
    hid_reset_mouse_report_set(&mouse_report_set);

    // Boot mouse has no standard wheel field. Prefer the real report layout so
    // wheels, report IDs, wider axes, and fractional sensitivity work on native
    // hardware; fall back to boot protocol only if that layout is unavailable.
    bool report_protocol = load_mouse_report_layout(dev);
    if (report_protocol && dev->mouse_is_boot && !hid_set_protocol(dev, dev->mouse_interface, HID_PROTOCOL_REPORT)) {
        hid_reset_mouse_report_set(&mouse_report_set);
        report_protocol = false;
    }
    if (!report_protocol) {
        if (dev->mouse_is_boot && hid_set_protocol(dev, dev->mouse_interface, HID_PROTOCOL_BOOT)) {
            mouse_boot_protocol = true;
            KLOG(LogModule::Usb, LogLevel::Info, "hid: mouse report protocol unavailable; using boot protocol");
        } else {
            KLOG(LogModule::Usb, LogLevel::Warn, "hid: no supported mouse report layout");
        }
    }

    hid_set_idle(dev, dev->mouse_interface, 0);
    mouse_x = screen_width / 2;
    mouse_y = screen_height / 2;
    input_pointer_axis_init(&mouse_x_axis, mouse_x);
    input_pointer_axis_init(&mouse_y_axis, mouse_y);

    xhci_register_interrupt_callback(dev->slot_id, dev->mouse_endpoint, mouse_interrupt_cb);
    uint16_t packet_size = dev->mouse_max_packet ? dev->mouse_max_packet : 64;
    if (mouse_report_set.count != 0) {
        packet_size = 0;
        for (uint8_t i = 0; i < mouse_report_set.count; i++) {
            const uint16_t size = static_cast<uint16_t>(mouse_report_set.layouts[i].report_bytes +
                                                        (mouse_report_set.uses_report_id ? 1u : 0u));
            if (size > packet_size)
                packet_size = size;
        }
    }
    if (packet_size > 64)
        packet_size = 64;
    if (!xhci_submit_interrupt_transfer(dev->slot_id, dev->mouse_endpoint, packet_size)) {
        KLOG(LogModule::Usb, LogLevel::Error, "hid: failed to arm mouse interrupt endpoint (slot %d, EP %d)",
             dev->slot_id, dev->mouse_endpoint);
        mouse_available = false;
        mouse_data_received = false;
        mouse_device = nullptr;
        return;
    }
    KLOG(LogModule::Usb, LogLevel::Info, "hid: mouse initialized (slot %d, EP %d)", dev->slot_id, dev->mouse_endpoint);
}

void usb_hid_device_connected(UsbDeviceInfo *dev)
{
    if (!dev || !dev->configured)
        return;
    if (dev->has_keyboard && dev->kbd_endpoint != 0)
        attach_keyboard(dev);
    if (dev->has_mouse && dev->mouse_endpoint != 0)
        attach_mouse(dev);
}

void usb_hid_device_disconnected(const UsbDeviceInfo *dev)
{
    if (dev && keyboard_device && keyboard_device->slot_id == dev->slot_id) {
        keyboard_available = false;
        keyboard_preferred = false;
        keyboard_device = nullptr;
        reset_keyboard_decoder_state();
    }

    if (dev && mouse_device && mouse_device->slot_id == dev->slot_id) {
        mouse_available = false;
        mouse_data_received = false;
        mouse_device = nullptr;
    }
}

void usb_hid_init()
{
    if (!keyboard_device)
        keyboard_device = usb_find_keyboard();
    if (!mouse_device)
        mouse_device = usb_find_mouse();
    keyboard_available = keyboard_device != nullptr;
    mouse_available = mouse_device != nullptr;

    KLOG(LogModule::Usb, LogLevel::Info, "hid: keyboard=%s mouse=%s", keyboard_available ? "yes" : "no",
         mouse_available ? "yes" : "no");
}

void usb_hid_update()
{
    usb_poll();

    if (keyboard_preferred && keyboard_device && repeat_key != 0 &&
        !xhci_interrupt_transfer_pending(keyboard_device->slot_id, keyboard_device->kbd_endpoint) &&
        timer_get_ticks() - keyboard_last_valid_report_tick > input_repeat_delay_ms()) {
        clear_repeat_state();
    }

    handle_key_repeat();
}

bool usb_hid_keyboard_available()
{
    return keyboard_available;
}
bool usb_hid_keyboard_preferred()
{
    return keyboard_preferred;
}
bool usb_hid_keyboard_has_char()
{
    return kb_head != kb_tail;
}

bool usb_hid_keyboard_get_key(InputKey *out)
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_kb_lock);
    if (kb_head == kb_tail || !out) {
        spinlock_release_irqrestore(&g_kb_lock, sl_flags);
        return false;
    }
    *out = kb_buffer[kb_head];
    kb_head = static_cast<uint8_t>((kb_head + 1) % KB_BUFFER_SIZE);
    spinlock_release_irqrestore(&g_kb_lock, sl_flags);
    return true;
}

bool usb_hid_mouse_available()
{
    return mouse_available && mouse_data_received;
}

void usb_hid_mouse_get_state(int32_t *x, int32_t *y, bool *left, bool *right, bool *middle)
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_mouse_lock);
    if (x)
        *x = mouse_x;
    if (y)
        *y = mouse_y;
    if (left)
        *left = mouse_left;
    if (right)
        *right = mouse_right;
    if (middle)
        *middle = mouse_middle;
    spinlock_release_irqrestore(&g_mouse_lock, sl_flags);
}

int8_t usb_hid_mouse_get_scroll()
{
    // Read-and-clear under the same lock process_mouse_report() accumulates
    // under; unlocked, a report landing between the read and the clear lost
    // its wheel delta.
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_mouse_lock);
    const int8_t delta = mouse_scroll;
    mouse_scroll = 0;
    spinlock_release_irqrestore(&g_mouse_lock, sl_flags);
    return delta;
}

void usb_hid_set_screen_size(int32_t width, int32_t height)
{
    screen_width = width;
    screen_height = height;
    mouse_x = width / 2;
    mouse_y = height / 2;
    input_pointer_axis_init(&mouse_x_axis, mouse_x);
    input_pointer_axis_init(&mouse_y_axis, mouse_y);
}

void usb_hid_set_debug(bool enabled)
{
    (void)enabled;
}
