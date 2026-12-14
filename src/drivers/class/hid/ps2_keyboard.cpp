#include <drivers/apic/ioapic.h>
#include <drivers/class/hid/input.h>
#include <drivers/class/hid/ps2_keyboard.h>
#include <kernel/arch/x86_64/io.h>
#include <kernel/arch/x86_64/pic.h>
#include <kernel/irq.h>
#include <kernel/scheduler.h>
#include <stdint.h>
#include <uapi/event.h>

extern "C" void signal_send_current(int sig);

// Keyboard buffer
#define KB_BUFFER_SIZE 256
static InputKey kb_buffer[KB_BUFFER_SIZE];
static uint32_t kb_buffer_start = 0;
static uint32_t kb_buffer_end = 0;

// Modifier states: bit 0 = left key, bit 1 = right key. Tracked per side so
// releasing one Shift/Ctrl/Alt while the other is still held keeps the modifier
// active (a single boolean dropped the still-held key).
static uint8_t shift_held = 0;
static uint8_t ctrl_held = 0;
static uint8_t alt_held = 0;
static uint8_t caps_lock = 0;
static uint8_t extended_scancode = 0; // For 0xE0 prefixed scancodes

static uint8_t mods_held()
{
    uint8_t mods = 0;
    if (shift_held)
        mods |= KEY_MOD_SHIFT;
    if (ctrl_held)
        mods |= KEY_MOD_CTRL;
    if (alt_held)
        mods |= KEY_MOD_ALT;
    return mods;
}

// Special key codes (KEY_UP_ARROW, KEY_SHIFT_LEFT, ...) come from uapi/event.h,
// the shared ABI every consumer decodes.

// US keyboard layout (lowercase)
static const char scancode_to_ascii[128] = {
    0,   27,   '1', '2', '3', '4', '5', '6',  '7', '8', '9', '0', '-', '=', '\b', '\t', 'q', 'w', 'e', 'r',  't',
    'y', 'u',  'i', 'o', 'p', '[', ']', '\n', 0,   'a', 's', 'd', 'f', 'g', 'h',  'j',  'k', 'l', ';', '\'', '`',
    0,   '\\', 'z', 'x', 'c', 'v', 'b', 'n',  'm', ',', '.', '/', 0,   '*', 0,    ' ',  0,   0,   0,   0,    0,
    0,   0,    0,   0,   0,   0,   0,   0,    0,   0,   0,   '-', 0,   0,   0,    '+',  0,   0,   0,   0,    0,
    0,   0,    0,   0,   0,   0,   0,   0,    0,   0,   0,   0,   0,   0,   0,    0,    0,   0,   0,   0,    0,
    0,   0,    0,   0,   0,   0,   0,   0,    0,   0,   0,   0,   0,   0,   0,    0,    0};

// Shifted characters
static const char scancode_to_ascii_shift[128] = {
    0,   27,  '!', '@', '#', '$', '%', '^',  '&', '*', '(', ')', '_', '+', '\b', '\t', 'Q', 'W', 'E', 'R', 'T',
    'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0,   'A', 'S', 'D', 'F', 'G', 'H',  'J',  'K', 'L', ':', '"', '~',
    0,   '|', 'Z', 'X', 'C', 'V', 'B', 'N',  'M', '<', '>', '?', 0,   '*', 0,    ' ',  0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,   '-', 0,   0,   0,    '+',  0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,   0,   0,   0,   0,    0,    0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,   0,   0,   0,   0,    0,    0};

static void push_char(char c)
{
    uint32_t tail = __atomic_load_n(&kb_buffer_end, __ATOMIC_RELAXED);
    uint32_t head = __atomic_load_n(&kb_buffer_start, __ATOMIC_ACQUIRE);
    if (tail - head < KB_BUFFER_SIZE) {
        kb_buffer[tail & (KB_BUFFER_SIZE - 1)] = {c, mods_held()};
        __atomic_store_n(&kb_buffer_end, tail + 1, __ATOMIC_RELEASE);
        scheduler_notify_input_waiters();
    }
}

// Set-1 extended (0xE0-prefixed) scancode to normalized navigation key.
// Returns false for extended keys that are not navigation (Super, etc.).
static bool extended_nav_key(uint8_t scancode, InputNavKey *out)
{
    switch (scancode) {
        case 0x48:
            *out = INPUT_NAV_UP;
            return true;
        case 0x50:
            *out = INPUT_NAV_DOWN;
            return true;
        case 0x4B:
            *out = INPUT_NAV_LEFT;
            return true;
        case 0x4D:
            *out = INPUT_NAV_RIGHT;
            return true;
        case 0x47:
            *out = INPUT_NAV_HOME;
            return true;
        case 0x4F:
            *out = INPUT_NAV_END;
            return true;
        case 0x53:
            *out = INPUT_NAV_DELETE;
            return true;
        case 0x52:
            *out = INPUT_NAV_INSERT;
            return true;
        case 0x49:
            *out = INPUT_NAV_PAGEUP;
            return true;
        case 0x51:
            *out = INPUT_NAV_PAGEDOWN;
            return true;
        default:
            return false;
    }
}

void ps2_keyboard_init()
{
    // Guard against floating bus on missing hardware (0xFF)
    if (inb(KEYBOARD_STATUS_PORT) == 0xFF) {
        return;
    }

    // Flush any pending data in the keyboard buffer
    uint32_t timeout = 1000;
    while (timeout-- && (inb(KEYBOARD_STATUS_PORT) & 0x01)) {
        inb(KEYBOARD_DATA_PORT);
    }

    if (apic_is_enabled() && ioapic_is_ready()) {
        ioapic_set_entry(1, irq_isa_to_vector(1));
        return;
    }

    pic_clear_mask(1);
}

void ps2_keyboard_handler()
{
    uint8_t scancode = inb(KEYBOARD_DATA_PORT);

    // Disabled via Settings: drop the scan code (the inb above already acks the
    // IRQ) so no new keys are buffered; the merged cursor/char state freezes.
    if (!input_device_enabled(INPUT_DEVICE_ID_PS2_KEYBOARD)) {
        extended_scancode = 0;
        return;
    }

    // Handle extended scancode prefix
    if (scancode == 0xE0) {
        extended_scancode = 1;
        return;
    }

    // Handle extended scancodes (arrow keys, Home, End, Delete, etc.)
    if (extended_scancode) {
        extended_scancode = 0;

        // Key release for extended keys
        if (scancode & 0x80) {
            uint8_t released = scancode & 0x7F;
            if (released == 0x1D) { // Right Ctrl release
                ctrl_held &= (uint8_t)~2u;
            } else if (released == 0x38) { // Right Alt release
                alt_held &= (uint8_t)~2u;
            }
            return;
        }

        // Extended key press
        if (scancode == 0x1D) { // Right Ctrl
            ctrl_held |= 2;
            return;
        }
        if (scancode == 0x38) { // Right Alt
            alt_held |= 2;
            return;
        }
        InputNavKey nav;
        if (extended_nav_key(scancode, &nav))
            push_char(input_nav_char(nav, mods_held()));
        return;
    }

    // Key release (standard keys)
    if (scancode & 0x80) {
        uint8_t released = scancode & 0x7F;
        if (released == 0x2A) { // Left Shift
            shift_held &= (uint8_t)~1u;
        } else if (released == 0x36) { // Right Shift
            shift_held &= (uint8_t)~2u;
        } else if (released == 0x1D) { // Left Ctrl
            ctrl_held &= (uint8_t)~1u;
        } else if (released == 0x38) { // Left Alt
            alt_held &= (uint8_t)~1u;
        }
        return;
    }

    // Key press (standard keys)
    if (scancode == 0x2A) { // Left Shift
        shift_held |= 1;
        return;
    }
    if (scancode == 0x36) { // Right Shift
        shift_held |= 2;
        return;
    }

    if (scancode == 0x1D) { // Left Ctrl
        ctrl_held |= 1;
        return;
    }

    if (scancode == 0x38) { // Left Alt
        alt_held |= 1;
        return;
    }

    if (scancode == 0x3A) { // Caps Lock
        caps_lock = !caps_lock;
        return;
    }

    char c;
    if (shift_held) {
        c = scancode_to_ascii_shift[scancode];
    } else {
        c = scancode_to_ascii[scancode];
    }

    // Alt+Space for Index trigger
    if (alt_held && c == ' ') {
        push_char(29); // Use GS (Group Separator) as Index trigger; push_char notifies
        return;
    }

    // Handle Ctrl key combinations - generate control codes
    if (ctrl_held && c != 0) {
        if (c == '\b') { // Ctrl+Backspace deletes the previous word
            push_char(KEY_CTRL_BACKSPACE);
            return;
        }
        char ctrl_c = input_ctrl_char(c);
        if (ctrl_c != 0) {
            if (ctrl_c == 3 && input_ctrl_c_to_signal()) {
                signal_send_current(2); // SIGINT
                return;
            }
            push_char(ctrl_c);
            return;
        }
    }

    // Handle Caps Lock for letters
    if (caps_lock && !ctrl_held) {
        if (c >= 'a' && c <= 'z') {
            c = c - 'a' + 'A';
        } else if (c >= 'A' && c <= 'Z') {
            c = c - 'A' + 'a';
        }
    }

    if (c != 0) {
        // push_char already notifies input waiters on a successful enqueue;
        // a second notify here doubled the sched-lock + IPI work per keystroke.
        push_char(c);
    }
}

uint8_t ps2_keyboard_has_char()
{
    uint32_t head = __atomic_load_n(&kb_buffer_start, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&kb_buffer_end, __ATOMIC_ACQUIRE);
    return head != tail;
}

bool ps2_keyboard_get_key(InputKey *out)
{
    uint32_t head = __atomic_load_n(&kb_buffer_start, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&kb_buffer_end, __ATOMIC_ACQUIRE);
    if (head == tail || !out) {
        return false;
    }
    *out = kb_buffer[head & (KB_BUFFER_SIZE - 1)];
    __atomic_store_n(&kb_buffer_start, head + 1, __ATOMIC_RELEASE);
    return true;
}
