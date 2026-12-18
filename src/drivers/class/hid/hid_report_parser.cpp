#include <drivers/class/hid/hid_report_parser.h>
#include <libk/kstring.h>

namespace {
constexpr uint16_t HID_USAGE_PAGE_GENERIC_DESKTOP = 0x01;
constexpr uint16_t HID_USAGE_PAGE_KEYBOARD = 0x07;
constexpr uint16_t HID_USAGE_PAGE_BUTTON = 0x09;
constexpr uint8_t HID_USAGE_MOUSE = 0x02;
constexpr uint8_t HID_USAGE_KEYBOARD = 0x06;
constexpr uint16_t HID_USAGE_X = 0x30;
constexpr uint16_t HID_USAGE_Y = 0x31;
constexpr uint16_t HID_USAGE_WHEEL = 0x38;
constexpr uint8_t HID_COLLECTION_APPLICATION = 0x01;
constexpr uint8_t HID_ITEM_TYPE_MAIN = 0;
constexpr uint8_t HID_ITEM_TYPE_GLOBAL = 1;
constexpr uint8_t HID_ITEM_TYPE_LOCAL = 2;
constexpr uint8_t HID_MAIN_INPUT = 8;
constexpr uint8_t HID_MAIN_COLLECTION = 10;
constexpr uint8_t HID_MAIN_END_COLLECTION = 12;
constexpr uint8_t HID_GLOBAL_USAGE_PAGE = 0;
constexpr uint8_t HID_GLOBAL_LOGICAL_MIN = 1;
constexpr uint8_t HID_GLOBAL_LOGICAL_MAX = 2;
constexpr uint8_t HID_GLOBAL_REPORT_SIZE = 7;
constexpr uint8_t HID_GLOBAL_REPORT_ID = 8;
constexpr uint8_t HID_GLOBAL_REPORT_COUNT = 9;
constexpr uint8_t HID_GLOBAL_PUSH = 10;
constexpr uint8_t HID_GLOBAL_POP = 11;
constexpr uint8_t HID_LOCAL_USAGE = 0;
constexpr uint8_t HID_LOCAL_USAGE_MIN = 1;
constexpr uint8_t HID_LOCAL_USAGE_MAX = 2;

struct HidGlobalState
{
    uint16_t usage_page;
    int32_t logical_min;
    int32_t logical_max;
    uint8_t report_size;
    uint8_t report_count;
    uint8_t report_id;
};

struct HidLocalState
{
    uint16_t usages[32];
    uint8_t usage_count;
    bool has_usage_min;
    bool has_usage_max;
    uint16_t usage_min;
    uint16_t usage_max;
};

struct ReportCursor
{
    bool used;
    uint8_t report_id;
    uint16_t bits;
};

enum class CollectionKind : uint8_t
{
    None,
    Keyboard,
    Mouse,
};

[[nodiscard]] static int32_t hid_sign_extend(uint32_t value, uint8_t bits)
{
    if (bits == 0 || bits >= 32)
        return static_cast<int32_t>(value);
    const uint32_t sign_bit = 1u << static_cast<uint32_t>(bits - 1);
    if ((value & sign_bit) == 0)
        return static_cast<int32_t>(value);
    const uint32_t mask = ~((1u << bits) - 1u);
    return static_cast<int32_t>(value | mask);
}

[[nodiscard]] static uint32_t hid_extract_bits(const uint8_t *data, uint16_t bit_offset, uint8_t bit_size)
{
    // Consume complete byte chunks rather than individual bits. Descriptors
    // bound bit_size to 32, so no shift here can reach the C++ word width.
    uint32_t value = 0;
    uint8_t produced = 0;
    while (produced < bit_size) {
        const uint16_t absolute_bit = static_cast<uint16_t>(bit_offset + produced);
        const uint8_t shift = static_cast<uint8_t>(absolute_bit & 7u);
        const uint8_t avail = static_cast<uint8_t>(8 - shift);
        uint8_t chunk = static_cast<uint8_t>(bit_size - produced);
        if (chunk > avail)
            chunk = avail;
        const uint32_t part = (static_cast<uint32_t>(data[absolute_bit / 8]) >> shift) & ((1u << chunk) - 1u);
        value |= part << produced;
        produced = static_cast<uint8_t>(produced + chunk);
    }
    return value;
}

static void hid_reset_local_state(HidLocalState *local)
{
    if (!local)
        return;
    local->usage_count = 0;
    local->has_usage_min = false;
    local->has_usage_max = false;
    local->usage_min = 0;
    local->usage_max = 0;
}

[[nodiscard]] static bool hid_usages_are_contiguous(const HidLocalState &local)
{
    if (local.usage_count == 0)
        return false;
    for (uint8_t i = 1; i < local.usage_count; i++) {
        if (static_cast<uint32_t>(local.usages[i]) != static_cast<uint32_t>(local.usages[0]) + i)
            return false;
    }
    return true;
}

[[nodiscard]] static uint16_t hid_local_usage(const HidLocalState &local, uint16_t index, bool *present)
{
    if (index < local.usage_count) {
        *present = true;
        return local.usages[index];
    }
    if (local.has_usage_min && local.has_usage_max && local.usage_max >= local.usage_min) {
        const uint32_t usage = static_cast<uint32_t>(local.usage_min) + index;
        if (usage <= local.usage_max) {
            *present = true;
            return static_cast<uint16_t>(usage);
        }
    }
    *present = false;
    return 0;
}

static ReportCursor *hid_get_report_cursor(ReportCursor *cursors, uint8_t report_id)
{
    for (uint8_t i = 0; i < 8; i++) {
        if (cursors[i].used && cursors[i].report_id == report_id)
            return &cursors[i];
    }
    for (uint8_t i = 0; i < 8; i++) {
        if (!cursors[i].used) {
            cursors[i].used = true;
            cursors[i].report_id = report_id;
            return &cursors[i];
        }
    }
    return nullptr;
}

static HidKeyboardReportLayout *hid_get_keyboard_layout(HidKeyboardReportSet *set, uint8_t report_id, bool create)
{
    if (!set)
        return nullptr;
    for (uint8_t i = 0; i < set->count; i++) {
        if (set->layouts[i].report_id == report_id)
            return &set->layouts[i];
    }
    if (!create || set->count >= HID_MAX_REPORT_LAYOUTS)
        return nullptr;
    HidKeyboardReportLayout *layout = &set->layouts[set->count++];
    layout->report_id = report_id;
    return layout;
}

static HidMouseReportLayout *hid_get_mouse_layout(HidMouseReportSet *set, uint8_t report_id, bool create)
{
    if (!set)
        return nullptr;
    for (uint8_t i = 0; i < set->count; i++) {
        if (set->layouts[i].report_id == report_id)
            return &set->layouts[i];
    }
    if (!create || set->count >= HID_MAX_REPORT_LAYOUTS)
        return nullptr;
    HidMouseReportLayout *layout = &set->layouts[set->count++];
    layout->report_id = report_id;
    return layout;
}

static bool hid_add_usage(HidDecodedKeyboardReport *report, uint32_t usage)
{
    if (!report || usage <= 3)
        return true;
    // The input layer currently maps the one-byte HID keyboard usage space.
    // Extended usages are not truncated into unrelated keys.
    if (usage > 0xFF)
        return true;
    for (uint8_t i = 0; i < report->usage_count; i++) {
        if (report->usages[i] == usage)
            return true;
    }
    if (report->usage_count >= sizeof(report->usages))
        return false;
    report->usages[report->usage_count++] = static_cast<uint8_t>(usage);
    return true;
}

static bool hid_parse_keyboard_field(HidKeyboardReportSet *set, const HidGlobalState &global,
                                     const HidLocalState &local, uint16_t bit_offset, bool variable)
{
    HidKeyboardReportLayout *layout = hid_get_keyboard_layout(set, global.report_id, true);
    if (!layout)
        return true; // Extra layouts are ignored without discarding supported ones.

    if (!variable) {
        if (global.report_size == 0 || global.report_size > 16 || global.report_count == 0 ||
            layout->array_count >= sizeof(layout->arrays) / sizeof(layout->arrays[0])) {
            return false;
        }
        auto &field = layout->arrays[layout->array_count++];
        field.bit_offset = bit_offset;
        field.report_size = global.report_size;
        field.report_count = global.report_count;
        return true;
    }

    uint16_t usage_min = 0;
    uint32_t usage_count = 0;
    if (local.has_usage_min && local.has_usage_max && local.usage_max >= local.usage_min) {
        usage_min = local.usage_min;
        usage_count = static_cast<uint32_t>(local.usage_max) - local.usage_min + 1;
    } else if (hid_usages_are_contiguous(local)) {
        usage_min = local.usages[0];
        usage_count = local.usage_count;
    } else if (local.usage_count == 1) {
        usage_min = local.usages[0];
        usage_count = 1;
    }
    if (usage_count == 0 || usage_count > 0xFFFF || global.report_size == 0 || global.report_size > 32 ||
        global.report_count == 0) {
        return false;
    }

    if (global.report_size == 1 && usage_min >= 0xE0 && usage_min + usage_count - 1 <= 0xE7) {
        if (layout->modifier_count + usage_count > sizeof(layout->modifiers) / sizeof(layout->modifiers[0]))
            return false;
        for (uint32_t i = 0; i < usage_count; i++) {
            auto &field = layout->modifiers[layout->modifier_count++];
            field.bit_offset = static_cast<uint16_t>(bit_offset + i);
            field.bit_size = 1;
            field.usage = static_cast<uint8_t>(usage_min + i);
        }
        return true;
    }

    if (layout->variable_count >= sizeof(layout->variables) / sizeof(layout->variables[0]))
        return false;
    auto &field = layout->variables[layout->variable_count++];
    field.bit_offset = bit_offset;
    field.report_size = global.report_size;
    field.report_count = global.report_count;
    field.usage_min = usage_min;
    field.usage_count = static_cast<uint16_t>(usage_count);
    return true;
}

static void hid_set_mouse_value(HidMouseValueField &field, uint16_t bit_offset, const HidGlobalState &global)
{
    if (field.present)
        return;
    field.present = true;
    field.is_signed = global.logical_min < 0 || (global.report_count != 0 && global.logical_max < 0);
    field.bit_offset = bit_offset;
    field.bit_size = global.report_size;
}

static bool hid_parse_mouse_field(HidMouseReportSet *set, const HidGlobalState &global, const HidLocalState &local,
                                  uint16_t bit_offset, bool variable, bool relative)
{
    if (!variable || global.report_size == 0 || global.report_size > 32 || global.report_count == 0)
        return true;

    HidMouseReportLayout *layout = hid_get_mouse_layout(set, global.report_id, true);
    if (!layout)
        return true;

    for (uint16_t i = 0; i < global.report_count; i++) {
        bool has_usage = false;
        const uint16_t usage = hid_local_usage(local, i, &has_usage);
        if (!has_usage)
            break;
        const uint16_t offset = static_cast<uint16_t>(bit_offset + i * global.report_size);
        if (global.usage_page == HID_USAGE_PAGE_BUTTON && global.report_size == 1 && usage >= 1 && usage <= 3) {
            auto &button = layout->buttons[usage - 1];
            if (!button.present) {
                button.present = true;
                button.bit_offset = offset;
            }
        } else if (global.usage_page == HID_USAGE_PAGE_GENERIC_DESKTOP && relative) {
            if (usage == HID_USAGE_X)
                hid_set_mouse_value(layout->x, offset, global);
            else if (usage == HID_USAGE_Y)
                hid_set_mouse_value(layout->y, offset, global);
            else if (usage == HID_USAGE_WHEEL)
                hid_set_mouse_value(layout->wheel, offset, global);
        }
    }
    return true;
}

static void hid_update_report_sizes(HidKeyboardReportSet *keyboard, HidMouseReportSet *mouse, uint8_t report_id,
                                    uint16_t report_bits)
{
    if (keyboard) {
        for (uint8_t i = 0; i < keyboard->count; i++) {
            auto &layout = keyboard->layouts[i];
            if (layout.report_id == report_id && report_bits > layout.report_bits)
                layout.report_bits = report_bits;
        }
    }
    if (mouse) {
        for (uint8_t i = 0; i < mouse->count; i++) {
            auto &layout = mouse->layouts[i];
            if (layout.report_id == report_id && ((report_bits + 7) / 8) > layout.report_bytes)
                layout.report_bytes = static_cast<uint16_t>((report_bits + 7) / 8);
        }
    }
}

static bool hid_parse_report_descriptor(const uint8_t *data, uint16_t length, HidKeyboardReportSet *keyboard,
                                        HidMouseReportSet *mouse)
{
    if (!data || (!keyboard && !mouse))
        return false;
    if (keyboard)
        hid_reset_keyboard_report_set(keyboard);
    if (mouse)
        hid_reset_mouse_report_set(mouse);

    HidGlobalState global = {};
    HidGlobalState global_stack[8];
    uint8_t global_depth = 0;
    HidLocalState local = {};
    ReportCursor cursors[8] = {};
    CollectionKind collection_stack[8] = {};
    uint8_t collection_depth = 0;
    CollectionKind collection_kind = CollectionKind::None;

    uint16_t offset = 0;
    while (offset < length) {
        const uint8_t prefix = data[offset++];
        if (prefix == 0xFE) {
            if (offset + 2 > length)
                return false;
            const uint8_t size = data[offset++];
            offset++;
            if (offset + size > length)
                return false;
            offset = static_cast<uint16_t>(offset + size);
            continue;
        }

        uint8_t item_size = static_cast<uint8_t>(prefix & 0x3u);
        if (item_size == 3)
            item_size = 4;
        if (offset + item_size > length)
            return false;

        uint32_t value = 0;
        for (uint8_t i = 0; i < item_size; i++)
            value |= static_cast<uint32_t>(data[offset + i]) << static_cast<uint32_t>(i * 8);
        offset = static_cast<uint16_t>(offset + item_size);

        const uint32_t unsigned_prefix = prefix;
        const uint8_t type = static_cast<uint8_t>((unsigned_prefix >> 2) & 0x3u);
        const uint8_t tag = static_cast<uint8_t>((unsigned_prefix >> 4) & 0xFu);

        if (type == HID_ITEM_TYPE_MAIN) {
            if (tag == HID_MAIN_COLLECTION) {
                uint16_t usage = 0;
                if (local.usage_count > 0)
                    usage = local.usages[0];
                else if (local.has_usage_min)
                    usage = local.usage_min;

                CollectionKind application = CollectionKind::None;
                if (value == HID_COLLECTION_APPLICATION && global.usage_page == HID_USAGE_PAGE_GENERIC_DESKTOP) {
                    if (usage == HID_USAGE_KEYBOARD)
                        application = CollectionKind::Keyboard;
                    else if (usage == HID_USAGE_MOUSE)
                        application = CollectionKind::Mouse;
                }
                if (collection_depth >= sizeof(collection_stack) / sizeof(collection_stack[0]))
                    return false;
                collection_kind = collection_kind == CollectionKind::None ? application : collection_kind;
                collection_stack[collection_depth++] = collection_kind;
            } else if (tag == HID_MAIN_END_COLLECTION) {
                if (collection_depth == 0)
                    return false;
                collection_depth--;
                collection_kind = collection_depth ? collection_stack[collection_depth - 1] : CollectionKind::None;
            } else if (tag == HID_MAIN_INPUT) {
                ReportCursor *cursor = hid_get_report_cursor(cursors, global.report_id);
                if (!cursor)
                    return false;
                const uint32_t field_bits = static_cast<uint32_t>(global.report_size) * global.report_count;
                if (field_bits > 0xFFFF || cursor->bits > 0xFFFF - field_bits)
                    return false;
                const uint16_t bit_offset = cursor->bits;
                cursor->bits = static_cast<uint16_t>(cursor->bits + field_bits);

                if ((value & 0x01u) == 0) {
                    const bool variable = (value & 0x02u) != 0;
                    const bool relative = (value & 0x04u) != 0;
                    if (collection_kind == CollectionKind::Keyboard && global.usage_page == HID_USAGE_PAGE_KEYBOARD) {
                        if (!hid_parse_keyboard_field(keyboard, global, local, bit_offset, variable))
                            return false;
                    } else if (collection_kind == CollectionKind::Mouse) {
                        if (!hid_parse_mouse_field(mouse, global, local, bit_offset, variable, relative))
                            return false;
                    }
                }
                hid_update_report_sizes(keyboard, mouse, global.report_id, cursor->bits);
            }
            hid_reset_local_state(&local);
            continue;
        }

        if (type == HID_ITEM_TYPE_GLOBAL) {
            switch (tag) {
                case HID_GLOBAL_USAGE_PAGE:
                    global.usage_page = static_cast<uint16_t>(value);
                    break;
                case HID_GLOBAL_LOGICAL_MIN:
                    global.logical_min = hid_sign_extend(value, static_cast<uint8_t>(item_size * 8));
                    break;
                case HID_GLOBAL_LOGICAL_MAX:
                    global.logical_max = hid_sign_extend(value, static_cast<uint8_t>(item_size * 8));
                    break;
                case HID_GLOBAL_REPORT_SIZE:
                    if (value > 0xFF)
                        return false;
                    global.report_size = static_cast<uint8_t>(value);
                    break;
                case HID_GLOBAL_REPORT_ID:
                    if (value == 0 || value > 0xFF)
                        return false;
                    global.report_id = static_cast<uint8_t>(value);
                    if (!hid_get_report_cursor(cursors, global.report_id))
                        return false;
                    break;
                case HID_GLOBAL_REPORT_COUNT:
                    if (value > 0xFF)
                        return false;
                    global.report_count = static_cast<uint8_t>(value);
                    break;
                case HID_GLOBAL_PUSH:
                    if (global_depth >= sizeof(global_stack) / sizeof(global_stack[0]))
                        return false;
                    global_stack[global_depth++] = global;
                    break;
                case HID_GLOBAL_POP:
                    if (global_depth == 0)
                        return false;
                    global = global_stack[--global_depth];
                    break;
                default:
                    break;
            }
            continue;
        }

        if (type == HID_ITEM_TYPE_LOCAL) {
            switch (tag) {
                case HID_LOCAL_USAGE:
                    if (local.usage_count >= sizeof(local.usages) / sizeof(local.usages[0]))
                        return false;
                    local.usages[local.usage_count++] = static_cast<uint16_t>(value);
                    break;
                case HID_LOCAL_USAGE_MIN:
                    local.has_usage_min = true;
                    local.usage_min = static_cast<uint16_t>(value);
                    break;
                case HID_LOCAL_USAGE_MAX:
                    local.has_usage_max = true;
                    local.usage_max = static_cast<uint16_t>(value);
                    break;
                default:
                    break;
            }
        }
    }

    if (collection_depth != 0)
        return false;

    uint8_t keyboard_valid = 0;
    if (keyboard) {
        for (uint8_t i = 0; i < keyboard->count; i++) {
            auto &layout = keyboard->layouts[i];
            layout.report_bytes = static_cast<uint16_t>((layout.report_bits + 7) / 8);
            layout.valid = layout.report_bytes != 0 &&
                           (layout.modifier_count != 0 || layout.array_count != 0 || layout.variable_count != 0);
            if (!layout.valid)
                continue;
            if (keyboard_valid != i)
                keyboard->layouts[keyboard_valid] = layout;
            keyboard_valid++;
            keyboard->uses_report_id |= layout.report_id != 0;
        }
        keyboard->count = keyboard_valid;
    }

    uint8_t mouse_valid = 0;
    if (mouse) {
        for (uint8_t i = 0; i < mouse->count; i++) {
            auto &layout = mouse->layouts[i];
            layout.valid = layout.report_bytes != 0 && layout.x.present && layout.y.present;
            if (!layout.valid)
                continue;
            if (mouse_valid != i)
                mouse->layouts[mouse_valid] = layout;
            mouse_valid++;
            mouse->uses_report_id |= layout.report_id != 0;
        }
        mouse->count = mouse_valid;
    }

    return (keyboard && keyboard->count != 0) || (mouse && mouse->count != 0);
}

static const HidKeyboardReportLayout *hid_keyboard_report_for_data(const HidKeyboardReportSet *set, const uint8_t *data,
                                                                   uint16_t length, const uint8_t **payload,
                                                                   uint16_t *payload_length)
{
    const uint8_t report_id = set->uses_report_id ? (length != 0 ? data[0] : 0) : 0;
    if (set->uses_report_id && length == 0)
        return nullptr;
    for (uint8_t i = 0; i < set->count; i++) {
        const auto &layout = set->layouts[i];
        if (layout.report_id != report_id)
            continue;
        *payload = data + (set->uses_report_id ? 1 : 0);
        *payload_length = static_cast<uint16_t>(length - (set->uses_report_id ? 1 : 0));
        return &layout;
    }
    return nullptr;
}

static const HidMouseReportLayout *hid_mouse_report_for_data(const HidMouseReportSet *set, const uint8_t *data,
                                                             uint16_t length, const uint8_t **payload,
                                                             uint16_t *payload_length)
{
    const uint8_t report_id = set->uses_report_id ? (length != 0 ? data[0] : 0) : 0;
    if (set->uses_report_id && length == 0)
        return nullptr;
    for (uint8_t i = 0; i < set->count; i++) {
        const auto &layout = set->layouts[i];
        if (layout.report_id != report_id)
            continue;
        *payload = data + (set->uses_report_id ? 1 : 0);
        *payload_length = static_cast<uint16_t>(length - (set->uses_report_id ? 1 : 0));
        return &layout;
    }
    return nullptr;
}

[[nodiscard]] static int32_t hid_decode_mouse_value(const HidMouseValueField &field, const uint8_t *payload)
{
    if (!field.present)
        return 0;
    const uint32_t value = hid_extract_bits(payload, field.bit_offset, field.bit_size);
    return field.is_signed ? hid_sign_extend(value, field.bit_size) : static_cast<int32_t>(value);
}
} // namespace

void hid_reset_keyboard_report_set(HidKeyboardReportSet *set)
{
    if (set)
        kstring::zero_memory(set, sizeof(HidKeyboardReportSet));
}

void hid_reset_mouse_report_set(HidMouseReportSet *set)
{
    if (set)
        kstring::zero_memory(set, sizeof(HidMouseReportSet));
}

void hid_reset_decoded_keyboard_report(HidDecodedKeyboardReport *report)
{
    if (report)
        kstring::zero_memory(report, sizeof(HidDecodedKeyboardReport));
}

bool hid_parse_keyboard_report_descriptor(const uint8_t *data, uint16_t length, HidKeyboardReportSet *out)
{
    return out && hid_parse_report_descriptor(data, length, out, nullptr) && out->count != 0;
}

bool hid_parse_mouse_report_descriptor(const uint8_t *data, uint16_t length, HidMouseReportSet *out)
{
    return out && hid_parse_report_descriptor(data, length, nullptr, out) && out->count != 0;
}

HidDecodeStatus hid_decode_keyboard_report(const HidKeyboardReportSet *set, const uint8_t *data, uint16_t length,
                                           HidDecodedKeyboardReport *out)
{
    if (!set || set->count == 0 || !data || !out)
        return HidDecodeStatus::Invalid;
    hid_reset_decoded_keyboard_report(out);

    const uint8_t *payload = nullptr;
    uint16_t payload_length = 0;
    const HidKeyboardReportLayout *layout = hid_keyboard_report_for_data(set, data, length, &payload, &payload_length);
    if (!layout)
        return set->uses_report_id && length != 0 ? HidDecodeStatus::Ignore : HidDecodeStatus::Invalid;
    if (payload_length < layout->report_bytes)
        return HidDecodeStatus::Invalid;

    for (uint8_t i = 0; i < layout->modifier_count; i++) {
        const auto &field = layout->modifiers[i];
        const uint32_t value = hid_extract_bits(payload, field.bit_offset, field.bit_size);
        if (value != 0 && field.usage >= 0xE0 && field.usage <= 0xE7)
            out->modifiers |= static_cast<uint8_t>(1u << static_cast<uint32_t>(field.usage - 0xE0));
    }

    for (uint8_t i = 0; i < layout->array_count; i++) {
        const auto &field = layout->arrays[i];
        for (uint16_t index = 0; index < field.report_count; index++) {
            const uint16_t offset = static_cast<uint16_t>(field.bit_offset + index * field.report_size);
            const uint32_t value = hid_extract_bits(payload, offset, field.report_size);
            if (value > 0xFF || !hid_add_usage(out, value))
                return HidDecodeStatus::Invalid;
        }
    }

    for (uint8_t i = 0; i < layout->variable_count; i++) {
        const auto &field = layout->variables[i];
        const uint16_t count = field.report_count < field.usage_count ? field.report_count : field.usage_count;
        for (uint16_t index = 0; index < count; index++) {
            const uint16_t offset = static_cast<uint16_t>(field.bit_offset + index * field.report_size);
            const uint32_t value = hid_extract_bits(payload, offset, field.report_size);
            if (value != 0 && !hid_add_usage(out, static_cast<uint32_t>(field.usage_min) + index))
                return HidDecodeStatus::Invalid;
        }
    }
    return HidDecodeStatus::Match;
}

HidDecodeStatus hid_decode_mouse_report(const HidMouseReportSet *set, const uint8_t *data, uint16_t length,
                                        HidDecodedMouseReport *out)
{
    if (!set || set->count == 0 || !data || !out)
        return HidDecodeStatus::Invalid;
    *out = {};

    const uint8_t *payload = nullptr;
    uint16_t payload_length = 0;
    const HidMouseReportLayout *layout = hid_mouse_report_for_data(set, data, length, &payload, &payload_length);
    if (!layout)
        return set->uses_report_id && length != 0 ? HidDecodeStatus::Ignore : HidDecodeStatus::Invalid;
    if (payload_length < layout->report_bytes)
        return HidDecodeStatus::Invalid;

    for (uint8_t i = 0; i < 3; i++) {
        if (layout->buttons[i].present && hid_extract_bits(payload, layout->buttons[i].bit_offset, 1) != 0)
            out->buttons |= static_cast<uint8_t>(1u << i);
    }
    out->x = hid_decode_mouse_value(layout->x, payload);
    out->y = hid_decode_mouse_value(layout->y, payload);
    out->wheel = hid_decode_mouse_value(layout->wheel, payload);
    return HidDecodeStatus::Match;
}

bool hid_keyboard_report_has_usage(const HidDecodedKeyboardReport *report, uint8_t usage)
{
    if (!report || usage == 0)
        return false;
    for (uint8_t i = 0; i < report->usage_count; i++) {
        if (report->usages[i] == usage)
            return true;
    }
    return false;
}
