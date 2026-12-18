#pragma once

#include <stdint.h>

inline constexpr uint8_t HID_MAX_REPORT_LAYOUTS = 4;

struct HidKeyboardBitField
{
    uint16_t bit_offset;
    uint8_t bit_size;
    uint8_t usage;
};

struct HidKeyboardArrayField
{
    uint16_t bit_offset;
    uint8_t report_size;
    uint8_t report_count;
};

struct HidKeyboardVariableField
{
    uint16_t bit_offset;
    uint8_t report_size;
    uint8_t report_count;
    uint16_t usage_min;
    uint16_t usage_count;
};

struct HidKeyboardReportLayout
{
    bool valid;
    uint8_t report_id;
    uint16_t report_bits;
    uint16_t report_bytes;

    uint8_t modifier_count;
    HidKeyboardBitField modifiers[8];

    uint8_t array_count;
    HidKeyboardArrayField arrays[8];

    uint8_t variable_count;
    HidKeyboardVariableField variables[8];
};

struct HidKeyboardReportSet
{
    bool uses_report_id;
    uint8_t count;
    HidKeyboardReportLayout layouts[HID_MAX_REPORT_LAYOUTS];
};

struct HidDecodedKeyboardReport
{
    uint8_t modifiers;
    uint8_t usages[64];
    uint8_t usage_count;
};

struct HidMouseBitField
{
    bool present;
    uint16_t bit_offset;
};

struct HidMouseValueField
{
    bool present;
    bool is_signed;
    uint16_t bit_offset;
    uint8_t bit_size;
};

struct HidMouseReportLayout
{
    bool valid;
    uint8_t report_id;
    uint16_t report_bytes;
    HidMouseBitField buttons[3];
    HidMouseValueField x;
    HidMouseValueField y;
    HidMouseValueField wheel;
};

struct HidMouseReportSet
{
    bool uses_report_id;
    uint8_t count;
    HidMouseReportLayout layouts[HID_MAX_REPORT_LAYOUTS];
};

struct HidDecodedMouseReport
{
    uint8_t buttons;
    int32_t x;
    int32_t y;
    int32_t wheel;
};

enum class HidDecodeStatus : uint8_t
{
    Match = 0,
    Ignore = 1,
    Invalid = 2,
};

void hid_reset_keyboard_report_set(HidKeyboardReportSet *set);
void hid_reset_mouse_report_set(HidMouseReportSet *set);
void hid_reset_decoded_keyboard_report(HidDecodedKeyboardReport *report);

bool hid_parse_keyboard_report_descriptor(const uint8_t *data, uint16_t length, HidKeyboardReportSet *out);
bool hid_parse_mouse_report_descriptor(const uint8_t *data, uint16_t length, HidMouseReportSet *out);

HidDecodeStatus hid_decode_keyboard_report(const HidKeyboardReportSet *set, const uint8_t *data, uint16_t length,
                                           HidDecodedKeyboardReport *out);
HidDecodeStatus hid_decode_mouse_report(const HidMouseReportSet *set, const uint8_t *data, uint16_t length,
                                        HidDecodedMouseReport *out);
bool hid_keyboard_report_has_usage(const HidDecodedKeyboardReport *report, uint8_t usage);
