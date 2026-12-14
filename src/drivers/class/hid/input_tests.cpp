#include <drivers/class/hid/input.h>
#include <kernel/ktest.h>
#include <uapi/event.h>
#include <uapi/input.h>

// Verifies the pointer-speed multiplier math (Q8, 256 == 1.0x) and device-id
// validation. Only pure functions are exercised; no live device state is
// toggled so the boot-time cursor is unaffected.

KTEST(input_pointer_scaling)
{
    // Default 1.0x: identity.
    input_set_pointer_speed(256);
    KTEST_EXPECT_EQ(input_scale_pointer(0), 0);
    KTEST_EXPECT_EQ(input_scale_pointer(100), 100);
    KTEST_EXPECT_EQ(input_scale_pointer(-100), -100);

    // 2.0x: deltas double (both signs).
    input_set_pointer_speed(512);
    KTEST_EXPECT_EQ(input_scale_pointer(50), 100);
    KTEST_EXPECT_EQ(input_scale_pointer(-50), -100);

    // 0.5x: deltas halve.
    input_set_pointer_speed(128);
    KTEST_EXPECT_EQ(input_scale_pointer(100), 50);

    // Out-of-range multipliers clamp to [16, 1024]; the floor keeps the pointer
    // movable (a delta of 256 still yields 16px at the floor) rather than frozen.
    input_set_pointer_speed(0);
    KTEST_EXPECT_EQ(input_scale_pointer(256), 16);
    input_set_pointer_speed(1);
    KTEST_EXPECT_EQ(input_scale_pointer(256), 16);
    input_set_pointer_speed(100000);
    KTEST_EXPECT_EQ(input_scale_pointer(1), 4); // 1 * 1024 / 256

    // At the ceiling multiplier a near-max delta overflows int32 and clamps.
    KTEST_EXPECT_EQ(input_scale_pointer(2000000000), INT32_MAX);
    KTEST_EXPECT_EQ(input_scale_pointer(-2000000000), INT32_MIN);

    // Restore the default so the live cursor is unaffected after the suite.
    input_set_pointer_speed(256);
}

KTEST(input_device_id_validation)
{
    KTEST_EXPECT(input_is_valid_device_id(INPUT_DEVICE_ID_PS2_MOUSE));
    KTEST_EXPECT(input_is_valid_device_id(INPUT_DEVICE_ID_PS2_KEYBOARD));
    KTEST_EXPECT(input_is_valid_device_id(1));
    KTEST_EXPECT(input_is_valid_device_id(15));
    KTEST_EXPECT(!input_is_valid_device_id(0));
    KTEST_EXPECT(!input_is_valid_device_id(16));
    KTEST_EXPECT(!input_is_valid_device_id(0x100));
    KTEST_EXPECT(!input_is_valid_device_id(0xFFFFFFFFu));
}

// The shared navigation mapping both keyboard drivers use: plain, Shift
// (selection) and Ctrl (word movement) variants must agree across PS/2 and USB.
// KEY_* codes are unsigned byte values carried in a signed char, so compare
// through unsigned char exactly like the app-side decoders do.
static bool nav_is(InputNavKey key, uint8_t mods, int expect)
{
    return (unsigned char)input_nav_char(key, mods) == expect;
}

KTEST(input_nav_char_mapping)
{
    KTEST_EXPECT(nav_is(INPUT_NAV_LEFT, 0, KEY_LEFT_ARROW));
    KTEST_EXPECT(nav_is(INPUT_NAV_LEFT, KEY_MOD_SHIFT, KEY_SHIFT_LEFT));
    KTEST_EXPECT(nav_is(INPUT_NAV_LEFT, KEY_MOD_CTRL, KEY_CTRL_LEFT));
    KTEST_EXPECT(nav_is(INPUT_NAV_LEFT, KEY_MOD_CTRL | KEY_MOD_SHIFT, KEY_CTRL_SHIFT_LEFT));
    KTEST_EXPECT(nav_is(INPUT_NAV_RIGHT, 0, KEY_RIGHT_ARROW));
    KTEST_EXPECT(nav_is(INPUT_NAV_RIGHT, KEY_MOD_SHIFT, KEY_SHIFT_RIGHT));
    KTEST_EXPECT(nav_is(INPUT_NAV_RIGHT, KEY_MOD_CTRL, KEY_CTRL_RIGHT));
    KTEST_EXPECT(nav_is(INPUT_NAV_RIGHT, KEY_MOD_CTRL | KEY_MOD_SHIFT, KEY_CTRL_SHIFT_RIGHT));
    KTEST_EXPECT(nav_is(INPUT_NAV_UP, 0, KEY_UP_ARROW));
    KTEST_EXPECT(nav_is(INPUT_NAV_UP, KEY_MOD_SHIFT, KEY_SHIFT_UP));
    KTEST_EXPECT(nav_is(INPUT_NAV_DOWN, KEY_MOD_SHIFT, KEY_SHIFT_DOWN));
    KTEST_EXPECT(nav_is(INPUT_NAV_HOME, 0, KEY_HOME));
    KTEST_EXPECT(nav_is(INPUT_NAV_HOME, KEY_MOD_SHIFT, KEY_SHIFT_HOME));
    KTEST_EXPECT(nav_is(INPUT_NAV_HOME, KEY_MOD_CTRL, KEY_CTRL_HOME));
    KTEST_EXPECT(nav_is(INPUT_NAV_END, KEY_MOD_SHIFT, KEY_SHIFT_END));
    KTEST_EXPECT(nav_is(INPUT_NAV_END, KEY_MOD_CTRL, KEY_CTRL_END));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, 0, KEY_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, KEY_MOD_CTRL, KEY_CTRL_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, KEY_MOD_SHIFT, KEY_SHIFT_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, 0, KEY_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, KEY_MOD_CTRL, KEY_CTRL_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, KEY_MOD_SHIFT, KEY_SHIFT_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_PAGEUP, KEY_MOD_SHIFT, KEY_PAGEUP));
    KTEST_EXPECT(nav_is(INPUT_NAV_PAGEDOWN, KEY_MOD_CTRL, KEY_PAGEDOWN));
    // Alt alone never changes the navigation code.
    KTEST_EXPECT(nav_is(INPUT_NAV_LEFT, KEY_MOD_ALT, KEY_LEFT_ARROW));
}

KTEST(input_ctrl_char_mapping)
{
    KTEST_EXPECT_EQ(input_ctrl_char('a'), 1);
    KTEST_EXPECT_EQ(input_ctrl_char('z'), 26);
    KTEST_EXPECT_EQ(input_ctrl_char('A'), 1);
    KTEST_EXPECT_EQ(input_ctrl_char('Z'), 26);
    KTEST_EXPECT_EQ(input_ctrl_char('c'), 3);
    KTEST_EXPECT_EQ(input_ctrl_char('v'), 22);
    KTEST_EXPECT_EQ(input_ctrl_char('['), 27);
    KTEST_EXPECT_EQ(input_ctrl_char('{'), 27);
    KTEST_EXPECT_EQ(input_ctrl_char('1'), 0);
    KTEST_EXPECT_EQ(input_ctrl_char(' '), 0);
    KTEST_EXPECT_EQ(input_ctrl_char('\b'), 0);
}
