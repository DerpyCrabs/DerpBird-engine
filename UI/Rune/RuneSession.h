/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonObject.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Time.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibURL/URL.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/SessionHistory.h>
#include <UI/Qt/SessionStore.h>

namespace Ladybird {

// Qt-free session lifecycle wrapper around UI/Qt/SessionStore for native Rune frontends.
//
// Mirrors Application, BrowserWindow, Tab, and RemoteView session lifecycle:
// - Read-only preflight inspection of Sessions.db before any schema migration or startup recovery,
//   so single-window callers can abort or fall back to transient mode without modifying persistent data
//   when the database contains multiple open/recoverable windows or a newer schema.
// - Explicit launch-plan consumption, window/tab ID mapping, Hub session-history reporting and restore,
//   tab tree parent and pin persistence, window geometry/name/layout overrides, close/reopen,
//   activation, signal-safe clean shutdown, and private/agent non-persistence.
class RuneSession final {
    AK_MAKE_NONCOPYABLE(RuneSession);
    AK_MAKE_NONMOVABLE(RuneSession);

public:
    AK_ALLOC_WITH_KMALLOC;

    enum class PreflightStatus : u8 {
        Ready,
        NonPersistent,
        DatabaseTooNew,
        MultipleWindowsUnsupported,
        Error,
    };

    struct StartupOptions {
        bool supports_multiple_windows { false };
        bool is_agent_window { false };
        bool is_private { false };
        bool install_signal_handlers { true };
        // When true, start() aborts without falling back to transient mode if preflight detects
        // an unsupported persistent DB state (DatabaseTooNew or MultipleWindowsUnsupported).
        bool abort_on_unsupported { false };
    };

    struct PreflightReport {
        PreflightStatus status { PreflightStatus::NonPersistent };
        SessionLaunchPolicy effective_policy { SessionLaunchPolicy::None };
        size_t open_window_count { 0 };
        size_t expected_launch_window_count { 0 };
        size_t named_window_count { 0 };
        bool follows_restart { false };
        u32 previous_unclean_exits { 0 };
        Optional<String> reason;

        bool can_persist() const { return status == PreflightStatus::Ready; }
        bool is_unsupported() const
        {
            return status == PreflightStatus::DatabaseTooNew
                || status == PreflightStatus::MultipleWindowsUnsupported;
        }
    };

    struct StartupResult {
        PreflightReport preflight;
        bool persistent { false };
        bool aborted { false };
    };

    struct WindowRegistration {
        WebView::IsPrivate is_private { WebView::IsPrivate::No };
        bool is_popup { false };
        bool is_app { false };
        String agent_id {};
        Optional<SessionWindowId> restored_window_id {};
    };

    explicit RuneSession(HubServerEndpoint::Proxy& hub);
    ~RuneSession();

    // Callbacks for the Rune frontend.
    Function<void()> on_closed_units_changed;
    Function<void()> on_quit_for_signal;

    // --- Two-phase startup & data protection ---

    // Inspects settings and (read-only) Sessions.db without modifying the persistent database.
    // Call commit_startup() to open the store or abort_persistent_startup() to stay transient.
    PreflightReport preflight(Hub::InitialState const& state, StartupOptions const& options);
    PreflightReport preflight(Hub::InitialState const& state) { return preflight(state, StartupOptions {}); }

    // Explicitly aborts persistent startup before modifying Sessions.db and ensures a transient store.
    void abort_persistent_startup();

    // Commits the startup inspected by preflight(). Refuses to touch Sessions.db on unsupported state.
    ErrorOr<StartupResult> commit_startup();

    // Convenience one-step startup: runs preflight() then commit_startup() (unless abort_on_unsupported
    // is set and preflight reports an unsupported persistent DB state).
    ErrorOr<StartupResult> start(Hub::InitialState const& state, StartupOptions const& options);
    ErrorOr<StartupResult> start(Hub::InitialState const& state) { return start(state, StartupOptions {}); }

    // Upgrades a deferred agent startup to persistent storage when a non-agent window opens later,
    // mirroring Application::restore_previous_session / reopen_closed_window_by_id / open_named_window.
    ErrorOr<StartupResult> activate_deferred_persistent_store(bool supports_multiple_windows = false);

    // --- Launch plan & startup recovery ---

    bool is_persistent() const;

    struct RetainedIds {
        HashTable<SessionWindowId> windows;
        HashTable<SessionTabId> tabs;
    };
    ErrorOr<RetainedIds> retained_ids();
    bool has_deferred_persistent_store() const { return m_deferred_session_directory.has_value(); }
    PreflightReport const& last_preflight() const { return m_last_preflight; }

    bool has_pending_launch_plan() const;
    size_t pending_launch_plan_window_count() const;

    // Takes the launch plan, falling back to resume_last_window() if empty and restore_previous_session() is enabled.
    Vector<RestoredSessionWindow> consume_launch_plan();
    // Takes only the raw startup launch plan from SessionStore without resume_last_window() fallback.
    Vector<RestoredSessionWindow> take_raw_launch_plan();
    // Single-window helper: fails without consuming if the pending plan has > 1 window.
    ErrorOr<Optional<RestoredSessionWindow>> consume_single_window_launch_plan();
    Optional<RestoredSessionWindow> take_named_window_from_launch_plan(StringView name);
    ErrorOr<Optional<RestoredSessionWindow>> resume_last_window();

    u32 consecutive_unclean_exits() const;
    bool follows_restart() const;
    Vector<RecentlyClosedSessionUnit> startup_recovery_units() const;

    // --- Settings ---

    void settings_changed(StringView settings_json, u64 last_applied_change_id);
    bool restore_previous_session() const { return m_restore_previous_session; }
    URL::URL const& new_tab_page_url() const { return m_new_tab_page_url; }
    Optional<SessionWindowGeometry> last_saved_window_geometry() const { return m_saved_window_geometry; }
    SessionLaunchPolicy launch_restore_policy() const;

    // --- Window lifecycle, geometry, identity & layout ---

    ErrorOr<Optional<SessionWindowId>> register_window(WindowRegistration const& registration);
    ErrorOr<Optional<SessionWindowId>> register_window() { return register_window(WindowRegistration {}); }
    ErrorOr<void> window_closing(SessionWindowId window_id, i64 active_tab_index, Vector<u64> const& view_ids = {});
    void window_detached(SessionWindowId window_id);
    void window_activated(SessionWindowId window_id);
    void window_geometry_changed(SessionWindowId window_id, SessionWindowGeometry geometry, bool is_fullscreen = false);

    bool is_window_tracked(SessionWindowId window_id) const { return m_windows.contains(window_id); }

    static Optional<String> normalize_window_name(StringView name);
    static String wayland_app_id_for_window_name(StringView normalized_name);

    Optional<String> window_name(SessionWindowId window_id) const;
    ErrorOr<void> set_window_name(SessionWindowId window_id, Optional<String> name);
    Optional<String> window_layout_overrides(SessionWindowId window_id) const;
    ErrorOr<void> set_window_layout_overrides(SessionWindowId window_id, Optional<String> json);
    Optional<JsonObject> window_layout_overrides_json(SessionWindowId window_id) const;
    ErrorOr<void> set_window_layout_overrides_json(SessionWindowId window_id, Optional<JsonObject> const& overrides);
    bool is_primary_window(SessionWindowId window_id) const;
    Optional<SessionWindowId> primary_window_id() const;
    ErrorOr<void> set_primary_window(Optional<SessionWindowId> window_id);
    Optional<SessionWindowId> find_window_by_name(StringView name) const;

    // --- Tab lifecycle, IDs, history, pin & tree ---

    ErrorOr<SessionTabId> tab_opened(
        SessionWindowId window_id,
        u64 view_id,
        URL::URL initial_url = {},
        Optional<i64> insertion_index = {},
        SessionStore::IsActive is_active = SessionStore::IsActive::No,
        Optional<SessionStore::ReopenedTab> reopened = {});

    // Deferred tabs have a shell ID until a real view can report history.
    enum class ViewState { Live, Deferred };
    void bind_restored_tab(SessionWindowId window_id, SessionTabId session_tab_id, u64 view_id, ViewState = ViewState::Live);
    void unbind_view(u64 view_id);
    void view_discarded(u64 view_id);

    Optional<SessionTabId> session_tab_id_for_view(u64 view_id) const;
    Optional<u64> view_id_for_session_tab(SessionTabId tab_id) const;

    // HubClientEndpoint callback (wire from RuneBrowser::view_session_history_changed).
    void view_session_history_changed(u64 view_id, WebView::SessionHistorySnapshot history, URL::URL url);

    Optional<WebView::SessionHistorySnapshot> load_tab_history(SessionTabId tab_id, WebView::IsPrivate is_private = WebView::IsPrivate::No);
    Optional<WebView::SessionHistorySnapshot> capture_view_history_snapshot(u64 view_id) const;

    void active_tab_changed(u64 view_id);
    void active_tab_changed_by_session_id(SessionTabId tab_id, WebView::IsPrivate is_private = WebView::IsPrivate::No);

    ErrorOr<void> tab_closed(u64 view_id, SessionStore::KeepForReopening keep_for_reopening = SessionStore::KeepForReopening::Yes);
    void tab_detached(u64 view_id);
    void tab_moved(u64 view_id, SessionWindowId new_window_id, i64 ordinal);
    void tab_order_changed(SessionWindowId window_id, Vector<u64> const& ordered_view_ids);
    void tab_order_changed_by_session_ids(SessionWindowId window_id, Vector<SessionTabId> ordered_tabs);
    ErrorOr<void> tab_pinned_changed(u64 view_id, bool pinned);

    ErrorOr<Optional<SessionTabId>> tab_tree_parent(SessionTabId tab_id, WebView::IsPrivate is_private = WebView::IsPrivate::No);
    ErrorOr<Optional<u64>> tab_tree_parent_view(u64 view_id);
    ErrorOr<void> set_tab_tree_parent(SessionTabId tab_id, Optional<SessionTabId> parent_tab_id, WebView::IsPrivate is_private = WebView::IsPrivate::No);
    ErrorOr<void> set_tab_tree_parent_view(u64 view_id, Optional<u64> parent_view_id);

    // --- Recently closed & reopen ---

    static Optional<SessionStore::ReopenedTab> make_reopened_tab(ClosedSessionUnit const& unit, ClosedSessionTab const& tab);

    bool has_closed_units(WebView::IsPrivate is_private = WebView::IsPrivate::No) const;
    Vector<RecentlyClosedSessionUnit> recently_closed_units(size_t limit, WebView::IsPrivate is_private = WebView::IsPrivate::No) const;
    ErrorOr<Optional<ClosedSessionUnit>> take_most_recently_closed(WebView::IsPrivate is_private = WebView::IsPrivate::No);
    ErrorOr<Optional<ClosedSessionUnit>> take_closed_unit(SessionWindowId unit_id, WebView::IsPrivate is_private = WebView::IsPrivate::No);
    Vector<SavedWindowSummary> closed_windows() const;
    Optional<SessionWindowId> most_recently_closed_window_id() const;
    ErrorOr<Optional<RestoredSessionWindow>> reopen_closed_window(SessionWindowId window_id);
    ErrorOr<void> forget_closed_window(SessionWindowId window_id);
    ErrorOr<void> remove_entries_accessed_since(UnixDateTime since);

    // --- Shutdown, signals & private reset ---

    void flush_dirty_state();
    void application_quitting();
    void application_quit_aborted();
    // HubClientEndpoint callback (wire from RuneBrowser::app_quit_for_signal).
    void app_quit_for_signal();
    void quit_for_signal();
    // Call only on normal exit (never on crash / Hub disconnect) to record clean exit in Sessions.db.
    void finish_clean_shutdown(bool restarting = false);
    bool is_clean_shutdown_finished() const { return m_clean_shutdown_finished; }
    void reset_private_session();

    SessionStore& store(WebView::IsPrivate is_private = WebView::IsPrivate::No);
    SessionStore const* store_if_present(WebView::IsPrivate is_private = WebView::IsPrivate::No) const;

private:
    struct TrackedWindow {
        WebView::IsPrivate is_private { WebView::IsPrivate::No };
        bool is_popup { false };
    };

    struct TrackedView {
        bool discarded { false };
        SessionTabId tab_id { 0 };
        SessionWindowId window_id { 0 };
        WebView::IsPrivate is_private { WebView::IsPrivate::No };
    };

    struct PendingStartup {
        ByteString data_directory;
        StartupOptions options;
        PreflightReport report;
    };

    static bool is_agent_window_env_set();
    static PreflightReport inspect_database_read_only(ByteString const& data_directory, SessionLaunchPolicy configured_policy, StartupOptions const& options);

    void apply_settings_json(StringView settings_json);
    void ensure_regular_store();
    void wire_store_callbacks();
    void install_signal_handlers();
    void unregister_signal_handlers();
    void notify_closed_units_changed(WebView::IsPrivate is_private);
    void detach_views_for_window(SessionWindowId window_id, Vector<u64> const& extra_view_ids);
    bool has_open_private_windows() const;

    HubServerEndpoint::Proxy& m_hub;
    RefPtr<Database::Database> m_session_database;
    Optional<Database::StatementID> m_retained_ids;
    OwnPtr<SessionStore> m_session_store;
    OwnPtr<SessionStore> m_private_session_store;
    Optional<ByteString> m_deferred_session_directory;
    Optional<PendingStartup> m_pending_startup;
    PreflightReport m_last_preflight {};

    bool m_restore_previous_session { true };
    URL::URL m_new_tab_page_url;
    Optional<SessionWindowGeometry> m_saved_window_geometry;

    HashMap<SessionWindowId, TrackedWindow> m_windows;
    HashMap<u64, TrackedView> m_view_to_tab;
    HashMap<SessionTabId, u64> m_regular_tab_to_view;
    HashMap<SessionTabId, u64> m_private_tab_to_view;

    Vector<int> m_signal_handlers;
    bool m_quit_is_finishing { false };
    bool m_clean_shutdown_finished { false };
};

}
