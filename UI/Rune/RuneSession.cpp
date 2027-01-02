/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneSession.h"

#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/NumericLimits.h>
#include <LibCore/EventLoop.h>
#include <LibDatabase/Database.h>
#include <LibDatabase/ResultRow.h>
#include <LibFileSystem/FileSystem.h>
#include <LibURL/InternalURLs.h>
#include <LibURL/Parser.h>
#include <LibWebView/Settings.h>
#include <signal.h>
#include <stdlib.h>

namespace Ladybird {

namespace {

constexpr auto NEW_TAB_PAGE_URL_KEY = "newTabPageURL"sv;
constexpr auto RESTORE_PREVIOUS_SESSION_KEY = "restorePreviousSession"sv;
constexpr auto SESSION_RESTORE_INITIALIZED_KEY = "derpbirdSessionRestoreInitialized"sv;
constexpr auto WINDOW_SETTINGS_KEY = "window"sv;
constexpr auto WINDOW_POSITION_KEY = "position"sv;
constexpr auto WINDOW_X_KEY = "x"sv;
constexpr auto WINDOW_Y_KEY = "y"sv;
constexpr auto WINDOW_SIZE_KEY = "size"sv;
constexpr auto WINDOW_WIDTH_KEY = "width"sv;
constexpr auto WINDOW_HEIGHT_KEY = "height"sv;
constexpr auto WINDOW_MAXIMIZED_KEY = "maximized"sv;

constexpr i64 UNIT_KIND_OPEN_WINDOW = 0;
constexpr i64 UNIT_KIND_CLOSED_WINDOW = 2;

URL::URL resolve_new_tab_preference(URL::URL url)
{
    if (url == URL::about_blank())
        return WebView::Settings::default_new_tab_page_url();
    return url;
}

ErrorOr<bool> table_exists(Database::Database& db, StringView table_name)
{
    auto stmt = TRY(db.prepare_statement("SELECT 1 AS found FROM sqlite_master WHERE type = 'table' AND name = :name LIMIT 1;"sv));
    bool found = false;
    TRY(db.try_execute_bound_statement(
        stmt,
        [&](auto& bind) -> ErrorOr<void> {
            return bind("name"sv, TRY(String::from_utf8(table_name)));
        },
        [&](Database::ResultRow&) -> ErrorOr<void> {
            found = true;
            return {};
        }));
    return found;
}

ErrorOr<bool> column_exists(Database::Database& db, StringView pragma_sql, StringView column_name)
{
    auto stmt = TRY(db.prepare_statement(pragma_sql));
    bool found = false;
    TRY(db.try_execute_bound_statement(
        stmt,
        [](auto&) -> ErrorOr<void> { return {}; },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            auto name = TRY(row.read_text("name"sv, 256));
            if (name == column_name)
                found = true;
            return {};
        }));
    return found;
}

ErrorOr<size_t> query_count(Database::Database& db, StringView sql)
{
    auto stmt = TRY(db.prepare_statement(sql));
    auto count = TRY(db.try_execute_bound_statement_one<i64>(
        stmt,
        [](auto&) -> ErrorOr<void> { return {}; },
        [](Database::ResultRow& row) -> ErrorOr<i64> {
            return row.read_integer<i64>("count"sv);
        }));
    return count > 0 ? static_cast<size_t>(count) : 0uz;
}

}

RuneSession::RuneSession(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
    , m_new_tab_page_url(WebView::Settings::default_new_tab_page_url())
{
}

RuneSession::~RuneSession()
{
    unregister_signal_handlers();
    on_closed_units_changed = nullptr;
    on_quit_for_signal = nullptr;
    if (m_session_store)
        m_session_store->on_closed_units_changed = nullptr;
    if (m_private_session_store)
        m_private_session_store->on_closed_units_changed = nullptr;
    flush_dirty_state();
}

bool RuneSession::is_agent_window_env_set()
{
    auto const* value = getenv("DERPBIRD_AGENT_WINDOW");
    return value != nullptr && value[0] != '\0';
}

void RuneSession::apply_settings_json(StringView settings_json)
{
    auto parsed = JsonValue::from_string(settings_json);
    if (parsed.is_error() || !parsed.value().is_object())
        return;

    auto const& json = parsed.value().as_object();
    m_restore_previous_session = !json.get_bool(SESSION_RESTORE_INITIALIZED_KEY).value_or(false)
        || json.get_bool(RESTORE_PREVIOUS_SESSION_KEY).value_or(true);

    if (auto url_text = json.get_string(NEW_TAB_PAGE_URL_KEY); url_text.has_value()) {
        if (auto parsed_url = URL::Parser::basic_parse(*url_text); parsed_url.has_value())
            m_new_tab_page_url = resolve_new_tab_preference(parsed_url.release_value());
    }

    if (auto window_obj = json.get_object(WINDOW_SETTINGS_KEY); window_obj.has_value()) {
        SessionWindowGeometry geometry {};
        bool has_size = false;
        if (auto pos = window_obj->get_object(WINDOW_POSITION_KEY); pos.has_value()) {
            geometry.x = pos->get_i32(WINDOW_X_KEY).value_or(0);
            geometry.y = pos->get_i32(WINDOW_Y_KEY).value_or(0);
        }
        if (auto size = window_obj->get_object(WINDOW_SIZE_KEY); size.has_value()) {
            auto w = size->get_i32(WINDOW_WIDTH_KEY).value_or(0);
            auto h = size->get_i32(WINDOW_HEIGHT_KEY).value_or(0);
            if (w > 0 && h > 0) {
                geometry.width = w;
                geometry.height = h;
                has_size = true;
            }
        }
        geometry.maximized = window_obj->get_bool(WINDOW_MAXIMIZED_KEY).value_or(false);
        if (has_size)
            m_saved_window_geometry = geometry;
        else
            m_saved_window_geometry.clear();
    }
}

void RuneSession::settings_changed(StringView settings_json, u64)
{
    apply_settings_json(settings_json);
}

SessionLaunchPolicy RuneSession::launch_restore_policy() const
{
    // Mirror Application::launch_restore_policy(): without the setting, only pinned tabs come back.
    if (m_restore_previous_session)
        return SessionLaunchPolicy::Everything;
    return SessionLaunchPolicy::PinnedOnly;
}

RuneSession::PreflightReport RuneSession::inspect_database_read_only(
    ByteString const& data_directory,
    SessionLaunchPolicy configured_policy,
    StartupOptions const& options)
{
    PreflightReport report {};
    report.status = PreflightStatus::Ready;
    report.effective_policy = configured_policy;

    auto db_path = LexicalPath::join(data_directory, "Sessions.db"sv).string();
    if (!FileSystem::exists(db_path))
        return report;

    auto inspect_result = [&]() -> ErrorOr<void> {
        auto database = TRY(Database::Database::create(
            data_directory,
            "Sessions"sv,
            { .foreign_keys = Database::Database::ForeignKeys::Yes }));

        auto migration_outcome = TRY(SessionStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
        if (migration_outcome != Database::MigrationOutcome::Success) {
            report.status = PreflightStatus::DatabaseTooNew;
            report.reason = "Sessions database was created by a newer Ladybird version"_string;
            return {};
        }

        if (TRY(table_exists(database, "SessionLifecycle"sv))) {
            bool has_restart = TRY(column_exists(database, "PRAGMA table_info(SessionLifecycle);"sv, "restart"sv));
            auto sql = has_restart
                ? "SELECT clean_exit, consecutive_unclean_exits, restart FROM SessionLifecycle WHERE id = 1;"sv
                : "SELECT clean_exit, consecutive_unclean_exits FROM SessionLifecycle WHERE id = 1;"sv;
            auto stmt = TRY(database->prepare_statement(sql));
            TRY(database->try_execute_bound_statement(
                stmt,
                [](auto&) -> ErrorOr<void> { return {}; },
                [&](Database::ResultRow& row) -> ErrorOr<void> {
                    auto clean_exit = TRY(row.read_integer<i64>("clean_exit"sv)) != 0;
                    auto prev_unclean = TRY(row.read_integer<i64>("consecutive_unclean_exits"sv));
                    auto restart = has_restart && TRY(row.read_integer<i64>("restart"sv)) != 0;
                    report.follows_restart = restart;
                    report.previous_unclean_exits = clean_exit
                        ? 0u
                        : static_cast<u32>(clamp(prev_unclean + 1, i64 { 0 }, i64 { NumericLimits<u32>::max() }));
                    return {};
                }));
        }

        report.effective_policy = report.follows_restart ? SessionLaunchPolicy::Everything : configured_policy;

        if (!TRY(table_exists(database, "Sessions"sv)) || !TRY(table_exists(database, "SessionTabs"sv)))
            return {};

        bool has_derpbird_windows = TRY(table_exists(database, "DerpBirdWindows"sv));
        bool has_pinned_column = TRY(column_exists(database, "PRAGMA table_info(SessionTabs);"sv, "pinned"sv));
        bool has_restore_at_launch = TRY(column_exists(database, "PRAGMA table_info(Sessions);"sv, "restore_at_launch"sv));

        if (has_derpbird_windows) {
            report.named_window_count = TRY(query_count(
                database,
                "SELECT COUNT(*) AS count FROM DerpBirdWindows WHERE name IS NOT NULL;"sv));
        }

        auto open_window_sql = has_derpbird_windows
            ? ByteString::formatted(
                "SELECT COUNT(*) AS count FROM Sessions s WHERE s.kind = {} "
                "AND (EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id) "
                "OR EXISTS(SELECT 1 FROM DerpBirdWindows w WHERE w.session_id = s.id AND w.name IS NOT NULL));",
                UNIT_KIND_OPEN_WINDOW)
            : ByteString::formatted(
                "SELECT COUNT(*) AS count FROM Sessions s WHERE s.kind = {} "
                "AND EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id);",
                UNIT_KIND_OPEN_WINDOW);
        report.open_window_count = TRY(query_count(database, open_window_sql));

        if (report.effective_policy == SessionLaunchPolicy::None) {
            report.expected_launch_window_count = 0;
        } else if (report.effective_policy == SessionLaunchPolicy::Everything) {
            if (report.open_window_count > 0) {
                report.expected_launch_window_count = report.open_window_count;
            } else if (has_restore_at_launch) {
                auto restore_sql = has_derpbird_windows
                    ? ByteString::formatted(
                        "SELECT COUNT(*) AS count FROM ("
                        "SELECT s.id FROM Sessions s WHERE s.kind = {} AND s.restore_at_launch != 0 "
                        "AND (EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id) "
                        "OR EXISTS(SELECT 1 FROM DerpBirdWindows w WHERE w.session_id = s.id AND w.name IS NOT NULL)) "
                        "ORDER BY s.close_sequence DESC, s.id DESC LIMIT 1);",
                        UNIT_KIND_CLOSED_WINDOW)
                    : ByteString::formatted(
                        "SELECT COUNT(*) AS count FROM ("
                        "SELECT s.id FROM Sessions s WHERE s.kind = {} AND s.restore_at_launch != 0 "
                        "AND EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id) "
                        "ORDER BY s.close_sequence DESC, s.id DESC LIMIT 1);",
                        UNIT_KIND_CLOSED_WINDOW);
                report.expected_launch_window_count = TRY(query_count(database, restore_sql));
            }
        } else if (report.effective_policy == SessionLaunchPolicy::PinnedOnly && has_pinned_column) {
            if (report.open_window_count > 0) {
                auto pinned_sql = ByteString::formatted(
                    "SELECT COUNT(*) AS count FROM Sessions s WHERE s.kind = {} "
                    "AND EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id AND t.pinned != 0);",
                    UNIT_KIND_OPEN_WINDOW);
                report.expected_launch_window_count = TRY(query_count(database, pinned_sql));
            } else if (has_restore_at_launch) {
                auto pinned_restore_sql = ByteString::formatted(
                    "SELECT COUNT(*) AS count FROM ("
                    "SELECT s.id FROM Sessions s WHERE s.kind = {} AND s.restore_at_launch != 0 "
                    "AND EXISTS(SELECT 1 FROM SessionTabs t WHERE t.session_id = s.id AND t.pinned != 0) "
                    "ORDER BY s.close_sequence DESC, s.id DESC LIMIT 1);",
                    UNIT_KIND_CLOSED_WINDOW);
                report.expected_launch_window_count = TRY(query_count(database, pinned_restore_sql));
            }
        }

        if (!options.supports_multiple_windows
            && (report.open_window_count > 1 || report.expected_launch_window_count > 1)) {
            report.status = PreflightStatus::MultipleWindowsUnsupported;
            report.reason = "Persistent Sessions database has multiple open windows, which this single-window runner does not support"_string;
        }
        return {};
    }();

    if (inspect_result.is_error()) {
        report.status = PreflightStatus::Error;
        report.reason = String::from_utf8_with_replacement_character(
            inspect_result.error().string_literal(),
            String::WithBOMHandling::No);
    }
    return report;
}

RuneSession::PreflightReport RuneSession::preflight(Hub::InitialState const& state, StartupOptions const& options)
{
    apply_settings_json(state.settings_json);

    m_pending_startup.clear();
    m_deferred_session_directory.clear();

    bool is_private = options.is_private || state.new_window == WebView::NewWindow::Private;
    bool is_agent = options.is_agent_window || is_agent_window_env_set();

    // Mirror Application::create_session_store(): an agent window defers persistent store creation
    // so it never touches Sessions.db unless a regular window is opened later.
    if (state.persists_sessions && !state.profile_is_temporary && !is_private && is_agent) {
        m_deferred_session_directory = state.data_directory;
        PreflightReport report {};
        report.status = PreflightStatus::NonPersistent;
        report.effective_policy = launch_restore_policy();
        report.reason = "Agent window does not persist sessions"_string;
        m_last_preflight = report;
        m_pending_startup = PendingStartup {
            .data_directory = state.data_directory,
            .options = options,
            .report = report,
        };
        return report;
    }

    if (!state.persists_sessions || state.profile_is_temporary || is_private || state.data_directory.is_empty()) {
        PreflightReport report {};
        report.status = PreflightStatus::NonPersistent;
        report.effective_policy = launch_restore_policy();
        if (is_private)
            report.reason = "Private window does not persist sessions"_string;
        else if (state.profile_is_temporary)
            report.reason = "Temporary profile does not persist sessions"_string;
        else if (!state.persists_sessions)
            report.reason = "Session persistence is disabled by Hub"_string;
        m_last_preflight = report;
        m_pending_startup = PendingStartup {
            .data_directory = state.data_directory,
            .options = options,
            .report = report,
        };
        return report;
    }

    if (options.supports_multiple_windows && !options.abort_on_unsupported) {
        PreflightReport report {};
        report.status = PreflightStatus::Ready;
        report.effective_policy = launch_restore_policy();
        m_last_preflight = report;
        m_pending_startup = PendingStartup {
            .data_directory = state.data_directory,
            .options = options,
            .report = report,
        };
        return report;
    }

    auto report = inspect_database_read_only(state.data_directory, launch_restore_policy(), options);
    m_last_preflight = report;
    m_pending_startup = PendingStartup {
        .data_directory = state.data_directory,
        .options = options,
        .report = report,
    };
    return report;
}

void RuneSession::abort_persistent_startup()
{
    m_pending_startup.clear();
    m_deferred_session_directory.clear();
    unregister_signal_handlers();
    if (!m_session_store) {
        m_session_store = SessionStore::create();
        wire_store_callbacks();
    }
}

ErrorOr<RuneSession::StartupResult> RuneSession::commit_startup()
{
    if (!m_pending_startup.has_value())
        return Error::from_string_literal("preflight() must be called before commit_startup()");

    auto pending = m_pending_startup.release_value();
    StartupResult result {
        .preflight = pending.report,
        .persistent = false,
        .aborted = false,
    };

    if (pending.report.is_unsupported()) {
        if (pending.options.abort_on_unsupported) {
            abort_persistent_startup();
            result.aborted = true;
            return result;
        }
        if (pending.report.reason.has_value())
            dbgln("Sessions will not be persisted this session: {}", *pending.report.reason);
        m_session_store = SessionStore::create();
        wire_store_callbacks();
        return result;
    }

    if (pending.report.status != PreflightStatus::Ready) {
        if (pending.report.status == PreflightStatus::Error && pending.report.reason.has_value())
            dbgln("Sessions will not be persisted this session: {}", *pending.report.reason);
        m_session_store = SessionStore::create();
        wire_store_callbacks();
        return result;
    }

    auto created = [&]() -> ErrorOr<NonnullOwnPtr<SessionStore>> {
        auto session_database = TRY(Database::Database::create(
            pending.data_directory,
            "Sessions"sv,
            { .foreign_keys = Database::Database::ForeignKeys::Yes }));
        if (TRY(SessionStore::migrate_schema(session_database)) != Database::MigrationOutcome::Success) {
            result.preflight.status = PreflightStatus::DatabaseTooNew;
            result.preflight.reason = "Sessions database was created by a newer Ladybird version"_string;
            return Error::from_string_literal("Sessions database was created by a newer Ladybird version");
        }
        auto sessions = TRY(SessionStore::create(session_database, launch_restore_policy()));
        m_session_database = session_database;
        m_retained_ids.clear();
        return sessions;
    }();

    if (created.is_error()) {
        dbgln("Sessions will not be persisted this session: {}", created.error());
        m_session_store = SessionStore::create();
        wire_store_callbacks();
        if (result.preflight.status != PreflightStatus::DatabaseTooNew) {
            result.preflight.status = PreflightStatus::Error;
            result.preflight.reason = String::from_utf8_with_replacement_character(
                created.error().string_literal(),
                String::WithBOMHandling::No);
        }
        m_last_preflight = result.preflight;
        return result;
    }

    m_session_store = created.release_value();
    m_clean_shutdown_finished = false;
    result.preflight.follows_restart = m_session_store->follows_restart();
    result.preflight.previous_unclean_exits = m_session_store->consecutive_unclean_exits();
    m_last_preflight = result.preflight;
    wire_store_callbacks();
    if (pending.options.install_signal_handlers && m_session_store->is_persistent())
        install_signal_handlers();

    result.persistent = m_session_store->is_persistent();
    return result;
}

ErrorOr<RuneSession::StartupResult> RuneSession::start(Hub::InitialState const& state, StartupOptions const& options)
{
    (void)preflight(state, options);
    return commit_startup();
}

ErrorOr<RuneSession::StartupResult> RuneSession::activate_deferred_persistent_store(bool supports_multiple_windows)
{
    if (!m_deferred_session_directory.has_value()) {
        return StartupResult {
            .preflight = m_last_preflight,
            .persistent = is_persistent(),
            .aborted = false,
        };
    }

    auto directory = m_deferred_session_directory.release_value();
    StartupOptions options {
        .supports_multiple_windows = supports_multiple_windows,
        .is_agent_window = false,
        .is_private = false,
        .install_signal_handlers = true,
        .abort_on_unsupported = false,
    };
    PreflightReport report {};
    if (supports_multiple_windows) {
        report.status = PreflightStatus::Ready;
        report.effective_policy = launch_restore_policy();
    } else {
        report = inspect_database_read_only(directory, launch_restore_policy(), options);
    }
    m_last_preflight = report;
    m_pending_startup = PendingStartup {
        .data_directory = move(directory),
        .options = options,
        .report = report,
    };
    return commit_startup();
}

void RuneSession::ensure_regular_store()
{
    if (!m_session_store) {
        m_session_store = SessionStore::create();
        wire_store_callbacks();
    }
}

void RuneSession::wire_store_callbacks()
{
    if (m_session_store) {
        m_session_store->on_closed_units_changed = [this] {
            if (on_closed_units_changed)
                on_closed_units_changed();
        };
    }
    if (m_private_session_store) {
        m_private_session_store->on_closed_units_changed = [this] {
            if (on_closed_units_changed)
                on_closed_units_changed();
        };
    }
}

void RuneSession::install_signal_handlers()
{
    unregister_signal_handlers();
#if !defined(AK_OS_WINDOWS)
    for (auto signal_number : { SIGINT, SIGTERM }) {
        m_signal_handlers.append(Core::EventLoop::register_signal(signal_number, [this](int) {
            quit_for_signal();
        }));
    }
#endif
}

void RuneSession::unregister_signal_handlers()
{
#if !defined(AK_OS_WINDOWS)
    for (auto handler : m_signal_handlers)
        Core::EventLoop::unregister_signal(handler);
#endif
    m_signal_handlers.clear();
}

SessionStore& RuneSession::store(WebView::IsPrivate is_private)
{
    if (is_private == WebView::IsPrivate::No) {
        ensure_regular_store();
        return *m_session_store;
    }
    if (!m_private_session_store) {
        m_private_session_store = SessionStore::create();
        wire_store_callbacks();
    }
    return *m_private_session_store;
}

SessionStore const* RuneSession::store_if_present(WebView::IsPrivate is_private) const
{
    if (is_private == WebView::IsPrivate::No)
        return m_session_store.ptr();
    return m_private_session_store.ptr();
}

bool RuneSession::is_persistent() const
{
    return m_session_store && m_session_store->is_persistent();
}

bool RuneSession::has_pending_launch_plan() const
{
    return m_session_store && m_session_store->has_pending_launch_plan();
}

size_t RuneSession::pending_launch_plan_window_count() const
{
    if (!m_session_store || !m_session_store->has_pending_launch_plan())
        return 0;
    size_t count = 0;
    for (auto const& summary : m_session_store->closed_windows()) {
        if (summary.from_launch_plan)
            ++count;
    }
    return count;
}

Vector<RestoredSessionWindow> RuneSession::take_raw_launch_plan()
{
    if (!m_session_store)
        return {};
    return m_session_store->take_launch_plan();
}

Vector<RestoredSessionWindow> RuneSession::consume_launch_plan()
{
    auto& regular = store(WebView::IsPrivate::No);
    auto plan = regular.take_launch_plan();
    if (plan.is_empty() && m_restore_previous_session) {
        auto resumed = regular.resume_last_window();
        if (resumed.is_error())
            dbgln("Unable to resume the last browser window: {}", resumed.error());
        else if (resumed.value().has_value())
            plan.append(resumed.value().release_value());
    }
    return plan;
}

ErrorOr<Optional<RestoredSessionWindow>> RuneSession::consume_single_window_launch_plan()
{
    auto count = pending_launch_plan_window_count();
    if (count > 1)
        return Error::from_string_literal("Launch plan contains multiple windows, unsupported by single-window caller");

    auto plan = consume_launch_plan();
    if (plan.is_empty())
        return Optional<RestoredSessionWindow> {};
    if (plan.size() > 1)
        return Error::from_string_literal("Launch plan contains multiple windows, unsupported by single-window caller");
    return Optional<RestoredSessionWindow> { move(plan[0]) };
}

Optional<RestoredSessionWindow> RuneSession::take_named_window_from_launch_plan(StringView name)
{
    auto normalized = SessionStore::normalize_window_name(name);
    if (!normalized.has_value())
        return {};
    return store(WebView::IsPrivate::No).take_named_window_from_launch_plan(*normalized);
}

ErrorOr<Optional<RestoredSessionWindow>> RuneSession::resume_last_window()
{
    return store(WebView::IsPrivate::No).resume_last_window();
}

u32 RuneSession::consecutive_unclean_exits() const
{
    return m_session_store ? m_session_store->consecutive_unclean_exits() : 0u;
}

bool RuneSession::follows_restart() const
{
    return m_session_store && m_session_store->follows_restart();
}

Vector<RecentlyClosedSessionUnit> RuneSession::startup_recovery_units() const
{
    if (!m_session_store || m_session_store->consecutive_unclean_exits() == 0)
        return {};
    Vector<RecentlyClosedSessionUnit> units;
    for (auto const& unit : m_session_store->recently_closed_units(NumericLimits<size_t>::max())) {
        if (unit.from_startup_recovery)
            units.append(unit);
    }
    return units;
}

ErrorOr<Optional<SessionWindowId>> RuneSession::register_window(WindowRegistration const& registration)
{
    // Mirror BrowserWindow::register_window_with_session_store(): app and agent windows are never tracked.
    if (registration.is_app || !registration.agent_id.is_empty())
        return Optional<SessionWindowId> {};

    SessionWindowId window_id = 0;
    if (registration.restored_window_id.has_value()) {
        window_id = *registration.restored_window_id;
    } else {
        window_id = TRY(store(registration.is_private).window_opened());
    }

    m_windows.set(window_id, TrackedWindow { .is_private = registration.is_private, .is_popup = registration.is_popup });
    return Optional<SessionWindowId> { window_id };
}

void RuneSession::detach_views_for_window(SessionWindowId window_id, Vector<u64> const& extra_view_ids)
{
    Vector<u64> views_to_clear;
    for (auto const& [view_id, tracked] : m_view_to_tab) {
        if (tracked.window_id == window_id)
            views_to_clear.append(view_id);
    }
    for (auto view_id : extra_view_ids) {
        if (!views_to_clear.contains_slow(view_id))
            views_to_clear.append(view_id);
    }
    for (auto view_id : views_to_clear)
        unbind_view(view_id);
}

bool RuneSession::has_open_private_windows() const
{
    for (auto const& [id, window] : m_windows) {
        (void)id;
        if (window.is_private == WebView::IsPrivate::Yes)
            return true;
    }
    return false;
}

ErrorOr<void> RuneSession::window_closing(SessionWindowId window_id, i64 active_tab_index, Vector<u64> const& view_ids)
{
    auto tracked = m_windows.take(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;

    auto result = store(is_private).window_closing({
        .window_id = window_id,
        .active_tab_index = max(active_tab_index, i64 { 0 }),
        .closed_at = UnixDateTime::now(),
    });

    // Clear view session IDs so late Hub reports cannot hit a reused tab ID.
    detach_views_for_window(window_id, view_ids);
    notify_closed_units_changed(is_private);

    if (is_private == WebView::IsPrivate::Yes && !has_open_private_windows())
        reset_private_session();

    return result;
}

void RuneSession::window_detached(SessionWindowId window_id)
{
    auto tracked = m_windows.take(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;
    store(is_private).window_detached(window_id);
    detach_views_for_window(window_id, {});

    if (is_private == WebView::IsPrivate::Yes && !has_open_private_windows())
        reset_private_session();
}

void RuneSession::window_activated(SessionWindowId window_id)
{
    auto tracked = m_windows.get(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;
    store(is_private).window_activated(window_id);
}

void RuneSession::window_geometry_changed(SessionWindowId window_id, SessionWindowGeometry geometry, bool is_fullscreen)
{
    // Mirror BrowserWindow::report_session_window_geometry(): keep pre-fullscreen normal geometry.
    if (is_fullscreen || geometry.width <= 0 || geometry.height <= 0)
        return;
    auto tracked = m_windows.get(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;
    store(is_private).window_geometry_changed(window_id, geometry);
}

Optional<String> RuneSession::normalize_window_name(StringView name)
{
    return SessionStore::normalize_window_name(name);
}

String RuneSession::wayland_app_id_for_window_name(StringView normalized_name)
{
    return SessionStore::wayland_app_id_for_window_name(normalized_name);
}

Optional<String> RuneSession::window_name(SessionWindowId window_id) const
{
    auto tracked = m_windows.get(window_id);
    if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
        return {};
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->window_name(window_id) : Optional<String> {};
}

ErrorOr<void> RuneSession::set_window_name(SessionWindowId window_id, Optional<String> name)
{
    auto tracked = m_windows.get(window_id);
    if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
        return Error::from_string_literal("Private windows cannot be named");
    return store(WebView::IsPrivate::No).set_window_name(window_id, move(name));
}

Optional<String> RuneSession::window_layout_overrides(SessionWindowId window_id) const
{
    auto tracked = m_windows.get(window_id);
    if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
        return {};
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->window_layout_overrides(window_id) : Optional<String> {};
}

ErrorOr<void> RuneSession::set_window_layout_overrides(SessionWindowId window_id, Optional<String> json)
{
    auto tracked = m_windows.get(window_id);
    if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
        return Error::from_string_literal("Private windows cannot persist layout overrides");
    return store(WebView::IsPrivate::No).set_window_layout_overrides(window_id, move(json));
}

Optional<JsonObject> RuneSession::window_layout_overrides_json(SessionWindowId window_id) const
{
    auto raw = window_layout_overrides(window_id);
    if (!raw.has_value())
        return {};
    auto parsed = JsonValue::from_string(*raw);
    if (parsed.is_error() || !parsed.value().is_object())
        return {};
    return parsed.value().as_object();
}

ErrorOr<void> RuneSession::set_window_layout_overrides_json(SessionWindowId window_id, Optional<JsonObject> const& overrides)
{
    if (!overrides.has_value() || overrides->is_empty())
        return set_window_layout_overrides(window_id, {});
    return set_window_layout_overrides(window_id, overrides->serialized());
}

bool RuneSession::is_primary_window(SessionWindowId window_id) const
{
    auto tracked = m_windows.get(window_id);
    if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
        return false;
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular && regular->is_primary_window(window_id);
}

Optional<SessionWindowId> RuneSession::primary_window_id() const
{
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->primary_window_id() : Optional<SessionWindowId> {};
}

ErrorOr<void> RuneSession::set_primary_window(Optional<SessionWindowId> window_id)
{
    if (window_id.has_value()) {
        auto tracked = m_windows.get(*window_id);
        if (tracked.has_value() && tracked->is_private == WebView::IsPrivate::Yes)
            return Error::from_string_literal("Private windows cannot be set as primary");
    }
    return store(WebView::IsPrivate::No).set_primary_window(window_id);
}

Optional<SessionWindowId> RuneSession::find_window_by_name(StringView name) const
{
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->find_window_by_name(name) : Optional<SessionWindowId> {};
}

ErrorOr<SessionTabId> RuneSession::tab_opened(
    SessionWindowId window_id,
    u64 view_id,
    URL::URL initial_url,
    Optional<i64> insertion_index,
    SessionStore::IsActive is_active,
    Optional<SessionStore::ReopenedTab> reopened)
{
    auto tracked = m_windows.get(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;

    SessionStore::TabOpened opened {
        .window_id = window_id,
        .initial_url = reopened.has_value() ? reopened->active_url : move(initial_url),
        .insertion_index = insertion_index,
        .is_active = is_active,
    };
    auto session_tab_id = TRY(store(is_private).tab_opened(move(opened), move(reopened)));
    bind_restored_tab(window_id, session_tab_id, view_id);
    return session_tab_id;
}

void RuneSession::bind_restored_tab(SessionWindowId window_id, SessionTabId session_tab_id, u64 view_id, ViewState state)
{
    auto tracked = m_windows.get(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;

    if (view_id != 0) {
        // Clear any stale reverse mapping if view_id was previously bound.
        if (auto existing = m_view_to_tab.get(view_id); existing.has_value()) {
            auto& reverse = existing->is_private == WebView::IsPrivate::Yes ? m_private_tab_to_view : m_regular_tab_to_view;
            if (auto mapped = reverse.get(existing->tab_id); mapped.has_value() && *mapped == view_id)
                reverse.remove(existing->tab_id);
        }
        // Enforce a 1-to-1 bijection by clearing any previous view mapped to session_tab_id.
        auto& reverse = is_private == WebView::IsPrivate::Yes ? m_private_tab_to_view : m_regular_tab_to_view;
        if (auto previous_view = reverse.get(session_tab_id); previous_view.has_value() && *previous_view != view_id) {
            if (auto prev_tracked = m_view_to_tab.take(*previous_view); prev_tracked.has_value() && !prev_tracked->discarded)
                m_hub.async_view_set_reports_session_history(*previous_view, false);
        }
        m_view_to_tab.set(view_id, TrackedView { .discarded = state == ViewState::Deferred, .tab_id = session_tab_id, .window_id = window_id, .is_private = is_private });
        reverse.set(session_tab_id, view_id);
        if (state == ViewState::Live)
            m_hub.async_view_set_reports_session_history(view_id, true);
    }
}

// Keep the session tab mapped while the UI still refers to its old ID.
// Hub no longer has a view to receive commands until the tab is restored.
void RuneSession::view_discarded(u64 view_id)
{
    auto it = m_view_to_tab.find(view_id);
    if (it != m_view_to_tab.end())
        it->value.discarded = true;
}

void RuneSession::unbind_view(u64 view_id)
{
    if (view_id == 0)
        return;
    if (auto existing = m_view_to_tab.take(view_id); existing.has_value()) {
        auto& reverse = existing->is_private == WebView::IsPrivate::Yes ? m_private_tab_to_view : m_regular_tab_to_view;
        if (auto mapped = reverse.get(existing->tab_id); mapped.has_value() && *mapped == view_id)
            reverse.remove(existing->tab_id);
        if (!existing->discarded)
            m_hub.async_view_set_reports_session_history(view_id, false);
    }
}

Optional<SessionTabId> RuneSession::session_tab_id_for_view(u64 view_id) const
{
    if (auto tracked = m_view_to_tab.get(view_id); tracked.has_value())
        return tracked->tab_id;
    return {};
}

Optional<u64> RuneSession::view_id_for_session_tab(SessionTabId tab_id) const
{
    if (auto view_id = m_regular_tab_to_view.get(tab_id); view_id.has_value())
        return *view_id;
    if (auto view_id = m_private_tab_to_view.get(tab_id); view_id.has_value())
        return *view_id;
    return {};
}

void RuneSession::view_session_history_changed(u64 view_id, WebView::SessionHistorySnapshot history, URL::URL url)
{
    // Mirror RemoteView::did_change_session_history(): ignore late reports after session_tab_id is cleared.
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return;
    store(tracked->is_private).update_tab_state({
        .tab_id = tracked->tab_id,
        .history = move(history),
        .url = move(url),
    });
}

Optional<WebView::SessionHistorySnapshot> RuneSession::load_tab_history(SessionTabId tab_id, WebView::IsPrivate is_private)
{
    return store(is_private).load_tab_history(tab_id);
}

Optional<WebView::SessionHistorySnapshot> RuneSession::capture_view_history_snapshot(u64 view_id) const
{
    if (view_id == 0)
        return {};
    return m_hub.view_session_history_snapshot(view_id);
}

ErrorOr<RuneSession::RetainedIds> RuneSession::retained_ids()
{
    if (!is_persistent() || !m_session_database)
        return Error::from_string_literal("No persistent sessions");
    // Include saved windows and recently closed tabs, independent of the
    // SessionStore retention limit. A failed read must never prune preferences.
    if (!m_retained_ids.has_value())
        m_retained_ids = TRY(m_session_database->prepare_statement("SELECT 0, id FROM Sessions UNION ALL SELECT 1, id FROM SessionTabs;"sv));
    RetainedIds ids;
    TRY(m_session_database->try_execute_statement(*m_retained_ids, [&](auto id) -> ErrorOr<void> {
        auto key = m_session_database->result_column<i64>(id, 1);
        if (m_session_database->result_column<i64>(id, 0))
            ids.tabs.set(key);
        else
            ids.windows.set(key);
        return {};
    }));
    // A live window can have writes waiting for a retry.
    for (auto const& entry : m_windows) {
        if (entry.value.is_private == WebView::IsPrivate::No)
            ids.windows.set(entry.key);
    }
    for (auto const& entry : m_regular_tab_to_view)
        ids.tabs.set(entry.key);
    return ids;
}

void RuneSession::active_tab_changed(u64 view_id)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return;
    store(tracked->is_private).active_tab_changed(tracked->tab_id);
}

void RuneSession::active_tab_changed_by_session_id(SessionTabId tab_id, WebView::IsPrivate is_private)
{
    store(is_private).active_tab_changed(tab_id);
}

ErrorOr<void> RuneSession::tab_closed(u64 view_id, SessionStore::KeepForReopening keep_for_reopening)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return {};

    auto tab_id = tracked->tab_id;
    auto is_private = tracked->is_private;
    auto result = store(is_private).tab_closed({
        .tab_id = tab_id,
        .closed_at = UnixDateTime::now(),
        .keep_for_reopening = keep_for_reopening,
    });

    // Clear the mapping before any late history report can arrive for a reopened tab reusing tab_id.
    unbind_view(view_id);
    notify_closed_units_changed(is_private);
    return result;
}

void RuneSession::tab_detached(u64 view_id)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return;
    store(tracked->is_private).tab_detached(tracked->tab_id);
    unbind_view(view_id);
}

void RuneSession::tab_moved(u64 view_id, SessionWindowId new_window_id, i64 ordinal)
{
    auto it = m_view_to_tab.find(view_id);
    if (it == m_view_to_tab.end())
        return;
    it->value.window_id = new_window_id;
    store(it->value.is_private).tab_moved({
        .tab_id = it->value.tab_id,
        .new_window_id = new_window_id,
        .ordinal = ordinal,
    });
}

void RuneSession::tab_order_changed(SessionWindowId window_id, Vector<u64> const& ordered_view_ids)
{
    Vector<SessionTabId> ordered_tabs;
    ordered_tabs.ensure_capacity(ordered_view_ids.size());
    for (auto view_id : ordered_view_ids) {
        if (auto tracked = m_view_to_tab.get(view_id); tracked.has_value())
            ordered_tabs.unchecked_append(tracked->tab_id);
    }
    tab_order_changed_by_session_ids(window_id, move(ordered_tabs));
}

void RuneSession::tab_order_changed_by_session_ids(SessionWindowId window_id, Vector<SessionTabId> ordered_tabs)
{
    auto tracked = m_windows.get(window_id);
    auto is_private = tracked.has_value() ? tracked->is_private : WebView::IsPrivate::No;
    store(is_private).tab_order_changed({
        .window_id = window_id,
        .ordered_tabs = move(ordered_tabs),
    });
}

ErrorOr<void> RuneSession::tab_pinned_changed(u64 view_id, bool pinned)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return {};
    return store(tracked->is_private).tab_pinned_changed(tracked->tab_id, pinned);
}

ErrorOr<Optional<SessionTabId>> RuneSession::tab_tree_parent(SessionTabId tab_id, WebView::IsPrivate is_private)
{
    return store(is_private).tab_tree_parent(tab_id);
}

ErrorOr<Optional<u64>> RuneSession::tab_tree_parent_view(u64 view_id)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return Optional<u64> {};
    auto parent_tab = TRY(store(tracked->is_private).tab_tree_parent(tracked->tab_id));
    if (!parent_tab.has_value())
        return Optional<u64> {};
    auto const& reverse = tracked->is_private == WebView::IsPrivate::Yes ? m_private_tab_to_view : m_regular_tab_to_view;
    if (auto parent_view = reverse.get(*parent_tab); parent_view.has_value())
        return Optional<u64> { *parent_view };
    return Optional<u64> {};
}

ErrorOr<void> RuneSession::set_tab_tree_parent(SessionTabId tab_id, Optional<SessionTabId> parent_tab_id, WebView::IsPrivate is_private)
{
    return store(is_private).set_tab_tree_parent(tab_id, parent_tab_id);
}

ErrorOr<void> RuneSession::set_tab_tree_parent_view(u64 view_id, Optional<u64> parent_view_id)
{
    auto tracked = m_view_to_tab.get(view_id);
    if (!tracked.has_value())
        return {};
    Optional<SessionTabId> parent_tab_id;
    if (parent_view_id.has_value() && *parent_view_id != 0) {
        auto parent_tracked = m_view_to_tab.get(*parent_view_id);
        if (!parent_tracked.has_value() || parent_tracked->is_private != tracked->is_private)
            return {};
        parent_tab_id = parent_tracked->tab_id;
    }
    return store(tracked->is_private).set_tab_tree_parent(tracked->tab_id, parent_tab_id);
}

Optional<SessionStore::ReopenedTab> RuneSession::make_reopened_tab(ClosedSessionUnit const& unit, ClosedSessionTab const& tab)
{
    if (!tab.tab_id.has_value())
        return {};
    return SessionStore::ReopenedTab {
        .unit_id = unit.id,
        .tab_id = *tab.tab_id,
        .active_url = tab.active_url,
        .current_used_step_index = tab.current_used_step_index,
    };
}

bool RuneSession::has_closed_units(WebView::IsPrivate is_private) const
{
    auto const* s = store_if_present(is_private);
    return s && s->has_closed_units();
}

Vector<RecentlyClosedSessionUnit> RuneSession::recently_closed_units(size_t limit, WebView::IsPrivate is_private) const
{
    auto const* s = store_if_present(is_private);
    return s ? s->recently_closed_units(limit) : Vector<RecentlyClosedSessionUnit> {};
}

ErrorOr<Optional<ClosedSessionUnit>> RuneSession::take_most_recently_closed(WebView::IsPrivate is_private)
{
    auto unit = TRY(store(is_private).take_most_recently_closed());
    if (unit.has_value())
        notify_closed_units_changed(is_private);
    return unit;
}

ErrorOr<Optional<ClosedSessionUnit>> RuneSession::take_closed_unit(SessionWindowId unit_id, WebView::IsPrivate is_private)
{
    auto unit = TRY(store(is_private).take_closed_unit(unit_id));
    if (unit.has_value())
        notify_closed_units_changed(is_private);
    return unit;
}

Vector<SavedWindowSummary> RuneSession::closed_windows() const
{
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->closed_windows() : Vector<SavedWindowSummary> {};
}

Optional<SessionWindowId> RuneSession::most_recently_closed_window_id() const
{
    auto const* regular = store_if_present(WebView::IsPrivate::No);
    return regular ? regular->most_recently_closed_window_id() : Optional<SessionWindowId> {};
}

ErrorOr<Optional<RestoredSessionWindow>> RuneSession::reopen_closed_window(SessionWindowId window_id)
{
    auto restored = TRY(store(WebView::IsPrivate::No).reopen_closed_window(window_id));
    if (restored.has_value())
        notify_closed_units_changed(WebView::IsPrivate::No);
    return restored;
}

ErrorOr<void> RuneSession::forget_closed_window(SessionWindowId window_id)
{
    TRY(store(WebView::IsPrivate::No).forget_closed_window(window_id));
    notify_closed_units_changed(WebView::IsPrivate::No);
    return {};
}

ErrorOr<void> RuneSession::remove_entries_accessed_since(UnixDateTime since)
{
    ErrorOr<void> first_error;
    for (auto* s : { m_session_store.ptr(), m_private_session_store.ptr() }) {
        if (!s)
            continue;
        if (auto result = s->remove_entries_accessed_since(since); result.is_error() && !first_error.is_error())
            first_error = result.release_error();
    }
    notify_closed_units_changed(WebView::IsPrivate::No);
    return first_error;
}

void RuneSession::notify_closed_units_changed(WebView::IsPrivate is_private)
{
    if (is_private == WebView::IsPrivate::No)
        m_hub.async_closed_tabs_changed();
    if (on_closed_units_changed)
        on_closed_units_changed();
}

void RuneSession::flush_dirty_state()
{
    if (m_session_store)
        m_session_store->flush_dirty_state();
}

void RuneSession::application_quitting()
{
    if (m_session_store)
        m_session_store->application_quitting();
}

void RuneSession::application_quit_aborted()
{
    m_quit_is_finishing = false;
    if (m_session_store)
        m_session_store->application_quit_aborted();
}

void RuneSession::app_quit_for_signal()
{
    quit_for_signal();
}

void RuneSession::quit_for_signal()
{
    if (m_quit_is_finishing)
        return;

    m_quit_is_finishing = true;
    application_quitting();
    if (on_quit_for_signal)
        on_quit_for_signal();
    else
        Core::EventLoop::current().quit(0);
}

void RuneSession::finish_clean_shutdown(bool restarting)
{
    if (m_clean_shutdown_finished)
        return;
    m_clean_shutdown_finished = true;

    unregister_signal_handlers();

    if (!m_session_store)
        return;

    m_session_store->flush_dirty_state();
    auto after_exit = SessionStore::AfterExit::KeepPinnedTabs;
    if (restarting)
        after_exit = SessionStore::AfterExit::Restart;
    else if (m_restore_previous_session)
        after_exit = SessionStore::AfterExit::KeepEverything;
    m_session_store->mark_clean_exit(after_exit);
}

void RuneSession::reset_private_session()
{
    m_hub.async_reset_private_browsing_session();

    Vector<u64> private_views;
    for (auto const& [view_id, tracked] : m_view_to_tab) {
        if (tracked.is_private == WebView::IsPrivate::Yes)
            private_views.append(view_id);
    }
    for (auto view_id : private_views)
        unbind_view(view_id);

    m_private_tab_to_view.clear();
    m_windows.remove_all_matching([](auto, auto const& window) {
        return window.is_private == WebView::IsPrivate::Yes;
    });
    m_private_session_store = nullptr;
}

}
