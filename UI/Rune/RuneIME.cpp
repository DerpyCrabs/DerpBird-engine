/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneIME.h"

#include <AK/ByteString.h>
#include <AK/ScopeGuard.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <AK/WeakPtr.h>
#include <UI/Qt/WaylandRegistry.h>
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <text-input-unstable-v3-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

namespace {

constexpr size_t MAX_SURROUNDING_BYTES = 4000;
constexpr size_t HALF_SURROUNDING_BYTES = 2000;

static bool is_utf8_continuation(char byte)
{
    return (static_cast<u8>(byte) & 0xC0) == 0x80;
}

static String decode_wayland_string(char const* text)
{
    if (!text || text[0] == '\0')
        return {};
    StringView view { text, strlen(text) };
    if (auto valid = String::from_utf8(view); !valid.is_error())
        return valid.release_value();
    return String::from_utf8_with_replacement_character(view, String::WithBOMHandling::No);
}

static i32 clamp_utf8_offset(StringView text, i32 cursor)
{
    if (cursor < 0)
        return -1;
    size_t at = min(static_cast<size_t>(cursor), text.length());
    while (at > 0 && at < text.length() && is_utf8_continuation(text[at]))
        --at;
    return static_cast<i32>(at);
}

static size_t count_utf16_code_units(StringView utf8)
{
    size_t units = 0;
    for (u32 code_point : Utf8View { utf8 })
        units += (code_point > 0xFFFF) ? 2 : 1;
    return units;
}

static size_t utf16_units_for_suffix_bytes(StringView before, u32 byte_count)
{
    if (byte_count == 0 || before.is_empty())
        return 0;
    size_t len = min<size_t>(byte_count, before.length());
    size_t start = before.length() - len;
    while (start < before.length() && is_utf8_continuation(before[start]))
        ++start;
    return count_utf16_code_units(before.substring_view(start));
}

static size_t utf16_units_for_prefix_bytes(StringView after, u32 byte_count)
{
    if (byte_count == 0 || after.is_empty())
        return 0;
    size_t len = min<size_t>(byte_count, after.length());
    while (len > 0 && len < after.length() && is_utf8_continuation(after[len]))
        --len;
    return count_utf16_code_units(after.substring_view(0, len));
}

struct SurroundingWindow {
    ByteString text;
    String before_slice;
    String after_slice;
    i32 cursor { 0 };
};

static SurroundingWindow build_surrounding_text(String const& before, String const& after)
{
    auto before_view = before.bytes_as_string_view();
    auto after_view = after.bytes_as_string_view();

    // Wayland strings are NUL-terminated; strip any embedded NULs so cursor stays in bounds.
    if (auto last_nul = before_view.find_last('\0'); last_nul.has_value())
        before_view = before_view.substring_view(*last_nul + 1);
    if (auto first_nul = after_view.find('\0'); first_nul.has_value())
        after_view = after_view.substring_view(0, *first_nul);

    size_t take_before = min(before_view.length(), HALF_SURROUNDING_BYTES);
    size_t take_after = min(after_view.length(), MAX_SURROUNDING_BYTES - take_before);
    if (take_before + take_after < MAX_SURROUNDING_BYTES && take_before < before_view.length())
        take_before = min(before_view.length(), MAX_SURROUNDING_BYTES - take_after);

    size_t before_start = before_view.length() - take_before;
    while (before_start < before_view.length() && is_utf8_continuation(before_view[before_start]))
        ++before_start;
    auto sliced_before = before_view.substring_view(before_start);

    size_t after_end = take_after;
    while (after_end > 0 && after_end < after_view.length() && is_utf8_continuation(after_view[after_end]))
        --after_end;
    auto sliced_after = after_view.substring_view(0, after_end);

    StringBuilder builder(sliced_before.length() + sliced_after.length());
    builder.append(sliced_before);
    builder.append(sliced_after);

    return SurroundingWindow {
        .text = builder.to_byte_string(),
        .before_slice = String::from_utf8_without_validation(sliced_before.bytes()),
        .after_slice = String::from_utf8_without_validation(sliced_after.bytes()),
        .cursor = static_cast<i32>(sliced_before.length()),
    };
}

}

RuneIME::~RuneIME()
{
    close();
}

void RuneIME::open(wl_display* display, wl_seat* seat, wl_surface* surface)
{
    close();
    if (!display || !seat || !surface)
        return;

    auto registry = WaylandRegistry::create(display);
    if (!registry)
        return;

    auto* manager = registry->bind<zwp_text_input_manager_v3>(zwp_text_input_manager_v3_interface, 1);
    if (!manager)
        return;

    m_input = zwp_text_input_manager_v3_get_text_input(manager, seat);
    zwp_text_input_manager_v3_destroy(manager);
    if (!m_input)
        return;

    m_display = display;
    m_surface = surface;

    static constexpr zwp_text_input_v3_listener listener {
        .enter = [](void* data, zwp_text_input_v3*, wl_surface* entered_surface) {
            static_cast<RuneIME*>(data)->handle_enter(entered_surface);
        },
        .leave = [](void* data, zwp_text_input_v3*, wl_surface* left_surface) {
            static_cast<RuneIME*>(data)->handle_leave(left_surface);
        },
        .preedit_string = [](void* data, zwp_text_input_v3*, char const* text, int32_t cursor_begin, int32_t cursor_end) {
            static_cast<RuneIME*>(data)->handle_preedit_string(text, cursor_begin, cursor_end);
        },
        .commit_string = [](void* data, zwp_text_input_v3*, char const* text) {
            static_cast<RuneIME*>(data)->handle_commit_string(text);
        },
        .delete_surrounding_text = [](void* data, zwp_text_input_v3*, uint32_t before_length, uint32_t after_length) {
            static_cast<RuneIME*>(data)->handle_delete_surrounding_text(before_length, after_length);
        },
        .done = [](void* data, zwp_text_input_v3*, uint32_t serial) {
            static_cast<RuneIME*>(data)->handle_done(serial);
        },
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
        .action = [](void*, zwp_text_input_v3*, uint32_t, uint32_t) { },
#endif
#ifdef ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION
        .language = [](void*, zwp_text_input_v3*, char const*) { },
#endif
#ifdef ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION
        .preedit_hint = [](void*, zwp_text_input_v3*, uint32_t, uint32_t, uint32_t) { },
#endif
    };

    zwp_text_input_v3_add_listener(m_input, &listener, this);
    WaylandRegistry::move_to_default_queue(m_input);
    wl_display_flush(m_display);
}

void RuneIME::close()
{
    auto old_target = m_active_target;
    bool was_composing = m_composing;

    if (m_input) {
        zwp_text_input_v3_destroy(m_input);
        m_input = nullptr;
        if (m_display)
            wl_display_flush(m_display);
    }

    m_display = nullptr;
    m_surface = nullptr;

    m_desired_target = 0;
    m_desired_sensitive = false;
    m_desired_caret = {};
    m_desired_before = {};
    m_desired_after = {};
    m_dirty = false;

    m_entered = false;
    m_active = false;
    m_active_target = 0;
    m_active_sensitive = false;
    m_sent_before = {};
    m_sent_after = {};
    m_serial = 0;
    m_activation_serial = 0;
    m_composing = false;
    m_in_ime_callback = false;
    m_ime_change_pending = false;
    m_change_from_ime = false;
    clear_pending();

    if (was_composing && old_target != 0 && on_preedit)
        on_preedit(old_target, {}, -1, -1);
}

void RuneIME::set_state(u64 target, bool sensitive, Gfx::IntRect caret, String before, String after)
{
    if (target == 0 || sensitive) {
        before = {};
        after = {};
    }
    if (target == 0) {
        sensitive = false;
        caret = {};
    }

    bool const target_changed = target != m_desired_target || sensitive != m_desired_sensitive;
    bool changed = target_changed
        || (target != 0 && (caret != m_desired_caret || before != m_desired_before || after != m_desired_after));

    m_desired_target = target;
    m_desired_sensitive = sensitive;
    m_desired_caret = caret;
    m_desired_before = move(before);
    m_desired_after = move(after);

    if (changed) {
        m_dirty = true;
        if (target == 0 || target_changed) {
            m_change_from_ime = false;
            m_ime_change_pending = false;
        } else if (m_in_ime_callback) {
            m_change_from_ime = true;
            m_ime_change_pending = false;
        } else if (m_ime_change_pending && target == m_active_target) {
            m_change_from_ime = true;
            m_ime_change_pending = false;
        } else {
            m_change_from_ime = false;
        }
    }

    sync();
}

void RuneIME::clear_pending()
{
    m_has_pending_preedit = false;
    m_pending_preedit = {};
    m_pending_cursor_begin = 0;
    m_pending_cursor_end = 0;
    m_has_pending_commit = false;
    m_pending_commit = {};
    m_pending_delete_before = 0;
    m_pending_delete_after = 0;
}

void RuneIME::sync()
{
    if (!m_input || !m_entered)
        return;

    bool const want_enabled = m_desired_target != 0;
    bool const target_changed = want_enabled && m_active
        && (m_desired_target != m_active_target || m_desired_sensitive != m_active_sensitive);

    if (want_enabled == m_active && !target_changed && (!m_dirty || !want_enabled))
        return;

    if (want_enabled) {
        if (!m_active || target_changed) {
            if (m_composing && m_active_target != 0 && m_active_target != m_desired_target) {
                auto old_target = m_active_target;
                m_composing = false;
                if (on_preedit) {
                    auto weak = make_weak_ptr();
                    on_preedit(old_target, {}, -1, -1);
                    if (!weak || !m_input || !m_entered)
                        return;
                    if (m_desired_target == 0) {
                        sync();
                        return;
                    }
                }
            }
            clear_pending();
            m_change_from_ime = false;
            m_ime_change_pending = false;
            m_activation_serial = m_serial + 1;
            zwp_text_input_v3_enable(m_input);
        }

        if (m_desired_sensitive) {
            zwp_text_input_v3_set_content_type(m_input,
                ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA | ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT,
                ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD);
            m_sent_before = {};
            m_sent_after = {};
        } else {
            zwp_text_input_v3_set_content_type(m_input,
                ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
            auto surrounding = build_surrounding_text(m_desired_before, m_desired_after);
            zwp_text_input_v3_set_surrounding_text(m_input, surrounding.text.characters(), surrounding.cursor, surrounding.cursor);
            auto change_cause = m_change_from_ime
                ? ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD
                : ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER;
            zwp_text_input_v3_set_text_change_cause(m_input, change_cause);
            m_sent_before = move(surrounding.before_slice);
            m_sent_after = move(surrounding.after_slice);
        }

        zwp_text_input_v3_set_cursor_rectangle(m_input,
            m_desired_caret.x(),
            m_desired_caret.y(),
            max(1, m_desired_caret.width()),
            max(1, m_desired_caret.height()));

        m_active = true;
        m_active_target = m_desired_target;
        m_active_sensitive = m_desired_sensitive;
        m_change_from_ime = false;
        zwp_text_input_v3_commit(m_input);
        ++m_serial;
        m_dirty = false;
        if (m_display)
            wl_display_flush(m_display);
    } else {
        auto old_target = m_active_target;
        bool was_composing = m_composing;

        zwp_text_input_v3_disable(m_input);
        clear_pending();
        m_active = false;
        m_active_target = 0;
        m_active_sensitive = false;
        m_composing = false;
        m_change_from_ime = false;
        m_ime_change_pending = false;
        m_sent_before = {};
        m_sent_after = {};

        zwp_text_input_v3_commit(m_input);
        ++m_serial;
        m_dirty = false;
        if (m_display)
            wl_display_flush(m_display);

        if (was_composing && old_target != 0 && on_preedit)
            on_preedit(old_target, {}, -1, -1);
    }
}

void RuneIME::handle_enter(wl_surface* surface)
{
    if (surface != m_surface)
        return;
    m_entered = true;
    sync();
}

void RuneIME::handle_leave(wl_surface* surface)
{
    if (surface && surface != m_surface)
        return;

    auto old_target = m_active_target;
    bool was_composing = m_composing;

    clear_pending();
    m_entered = false;
    m_active = false;
    m_active_target = 0;
    m_active_sensitive = false;
    m_composing = false;
    m_change_from_ime = false;
    m_ime_change_pending = false;
    m_sent_before = {};
    m_sent_after = {};

    if (was_composing && old_target != 0 && on_preedit)
        on_preedit(old_target, {}, -1, -1);
}

void RuneIME::handle_preedit_string(char const* text, i32 cursor_begin, i32 cursor_end)
{
    m_pending_preedit = decode_wayland_string(text);
    auto view = m_pending_preedit.bytes_as_string_view();
    m_pending_cursor_begin = clamp_utf8_offset(view, cursor_begin);
    m_pending_cursor_end = clamp_utf8_offset(view, cursor_end);
    m_has_pending_preedit = true;
}

void RuneIME::handle_commit_string(char const* text)
{
    m_pending_commit = decode_wayland_string(text);
    m_has_pending_commit = true;
}

void RuneIME::handle_delete_surrounding_text(u32 before_length, u32 after_length)
{
    m_pending_delete_before = before_length;
    m_pending_delete_after = after_length;
}

void RuneIME::handle_done(u32 serial)
{
    if (!m_active || !m_entered || m_active_target == 0) {
        clear_pending();
        return;
    }

    // Accept delayed commits from the current activation, but never send
    // text meant for a previous field to the newly focused editor.
    if (static_cast<i32>(serial - m_activation_serial) < 0) {
        clear_pending();
        return;
    }
    bool const serial_matches = (serial == m_serial);

    auto target = m_active_target;
    bool has_preedit = m_has_pending_preedit;
    String preedit = move(m_pending_preedit);
    i32 cursor_begin = m_pending_cursor_begin;
    i32 cursor_end = m_pending_cursor_end;
    bool has_commit = m_has_pending_commit;
    String commit = move(m_pending_commit);
    u32 delete_before = m_pending_delete_before;
    u32 delete_after = m_pending_delete_after;
    clear_pending();

    i32 replacement_start = 0;
    i32 replacement_length = 0;
    if (serial_matches && !m_active_sensitive && (delete_before > 0 || delete_after > 0)) {
        auto before_utf16 = utf16_units_for_suffix_bytes(m_sent_before.bytes_as_string_view(), delete_before);
        auto after_utf16 = utf16_units_for_prefix_bytes(m_sent_after.bytes_as_string_view(), delete_after);
        replacement_start = -static_cast<i32>(before_utf16);
        replacement_length = static_cast<i32>(before_utf16 + after_utf16);
    }

    bool emit_commit = (has_commit && !commit.is_empty()) || replacement_length > 0;
    auto weak = make_weak_ptr();
    m_in_ime_callback = true;
    ScopeGuard clear_in_callback = [weak] {
        if (weak)
            weak->m_in_ime_callback = false;
    };

    // 1. Replace existing preedit string with the cursor.
    if (m_composing && (emit_commit || !has_preedit)) {
        m_composing = false;
        if (on_preedit) {
            on_preedit(target, {}, -1, -1);
            if (!weak)
                return;
        }
    }

    // 2-3. Delete requested surrounding text and insert commit string.
    if (emit_commit) {
        m_ime_change_pending = true;
        if (on_commit) {
            on_commit(target, move(commit), replacement_start, replacement_length);
            if (!weak)
                return;
        }
    }

    // 5-6. Insert new preedit text and place cursor inside it.
    if (has_preedit && m_active && m_entered && m_active_target == target) {
        m_composing = !preedit.is_empty();
        if (on_preedit) {
            on_preedit(target, move(preedit), cursor_begin, cursor_end);
            if (!weak)
                return;
        }
    }

    m_in_ime_callback = false;
    sync();
}

}
