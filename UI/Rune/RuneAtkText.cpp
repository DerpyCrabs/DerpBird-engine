/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneAtkText.h"
#include "RuneAtkTree.h"

#include <AK/NumericLimits.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <AK/Vector.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>

#include <atk/atk.h>

namespace Ladybird {

namespace {

constexpr StringView PASSWORD_MASK_UTF8 = "\xE2\x80\xA2"sv; // U+2022 BULLET
constexpr StringView OBJECT_REPLACEMENT_UTF8 = "\xEF\xBF\xBC"sv; // U+FFFC

bool is_text_control(WebView::AccessibilityNodeData const& data)
{
    auto role = data.role.view();
    return role == "textbox"sv || role == "searchbox"sv || data.is_password
        || (role == "combobox"sv && data.is_editable);
}

bool is_leaf_like_container_role(Utf16View role)
{
    return role == "link"sv
        || role == "button"sv
        || role == "heading"sv
        || role == "img"sv
        || role == "image"sv
        || role == "menuitem"sv
        || role == "tab"sv
        || role == "checkbox"sv
        || role == "radio"sv
        || role == "listitem"sv;
}

String mask_password_text(StringView raw_utf8)
{
    Utf8View view { raw_utf8 };
    auto count = view.length();
    if (count == 0)
        return {};
    StringBuilder builder(count * PASSWORD_MASK_UTF8.length());
    for (size_t i = 0; i < count; ++i)
        builder.append(PASSWORD_MASK_UTF8);
    return MUST(builder.to_string());
}

bool is_ignored_role(Utf16View role, String const& name)
{
    return role == "generic"sv && name.is_empty();
}

void gather_unignored_children(WebView::AccessibilityTreeManager const& manager, i64 node_id, Vector<i64>& out)
{
    auto const* data = manager.node(node_id);
    if (!data)
        return;

    for (auto child_id : data->child_ids) {
        auto const* child_data = manager.node(child_id);
        if (!child_data)
            continue;
        if (is_ignored_role(child_data->role.view(), child_data->name))
            gather_unignored_children(manager, child_id, out);
        else
            out.append(child_id);
    }
}

// Returns the exposed UTF-8 text for an AtkObject. Password fields are always masked with U+2022.
String exposed_node_text(AtkObject* obj, WebView::AccessibilityNodeData const& data)
{
    if (data.is_password)
        return mask_password_text(data.details->value.bytes_as_string_view());

    if (is_text_control(data))
        return data.details->value;

    auto role = data.role.view();
    if (role == "text leaf"sv)
        return data.name;

    if (role == "list"sv)
        return {};

    if (is_leaf_like_container_role(role) && !data.name.is_empty())
        return data.name;

    if (auto const* manager = rune_atk_manager(obj)) {
        Vector<i64> unignored;
        gather_unignored_children(*manager, data.id, unignored);
        if (!unignored.is_empty()) {
            StringBuilder builder;
            bool has_text_leaf = false;
            for (auto child_id : unignored) {
                auto const* child_data = manager->node(child_id);
                if (!child_data)
                    continue;
                if (child_data->role.view() == "text leaf"sv && !child_data->is_password) {
                    builder.append(child_data->name.bytes_as_string_view());
                    has_text_leaf = true;
                } else {
                    builder.append(OBJECT_REPLACEMENT_UTF8);
                }
            }
            if (has_text_leaf)
                return MUST(builder.to_string());
        }
    }

    return data.name;
}

// Offset conversions between ATK code-point offsets, UTF-8 byte offsets, and UTF-16 code-unit offsets.
size_t code_point_to_byte_offset(Utf8View view, gint cp_offset)
{
    if (cp_offset <= 0)
        return 0;
    return view.byte_offset_of(static_cast<size_t>(cp_offset));
}

u32 code_point_to_utf16_offset(Utf8View view, gint cp_offset)
{
    if (cp_offset <= 0)
        return 0;
    u32 utf16_units = 0;
    gint index = 0;
    for (u32 cp : view) {
        if (index >= cp_offset)
            break;
        utf16_units += cp > 0xFFFF ? 2u : 1u;
        ++index;
    }
    return utf16_units;
}

gint utf16_to_code_point_offset(Utf8View view, u32 utf16_offset)
{
    u32 utf16_units = 0;
    gint cp_index = 0;
    for (u32 cp : view) {
        if (utf16_units >= utf16_offset)
            break;
        utf16_units += cp > 0xFFFF ? 2u : 1u;
        ++cp_index;
    }
    return cp_index;
}

gchar* slice_utf8_by_code_points(Utf8View view, gint start_cp, gint end_cp)
{
    auto length = static_cast<gint>(view.length());
    if (end_cp == -1 || end_cp > length)
        end_cp = length;
    if (start_cp < 0 || start_cp >= end_cp)
        return g_strdup("");
    auto start_byte = code_point_to_byte_offset(view, start_cp);
    auto end_byte = code_point_to_byte_offset(view, end_cp);
    auto bytes = view.as_string();
    return g_strndup(bytes.characters_without_null_termination() + start_byte, end_byte - start_byte);
}

struct SelectionRange {
    gint start { 0 };
    gint end { 0 };
};

Optional<SelectionRange> node_selection_range(WebView::AccessibilityNodeData const& data, gint length)
{
    if (data.selection_start >= 0 && data.selection_end > data.selection_start) {
        auto start = clamp(static_cast<gint>(data.selection_start), 0, length);
        auto end = clamp(static_cast<gint>(data.selection_end), 0, length);
        if (start < end)
            return SelectionRange { start, end };
    }

    if (auto const& range = data.details->text_control_selection_utf16; range.has_value() && range->start < range->end) {
        Utf8View raw_view { data.details->value.bytes_as_string_view() };
        auto start = clamp(utf16_to_code_point_offset(raw_view, range->start), 0, length);
        auto end = clamp(utf16_to_code_point_offset(raw_view, range->end), 0, length);
        if (start < end)
            return SelectionRange { start, end };
    }

    return {};
}

Vector<u32> collect_code_points(Utf8View view)
{
    Vector<u32> code_points;
    code_points.ensure_capacity(view.length());
    for (u32 cp : view)
        code_points.unchecked_append(cp);
    return code_points;
}

bool is_word_code_point(u32 cp)
{
    return g_unichar_isalnum(static_cast<gunichar>(cp)) || cp == '_';
}

bool is_space_code_point(u32 cp)
{
    return g_unichar_isspace(static_cast<gunichar>(cp));
}

bool is_sentence_terminator(u32 cp)
{
    return cp == '.' || cp == '!' || cp == '?' || cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F;
}

bool is_sentence_closing(u32 cp)
{
    return cp == '"' || cp == '\'' || cp == ')' || cp == ']' || cp == '}' || cp == 0x201D || cp == 0x2019;
}

Vector<gint> compute_word_starts(ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> starts;
    starts.append(0);
    for (gint i = 1; i < length; ++i) {
        bool prev_space = is_space_code_point(cps[i - 1]);
        bool cur_space = is_space_code_point(cps[i]);
        if (cur_space)
            continue;
        if (prev_space || is_word_code_point(cps[i]) != is_word_code_point(cps[i - 1]))
            starts.append(i);
    }
    starts.append(length);
    return starts;
}

Vector<gint> compute_word_ends(ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> ends;
    ends.append(0);
    for (gint i = 1; i < length; ++i) {
        bool prev_space = is_space_code_point(cps[i - 1]);
        bool cur_space = is_space_code_point(cps[i]);
        if (prev_space)
            continue;
        if (cur_space || is_word_code_point(cps[i]) != is_word_code_point(cps[i - 1]))
            ends.append(i);
    }
    ends.append(length);
    return ends;
}

Vector<gint> compute_sentence_starts(ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> starts;
    starts.append(0);
    for (gint i = 0; i < length; ++i) {
        if (cps[i] == '\n') {
            gint next = i + 1;
            if (next < length && next > starts.last())
                starts.append(next);
            continue;
        }
        if (is_sentence_terminator(cps[i])) {
            gint next = i + 1;
            while (next < length && is_sentence_closing(cps[next]))
                ++next;
            gint after_punct = next;
            while (next < length && is_space_code_point(cps[next]) && cps[next] != '\n')
                ++next;
            if ((next > after_punct || (next < length && cps[next] == '\n')) && next < length && next > starts.last())
                starts.append(next);
            i = max(i, next - 1);
        }
    }
    starts.append(length);
    return starts;
}

Vector<gint> compute_sentence_ends(ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> ends;
    ends.append(0);
    for (gint i = 0; i < length; ++i) {
        if (cps[i] == '\n') {
            if (i > ends.last())
                ends.append(i);
            continue;
        }
        if (is_sentence_terminator(cps[i])) {
            gint next = i + 1;
            while (next < length && is_sentence_closing(cps[next]))
                ++next;
            if (next < length && next > ends.last() && (is_space_code_point(cps[next]) || cps[next] == '\n'))
                ends.append(next);
            i = max(i, next - 1);
        }
    }
    ends.append(length);
    return ends;
}

Vector<gint> compute_line_starts(WebView::AccessibilityNodeData const& data, ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> starts;
    starts.append(0);

    auto const& geometry = *data.text_geometry;
    auto breaks = geometry.line_break_character_offsets();
    if (!breaks.is_empty() && !is_leaf_like_container_role(data.role.view())) {
        for (i32 off : breaks) {
            if (off > starts.last() && off < length)
                starts.append(static_cast<gint>(off));
        }
    }

    if (starts.size() == 1) {
        for (gint i = 0; i < length; ++i) {
            if (cps[i] == '\n' && i + 1 < length && i + 1 > starts.last())
                starts.append(i + 1);
        }
    }

    starts.append(length);
    return starts;
}

Vector<gint> compute_line_ends(WebView::AccessibilityNodeData const& data, ReadonlySpan<u32> cps)
{
    auto starts = compute_line_starts(data, cps);
    auto length = static_cast<gint>(cps.size());
    Vector<gint> ends;
    ends.append(0);
    for (size_t i = 1; i + 1 < starts.size(); ++i) {
        gint boundary = starts[i];
        if (boundary > 0 && cps[boundary - 1] == '\n')
            --boundary;
        if (boundary > ends.last() && boundary < length)
            ends.append(boundary);
    }
    ends.append(length);
    return ends;
}

Vector<gint> compute_paragraph_starts(ReadonlySpan<u32> cps)
{
    auto length = static_cast<gint>(cps.size());
    Vector<gint> starts;
    starts.append(0);
    for (gint i = 0; i < length; ++i) {
        if (cps[i] == '\n' && i + 1 < length && i + 1 > starts.last())
            starts.append(i + 1);
    }
    starts.append(length);
    return starts;
}

enum class RelativePosition {
    Before,
    At,
    After,
};

gchar* extract_segment(Utf8View view, ReadonlySpan<gint> boundaries, gint offset, RelativePosition position, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = -1;
    if (end_offset)
        *end_offset = -1;

    auto length = static_cast<gint>(view.length());
    if (length == 0 || boundaries.size() < 2)
        return nullptr;

    if (offset == -1)
        offset = length;
    if (offset < 0 || offset > length)
        return nullptr;

    // Locate the segment index containing offset. When offset == length, land on the last segment.
    gint seg = 0;
    auto seg_count = static_cast<gint>(boundaries.size()) - 1;
    while (seg + 1 < seg_count && boundaries[seg + 1] <= offset)
        ++seg;

    if (position == RelativePosition::Before)
        --seg;
    else if (position == RelativePosition::After)
        ++seg;

    if (seg < 0 || seg >= seg_count)
        return nullptr;

    gint start = boundaries[seg];
    gint end = boundaries[seg + 1];
    if (start_offset)
        *start_offset = start;
    if (end_offset)
        *end_offset = end;
    return slice_utf8_by_code_points(view, start, end);
}

gchar* extract_char_segment(Utf8View view, gint offset, RelativePosition position, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = -1;
    if (end_offset)
        *end_offset = -1;

    auto length = static_cast<gint>(view.length());
    if (offset == -1)
        offset = length;
    if (offset < 0 || offset > length)
        return nullptr;

    if (position == RelativePosition::Before)
        --offset;
    else if (position == RelativePosition::After) {
        if (offset >= length)
            return nullptr;
        ++offset;
    }

    if (offset < 0 || offset >= length)
        return nullptr;

    if (start_offset)
        *start_offset = offset;
    if (end_offset)
        *end_offset = offset + 1;
    return slice_utf8_by_code_points(view, offset, offset + 1);
}

gchar* text_for_boundary(AtkText* text, gint offset, AtkTextBoundary boundary_type, RelativePosition position, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = -1;
    if (end_offset)
        *end_offset = -1;
    if (!text)
        return nullptr;

    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return nullptr;

    auto content = exposed_node_text(obj, *data);
    Utf8View view { content.bytes_as_string_view() };

    if (boundary_type == ATK_TEXT_BOUNDARY_CHAR)
        return extract_char_segment(view, offset, position, start_offset, end_offset);

    auto cps = collect_code_points(view);
    Vector<gint> boundaries;
    switch (boundary_type) {
    case ATK_TEXT_BOUNDARY_WORD_START:
        boundaries = compute_word_starts(cps);
        break;
    case ATK_TEXT_BOUNDARY_WORD_END:
        boundaries = compute_word_ends(cps);
        break;
    case ATK_TEXT_BOUNDARY_SENTENCE_START:
        boundaries = compute_sentence_starts(cps);
        break;
    case ATK_TEXT_BOUNDARY_SENTENCE_END:
        boundaries = compute_sentence_ends(cps);
        break;
    case ATK_TEXT_BOUNDARY_LINE_START:
        boundaries = compute_line_starts(*data, cps);
        break;
    case ATK_TEXT_BOUNDARY_LINE_END:
        boundaries = compute_line_ends(*data, cps);
        break;
    case ATK_TEXT_BOUNDARY_CHAR:
        break;
    }

    return extract_segment(view, boundaries, offset, position, start_offset, end_offset);
}

AtkAttributeSet* append_attribute(AtkAttributeSet* set, AtkTextAttribute attr, StringView value)
{
    if (value.is_empty())
        return set;
    auto const* name = atk_text_attribute_get_name(attr);
    if (!name)
        return set;
    auto* entry = g_new(AtkAttribute, 1);
    entry->name = g_strdup(name);
    entry->value = g_strndup(value.characters_without_null_termination(), value.length());
    return g_slist_prepend(set, entry);
}

AtkAttributeSet* build_text_attributes(WebView::AccessibilityNodeData const& data)
{
    AtkAttributeSet* set = nullptr;
    set = append_attribute(set, ATK_TEXT_ATTR_DIRECTION, "ltr"sv);
    if (data.is_editable)
        set = append_attribute(set, ATK_TEXT_ATTR_EDITABLE, "true"sv);

    auto const& style = *data.text_style;
    set = append_attribute(set, ATK_TEXT_ATTR_FAMILY_NAME, style.font_family.bytes_as_string_view());
    set = append_attribute(set, ATK_TEXT_ATTR_SIZE, style.font_size.bytes_as_string_view());
    set = append_attribute(set, ATK_TEXT_ATTR_WEIGHT, style.font_weight.bytes_as_string_view());
    set = append_attribute(set, ATK_TEXT_ATTR_STYLE, style.font_style.bytes_as_string_view());
    set = append_attribute(set, ATK_TEXT_ATTR_FG_COLOR, style.color.bytes_as_string_view());
    set = append_attribute(set, ATK_TEXT_ATTR_BG_COLOR, style.background_color.bytes_as_string_view());

    auto decoration = style.text_decoration.bytes_as_string_view();
    if (decoration.contains("underline"sv))
        set = append_attribute(set, ATK_TEXT_ATTR_UNDERLINE, "single"sv);
    if (decoration.contains("line-through"sv))
        set = append_attribute(set, ATK_TEXT_ATTR_STRIKETHROUGH, "true"sv);

    return g_slist_reverse(set);
}

// AtkTextIface callbacks

gchar* rune_atk_text_get_text(AtkText* text, gint start_offset, gint end_offset)
{
    if (!text)
        return g_strdup("");
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return g_strdup("");

    auto content = exposed_node_text(obj, *data);
    return slice_utf8_by_code_points(Utf8View { content.bytes_as_string_view() }, start_offset, end_offset);
}

gunichar rune_atk_text_get_character_at_offset(AtkText* text, gint offset)
{
    if (!text || offset < 0)
        return 0;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return 0;

    auto content = exposed_node_text(obj, *data);
    Utf8View view { content.bytes_as_string_view() };
    gint index = 0;
    for (u32 cp : view) {
        if (index == offset)
            return static_cast<gunichar>(cp);
        ++index;
    }
    return 0;
}

gint rune_atk_text_get_character_count(AtkText* text)
{
    if (!text)
        return 0;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return 0;

    auto content = exposed_node_text(obj, *data);
    return static_cast<gint>(Utf8View { content.bytes_as_string_view() }.length());
}

gchar* rune_atk_text_get_string_at_offset(AtkText* text, gint offset, AtkTextGranularity granularity, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = -1;
    if (end_offset)
        *end_offset = -1;
    if (!text)
        return nullptr;

    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return nullptr;

    auto content = exposed_node_text(obj, *data);
    Utf8View view { content.bytes_as_string_view() };

    if (granularity == ATK_TEXT_GRANULARITY_CHAR)
        return extract_char_segment(view, offset, RelativePosition::At, start_offset, end_offset);

    auto cps = collect_code_points(view);
    Vector<gint> boundaries;
    switch (granularity) {
    case ATK_TEXT_GRANULARITY_WORD:
        boundaries = compute_word_starts(cps);
        break;
    case ATK_TEXT_GRANULARITY_SENTENCE:
        boundaries = compute_sentence_starts(cps);
        break;
    case ATK_TEXT_GRANULARITY_LINE:
        boundaries = compute_line_starts(*data, cps);
        break;
    case ATK_TEXT_GRANULARITY_PARAGRAPH:
        boundaries = compute_paragraph_starts(cps);
        break;
    case ATK_TEXT_GRANULARITY_CHAR:
        break;
    }

    return extract_segment(view, boundaries, offset, RelativePosition::At, start_offset, end_offset);
}

gchar* rune_atk_text_get_text_at_offset(AtkText* text, gint offset, AtkTextBoundary boundary_type, gint* start_offset, gint* end_offset)
{
    return text_for_boundary(text, offset, boundary_type, RelativePosition::At, start_offset, end_offset);
}

gchar* rune_atk_text_get_text_before_offset(AtkText* text, gint offset, AtkTextBoundary boundary_type, gint* start_offset, gint* end_offset)
{
    return text_for_boundary(text, offset, boundary_type, RelativePosition::Before, start_offset, end_offset);
}

gchar* rune_atk_text_get_text_after_offset(AtkText* text, gint offset, AtkTextBoundary boundary_type, gint* start_offset, gint* end_offset)
{
    return text_for_boundary(text, offset, boundary_type, RelativePosition::After, start_offset, end_offset);
}

gint rune_atk_text_get_caret_offset(AtkText* text)
{
    if (!text)
        return -1;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return -1;

    auto content = exposed_node_text(obj, *data);
    auto length = static_cast<gint>(Utf8View { content.bytes_as_string_view() }.length());

    if (data->caret_offset >= 0)
        return min(static_cast<gint>(data->caret_offset), length);

    if (data->is_focused && data->details->text_control_selection_utf16.has_value()) {
        Utf8View raw_view { data->details->value.bytes_as_string_view() };
        return min(utf16_to_code_point_offset(raw_view, data->details->text_control_selection_utf16->end), length);
    }

    return -1;
}

gboolean rune_atk_text_set_caret_offset(AtkText* text, gint offset)
{
    if (!text || offset < 0)
        return FALSE;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data || !is_text_control(*data) || data->is_disabled)
        return FALSE;

    Utf8View raw_view { data->details->value.bytes_as_string_view() };
    auto length = static_cast<gint>(raw_view.length());
    if (offset > length)
        return FALSE;

    auto utf16_offset = code_point_to_utf16_offset(raw_view, offset);
    rune_atk_action(obj, "set_text_selection"_string, WebView::AccessibilityTextRange { utf16_offset, utf16_offset });
    return TRUE;
}

gint rune_atk_text_get_n_selections(AtkText* text)
{
    if (!text)
        return 0;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return 0;

    auto content = exposed_node_text(obj, *data);
    auto length = static_cast<gint>(Utf8View { content.bytes_as_string_view() }.length());
    return node_selection_range(*data, length).has_value() ? 1 : 0;
}

gchar* rune_atk_text_get_selection(AtkText* text, gint selection_num, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = 0;
    if (end_offset)
        *end_offset = 0;
    if (!text || selection_num != 0)
        return nullptr;

    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return nullptr;

    auto content = exposed_node_text(obj, *data);
    Utf8View view { content.bytes_as_string_view() };
    auto selection = node_selection_range(*data, static_cast<gint>(view.length()));
    if (!selection.has_value())
        return nullptr;

    if (start_offset)
        *start_offset = selection->start;
    if (end_offset)
        *end_offset = selection->end;
    return slice_utf8_by_code_points(view, selection->start, selection->end);
}

gboolean rune_atk_text_set_selection(AtkText* text, gint selection_num, gint start_offset, gint end_offset)
{
    if (!text || selection_num != 0)
        return FALSE;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data || !is_text_control(*data) || data->is_disabled)
        return FALSE;

    Utf8View raw_view { data->details->value.bytes_as_string_view() };
    auto length = static_cast<gint>(raw_view.length());
    if (end_offset == -1)
        end_offset = length;
    if (start_offset < 0 || end_offset < 0 || start_offset > length || end_offset > length)
        return FALSE;
    if (start_offset > end_offset)
        swap(start_offset, end_offset);

    auto start_utf16 = code_point_to_utf16_offset(raw_view, start_offset);
    auto end_utf16 = code_point_to_utf16_offset(raw_view, end_offset);
    rune_atk_action(obj, "set_text_selection"_string, WebView::AccessibilityTextRange { start_utf16, end_utf16 });
    return TRUE;
}

gboolean rune_atk_text_add_selection(AtkText* text, gint start_offset, gint end_offset)
{
    return rune_atk_text_set_selection(text, 0, start_offset, end_offset);
}

gboolean rune_atk_text_remove_selection(AtkText* text, gint selection_num)
{
    if (!text || selection_num != 0)
        return FALSE;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data || !is_text_control(*data) || data->is_disabled)
        return FALSE;

    Utf8View raw_view { data->details->value.bytes_as_string_view() };
    auto length = static_cast<gint>(raw_view.length());
    auto selection = node_selection_range(*data, length);
    if (!selection.has_value())
        return FALSE;

    gint caret = data->caret_offset >= 0 ? min(static_cast<gint>(data->caret_offset), length) : selection->end;
    auto caret_utf16 = code_point_to_utf16_offset(raw_view, caret);
    rune_atk_action(obj, "set_text_selection"_string, WebView::AccessibilityTextRange { caret_utf16, caret_utf16 });
    return TRUE;
}

AtkAttributeSet* rune_atk_text_get_run_attributes(AtkText* text, gint offset, gint* start_offset, gint* end_offset)
{
    if (start_offset)
        *start_offset = 0;
    if (end_offset)
        *end_offset = 0;
    if (!text)
        return nullptr;
    auto* obj = ATK_OBJECT(text);
    auto const* data = rune_atk_node(obj);
    if (!data)
        return nullptr;

    auto length = rune_atk_text_get_character_count(text);
    if (offset < 0 || offset > length)
        return nullptr;

    if (start_offset)
        *start_offset = 0;
    if (end_offset)
        *end_offset = length;
    return build_text_attributes(*data);
}

AtkAttributeSet* rune_atk_text_get_default_attributes(AtkText* text)
{
    if (!text)
        return nullptr;
    auto const* data = rune_atk_node(ATK_OBJECT(text));
    if (!data)
        return nullptr;
    return build_text_attributes(*data);
}

gboolean rune_atk_text_scroll_substring_to(AtkText* text, gint, gint, AtkScrollType)
{
    if (!text)
        return FALSE;
    auto* obj = ATK_OBJECT(text);
    if (!rune_atk_node(obj))
        return FALSE;
    rune_atk_action(obj, "scroll_into_view"_string, WebView::AccessibilityActionValue {});
    return TRUE;
}

gboolean rune_atk_text_scroll_substring_to_point(AtkText* text, gint, gint, AtkCoordType, gint, gint)
{
    if (!text)
        return FALSE;
    auto* obj = ATK_OBJECT(text);
    if (!rune_atk_node(obj))
        return FALSE;
    rune_atk_action(obj, "scroll_into_view"_string, WebView::AccessibilityActionValue {});
    return TRUE;
}

void rune_atk_text_iface_init(AtkTextIface* iface, gpointer)
{
    iface->get_text = rune_atk_text_get_text;
    iface->get_character_at_offset = rune_atk_text_get_character_at_offset;
    iface->get_character_count = rune_atk_text_get_character_count;
    iface->get_string_at_offset = rune_atk_text_get_string_at_offset;
    iface->get_text_at_offset = rune_atk_text_get_text_at_offset;
    iface->get_text_before_offset = rune_atk_text_get_text_before_offset;
    iface->get_text_after_offset = rune_atk_text_get_text_after_offset;
    iface->get_caret_offset = rune_atk_text_get_caret_offset;
    iface->set_caret_offset = rune_atk_text_set_caret_offset;
    iface->get_n_selections = rune_atk_text_get_n_selections;
    iface->get_selection = rune_atk_text_get_selection;
    iface->add_selection = rune_atk_text_add_selection;
    iface->set_selection = rune_atk_text_set_selection;
    iface->remove_selection = rune_atk_text_remove_selection;
    iface->get_run_attributes = rune_atk_text_get_run_attributes;
    iface->get_default_attributes = rune_atk_text_get_default_attributes;
    iface->scroll_substring_to = rune_atk_text_scroll_substring_to;
    iface->scroll_substring_to_point = rune_atk_text_scroll_substring_to_point;
}

}

void rune_atk_add_text_interface(GType type)
{
    if (type == G_TYPE_INVALID)
        return;

    static GInterfaceInfo const info = {
        .interface_init = reinterpret_cast<GInterfaceInitFunc>(rune_atk_text_iface_init),
        .interface_finalize = nullptr,
        .interface_data = nullptr,
    };
    g_type_add_interface_static(type, ATK_TYPE_TEXT, &info);
}

}
