/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <AK/LexicalPath.h>
#include <AK/Random.h>
#include <AK/String.h>
#include <LibCore/ArgsParser.h>
#include <LibCore/EventLoop.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/SessionHistory.h>
#include <LibWebView/Utilities.h>
#include <stdlib.h>

namespace {

class TestApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(TestApplication)

public:
    explicit TestApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions& web_content_options) override
    {
        browser_options.headless_mode.clear();
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
        web_content_options.is_test_mode = WebView::IsTestMode::Yes;
    }
};

}

static void test_crash_overlay(bool bidi_reload_only)
{
    Test::HeadlessTestEnvironment environment { "TestCrashOverlay"sv };
    auto const& test_directory = environment.directory();

    VERIFY(setenv("XDG_DATA_HOME", test_directory.characters(), 1) == 0);

    auto app = TRY_OR_FAIL(environment.create_application<TestApplication>());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(theme, { 1000, 700 });
    size_t loads_finished = 0;
    view->on_load_finish = [&](auto const&) { ++loads_finished; };
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 1; });

    auto evaluate = [&](StringView source) {
        Optional<JsonValue> result;
        view->on_request_alert = [&](Utf16String const& value) {
            result = MUST(JsonValue::from_string(value.to_utf8()));
            view->alert_closed();
        };
        view->run_javascript(MUST(String::formatted("alert(JSON.stringify(({}) ?? null))", source)));
        Core::EventLoop::current().spin_until([&] { return result.has_value(); });
        view->on_request_alert = nullptr;
        return result.release_value();
    };
    auto first_url = URL::Parser::basic_parse("data:text/html,<title>First</title>first-page"sv).release_value();
    auto failed_url = URL::Parser::basic_parse("data:text/html,<title>Failed page</title>original-page-content"sv).release_value();
    view->load_from_browser_ui(first_url);
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 2; });
    view->load_from_browser_ui(failed_url);
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 3; });
    auto history_step = view->traversable().session_history().current_step();

    auto crash_and_wait_for_screen = [&] {
        view->debug_request("crash-current-page"sv);
        Core::EventLoop::current().spin_until([&] { return view->crash_overlay_active(); });
        VERIFY(view->url() == failed_url);
        VERIFY(view->title() == "Failed page"_utf16);
        VERIFY(view->traversable().session_history().current_step() == history_step);
        VERIFY(view->traversable().session_history().current_entry().url == failed_url);
        VERIFY(view->crash_overlay_failed_url() == failed_url.serialize());
    };

    auto const& session_history = view->traversable().session_history();
    auto crash_and_load = [&](auto load) {
        Core::EventLoop::current().spin_until([&] { return !view->crash_overlay_active(); });
        view->debug_request("crash-current-page"sv);
        Core::EventLoop::current().spin_until([&] { return view->crash_overlay_active(); });
        auto loads_before = loads_finished;
        load();
        Core::EventLoop::current().spin_until([&] { return loads_finished > loads_before; });
    };

    auto check_bidi_reload = [&] {
        // A BiDi reload recovers the active document with its command's navigation ID, and dismisses the crash screen
        // once the replacement document paints.
        auto document_before_crash = view->traversable().active_document().id();
        // NB: The callback is cleared below before its captured state leaves scope.
        IGNORE_USE_IN_ESCAPING_LAMBDA bool recovered_document_painted = false;
        view->on_ready_to_paint = [view = view->make_weak_ptr(), document_before_crash, &recovered_document_painted] {
            if (view && view->traversable().active_document().id() != document_before_crash)
                recovered_document_painted = true;
        };
        auto navigation_id = Utf16String::from_utf8(generate_random_uuid());
        crash_and_load([view = view.ptr(), navigation_id] { view->reload_for_webdriver_bidi(WebView::BypassCache::No, navigation_id); });
        Core::EventLoop::current().spin_until([&] { return recovered_document_painted; });
        VERIFY(!view->crash_overlay_active());
        view->on_ready_to_paint = nullptr;
    };

    if (bidi_reload_only) {
        check_bidi_reload();
        VERIFY(view->url() == failed_url);
        VERIFY(evaluate("document.body.textContent === 'original-page-content'"sv).as_bool());
        VERIFY(session_history.used_step_count() == 2);
        outln("PASS: BiDi reload recovers the crash overlay");
        return;
    }

    crash_and_wait_for_screen();
    view->reload();
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 4; });
    VERIFY(evaluate("document.body.textContent === 'original-page-content'"sv).as_bool());
    VERIFY(evaluate("typeof ladybird === 'undefined'"sv).as_bool());
    VERIFY(view->traversable().session_history().current_step() == history_step);

    // Back from the crash screen must traverse the original history, without an
    // extra crash-document entry or losing the original forward destination.
    Core::EventLoop::current().spin_until([&] { return !view->crash_overlay_active(); });
    crash_and_wait_for_screen();
    view->traverse_the_history_by_delta(-1);
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 5; });
    VERIFY(view->url() == first_url);
    VERIFY(evaluate("document.body.textContent === 'first-page'"sv).as_bool());
    view->traverse_the_history_by_delta(1);
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 6; });
    VERIFY(view->url() == failed_url);
    VERIFY(evaluate("document.body.textContent === 'original-page-content'"sv).as_bool());

    // A load from the browser's UI navigates the tab whose document was lost as it would the document: to its URL, it
    // replaces its entry, to another it pushes one, and to a fragment of its URL it loads the URL again.
    crash_and_load([&] { view->load_from_browser_ui(failed_url); });
    VERIFY(session_history.current_step() == history_step);
    VERIFY(session_history.used_step_count() == 2);
    VERIFY(evaluate("document.body.textContent === 'original-page-content'"sv).as_bool());

    crash_and_load([&] { view->load_from_browser_ui(first_url); });
    VERIFY(session_history.used_step_count() == 3);
    VERIFY(evaluate("document.body.textContent === 'first-page'"sv).as_bool());

    auto first_url_with_fragment = first_url;
    first_url_with_fragment.set_fragment("fragment"sv);
    crash_and_load([&] { view->load_from_browser_ui(first_url_with_fragment); });
    VERIFY(session_history.used_step_count() == 4);
    VERIFY(view->url() == first_url_with_fragment);
    VERIFY(evaluate("document.body.textContent === 'first-page'"sv).as_bool());

    crash_and_load([&] { view->load_html("<title>HTML</title>loaded-html"sv); });
    VERIFY(session_history.used_step_count() == 5);
    VERIFY(evaluate("document.body.textContent === 'loaded-html'"sv).as_bool());

    check_bidi_reload();
    VERIFY(evaluate("document.body.textContent === 'loaded-html'"sv).as_bool());
    VERIFY(session_history.used_step_count() == 5);
    outln("PASS: native crash overlay state, reload and history");
}

TEST_CASE(crash_overlay)
{
    test_crash_overlay(false);
}

TEST_CASE(bidi_crash_recovery)
{
    test_crash_overlay(true);
}

TEST_CASE(uncommitted_initial_navigation_preserves_session_url)
{
    Test::HeadlessTestEnvironment environment { "TestCrashOverlayUncommitted"sv };
    auto const& test_directory = environment.directory();

    VERIFY(setenv("XDG_DATA_HOME", test_directory.characters(), 1) == 0);

    auto app = TRY_OR_FAIL(environment.create_application<TestApplication>());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));

    size_t held_requests = 0;
    Test::PageServer server([&](StringView) -> Test::PageResponse {
        ++held_requests;
        return { .hold = true };
    });

    auto pending_url = server.url("127.0.0.1"sv, "/pending"sv);
    auto crashed_url = server.url("127.0.0.1"sv, "/crashed"sv);

    // 1. In-flight and stopped initial navigation preserves URL in displayed_url and session_history_snapshot.
    {
        auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
        Core::EventLoop::current().spin_until([&] { return !view->is_loading(); });

        view->set_reports_session_history(true);
        view->load_from_browser_ui(pending_url);
        Core::EventLoop::current().spin_until([&] { return held_requests >= 1; });

        EXPECT_EQ(view->url(), URL::about_blank());
        EXPECT_EQ(view->displayed_url(), pending_url);
        auto in_flight_snapshot = view->session_history_snapshot();
        EXPECT_EQ(in_flight_snapshot.entries.size(), 1uz);
        EXPECT_EQ(in_flight_snapshot.entries[0].url, pending_url);
        TRY_OR_FAIL(WebView::validate_snapshot_is_restorable(in_flight_snapshot.entries, in_flight_snapshot.used_steps, in_flight_snapshot.current_used_step_index));

        view->stop_loading();
        Core::EventLoop::current().spin_until([&] { return !view->is_loading(); });

        EXPECT_EQ(view->url(), URL::about_blank());
        EXPECT_EQ(view->displayed_url(), pending_url);
        auto stopped_snapshot = view->session_history_snapshot();
        EXPECT_EQ(stopped_snapshot.entries.size(), 1uz);
        EXPECT_EQ(stopped_snapshot.entries[0].url, pending_url);
        TRY_OR_FAIL(WebView::validate_snapshot_is_restorable(stopped_snapshot.entries, stopped_snapshot.used_steps, stopped_snapshot.current_used_step_index));

        view->debug_request("crash-current-page"sv);
        Core::EventLoop::current().spin_until([&] { return view->crash_overlay_active(); });
        EXPECT_EQ(view->displayed_url(), pending_url);
        EXPECT_EQ(view->crash_overlay_failed_url(), pending_url.serialize());
    }

    // 2. Crash before initial commit preserves URL in displayed_url and session_history_snapshot.
    {
        auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
        Core::EventLoop::current().spin_until([&] { return !view->is_loading(); });

        view->set_reports_session_history(true);
        view->load_from_browser_ui(crashed_url);
        Core::EventLoop::current().spin_until([&] { return held_requests >= 2; });

        view->debug_request("crash-current-page"sv);
        Core::EventLoop::current().spin_until([&] { return view->crash_overlay_active(); });

        EXPECT_EQ(view->url(), URL::about_blank());
        EXPECT_EQ(view->displayed_url(), crashed_url);
        EXPECT_EQ(view->crash_overlay_failed_url(), crashed_url.serialize());
        // A replacement process may itself die before Reload, while its document
        // is still about:blank. Keep the original URL and the retry descriptor.
        IGNORE_USE_IN_ESCAPING_LAMBDA bool replacement_crashed = false;
        view->on_crash_overlay_state_change = [&](bool active) { replacement_crashed = active; };
        view->debug_request("crash-current-page"sv);
        Core::EventLoop::current().spin_until([&] { return replacement_crashed; });
        view->on_crash_overlay_state_change = nullptr;
        EXPECT_EQ(view->displayed_url(), crashed_url);
        EXPECT_EQ(view->crash_overlay_failed_url(), crashed_url.serialize());
        auto crashed_snapshot = view->session_history_snapshot();
        EXPECT_EQ(crashed_snapshot.entries.size(), 1uz);
        EXPECT_EQ(crashed_snapshot.entries[0].url, crashed_url);
        TRY_OR_FAIL(WebView::validate_snapshot_is_restorable(crashed_snapshot.entries, crashed_snapshot.used_steps, crashed_snapshot.current_used_step_index));

        view->reload();
        Core::EventLoop::current().spin_until([&] { return held_requests >= 3 || !view->is_loading(); });
        EXPECT_EQ(held_requests, 3uz);
        EXPECT_EQ(view->displayed_url(), crashed_url);
    }
}
