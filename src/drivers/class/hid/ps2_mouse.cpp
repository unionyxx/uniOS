#include <boot/boot_info.h>
#include <drivers/apic/ioapic.h>
#include <drivers/class/hid/input.h>
#include <drivers/class/hid/ps2_mouse.h>
#include <kernel/arch/x86_64/io.h>
#include <kernel/arch/x86_64/pic.h>
#include <kernel/irq.h>
#include <kernel/scheduler.h>
#include <kernel/sync/spinlock.h>

extern const BootFramebuffer *g_framebuffer;

static Spinlock g_mouse_lock = SPINLOCK_INIT;
static MouseState state = {0, 0, false, false, false, 0};
static InputPointerAxis mouse_x_axis = {};
static InputPointerAxis mouse_y_axis = {};
static uint8_t mouse_cycle = 0;
static uint8_t mouse_packet_size = 3;
static int8_t mouse_byte[4];

// PS/2 mouse ports
#define MOUSE_DATA 0x60
#define MOUSE_STATUS 0x64
#define MOUSE_COMMAND 0x64

static void mouse_wait(uint8_t type)
{
    uint32_t timeout = 100000;
    if (type == 0) {
        // Wait for data
        while (timeout--) {
            if ((inb(MOUSE_STATUS) & 1) == 1)
                return;
        }
    } else {
        // Wait to send
        while (timeout--) {
            if ((inb(MOUSE_STATUS) & 2) == 0)
                return;
        }
    }
}

static void mouse_write(uint8_t data)
{
    mouse_wait(1);
    outb(MOUSE_COMMAND, 0xD4); // Tell controller we're sending to mouse
    mouse_wait(1);
    outb(MOUSE_DATA, data);
}

static uint8_t mouse_read()
{
    mouse_wait(0);
    return inb(MOUSE_DATA);
}

static bool mouse_expect_ack()
{
    return mouse_read() == 0xFA;
}

static bool mouse_set_sample_rate(uint8_t rate)
{
    mouse_write(0xF3);
    if (!mouse_expect_ack())
        return false;
    mouse_write(rate);
    return mouse_expect_ack();
}

static uint8_t mouse_get_device_id()
{
    mouse_write(0xF2);
    if (!mouse_expect_ack())
        return 0;
    return mouse_read();
}

void ps2_mouse_init()
{
    // Enable auxiliary device (mouse)
    mouse_wait(1);
    outb(MOUSE_COMMAND, 0xA8);

    // Enable interrupts
    mouse_wait(1);
    outb(MOUSE_COMMAND, 0x20); // Get compaq status
    mouse_wait(0);
    uint8_t status = inb(MOUSE_DATA) | 2; // Enable IRQ12
    mouse_wait(1);
    outb(MOUSE_COMMAND, 0x60); // Set compaq status
    mouse_wait(1);
    outb(MOUSE_DATA, status);

    // Use default settings
    mouse_write(0xF6);
    mouse_expect_ack();

    // IntelliMouse-compatible devices switch to 4-byte packets after this sample-rate sequence.
    if (mouse_set_sample_rate(200) && mouse_set_sample_rate(100) && mouse_set_sample_rate(80)) {
        uint8_t id = mouse_get_device_id();
        if (id == 3 || id == 4)
            mouse_packet_size = 4;
    }

    // Enable mouse
    mouse_write(0xF4);
    mouse_expect_ack();

    // Initialize position to center of screen
    if (g_framebuffer) {
        state.x = g_framebuffer->width / 2;
        state.y = g_framebuffer->height / 2;
    }
    input_pointer_axis_init(&mouse_x_axis, state.x);
    input_pointer_axis_init(&mouse_y_axis, state.y);

    if (apic_is_enabled() && ioapic_is_ready()) {
        ioapic_set_entry(12, irq_isa_to_vector(12));
        return;
    }

    // Unmask IRQ2 (cascade) and IRQ12 (mouse) in PIC
    pic_clear_mask(2);  // Enable cascade from slave PIC
    pic_clear_mask(12); // Enable mouse IRQ
}

void ps2_mouse_handler()
{
    uint8_t data = inb(MOUSE_DATA);
    uint64_t flags = spinlock_acquire_irqsave(&g_mouse_lock);

    // Disabled via Settings: drop the packet (the inb above already acks IRQ12)
    // so the frozen cursor position is preserved rather than snapping to origin.
    if (!input_device_enabled(INPUT_DEVICE_ID_PS2_MOUSE)) {
        mouse_cycle = 0;
        spinlock_release_irqrestore(&g_mouse_lock, flags);
        return;
    }

    switch (mouse_cycle) {
        case 0:
            mouse_byte[0] = data;
            if (data & 0x08) { // Validate byte (bit 3 always set)
                mouse_cycle++;
            }
            break;
        case 1:
            mouse_byte[1] = data;
            mouse_cycle++;
            break;
        case 2:
            mouse_byte[2] = data;
            if (mouse_packet_size > 3) {
                mouse_cycle++;
                break;
            }
            [[fallthrough]];
        case 3:
            if (mouse_packet_size > 3)
                mouse_byte[3] = data;
            mouse_cycle = 0;

            // Parse mouse packet
            state.left_button = mouse_byte[0] & 0x01;
            state.right_button = mouse_byte[0] & 0x02;
            state.middle_button = mouse_byte[0] & 0x04;

            // Update position
            int32_t dx = mouse_byte[1];
            int32_t dy = mouse_byte[2];

            // Handle sign extension
            if (mouse_byte[0] & 0x10)
                dx |= 0xFFFFFF00;
            if (mouse_byte[0] & 0x20)
                dy |= 0xFFFFFF00;

            const int32_t width = g_framebuffer ? static_cast<int32_t>(g_framebuffer->width) : INT32_MAX;
            const int32_t height = g_framebuffer ? static_cast<int32_t>(g_framebuffer->height) : INT32_MAX;
            state.x = input_pointer_axis_move(&mouse_x_axis, dx, width);
            state.y = input_pointer_axis_move(&mouse_y_axis, -dy, height); // Y is inverted

            if (mouse_packet_size > 3) {
                int8_t wheel = mouse_byte[3] & 0x0F;
                if (wheel & 0x08)
                    wheel |= (int8_t)0xF0;
                state.scroll_delta += wheel;
            }
            spinlock_release_irqrestore(&g_mouse_lock, flags);
            scheduler_notify_input_waiters();
            return;
    }
    spinlock_release_irqrestore(&g_mouse_lock, flags);
}

MouseState ps2_mouse_get_state()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_mouse_lock);
    MouseState copy = state;
    spinlock_release_irqrestore(&g_mouse_lock, flags);
    return copy;
}

int8_t ps2_mouse_get_scroll()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_mouse_lock);
    int8_t delta = state.scroll_delta;
    state.scroll_delta = 0;
    spinlock_release_irqrestore(&g_mouse_lock, flags);
    return delta;
}
