/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibCore/Timer.h>

namespace Ladybird {

class RuneSession;

class RunePreferences final : public Weakable<RunePreferences> {
    AK_MAKE_NONCOPYABLE(RunePreferences);
    AK_MAKE_NONMOVABLE(RunePreferences);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr int DEFAULT_SIDEBAR_WIDTH = 196;
    static constexpr int MIN_SIDEBAR_WIDTH = 120;
    static constexpr int MAX_SIDEBAR_WIDTH = 600;

    struct EffectiveLayout {
        String preset;
        String side;
        String address;
        bool auto_hide { false };
        int sidebar_width { DEFAULT_SIDEBAR_WIDTH };
        bool has_overrides { false };
    };

    struct WorkspaceEntry {
        String id;
        String name;
        String icon;
        String color;
    };

    struct SavedSplit {
        i64 second { 0 };
        bool vertical { false };
        double ratio { 0.5 };
    };

    explicit RunePreferences(HubServerEndpoint::Proxy& hub);
    ~RunePreferences();

    void start(Hub::InitialState const& state, bool is_private);
    void settings_changed(ByteString const& settings_json, u64 last_applied_change_id);

    bool command(JsonObject const& data);
    JsonObject snapshot() const;

    // Window session store integration for per-window layout overrides
    Function<void()> on_change;
    Function<void(Optional<String>)> on_save_layout;
    void restore_layout(Optional<String> const& layout_json);

    // Optional shared monotonic change-id allocator to coordinate Hub settings writes with RuneServices
    Function<u64()> next_settings_change_id;

    EffectiveLayout effective_layout() const;
    bool has_layout_overrides() const { return effective_layout().has_overrides; }
    bool is_dark() const;
    bool always_close() const;
    bool wrap_tabs() const;

    // Workspace settings persistence (AK/LibCore replacement for DerpBirdChrome QSettings storage)
    Vector<WorkspaceEntry> load_workspaces(u64 window_id) const;
    void save_workspaces(u64 window_id, ReadonlySpan<WorkspaceEntry> workspaces);
    void save_workspaces(u64 window_id, JsonArray const& workspaces);
    Optional<String> load_tab_workspace(u64 session_tab_id) const;
    void save_tab_workspace(u64 session_tab_id, StringView workspace_id);
    void schedule_session_cleanup(RuneSession&);
    Optional<SavedSplit> load_split(i64 first) const;
    void save_split(i64 first, Optional<SavedSplit>);
    static bool is_valid_workspace_icon(StringView);
    static bool is_valid_workspace_color(StringView);
    void flush_local_preferences();

private:
    struct HubTabSettings {
        bool vertical_tabs_enabled { false };
        bool vertical_tabs_expanded { false };
        bool vertical_tabs_right { false };
        Optional<u16> vertical_tabs_expanded_width;
        bool everything_in_sidebar { false };
        bool address_bar_on_bottom { false };
        bool auto_hide_chrome { false };

        bool operator==(HubTabSettings const&) const = default;
    };

    struct SharedLocalState;

    void notify_change();
    void notify_shared_change();
    bool apply_settings_json(StringView settings_json);
    void send_hub_settings_update(JsonObject const& changes);
    void save_window_layout_overrides(Optional<JsonObject> overrides);

    void attach_shared_local(NonnullRefPtr<SharedLocalState> shared_local, bool flush_previous);
    void detach_shared_local(bool flush_before_detach);
    void load_local_preferences(ByteString const& config_directory);
    void load_legacy_ini_preferences(ByteString const& ini_path);
    void schedule_local_save();

    static Optional<JsonObject> sanitize_layout_overrides(JsonObject const& raw);
    static bool is_valid_preset(StringView);
    static bool is_valid_side(StringView);
    static bool is_valid_address(StringView);


    void handle_set_chrome_layout(JsonObject const& data);
    void handle_set_layout(JsonObject const& data);
    void handle_set_sidebar_width(JsonObject const& data);
    void handle_set_appearance(JsonObject const& data, bool include_theme);
    void handle_set_wrap_tabs(JsonObject const& data);

    HubServerEndpoint::Proxy& m_hub;
    bool m_is_private { false };

    // Hub-backed settings state
    String m_interface_theme { "system"_string };
    HubTabSettings m_tab_settings;
    u64 m_last_seen_change_id { 0 };
    u64 m_last_sent_change_id { 0 };
    Optional<u64> m_pending_change_id;

    // Per-window layout overrides (persisted by Window session store via on_save_layout/restore_layout)
    Optional<JsonObject> m_window_layout_overrides;

    // Shared local shell preferences (DerpBirdChrome.json in config_directory)
    NonnullRefPtr<SharedLocalState> m_shared_local;
};

} // namespace Ladybird
