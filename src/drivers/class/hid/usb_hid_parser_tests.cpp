#include <drivers/class/hid/hid_report_parser.h>
#include <drivers/class/hid/usb_hid.h>
#include <kernel/ktest.h>

namespace {
constexpr uint8_t kBootKeyboardDescriptor[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
                                               0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01,
                                               0x75, 0x08, 0x81, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
                                               0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0};

constexpr uint8_t kReportIdKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0};

constexpr uint8_t kNkroDescriptor[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15,
                                       0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x05, 0x07, 0x19, 0x00,
                                       0x29, 0x67, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x68, 0x81, 0x02, 0xC0};

// Two independent keyboard applications on one interface. The old parser
// rejected the entire descriptor when the second report ID appeared.
constexpr uint8_t kMultiReportKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75,
    0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0, 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x02, 0x05, 0x07,
    0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81,
    0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0};

constexpr uint8_t kFullUsageRangeKeyboardDescriptor[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07,
                                                         0x19, 0x00, 0x29, 0xFF, 0x15, 0x00, 0x25, 0x01,
                                                         0x75, 0x01, 0x95, 0xFF, 0x81, 0x02, 0xC0};

// Buttons, 8-bit X/Y/wheel, and a trailing constant byte. Five-byte reports
// like this were previously mistaken for reports prefixed by a report ID.
constexpr uint8_t kWheelMouseDescriptor[] = {0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
                                             0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
                                             0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
                                             0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03,
                                             0x81, 0x06, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0xC0, 0xC0};

constexpr uint8_t kWideReportIdMouseDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x07, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00,
    0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0};

// Each relative value has its own Input item instead of sharing one report
// count. This is common on descriptor-rich desktop mice.
constexpr uint8_t kSeparateFieldMouseDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95,
    0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x15, 0x81,
    0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0x09, 0x31, 0x81, 0x06, 0x09, 0x38, 0x81, 0x06, 0xC0};

static bool parse_keyboard(const uint8_t *descriptor, uint16_t length, HidKeyboardReportSet &set)
{
    return hid_parse_keyboard_report_descriptor(descriptor, length, &set) && set.count != 0;
}
} // namespace

KTEST(hid_parse_boot_keyboard_descriptor)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kBootKeyboardDescriptor, sizeof(kBootKeyboardDescriptor), set));
    KTEST_EXPECT(!set.uses_report_id);
    KTEST_EXPECT_EQ(set.count, 1);
    KTEST_EXPECT(set.layouts[0].valid);
    KTEST_EXPECT_EQ(set.layouts[0].report_bytes, 8);
    KTEST_EXPECT_EQ(set.layouts[0].modifier_count, 8);
    KTEST_EXPECT_EQ(set.layouts[0].array_count, 1);
}

KTEST(hid_decode_boot_keyboard_report)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kBootKeyboardDescriptor, sizeof(kBootKeyboardDescriptor), set));

    const uint8_t report[8] = {0x02, 0x00, 0x04, 0x05, 0, 0, 0, 0};
    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.modifiers, 0x02);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x04));
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x05));
    KTEST_EXPECT(hid_decode_keyboard_report(&set, report, 7, &decoded) == HidDecodeStatus::Invalid);
}

KTEST(hid_decode_report_id_keyboard_report)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kReportIdKeyboardDescriptor, sizeof(kReportIdKeyboardDescriptor), set));
    KTEST_EXPECT(set.uses_report_id);
    KTEST_EXPECT_EQ(set.layouts[0].report_id, 1);

    const uint8_t keyboard_report[9] = {0x01, 0x00, 0x00, 0x1E, 0, 0, 0, 0, 0};
    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, keyboard_report, sizeof(keyboard_report), &decoded) ==
                 HidDecodeStatus::Match);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x1E));

    const uint8_t consumer_report[2] = {0x02, 0x01};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, consumer_report, sizeof(consumer_report), &decoded) ==
                 HidDecodeStatus::Ignore);
}

KTEST(hid_decode_multiple_keyboard_report_ids)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kMultiReportKeyboardDescriptor, sizeof(kMultiReportKeyboardDescriptor), set));
    KTEST_EXPECT_EQ(set.count, 2);
    KTEST_EXPECT_EQ(set.layouts[0].report_id, 1);
    KTEST_EXPECT_EQ(set.layouts[1].report_id, 2);

    const uint8_t first[9] = {0x01, 0x00, 0x00, 0x1E, 0, 0, 0, 0, 0};
    const uint8_t second[9] = {0x02, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, first, sizeof(first), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x1E));
    KTEST_EXPECT(hid_decode_keyboard_report(&set, second, sizeof(second), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.modifiers, 0x02);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x04));
}

KTEST(hid_decode_nkro_bitmap_report)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kNkroDescriptor, sizeof(kNkroDescriptor), set));
    KTEST_EXPECT_EQ(set.layouts[0].variable_count, 1);

    uint8_t report[14] = {};
    report[0] = 0x02;
    report[1] = (1u << 4);
    report[5] = (1u << 2);

    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.modifiers, 0x02);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x04));
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 0x22));
}

KTEST(hid_full_usage_range_does_not_wrap)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kFullUsageRangeKeyboardDescriptor, sizeof(kFullUsageRangeKeyboardDescriptor), set));
    KTEST_EXPECT_EQ(set.layouts[0].variable_count, 1);
    KTEST_EXPECT_EQ(set.layouts[0].variables[0].usage_count, 256);
    KTEST_EXPECT_EQ(set.layouts[0].report_bytes, 32);

    uint8_t report[32] = {};
    report[31] = 0x40; // Bit 254 in a 255-bit variable field.
    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT(hid_keyboard_report_has_usage(&decoded, 254));
}

KTEST(hid_ignore_rollover_usages)
{
    HidKeyboardReportSet set = {};
    KTEST_EXPECT(parse_keyboard(kBootKeyboardDescriptor, sizeof(kBootKeyboardDescriptor), set));

    const uint8_t report[8] = {0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01};
    HidDecodedKeyboardReport decoded = {};
    KTEST_EXPECT(hid_decode_keyboard_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.usage_count, 0);
}

KTEST(hid_decode_five_byte_mouse_wheel_report)
{
    HidMouseReportSet set = {};
    KTEST_EXPECT(hid_parse_mouse_report_descriptor(kWheelMouseDescriptor, sizeof(kWheelMouseDescriptor), &set));
    KTEST_EXPECT_EQ(set.count, 1);
    KTEST_EXPECT(!set.uses_report_id);
    KTEST_EXPECT_EQ(set.layouts[0].report_bytes, 5);
    KTEST_EXPECT_EQ(set.layouts[0].x.bit_offset, 8);
    KTEST_EXPECT_EQ(set.layouts[0].y.bit_offset, 16);
    KTEST_EXPECT_EQ(set.layouts[0].wheel.bit_offset, 24);

    const uint8_t report[5] = {HID_MOUSE_LEFT | HID_MOUSE_MIDDLE, 0xFE, 0x03, 0xFF, 0xA5};
    HidDecodedMouseReport decoded = {};
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.buttons, HID_MOUSE_LEFT | HID_MOUSE_MIDDLE);
    KTEST_EXPECT_EQ(decoded.x, -2);
    KTEST_EXPECT_EQ(decoded.y, 3);
    KTEST_EXPECT_EQ(decoded.wheel, -1);
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, 4, &decoded) == HidDecodeStatus::Invalid);
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, 0, &decoded) == HidDecodeStatus::Invalid);
}

KTEST(hid_decode_separate_mouse_fields)
{
    HidMouseReportSet set = {};
    KTEST_EXPECT(
        hid_parse_mouse_report_descriptor(kSeparateFieldMouseDescriptor, sizeof(kSeparateFieldMouseDescriptor), &set));
    KTEST_EXPECT_EQ(set.count, 1);
    KTEST_EXPECT_EQ(set.layouts[0].report_bytes, 4);
    KTEST_EXPECT_EQ(set.layouts[0].x.bit_offset, 8);
    KTEST_EXPECT_EQ(set.layouts[0].y.bit_offset, 16);
    KTEST_EXPECT_EQ(set.layouts[0].wheel.bit_offset, 24);

    const uint8_t report[4] = {HID_MOUSE_RIGHT, 0x7F, 0x80, 0x01};
    HidDecodedMouseReport decoded = {};
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.buttons, HID_MOUSE_RIGHT);
    KTEST_EXPECT_EQ(decoded.x, 127);
    KTEST_EXPECT_EQ(decoded.y, -128);
    KTEST_EXPECT_EQ(decoded.wheel, 1);
}

KTEST(hid_decode_wide_report_id_mouse_report)
{
    HidMouseReportSet set = {};
    KTEST_EXPECT(
        hid_parse_mouse_report_descriptor(kWideReportIdMouseDescriptor, sizeof(kWideReportIdMouseDescriptor), &set));
    KTEST_EXPECT(set.uses_report_id);
    KTEST_EXPECT_EQ(set.layouts[0].report_id, 7);
    KTEST_EXPECT_EQ(set.layouts[0].report_bytes, 6);
    KTEST_EXPECT_EQ(set.layouts[0].x.bit_size, 16);
    KTEST_EXPECT_EQ(set.layouts[0].y.bit_size, 16);

    const uint8_t report[7] = {0x07, 0x01, 0xFE, 0xFF, 0x03, 0x00, 0xFF};
    HidDecodedMouseReport decoded = {};
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, sizeof(report), &decoded) == HidDecodeStatus::Match);
    KTEST_EXPECT_EQ(decoded.buttons, HID_MOUSE_LEFT);
    KTEST_EXPECT_EQ(decoded.x, -2);
    KTEST_EXPECT_EQ(decoded.y, 3);
    KTEST_EXPECT_EQ(decoded.wheel, -1);

    KTEST_EXPECT(hid_decode_mouse_report(&set, report, 6, &decoded) == HidDecodeStatus::Invalid);
    KTEST_EXPECT(hid_decode_mouse_report(&set, report, 0, &decoded) == HidDecodeStatus::Invalid);

    const uint8_t unrelated[2] = {0x08, 0x00};
    KTEST_EXPECT(hid_decode_mouse_report(&set, unrelated, sizeof(unrelated), &decoded) == HidDecodeStatus::Ignore);
}

KTEST(hid_reject_truncated_descriptors)
{
    HidKeyboardReportSet keyboard = {};
    HidMouseReportSet mouse = {};
    KTEST_EXPECT(
        !hid_parse_keyboard_report_descriptor(kBootKeyboardDescriptor, sizeof(kBootKeyboardDescriptor) - 1, &keyboard));
    KTEST_EXPECT(!hid_parse_mouse_report_descriptor(kWheelMouseDescriptor, sizeof(kWheelMouseDescriptor) - 1, &mouse));
    KTEST_EXPECT(!hid_parse_mouse_report_descriptor(kSeparateFieldMouseDescriptor, 3, &mouse));
}
