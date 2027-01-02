/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "RuneInput.h"
#include <AK/Optional.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace Ladybird {

namespace extension_shortcut_detail {

inline bool is_function_key_name(StringView key)
{
    if (key.length() == 2 && key[0] == 'F' && key[1] >= '1' && key[1] <= '9')
        return true;
    if (key.length() == 3 && key[0] == 'F' && key[1] == '1' && key[2] >= '0' && key[2] <= '9')
        return true;
    return false;
}

inline bool is_valid_key_name(StringView key)
{
    if (key.length() == 1) {
        auto ch = key[0];
        return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    }
    if (is_function_key_name(key))
        return true;
    return key.is_one_of(
        "Comma"sv,
        "Period"sv,
        "Home"sv,
        "End"sv,
        "PageUp"sv,
        "PageDown"sv,
        "Space"sv,
        "Insert"sv,
        "Delete"sv,
        "Up"sv,
        "Down"sv,
        "Left"sv,
        "Right"sv);
}

inline StringView digit_from_evdev(u32 evdev)
{
    switch (evdev) {
    case KEY_0: return "0"sv;
    case KEY_1: return "1"sv;
    case KEY_2: return "2"sv;
    case KEY_3: return "3"sv;
    case KEY_4: return "4"sv;
    case KEY_5: return "5"sv;
    case KEY_6: return "6"sv;
    case KEY_7: return "7"sv;
    case KEY_8: return "8"sv;
    case KEY_9: return "9"sv;
    default: return {};
    }
}

inline StringView key_name_from_input(u32 evdev, u32 sym, u32 mods)
{
    static constexpr StringView uppercase_letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"sv;
    static constexpr StringView digits = "0123456789"sv;

    if (sym >= XKB_KEY_a && sym <= XKB_KEY_z)
        return uppercase_letters.substring_view(sym - XKB_KEY_a, 1);
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z)
        return uppercase_letters.substring_view(sym - XKB_KEY_A, 1);
    if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9)
        return digits.substring_view(sym - XKB_KEY_0, 1);
    if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9)
        return digits.substring_view(sym - XKB_KEY_KP_0, 1);

    if (auto digit = digit_from_evdev(evdev); !digit.is_empty())
        return digit;

    switch (sym) {
    case XKB_KEY_F1: return "F1"sv;
    case XKB_KEY_F2: return "F2"sv;
    case XKB_KEY_F3: return "F3"sv;
    case XKB_KEY_F4: return "F4"sv;
    case XKB_KEY_F5: return "F5"sv;
    case XKB_KEY_F6: return "F6"sv;
    case XKB_KEY_F7: return "F7"sv;
    case XKB_KEY_F8: return "F8"sv;
    case XKB_KEY_F9: return "F9"sv;
    case XKB_KEY_F10: return "F10"sv;
    case XKB_KEY_F11: return "F11"sv;
    case XKB_KEY_F12: return "F12"sv;
    case XKB_KEY_F13: return "F13"sv;
    case XKB_KEY_F14: return "F14"sv;
    case XKB_KEY_F15: return "F15"sv;
    case XKB_KEY_F16: return "F16"sv;
    case XKB_KEY_F17: return "F17"sv;
    case XKB_KEY_F18: return "F18"sv;
    case XKB_KEY_F19: return "F19"sv;
    case XKB_KEY_comma:
    case XKB_KEY_KP_Separator:
        return "Comma"sv;
    case XKB_KEY_period:
    case XKB_KEY_KP_Decimal:
        return "Period"sv;
    case XKB_KEY_Home:
    case XKB_KEY_KP_Home:
        return "Home"sv;
    case XKB_KEY_End:
    case XKB_KEY_KP_End:
        return "End"sv;
    case XKB_KEY_Page_Up:
    case XKB_KEY_KP_Page_Up:
        return "PageUp"sv;
    case XKB_KEY_Page_Down:
    case XKB_KEY_KP_Page_Down:
        return "PageDown"sv;
    case XKB_KEY_space:
    case XKB_KEY_KP_Space:
        return "Space"sv;
    case XKB_KEY_Insert:
    case XKB_KEY_KP_Insert:
        return "Insert"sv;
    case XKB_KEY_Delete:
    case XKB_KEY_KP_Delete:
        return "Delete"sv;
    case XKB_KEY_Up:
    case XKB_KEY_KP_Up:
        return "Up"sv;
    case XKB_KEY_Down:
    case XKB_KEY_KP_Down:
        return "Down"sv;
    case XKB_KEY_Left:
    case XKB_KEY_KP_Left:
        return "Left"sv;
    case XKB_KEY_Right:
    case XKB_KEY_KP_Right:
        return "Right"sv;
    default:
        break;
    }

    if (mods & RuneInput::MOD_SHIFT) {
        if (evdev == KEY_COMMA)
            return "Comma"sv;
        if (evdev == KEY_DOT)
            return "Period"sv;
    }

    return {};
}

struct ParsedShortcut {
    u32 mods { 0u };
    StringView key;
};

inline Optional<ParsedShortcut> parse_shortcut(StringView text)
{
    if (text.is_empty())
        return {};

    u32 parsed_mods = 0u;
    StringView key;
    size_t start = 0;

    while (true) {
        auto plus = text.find('+', start);
        auto part = (plus.has_value() ? text.substring_view(start, *plus - start) : text.substring_view(start)).trim_whitespace();
        if (part.is_empty())
            return {};

        if (!plus.has_value()) {
            key = part;
            break;
        }

        u32 bit = 0u;
        if (part == "Alt"sv)
            bit = RuneInput::MOD_ALT;
        else if (part == "Ctrl"sv || part == "Command"sv)
            bit = RuneInput::MOD_CTRL;
        else if (part == "Shift"sv)
            bit = RuneInput::MOD_SHIFT;
        else
            return {};

        if (parsed_mods & bit)
            return {};
        parsed_mods |= bit;
        start = *plus + 1;
    }

    if (!is_valid_key_name(key))
        return {};
    if (!is_function_key_name(key) && !(parsed_mods & (RuneInput::MOD_CTRL | RuneInput::MOD_ALT)))
        return {};

    return ParsedShortcut { parsed_mods, key };
}

}

inline Optional<String> match_extension_shortcut(ReadonlySpan<String> shortcuts, u32 evdev, u32 sym, u32 mods)
{
    if (shortcuts.is_empty())
        return {};
    if (mods & RuneInput::MOD_META)
        return {};

    u32 effective_mods = mods & (RuneInput::MOD_ALT | RuneInput::MOD_CTRL | RuneInput::MOD_SHIFT);
    auto key = extension_shortcut_detail::key_name_from_input(evdev, sym, effective_mods);
    if (key.is_empty())
        return {};
    if (!extension_shortcut_detail::is_function_key_name(key) && !(effective_mods & (RuneInput::MOD_CTRL | RuneInput::MOD_ALT)))
        return {};

    for (auto const& shortcut : shortcuts) {
        auto parsed = extension_shortcut_detail::parse_shortcut(shortcut.bytes_as_string_view());
        if (parsed.has_value() && parsed->mods == effective_mods && parsed->key == key)
            return shortcut;
    }

    return {};
}

}
