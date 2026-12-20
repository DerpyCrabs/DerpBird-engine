/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <Hub/HubClientEndpoint.h>
#include <LibWebView/CrashReportOutbox.h>
#include <LibWebView/FileDownloader.h>

namespace Hub {
class DerpBird;

namespace FFI {

struct Service;

}

// The LibWebView observers and callbacks attached to the Rust connection.
class ConnectionFromUI final
    : public WebView::FileDownloaderObserver
    , public WebView::CrashReportOutboxObserver {
    AK_MAKE_NONCOPYABLE(ConnectionFromUI);
    AK_MAKE_NONMOVABLE(ConnectionFromUI);

public:
    explicit ConnectionFromUI(FFI::Service const&);
    virtual ~ConnectionFromUI() override;

    static ConnectionFromUI* the();
    static Vector<DownloadState> downloads();

    // The ID that the UI gave an input event, from the browser data of the event. Input the UI didn't send has none,
    // whether it carries no browser data or someone else's (WebDriver's, e.g.).
    static Optional<u64> input_id_of(Web::BrowserInputData const*);

    template<typename Event, typename... Args>
    void send(Args&&... args)
    {
        post(MUST(Event::static_encode(forward<Args>(args)...)));
    }

    FFI::Service const& service() const { return m_service; }

    void async_derpbird_ui_event(u64 view_id, String event, JsonValue data) { send<Messages::HubClient::DerpbirdUiEvent>(view_id, move(event), move(data)); }
    void async_derpbird_ui_request(u64 request_id, u64 view_id, String operation, JsonValue payload) { send<Messages::HubClient::DerpbirdUiRequest>(request_id, view_id, move(operation), move(payload)); }
    void async_derpbird_shell_request(u64 view_id, u64 request_id, JsonValue payload) { send<Messages::HubClient::DerpbirdShellRequest>(view_id, request_id, move(payload)); }
    void async_derpbird_result(u64 request_id, JsonValue result, Optional<String> error) { send<Messages::HubClient::DerpbirdResult>(request_id, move(result), move(error)); }

    void derpbird_command(u64 request_id, u64 view_id, String command, JsonValue payload);
    void derpbird_shell_response(u64 request_id, JsonValue result, Optional<String> error);
    void derpbird_ui_response(u64 request_id, JsonValue result, Optional<String> error);
    void view_http_authentication_closed(u64 challenge_id, Optional<String> authorization);
    bool set_pointer_lock(u64 view_id, bool enabled, bool raw);
    void shutdown_derpbird(Function<void()> on_done);

private:
    void post(IPC::MessageBuffer);

    virtual void crash_reports_changed() override;
    virtual void download_added(WebView::FileDownloader::Download const&) override;
    virtual void download_updated(WebView::FileDownloader::Download const&) override;
    virtual void download_removed(u64 id, WebView::IsPrivate) override;

    FFI::Service const& m_service;
    OwnPtr<DerpBird> m_derpbird;
    u64 m_next_http_challenge { 0 };
    HashMap<u64, Function<void(Optional<String>)>> m_http_challenges;
};

}
