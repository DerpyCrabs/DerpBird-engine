/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RunePreferences.h"
#include "RuneSession.h"
#include <AK/CharacterTypes.h>
#include <AK/HashMap.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/NeverDestroyed.h>
#include <AK/RefCounted.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <AK/WeakPtr.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/Utilities.h>
#include <cmath>

namespace Ladybird {

namespace {

constexpr size_t MAX_WORKSPACES_PER_WINDOW = 64;
constexpr size_t MAX_WORKSPACE_ID_LENGTH = 128;
constexpr size_t MAX_WORKSPACE_NAME_LENGTH = 32;
constexpr double MIN_SPLIT_RATIO = 0.2;
constexpr double MAX_SPLIT_RATIO = 0.8;

Optional<bool> parse_ini_bool(StringView value)
{
    auto trimmed = value.trim_whitespace();
    if (trimmed.equals_ignoring_ascii_case("true"sv) || trimmed == "1"sv)
        return true;
    if (trimmed.equals_ignoring_ascii_case("false"sv) || trimmed == "0"sv)
        return false;
    return {};
}

void append_qt_ini_escape(StringBuilder& builder, StringView raw, size_t& index, bool as_byte_array)
{
    char esc = raw[++index];
    switch (esc) {
    case '0':
        builder.append('\0');
        return;
    case 'a':
        builder.append('\a');
        return;
    case 'b':
        builder.append('\b');
        return;
    case 'f':
        builder.append('\f');
        return;
    case 'n':
        builder.append('\n');
        return;
    case 'r':
        builder.append('\r');
        return;
    case 't':
        builder.append('\t');
        return;
    case 'v':
        builder.append('\v');
        return;
    case '"':
        builder.append('"');
        return;
    case '\\':
        builder.append('\\');
        return;
    case 'x': {
        u32 code = 0;
        size_t digits = 0;
        while (digits < 4 && index + 1 < raw.length() && is_ascii_hex_digit(raw[index + 1])) {
            code = (code << 4) | parse_ascii_hex_digit(raw[++index]);
            ++digits;
        }
        if (digits == 0) {
            builder.append('x');
        } else if (as_byte_array && code <= 0xFF) {
            builder.append(static_cast<char>(code));
        } else {
            builder.append_code_point(code);
        }
        return;
    }
    default:
        builder.append(esc);
        return;
    }
}

ByteString unescape_qt_ini_value(StringView value, bool as_byte_array)
{
    auto trimmed = value.trim_whitespace();
    if (trimmed.length() >= 2 && trimmed.starts_with('"') && trimmed.ends_with('"'))
        trimmed = trimmed.substring_view(1, trimmed.length() - 2);

    StringBuilder builder;
    for (size_t i = 0; i < trimmed.length(); ++i) {
        if (trimmed[i] == '\\' && i + 1 < trimmed.length()) {
            append_qt_ini_escape(builder, trimmed, i, as_byte_array);
            continue;
        }
        builder.append(trimmed[i]);
    }
    return builder.to_byte_string();
}

Vector<ByteString> parse_qt_ini_string_list(StringView value)
{
    auto trimmed = value.trim_whitespace();
    if (trimmed.is_empty())
        return {};

    Vector<ByteString> items;
    StringBuilder current;
    bool in_quotes = false;
    bool item_quoted = false;

    auto flush_item = [&] {
        auto item = current.to_byte_string();
        if (!item_quoted)
            item = ByteString(item.view().trim_whitespace());
        items.append(move(item));
        current.clear();
        item_quoted = false;
    };

    for (size_t i = 0; i < trimmed.length(); ++i) {
        char ch = trimmed[i];
        if (ch == '\\' && i + 1 < trimmed.length()) {
            append_qt_ini_escape(current, trimmed, i, false);
            continue;
        }
        if (ch == '"') {
            in_quotes = !in_quotes;
            item_quoted = true;
            continue;
        }
        if (ch == ',' && !in_quotes) {
            flush_item();
            continue;
        }
        current.append(ch);
    }
    flush_item();
    return items;
}

bool is_valid_split_ratio(double ratio)
{
    return std::isfinite(ratio) && ratio >= MIN_SPLIT_RATIO && ratio <= MAX_SPLIT_RATIO;
}

JsonArray serialize_sanitized_workspaces(ReadonlySpan<RunePreferences::WorkspaceEntry> workspaces)
{
    Vector<RunePreferences::WorkspaceEntry> clean;
    clean.ensure_capacity(min(workspaces.size(), MAX_WORKSPACES_PER_WINDOW));
    for (auto const& workspace : workspaces) {
        auto trimmed_name = workspace.name.bytes_as_string_view().trim_whitespace();
        if (workspace.id.is_empty() || workspace.id.bytes().size() > MAX_WORKSPACE_ID_LENGTH
            || trimmed_name.is_empty() || Utf8View(trimmed_name).length() > MAX_WORKSPACE_NAME_LENGTH
            || !RunePreferences::is_valid_workspace_icon(workspace.icon)
            || !RunePreferences::is_valid_workspace_color(workspace.color))
            continue;

        RunePreferences::WorkspaceEntry entry {
            .id = workspace.id,
            .name = String::from_utf8_with_replacement_character(trimmed_name, String::WithBOMHandling::No),
            .icon = workspace.icon,
            .color = workspace.color,
        };

        bool replaced = false;
        for (auto& existing : clean) {
            if (existing.id == entry.id) {
                existing = move(entry);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            if (clean.size() >= MAX_WORKSPACES_PER_WINDOW)
                continue;
            clean.append(move(entry));
        }
    }

    JsonArray rows;
    for (auto const& workspace : clean) {
        JsonObject item;
        item.set("id"sv, workspace.id);
        item.set("name"sv, workspace.name);
        item.set("icon"sv, workspace.icon);
        item.set("color"sv, workspace.color);
        rows.must_append(move(item));
    }
    return rows;
}

Vector<RunePreferences::WorkspaceEntry> workspace_entries_from_json_array(JsonArray const& workspaces)
{
    Vector<RunePreferences::WorkspaceEntry> entries;
    entries.ensure_capacity(min(workspaces.size(), MAX_WORKSPACES_PER_WINDOW));
    for (auto const& value : workspaces.values()) {
        if (!value.is_object())
            continue;
        auto const& obj = value.as_object();
        auto id = obj.get_string("id"sv);
        auto name = obj.get_string("name"sv);
        auto icon = obj.get_string("icon"sv);
        auto color = obj.get_string("color"sv);
        if (!id.has_value() || !name.has_value() || !icon.has_value() || !color.has_value())
            continue;
        entries.append({ *id, *name, *icon, *color });
    }
    return entries;
}

} // namespace

struct RunePreferences::SharedLocalState final : public RefCounted<SharedLocalState> {
    AK_MAKE_NONCOPYABLE(SharedLocalState);
    AK_MAKE_NONMOVABLE(SharedLocalState);

public:
    static NonnullRefPtr<SharedLocalState> create_unshared(bool is_temporary = false)
    {
        auto state = adopt_ref(*new SharedLocalState);
        state->profile_is_temporary = is_temporary;
        return state;
    }

    static NonnullRefPtr<SharedLocalState> get_or_create_for_path(ByteString const& path, bool is_temporary)
    {
        auto& registry = shared_registry();
        if (auto it = registry.find(path); it != registry.end()) {
            if (!is_temporary)
                it->value->profile_is_temporary = false;
            return *it->value;
        }

        auto state = adopt_ref(*new SharedLocalState);
        state->path = path;
        state->profile_is_temporary = is_temporary;
        registry.set(path, state.ptr());
        return state;
    }

    ~SharedLocalState()
    {
        flush();
        if (!path.is_empty()) {
            auto& registry = shared_registry();
            if (auto it = registry.find(path); it != registry.end() && it->value == this)
                registry.remove(it);
        }
    }

    void schedule_save()
    {
        if (path.is_empty() || profile_is_temporary)
            return;

        dirty = true;
        save_timer->start(AK::Duration::from_milliseconds(500));
    }

    void prune(RuneSession::RetainedIds const& retained)
    {
        auto remove_stale = [&](JsonObject& rows, auto keep) {
            Vector<String> stale;
            rows.for_each_member([&](String const& key, JsonValue const& value) {
                if (!keep(key.to_number<i64>().value_or(0), value))
                    stale.append(key);
            });
            for (auto const& key : stale)
                rows.remove(key);
            dirty |= !stale.is_empty();
        };
        remove_stale(tab_workspaces, [&](i64 id, JsonValue const&) { return retained.tabs.contains(id); });
        remove_stale(workspaces_by_window, [&](i64 id, JsonValue const&) { return retained.windows.contains(id); });
        remove_stale(splits, [&](i64 first, JsonValue const& value) {
            return retained.tabs.contains(first) && value.is_object() && retained.tabs.contains(value.as_object().get_integer<i64>("second"sv).value_or(0));
        });
    }

    void flush()
    {
        save_timer->stop();
        if (auto* session = exchange(pending_cleanup, nullptr)) {
            if (auto retained = session->retained_ids(); !retained.is_error())
                prune(retained.value());
        }
        if (!dirty || path.is_empty() || profile_is_temporary)
            return;

        JsonObject root;
        root.set("alwaysClose"sv, always_close);
        root.set("wrapTabs"sv, wrap_tabs);
        root.set("workspaces"sv, workspaces_by_window);
        root.set("workspaceTabs"sv, tab_workspaces);
        root.set("splits"sv, splits);

        if (auto result = WebView::write_json_file(path, root); result.is_error()) {
            warnln("Unable to persist DerpBird shell preferences: {}", result.error());
            return;
        }

        dirty = false;
    }

    ByteString path;
    bool profile_is_temporary { false };
    bool loaded { false };
    bool pending_migration_save { false };
    bool always_close { true };
    bool wrap_tabs { false };
    JsonObject workspaces_by_window;
    JsonObject tab_workspaces;
    JsonObject splits;
    // RuneApplication owns the session and destroys all its windows first.
    RuneSession* pending_cleanup { nullptr };
    bool dirty { false };
    NonnullRefPtr<Core::Timer> save_timer { Core::Timer::create() };
    Vector<WeakPtr<RunePreferences>> observers;

private:
    SharedLocalState()
    {
        save_timer->set_single_shot(true);
        save_timer->on_timeout = [this] { flush(); };
    }

    static HashMap<ByteString, SharedLocalState*>& shared_registry()
    {
        static NeverDestroyed<HashMap<ByteString, SharedLocalState*>> s_registry;
        return *s_registry;
    }
};

RunePreferences::RunePreferences(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
    , m_shared_local(SharedLocalState::create_unshared())
{
    m_shared_local->observers.append(make_weak_ptr());
}

RunePreferences::~RunePreferences()
{
    detach_shared_local(true);
}

void RunePreferences::attach_shared_local(NonnullRefPtr<SharedLocalState> shared_local, bool flush_previous)
{
    if (m_shared_local.ptr() == shared_local.ptr())
        return;

    detach_shared_local(flush_previous);
    m_shared_local = move(shared_local);
    m_shared_local->observers.append(make_weak_ptr());
}

void RunePreferences::detach_shared_local(bool flush_before_detach)
{
    if (flush_before_detach && !m_is_private)
        m_shared_local->flush();
    m_shared_local->observers.remove_all_matching([this](WeakPtr<RunePreferences> const& observer) {
        return !observer || observer.ptr() == this;
    });
}

void RunePreferences::start(Hub::InitialState const& state, bool is_private)
{
    m_is_private = is_private;

    m_interface_theme = "system"_string;
    m_tab_settings = {};
    m_last_seen_change_id = 0;
    m_last_sent_change_id = 0;
    m_pending_change_id.clear();

    (void)apply_settings_json(state.settings_json);

    if (!state.config_directory.is_empty()) {
        auto path = LexicalPath::join(state.config_directory, "DerpBirdChrome.json"sv).string();
        auto shared = SharedLocalState::get_or_create_for_path(path, state.profile_is_temporary);
        attach_shared_local(move(shared), true);
        if (!m_shared_local->loaded) {
            m_shared_local->loaded = true;
            load_local_preferences(state.config_directory);
        } else if (!m_is_private && m_shared_local->pending_migration_save) {
            m_shared_local->pending_migration_save = false;
            schedule_local_save();
        }
    } else {
        attach_shared_local(SharedLocalState::create_unshared(state.profile_is_temporary), true);
    }
}

void RunePreferences::settings_changed(ByteString const& settings_json, u64 last_applied_change_id)
{
    if (last_applied_change_id > m_last_seen_change_id)
        m_last_seen_change_id = last_applied_change_id;

    if (m_pending_change_id.has_value()) {
        if (last_applied_change_id < *m_pending_change_id)
            return;
        m_pending_change_id.clear();
    }

    if (apply_settings_json(settings_json))
        notify_change();
}

void RunePreferences::notify_change()
{
    if (on_change)
        on_change();
}

void RunePreferences::notify_shared_change()
{
    Vector<WeakPtr<RunePreferences>> observers;
    observers.ensure_capacity(m_shared_local->observers.size());
    m_shared_local->observers.remove_all_matching([&](WeakPtr<RunePreferences> const& observer) {
        if (!observer)
            return true;
        observers.unchecked_append(observer);
        return false;
    });

    for (auto const& observer : observers) {
        if (auto* preferences = observer.ptr())
            preferences->notify_change();
    }
}

bool RunePreferences::is_dark() const
{
    return m_interface_theme != "light"sv;
}

bool RunePreferences::always_close() const
{
    return m_shared_local->always_close;
}

bool RunePreferences::wrap_tabs() const
{
    return m_shared_local->wrap_tabs;
}

bool RunePreferences::is_valid_preset(StringView preset)
{
    return preset.is_one_of("classic"sv, "sidebar"sv, "bottom"sv, "compact"sv);
}

bool RunePreferences::is_valid_side(StringView side)
{
    return side.is_one_of("left"sv, "right"sv);
}

bool RunePreferences::is_valid_address(StringView address)
{
    return address.is_one_of("top"sv, "bottom"sv);
}

bool RunePreferences::is_valid_workspace_icon(StringView icon)
{
    return icon.is_one_of("research"sv, "home"sv, "code"sv, "leaf"sv);
}

bool RunePreferences::is_valid_workspace_color(StringView color)
{
    return color.is_one_of("sage"sv, "peach"sv, "lilac"sv, "blue"sv);
}

Optional<JsonObject> RunePreferences::sanitize_layout_overrides(JsonObject const& raw)
{
    JsonObject clean;
    if (auto preset = raw.get_string("preset"sv); preset.has_value() && is_valid_preset(*preset))
        clean.set("preset"sv, *preset);
    if (auto side = raw.get_string("side"sv); side.has_value() && is_valid_side(*side))
        clean.set("side"sv, *side);
    if (auto address = raw.get_string("address"sv); address.has_value() && is_valid_address(*address))
        clean.set("address"sv, *address);
    if (auto auto_hide = raw.get_bool("autoHide"sv); auto_hide.has_value())
        clean.set("autoHide"sv, *auto_hide);
    if (auto width = raw.get_integer<int>("sidebarWidth"sv); width.has_value() && *width >= MIN_SIDEBAR_WIDTH && *width <= MAX_SIDEBAR_WIDTH)
        clean.set("sidebarWidth"sv, *width);
    if (clean.is_empty())
        return {};
    return clean;
}

bool RunePreferences::apply_settings_json(StringView settings_json)
{
    if (settings_json.is_empty())
        return false;

    auto parsed = JsonValue::from_string(settings_json);
    if (parsed.is_error() || !parsed.value().is_object())
        return false;

    auto const& root = parsed.value().as_object();

    String next_theme = "system"_string;
    if (auto appearance = root.get_object("appearance"sv); appearance.has_value()) {
        if (auto theme = appearance->get_string("interfaceTheme"sv); theme.has_value() && theme->is_one_of("system"sv, "light"sv, "dark"sv))
            next_theme = *theme;
    }

    HubTabSettings next_tabs;
    if (auto tabs = root.get_object("tabs"sv); tabs.has_value()) {
        next_tabs.vertical_tabs_enabled = tabs->get_bool("verticalTabsEnabled"sv).value_or(false);
        next_tabs.vertical_tabs_expanded = tabs->get_bool("verticalTabsExpanded"sv).value_or(false);
        next_tabs.vertical_tabs_right = tabs->get_string("verticalTabsPosition"sv).value_or("left"_string) == "right"sv;
        next_tabs.vertical_tabs_expanded_width = tabs->get_integer<u16>("verticalTabsExpandedWidth"sv);
        next_tabs.everything_in_sidebar = tabs->get_bool("everythingInSidebar"sv).value_or(false);
        next_tabs.address_bar_on_bottom = tabs->get_bool("addressBarOnBottom"sv).value_or(false);
        next_tabs.auto_hide_chrome = tabs->get_bool("autoHideChrome"sv).value_or(false);
    }

    bool changed = (next_theme != m_interface_theme) || (next_tabs != m_tab_settings);
    m_interface_theme = move(next_theme);
    m_tab_settings = next_tabs;
    return changed;
}

void RunePreferences::send_hub_settings_update(JsonObject const& changes)
{
    if (changes.is_empty())
        return;

    u64 change_id = 0;
    if (next_settings_change_id) {
        change_id = next_settings_change_id();
    } else {
        change_id = max(m_last_sent_change_id, m_last_seen_change_id) + 1;
    }

    m_last_sent_change_id = change_id;
    m_pending_change_id = change_id;

    auto serialized = changes.serialized();
    m_hub.async_update_settings(change_id, serialized.bytes_as_string_view());
}

RunePreferences::EffectiveLayout RunePreferences::effective_layout() const
{
    EffectiveLayout layout {
        .preset = m_tab_settings.vertical_tabs_enabled
            ? (m_tab_settings.everything_in_sidebar ? "compact"_string : "sidebar"_string)
            : (m_tab_settings.address_bar_on_bottom ? "bottom"_string : "classic"_string),
        .side = m_tab_settings.vertical_tabs_right ? "right"_string : "left"_string,
        .address = m_tab_settings.address_bar_on_bottom ? "bottom"_string : "top"_string,
        .auto_hide = m_tab_settings.auto_hide_chrome,
        .sidebar_width = clamp<int>(m_tab_settings.vertical_tabs_expanded_width.value_or(DEFAULT_SIDEBAR_WIDTH), MIN_SIDEBAR_WIDTH, MAX_SIDEBAR_WIDTH),
        .has_overrides = false,
    };

    if (!m_window_layout_overrides.has_value() || m_window_layout_overrides->is_empty())
        return layout;

    layout.has_overrides = true;
    if (auto preset = m_window_layout_overrides->get_string("preset"sv); preset.has_value() && is_valid_preset(*preset))
        layout.preset = *preset;
    if (auto side = m_window_layout_overrides->get_string("side"sv); side.has_value() && is_valid_side(*side))
        layout.side = *side;
    if (auto address = m_window_layout_overrides->get_string("address"sv); address.has_value() && is_valid_address(*address))
        layout.address = *address;
    if (auto auto_hide = m_window_layout_overrides->get_bool("autoHide"sv); auto_hide.has_value())
        layout.auto_hide = *auto_hide;
    if (auto width = m_window_layout_overrides->get_integer<int>("sidebarWidth"sv); width.has_value() && *width >= MIN_SIDEBAR_WIDTH && *width <= MAX_SIDEBAR_WIDTH)
        layout.sidebar_width = *width;
    return layout;
}

void RunePreferences::restore_layout(Optional<String> const& layout_json)
{
    Optional<JsonObject> next_overrides;
    if (layout_json.has_value() && !layout_json->is_empty()) {
        if (auto parsed = JsonValue::from_string(*layout_json); !parsed.is_error() && parsed.value().is_object())
            next_overrides = sanitize_layout_overrides(parsed.value().as_object());
    }

    bool changed = m_window_layout_overrides.has_value() != next_overrides.has_value();
    if (!changed && m_window_layout_overrides.has_value() && next_overrides.has_value())
        changed = m_window_layout_overrides->serialized() != next_overrides->serialized();

    m_window_layout_overrides = move(next_overrides);
    if (changed)
        notify_change();
}

void RunePreferences::save_window_layout_overrides(Optional<JsonObject> overrides)
{
    if (overrides.has_value())
        overrides = sanitize_layout_overrides(*overrides);

    m_window_layout_overrides = move(overrides);

    if (!m_is_private && on_save_layout) {
        Optional<String> serialized;
        if (m_window_layout_overrides.has_value())
            serialized = m_window_layout_overrides->serialized();
        on_save_layout(move(serialized));
    }

    notify_change();
}

void RunePreferences::load_local_preferences(ByteString const& config_directory)
{
    if (FileSystem::exists(m_shared_local->path)) {
        auto json = WebView::read_json_file(m_shared_local->path);
        if (json.is_error()) {
            warnln("Unable to read DerpBird shell preferences: {}", json.error());
            auto st = Core::System::stat(m_shared_local->path);
            if (!st.is_error() && st.value().st_size > 0) {
                auto backup_path = ByteString::formatted("{}.corrupt", m_shared_local->path);
                if (auto res = Core::System::rename(m_shared_local->path, backup_path); res.is_error())
                    warnln("Unable to back up corrupt DerpBird shell preferences: {}", res.error());
            }
            return;
        }

        auto const& root = json.value();
        m_shared_local->always_close = root.get_bool("alwaysClose"sv).value_or(true);
        m_shared_local->wrap_tabs = root.get_bool("wrapTabs"sv).value_or(false);
        if (auto workspaces = root.get_object("workspaces"sv); workspaces.has_value())
            m_shared_local->workspaces_by_window = *workspaces;
        if (auto tab_workspaces = root.get_object("workspaceTabs"sv); tab_workspaces.has_value())
            m_shared_local->tab_workspaces = *tab_workspaces;
        if (auto splits = root.get_object("splits"sv); splits.has_value())
            m_shared_local->splits = *splits;
        return;
    }

    auto legacy_ini_path = LexicalPath::join(config_directory, "DerpBirdChrome.ini"sv).string();
    if (FileSystem::exists(legacy_ini_path))
        load_legacy_ini_preferences(legacy_ini_path);
}

void RunePreferences::load_legacy_ini_preferences(ByteString const& ini_path)
{
    auto file_or_error = Core::File::open(ini_path, Core::File::OpenMode::Read);
    if (file_or_error.is_error())
        return;

    auto contents_or_error = file_or_error.value()->read_until_eof();
    if (contents_or_error.is_error())
        return;

    StringView text { contents_or_error.value().bytes() };
    StringView current_section;
    bool migrated_any = false;

    for (auto raw_line : text.lines()) {
        auto line = raw_line.trim_whitespace();
        if (line.is_empty() || line.starts_with(';') || line.starts_with('#'))
            continue;
        if (line.starts_with('[') && line.ends_with(']')) {
            current_section = line.substring_view(1, line.length() - 2).trim_whitespace();
            continue;
        }
        auto eq = line.find('=');
        if (!eq.has_value())
            continue;
        auto key = line.substring_view(0, *eq).trim_whitespace();
        auto value = line.substring_view(*eq + 1).trim_whitespace();

        if (current_section.is_empty() || current_section.equals_ignoring_ascii_case("General"sv)) {
            if (key == "alwaysClose"sv) {
                if (auto parsed = parse_ini_bool(value); parsed.has_value()) {
                    m_shared_local->always_close = *parsed;
                    migrated_any = true;
                }
            } else if (key == "wrapTabs"sv) {
                if (auto parsed = parse_ini_bool(value); parsed.has_value()) {
                    m_shared_local->wrap_tabs = *parsed;
                    migrated_any = true;
                }
            } else if (key == "theme"sv && m_interface_theme == "system"sv) {
                String next_theme = value == "light"sv ? "light"_string : "dark"_string;
                m_interface_theme = next_theme;
                if (!m_is_private) {
                    JsonObject appearance;
                    appearance.set("interfaceTheme"sv, next_theme);
                    JsonObject changes;
                    changes.set("appearance"sv, move(appearance));
                    send_hub_settings_update(changes);
                }
            }
            continue;
        }

        if (current_section == "workspaces"sv) {
            auto window_id = key.to_number<u64>();
            if (!window_id.has_value() || *window_id == 0)
                continue;

            auto decoded = unescape_qt_ini_value(value, true);
            auto decoded_view = decoded.view();
            constexpr StringView byte_array_prefix = "@ByteArray("sv;
            if (!decoded_view.starts_with(byte_array_prefix) || !decoded_view.ends_with(')'))
                continue;

            auto json_view = decoded_view.substring_view(byte_array_prefix.length(), decoded_view.length() - byte_array_prefix.length() - 1);
            auto parsed = JsonValue::from_string(json_view);
            if (parsed.is_error() || !parsed.value().is_array())
                continue;

            auto entries = workspace_entries_from_json_array(parsed.value().as_array());
            auto rows = serialize_sanitized_workspaces(entries.span());
            if (rows.is_empty())
                continue;

            m_shared_local->workspaces_by_window.set(String::number(*window_id), move(rows));
            migrated_any = true;
            continue;
        }

        if (current_section == "workspaceTabs"sv) {
            auto tab_id = key.to_number<u64>();
            if (!tab_id.has_value() || *tab_id == 0)
                continue;

            auto decoded = unescape_qt_ini_value(value, false);
            if (decoded.is_empty() || decoded.length() > MAX_WORKSPACE_ID_LENGTH)
                continue;

            m_shared_local->tab_workspaces.set(
                String::number(*tab_id),
                String::from_utf8_with_replacement_character(decoded.view(), String::WithBOMHandling::No));
            migrated_any = true;
            continue;
        }

        if (current_section == "splits"sv) {
            auto first = key.to_number<i64>();
            if (!first.has_value() || *first <= 0)
                continue;

            auto parts = parse_qt_ini_string_list(value);
            if (parts.size() != 3)
                continue;

            auto second = parts[0].view().to_number<i64>();
            if (!second.has_value() || *second <= 0 || *second == *first)
                continue;

            auto orientation = parts[1].view();
            if (orientation != "vertical"sv && orientation != "horizontal"sv)
                continue;

            auto ratio = parts[2].view().to_number<double>();
            if (!ratio.has_value() || !is_valid_split_ratio(*ratio))
                continue;

            JsonObject entry;
            entry.set("second"sv, *second);
            entry.set("vertical"sv, orientation == "vertical"sv);
            entry.set("ratio"sv, *ratio);
            m_shared_local->splits.set(String::number(*first), move(entry));
            migrated_any = true;
        }
    }

    if (migrated_any) {
        if (m_is_private)
            m_shared_local->pending_migration_save = true;
        else
            schedule_local_save();
    }
}

void RunePreferences::schedule_local_save()
{
    if (m_is_private)
        return;
    m_shared_local->schedule_save();
}

void RunePreferences::flush_local_preferences()
{
    if (m_is_private)
        return;
    m_shared_local->flush();
}

Vector<RunePreferences::WorkspaceEntry> RunePreferences::load_workspaces(u64 window_id) const
{
    Vector<WorkspaceEntry> workspaces;
    workspaces.append({ "default"_string, "Default"_string, "research"_string, "sage"_string });

    if (m_is_private || window_id == 0)
        return workspaces;

    auto key = String::number(window_id);
    auto rows = m_shared_local->workspaces_by_window.get_array(key);
    if (!rows.has_value())
        return workspaces;

    for (auto const& value : rows->values()) {
        if (!value.is_object())
            continue;
        auto const& obj = value.as_object();
        auto id = obj.get_string("id"sv);
        auto name = obj.get_string("name"sv);
        auto icon = obj.get_string("icon"sv);
        auto color = obj.get_string("color"sv);
        if (!id.has_value() || !name.has_value() || !icon.has_value() || !color.has_value())
            continue;

        auto trimmed_name = name->bytes_as_string_view().trim_whitespace();
        if (id->is_empty() || id->bytes().size() > MAX_WORKSPACE_ID_LENGTH
            || trimmed_name.is_empty() || Utf8View(trimmed_name).length() > MAX_WORKSPACE_NAME_LENGTH
            || !is_valid_workspace_icon(*icon) || !is_valid_workspace_color(*color))
            continue;

        WorkspaceEntry entry {
            .id = *id,
            .name = String::from_utf8_with_replacement_character(trimmed_name, String::WithBOMHandling::No),
            .icon = *icon,
            .color = *color,
        };

        bool replaced = false;
        for (auto& existing : workspaces) {
            if (existing.id == entry.id) {
                existing = move(entry);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            if (workspaces.size() >= MAX_WORKSPACES_PER_WINDOW)
                continue;
            workspaces.append(move(entry));
        }
    }

    return workspaces;
}

void RunePreferences::save_workspaces(u64 window_id, ReadonlySpan<WorkspaceEntry> workspaces)
{
    if (m_is_private || window_id == 0)
        return;

    auto rows = serialize_sanitized_workspaces(workspaces);
    m_shared_local->workspaces_by_window.set(String::number(window_id), move(rows));
    schedule_local_save();
}

void RunePreferences::save_workspaces(u64 window_id, JsonArray const& workspaces)
{
    if (m_is_private || window_id == 0)
        return;

    auto entries = workspace_entries_from_json_array(workspaces);
    save_workspaces(window_id, entries.span());
}

Optional<String> RunePreferences::load_tab_workspace(u64 session_tab_id) const
{
    if (m_is_private || session_tab_id == 0)
        return {};
    return m_shared_local->tab_workspaces.get_string(String::number(session_tab_id)).copy();
}

void RunePreferences::save_tab_workspace(u64 session_tab_id, StringView workspace_id)
{
    if (m_is_private || session_tab_id == 0 || workspace_id.is_empty() || workspace_id.length() > MAX_WORKSPACE_ID_LENGTH)
        return;

    if (load_tab_workspace(session_tab_id) == workspace_id)
        return;
    m_shared_local->tab_workspaces.set(String::number(session_tab_id), String::from_utf8_with_replacement_character(workspace_id, String::WithBOMHandling::No));
    schedule_local_save();
}

void RunePreferences::schedule_session_cleanup(RuneSession& session)
{
    if (m_is_private || m_shared_local->profile_is_temporary || !session.is_persistent())
        return;
    if (m_shared_local->tab_workspaces.is_empty() && m_shared_local->splits.is_empty() && m_shared_local->workspaces_by_window.is_empty())
        return;
    m_shared_local->pending_cleanup = &session;
    m_shared_local->save_timer->start(AK::Duration::from_milliseconds(500));
}

Optional<RunePreferences::SavedSplit> RunePreferences::load_split(i64 first) const
{
    if (m_is_private || first <= 0)
        return {};

    auto entry = m_shared_local->splits.get_object(String::number(first));
    if (!entry.has_value())
        return {};

    auto second = entry->get_integer<i64>("second"sv);
    auto vertical = entry->get_bool("vertical"sv);
    auto ratio = entry->get_double_with_precision_loss("ratio"sv);
    if (!second.has_value() || *second <= 0 || *second == first
        || !vertical.has_value()
        || !ratio.has_value() || !is_valid_split_ratio(*ratio))
        return {};

    return SavedSplit { *second, *vertical, *ratio };
}

void RunePreferences::save_split(i64 first, Optional<SavedSplit> split)
{
    if (m_is_private || first <= 0)
        return;

    auto key = String::number(first);
    if (!split.has_value()) {
        if (!m_shared_local->splits.has(key))
            return;
        m_shared_local->splits.remove(key);
        schedule_local_save();
        return;
    }

    if (split->second <= 0 || split->second == first || !is_valid_split_ratio(split->ratio))
        return;

    JsonObject entry;
    entry.set("second"sv, split->second);
    entry.set("vertical"sv, split->vertical);
    entry.set("ratio"sv, split->ratio);
    m_shared_local->splits.set(key, move(entry));
    schedule_local_save();
}

void RunePreferences::handle_set_chrome_layout(JsonObject const& data)
{
    auto layout = data.get_object("layout"sv);
    if (!layout.has_value())
        return;

    auto preset = layout->get_string("preset"sv);
    auto side = layout->get_string("side"sv);
    auto address = layout->get_string("address"sv);
    auto auto_hide = layout->get_bool("autoHide"sv);
    if (layout->has("autoHide"sv) && !auto_hide.has_value())
        return;
    if (!preset.has_value() || !is_valid_preset(*preset)
        || !side.has_value() || !is_valid_side(*side)
        || !address.has_value() || !is_valid_address(*address))
        return;

    auto scope = data.get_string("scope"sv);
    if (scope.has_value() && !scope->is_one_of("window"sv, "global"sv))
        return;

    if (scope == "window"sv) {
        auto overrides = m_window_layout_overrides.value_or(JsonObject {});
        overrides.set("preset"sv, *preset);
        overrides.set("side"sv, *side);
        overrides.set("address"sv, *address);
        if (auto_hide.has_value())
            overrides.set("autoHide"sv, *auto_hide);
        save_window_layout_overrides(move(overrides));
        return;
    }

    auto next_tabs = m_tab_settings;
    next_tabs.vertical_tabs_enabled = preset->is_one_of("sidebar"sv, "compact"sv);
    next_tabs.everything_in_sidebar = (*preset == "compact"sv);
    next_tabs.vertical_tabs_right = (*side == "right"sv);
    next_tabs.address_bar_on_bottom = (*preset == "bottom"sv) || (*preset != "classic"sv && *address == "bottom"sv);
    if (auto_hide.has_value())
        next_tabs.auto_hide_chrome = *auto_hide;
    if (next_tabs.vertical_tabs_enabled && next_tabs.everything_in_sidebar
        && !(m_tab_settings.vertical_tabs_enabled && m_tab_settings.everything_in_sidebar))
        next_tabs.vertical_tabs_expanded = true;

    bool hub_changed = (next_tabs != m_tab_settings);
    if (hub_changed) {
        m_tab_settings = next_tabs;
        JsonObject tabs_changes;
        tabs_changes.set("verticalTabsEnabled"sv, m_tab_settings.vertical_tabs_enabled);
        tabs_changes.set("verticalTabsExpanded"sv, m_tab_settings.vertical_tabs_expanded);
        tabs_changes.set("verticalTabsPosition"sv, m_tab_settings.vertical_tabs_right ? "right"sv : "left"sv);
        tabs_changes.set("everythingInSidebar"sv, m_tab_settings.everything_in_sidebar);
        tabs_changes.set("addressBarOnBottom"sv, m_tab_settings.address_bar_on_bottom);
        if (auto_hide.has_value())
            tabs_changes.set("autoHideChrome"sv, m_tab_settings.auto_hide_chrome);

        JsonObject changes;
        changes.set("tabs"sv, move(tabs_changes));
        send_hub_settings_update(changes);
    }

    if (!scope.has_value() && m_window_layout_overrides.has_value()) {
        // Legacy/unscoped layout commands also clear conflicting per-window layout overrides.
        auto overrides = *m_window_layout_overrides;
        overrides.remove("preset"sv);
        overrides.remove("side"sv);
        overrides.remove("address"sv);
        if (auto_hide.has_value())
            overrides.remove("autoHide"sv);
        save_window_layout_overrides(move(overrides));
        return;
    }

    if (hub_changed)
        notify_change();
}

void RunePreferences::handle_set_layout(JsonObject const& data)
{
    auto layout = data.get_string("layout"sv);
    if (!layout.has_value() || !layout->is_one_of("vertical"sv, "horizontal"sv))
        return;

    auto next_tabs = m_tab_settings;
    next_tabs.vertical_tabs_enabled = (*layout == "vertical"sv);
    next_tabs.everything_in_sidebar = false;
    next_tabs.address_bar_on_bottom = false;

    bool hub_changed = (next_tabs != m_tab_settings);
    if (hub_changed) {
        m_tab_settings = next_tabs;
        JsonObject tabs_changes;
        tabs_changes.set("verticalTabsEnabled"sv, m_tab_settings.vertical_tabs_enabled);
        tabs_changes.set("everythingInSidebar"sv, false);
        tabs_changes.set("addressBarOnBottom"sv, false);

        JsonObject changes;
        changes.set("tabs"sv, move(tabs_changes));
        send_hub_settings_update(changes);
    }

    if (m_window_layout_overrides.has_value()) {
        auto overrides = *m_window_layout_overrides;
        overrides.remove("preset"sv);
        overrides.remove("address"sv);
        save_window_layout_overrides(move(overrides));
        return;
    }

    if (hub_changed)
        notify_change();
}

void RunePreferences::handle_set_sidebar_width(JsonObject const& data)
{
    auto width = data.get_integer<int>("width"sv);
    if (!width.has_value() || *width < MIN_SIDEBAR_WIDTH || *width > MAX_SIDEBAR_WIDTH)
        return;

    auto scope = data.get_string("scope"sv);
    if (scope.has_value() && !scope->is_one_of("window"sv, "global"sv))
        return;

    if (scope == "global"sv) {
        auto clamped = static_cast<u16>(*width);
        if (m_tab_settings.vertical_tabs_expanded_width == clamped)
            return;

        m_tab_settings.vertical_tabs_expanded_width = clamped;
        JsonObject tabs_changes;
        tabs_changes.set("verticalTabsExpandedWidth"sv, clamped);
        JsonObject changes;
        changes.set("tabs"sv, move(tabs_changes));
        send_hub_settings_update(changes);
        notify_change();
        return;
    }

    auto overrides = m_window_layout_overrides.value_or(JsonObject {});
    overrides.set("sidebarWidth"sv, *width);
    save_window_layout_overrides(move(overrides));
}

void RunePreferences::handle_set_appearance(JsonObject const& data, bool include_theme)
{
    auto theme = data.get_string("theme"sv);
    auto always_close = data.get_bool("alwaysClose"sv);
    if (!always_close.has_value())
        return;
    if (include_theme && (!theme.has_value() || !theme->is_one_of("dark"sv, "light"sv)))
        return;

    bool theme_changed = false;
    if (include_theme && m_interface_theme != *theme) {
        m_interface_theme = *theme;
        JsonObject appearance;
        appearance.set("interfaceTheme"sv, m_interface_theme);
        JsonObject changes;
        changes.set("appearance"sv, move(appearance));
        send_hub_settings_update(changes);
        theme_changed = true;
    }

    bool local_changed = false;
    if (m_shared_local->always_close != *always_close) {
        m_shared_local->always_close = *always_close;
        schedule_local_save();
        local_changed = true;
    }

    if (local_changed)
        notify_shared_change();
    else if (theme_changed)
        notify_change();
}

void RunePreferences::handle_set_wrap_tabs(JsonObject const& data)
{
    auto value = data.get_bool("value"sv);
    if (!value.has_value())
        return;

    if (m_shared_local->wrap_tabs == *value)
        return;

    m_shared_local->wrap_tabs = *value;
    schedule_local_save();
    notify_shared_change();
}

bool RunePreferences::command(JsonObject const& data)
{
    auto type = data.get_string("type"sv).value_or(String {});
    if (type.is_empty())
        return false;

    if (type == "shell.set-chrome-layout"sv) {
        handle_set_chrome_layout(data);
        return true;
    }
    if (type == "shell.reset-window-layout"sv) {
        save_window_layout_overrides({});
        return true;
    }
    if (type == "shell.set-layout"sv) {
        handle_set_layout(data);
        return true;
    }
    if (type == "shell.set-sidebar-width"sv) {
        handle_set_sidebar_width(data);
        return true;
    }
    if (type == "shell.set-appearance"sv) {
        handle_set_appearance(data, true);
        return true;
    }
    if (type == "shell.set-always-close"sv) {
        handle_set_appearance(data, false);
        return true;
    }
    if (type == "shell.set-wrap-tabs"sv) {
        handle_set_wrap_tabs(data);
        return true;
    }
    return false;
}

JsonObject RunePreferences::snapshot() const
{
    auto layout = effective_layout();

    JsonObject chrome_layout;
    chrome_layout.set("preset"sv, layout.preset);
    chrome_layout.set("side"sv, layout.side);
    chrome_layout.set("address"sv, layout.address);
    chrome_layout.set("autoHide"sv, layout.auto_hide);

    JsonObject preferences;
    preferences.set("layout"sv, layout.preset.is_one_of("sidebar"sv, "compact"sv) ? "vertical"sv : "horizontal"sv);
    preferences.set("chromeLayout"sv, move(chrome_layout));
    preferences.set("sidebarWidth"sv, layout.sidebar_width);
    preferences.set("theme"sv, is_dark() ? "dark"sv : "light"sv);
    preferences.set("alwaysClose"sv, m_shared_local->always_close);
    preferences.set("wrapTabs"sv, m_shared_local->wrap_tabs);
    return preferences;
}

} // namespace Ladybird
