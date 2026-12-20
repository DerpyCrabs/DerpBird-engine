/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Hub/Application.h>
#include <Hub/ConnectionFromUI.h>
#include <Hub/DerpBird.h>
#include <Hub/HubRustFFI.h>
#include <Hub/Proxies.h>
#include <LibFetch/Fetch/Fetching/EngineFetching.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/ExtensionPlaces.h>
#include <LibWebView/ExtensionTabs.h>
#include <LibWebView/GamepadManager.h>
#include <LibWebView/Settings.h>
#include <LibWebView/TabPerformanceMonitor.h>
#include <LibWebView/WebUI/ApplicationWebUI.h>

namespace Hub {

static ConnectionFromUI* s_the;

ConnectionFromUI::ConnectionFromUI(FFI::Service const& service)
    : m_service(service)
{
    s_the = this;
    Web::Fetch::Fetching::set_basic_authentication_callbacks(
        [](Web::HTML::CrossProcessId id, URL::URL const& url, bool retry, Function<void(Optional<String>)> done) {
            auto* target = WebView::CanonicalTraversable::traversable_containing(id);
            if (!target || !target->view().has_value() || !s_the || s_the->m_http_challenges.size() >= 32) {
                done({});
                return;
            }
            auto& view = *target->view();
            auto& session = view.session();
            if (!session.http_basic_authorization(url).authorization.is_empty()) {
                retry = true;
                session.set_http_basic_authorization(url, {});
            }
            auto challenge = ++s_the->m_next_http_challenge;
            s_the->m_http_challenges.set(challenge, move(done));
            s_the->send<Messages::HubClient::ViewHttpAuthentication>(view.view_id(), challenge, url.origin().serialize(), retry);
        },
        [](Web::HTML::CrossProcessId id, URL::URL const& url, String header, String challenge) {
            auto* target = WebView::CanonicalTraversable::traversable_containing(id);
            if (target && target->view().has_value() && s_the) {
                auto& view = *target->view();
                if (view.session().is_private() == WebView::IsPrivate::No)
                    s_the->send<Messages::HubClient::ViewHttpAuthenticationSucceeded>(view.view_id(), url.origin().serialize(), header);
                view.session().set_http_basic_authorization(url, move(header), move(challenge));
            }
        });
    m_derpbird = make<DerpBird>(*this);

    WebView::ExtensionTabs::set_ui_window_request_handler([this](WebView::WindowRequest const& request) {
        send<Messages::HubClient::WindowRequest>(request);
    });
    WebView::ExtensionPlaces::set_ui_history_search_handler([this](WebView::ExtensionHistorySearch const& search) {
        send<Messages::HubClient::ExtensionHistorySearch>(search);
    });
    WebView::ExtensionPlaces::set_ui_bookmarks_handler([this](u64 request_id) {
        send<Messages::HubClient::ExtensionBookmarksRead>(request_id);
    });
    WebView::ExtensionPlaces::set_ui_sessions_handler([this](u64 request_id, bool restore, Optional<u64> closed_tab_id) {
        send<Messages::HubClient::ExtensionSessionsRequest>(request_id, restore, closed_tab_id);
    });

    // NB: The UI reads the gamepads.
    WebView::GamepadManager::the().set_source(make<GamepadSourceInUI>());
    Application::settings().on_persist = [this](JsonValue const& settings) {
        auto json = settings.serialized();
        FFI::hub_settings_changed(&m_service, json.bytes());
    };
    Application::settings().on_private_host_settings_forgotten = [this] {
        send<Messages::HubClient::PrivateHostSettingsForgotten>();
    };
    WebView::ApplicationWebUI::set_callbacks({
        .on_open = [this](u64 id, String const& host, WebView::IsPrivate is_private) { send<Messages::HubClient::WebUiOpened>(id, host, is_private); },
        .on_message = [this](u64 id, String name, JsonValue data) { send<Messages::HubClient::WebUiMessage>(id, move(name), move(data)); },
        .on_close = [this](u64 id) { send<Messages::HubClient::WebUiClosed>(id); },
    });
    (void)WebView::TabPerformanceMonitor::the();

    auto& browser_process = Application::the().browser_process();
    browser_process.on_new_tab = [this](auto const& urls, auto const& activation_token) { send<Messages::HubClient::AppOpenNewTab>(urls, activation_token); };
    browser_process.on_new_window = [this](auto const& urls, WebView::IsPrivate is_private, bool app_window) { send<Messages::HubClient::AppOpenNewWindow>(urls, is_private, app_window); };
    browser_process.on_named_window = [this](String const& name, auto const& urls, auto const& activation_token) { send<Messages::HubClient::AppOpenNamedWindow>(name, urls, activation_token); };
}

ConnectionFromUI::~ConnectionFromUI()
{
    WebView::ApplicationWebUI::set_callbacks({});
    Application::settings().on_persist = nullptr;
    Application::settings().on_private_host_settings_forgotten = nullptr;
    auto& browser_process = Application::the().browser_process();
    browser_process.on_new_tab = nullptr;
    browser_process.on_new_window = nullptr;
    browser_process.on_named_window = nullptr;
    Web::Fetch::Fetching::set_basic_authentication_callbacks(nullptr, nullptr);
    WebView::ExtensionTabs::set_ui_window_request_handler({});
    WebView::ExtensionPlaces::set_ui_history_search_handler({});
    WebView::ExtensionPlaces::set_ui_bookmarks_handler({});
    WebView::ExtensionPlaces::set_ui_sessions_handler({});
    s_the = nullptr;
}

ConnectionFromUI* ConnectionFromUI::the()
{
    return s_the;
}

void ConnectionFromUI::post(IPC::MessageBuffer message)
{
    auto attachments = IPC::release_raw_attachments(message.take_attachments());
    FFI::hub_post_event(&m_service, message.data().span(), attachments);
}

static DownloadState state_of_download(WebView::FileDownloader::Download const& download)
{
    DownloadState state;
    state.id = download.id;
    state.source_view_id = download.source_view_id;
    state.is_private = download.is_private;
    state.url = download.url;
    state.destination = download.destination.string();
    state.status = download.status;
    state.downloaded_size = download.downloaded_size;
    state.total_size = download.total_size;
    state.error = download.error;
    state.can_resume = download.can_resume;
    state.can_retry = download.can_retry;
    state.bytes_per_second = download.bytes_per_second;
    state.is_waiting_to_retry = download.is_waiting_to_retry;
    state.created_time = download.created_time;
    state.finished_time = download.finished_time;
    state.segments = Application::the().file_downloader().segment_progress(download.id);
    return state;
}

Vector<DownloadState> ConnectionFromUI::downloads()
{
    Vector<DownloadState> downloads;
    for (auto const& download : Application::the().file_downloader().downloads())
        downloads.append(state_of_download(download));
    return downloads;
}

void ConnectionFromUI::download_added(WebView::FileDownloader::Download const& download)
{
    send<Messages::HubClient::DownloadAdded>(state_of_download(download));
}

void ConnectionFromUI::download_updated(WebView::FileDownloader::Download const& download)
{
    send<Messages::HubClient::DownloadUpdated>(state_of_download(download));
}

void ConnectionFromUI::download_removed(u64 id, WebView::IsPrivate is_private)
{
    send<Messages::HubClient::DownloadRemoved>(id, is_private);
}

void ConnectionFromUI::crash_reports_changed()
{
    send<Messages::HubClient::CrashReportsChanged>();
}

void ConnectionFromUI::view_http_authentication_closed(u64 challenge_id, Optional<String> authorization)
{
    if (auto callback = m_http_challenges.take(challenge_id); callback.has_value())
        (*callback)(move(authorization));
}

bool ConnectionFromUI::set_pointer_lock(u64 view_id, bool enabled, bool raw)
{
    return FFI::hub_view_set_pointer_lock(&m_service, view_id, enabled, raw);
}

void ConnectionFromUI::shutdown_derpbird(Function<void()> on_done)
{
    if (m_derpbird)
        m_derpbird->shutdown(move(on_done));
    else if (on_done)
        on_done();
}

void ConnectionFromUI::derpbird_command(u64 id, u64 view, String command, JsonValue payload)
{
    m_derpbird->command(id, view, move(command), move(payload));
}

void ConnectionFromUI::derpbird_shell_response(u64 id, JsonValue result, Optional<String> error)
{
    m_derpbird->shell_response(id, move(result), move(error));
}

void ConnectionFromUI::derpbird_ui_response(u64 id, JsonValue result, Optional<String> error)
{
    m_derpbird->ui_response(id, move(result), move(error));
}

}
