#include <drivers/class/hid/input.h>
#include <kernel/ktest.h>
#include <uapi/event.h>
#include <uapi/input.h>

KTEST(input_pointer_linear_precision_and_clamping)
{
    InputPointerAxis axis = {};
    input_set_pointer_speed(256);
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 0, 1000), 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 7, 1000), 107);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, -20, 1000), 87);

    // A constant 2x multiplier is linear in both directions; there is no
    // threshold above which large deltas receive an additional boost.
    input_set_pointer_speed(512);
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 50, 1000), 200);
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, -50, 1000), 0);

    input_set_pointer_speed(128);
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 100, 1000), 150);

    // Two half-pixel reports make one pixel. No fraction is discarded between
    // reports, and negative motion follows the same rule in reverse.
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 1, 1000), 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 1, 1000), 101);
    input_pointer_axis_init(&axis, 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, -1, 1000), 100);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, -1, 1000), 99);

    // Clamping is on the fixed-point position itself, before integer rounding.
    input_set_pointer_speed(256);
    input_pointer_axis_init(&axis, 0);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, -1, 1920), 0);
    input_pointer_axis_init(&axis, 1919);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 1, 1920), 1919);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 100, 1920), 1919);
    KTEST_EXPECT_EQ(axis.position_q8, 1919LL << 8);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 1, 0), 0);

    // Setter limits still provide constant sensitivity, never acceleration.
    input_set_pointer_speed(0);
    KTEST_EXPECT_EQ(input_pointer_speed(), 16);
    input_pointer_axis_init(&axis, 0);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 256, 1000), 16);
    input_set_pointer_speed(100000);
    KTEST_EXPECT_EQ(input_pointer_speed(), 1024);
    input_pointer_axis_init(&axis, 0);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, 1, 1000), 4);

    // Extreme device deltas saturate at the requested screen limits without
    // overflowing either the fixed-point accumulator or the public coordinate.
    input_pointer_axis_init(&axis, 0);
    KTEST_EXPECT_EQ(input_pointer_axis_move(&axis, INT32_MAX, INT32_MAX), INT32_MAX - 1);
    input_pointer_axis_move(&axis, INT32_MIN, INT32_MAX);
    KTEST_EXPECT_EQ(axis.position_q8, 0);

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
    KTEST_EXPECT(nav_is(INPUT_NAV_END, 0, KEY_END));
    KTEST_EXPECT(nav_is(INPUT_NAV_END, KEY_MOD_CTRL, KEY_CTRL_END));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, 0, KEY_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, KEY_MOD_CTRL, KEY_CTRL_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_DELETE, KEY_MOD_SHIFT, KEY_SHIFT_DELETE));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, 0, KEY_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, KEY_MOD_CTRL, KEY_CTRL_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_INSERT, KEY_MOD_SHIFT, KEY_SHIFT_INSERT));
    KTEST_EXPECT(nav_is(INPUT_NAV_PAGEUP, KEY_MOD_SHIFT, KEY_PAGEUP));
    KTEST_EXPECT(nav_is(INPUT_NAV_PAGEDOWN, KEY_MOD_CTRL, KEY_PAGEDOWN));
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
