/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneSystemIntegration.h"

#include <AK/Format.h>
#include <LibCore/Environment.h>

#if defined(AK_OS_LINUX)
#    include <UI/Qt/DefaultBrowserLinux.h>
#elif defined(AK_OS_MACOS)
#    include <LibWebView/MediaSessionPlatformBackendMacOS.h>
#elif defined(AK_OS_WINDOWS)
#    include <LibWebView/MediaSessionPlatformBackendWindows.h>
#endif

namespace Ladybird {

RuneSystemIntegration::RuneSystemIntegration(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
    , m_default_browser(create_default_browser())
{
}

RuneSystemIntegration::~RuneSystemIntegration()
{
    if (m_default_browser)
        m_default_browser->on_status_change = nullptr;
    if (m_media_session_platform_backend)
        m_media_session_platform_backend->on_action = nullptr;
    m_media_session_platform_backend = nullptr;
}

ByteString RuneSystemIntegration::default_desktop_id()
{
    auto agent = Core::Environment::get("DERPBIRD_AGENT"sv);
    if (agent.has_value() && *agent == "1"sv)
        return "org.derpbird.Agent.desktop";
    return "derpbird.desktop";
}

OwnPtr<WebView::DefaultBrowser> RuneSystemIntegration::create_default_browser()
{
#if defined(AK_OS_LINUX)
    return make<DefaultBrowserLinux>(default_desktop_id());
#else
    return {};
#endif
}

void RuneSystemIntegration::start()
{
    if (m_started)
        return;
    m_started = true;

    if (!m_default_browser) {
        m_hub.async_default_browser_status_changed(WebView::DefaultBrowserStatus::Unavailable);
        return;
    }

    m_default_browser->on_status_change = [weak_this = make_weak_ptr()] {
        if (!weak_this || !weak_this->m_default_browser)
            return;
        weak_this->m_hub.async_default_browser_status_changed(weak_this->m_default_browser->status());
    };
    if (m_default_browser->status() != WebView::DefaultBrowserStatus::Unknown)
        m_hub.async_default_browser_status_changed(m_default_browser->status());
    m_default_browser->refresh();
}

void RuneSystemIntegration::refresh()
{
    if (m_default_browser)
        m_default_browser->refresh();
}

void RuneSystemIntegration::default_browser_make_default()
{
    if (!m_default_browser) {
        m_hub.async_default_browser_make_default_finished(true, {});
        return;
    }

    m_default_browser->make_default([weak_this = make_weak_ptr()](WebView::MakeDefaultBrowserResult const& result) {
        if (!weak_this)
            return;
        weak_this->m_hub.async_default_browser_make_default_finished(result.failed, result.system_message);
    });
}

OwnPtr<WebView::MediaSessionPlatformBackend> RuneSystemIntegration::create_media_session_platform_backend()
{
    OwnPtr<WebView::MediaSessionPlatformBackend> backend;
#if defined(AK_OS_MACOS)
    backend = make<WebView::MediaSessionPlatformBackendMacOS>();
#elif defined(AK_OS_WINDOWS)
    auto windows_backend = WebView::MediaSessionPlatformBackendWindows::create();
    if (windows_backend.is_error()) {
        warnln("Unable to publish media sessions to the system media controls: {}", windows_backend.error());
        return {};
    }
    backend = windows_backend.release_value();
#endif
    // LibWebView currently has no Linux/MPRIS MediaSessionPlatformBackend, matching UI/Qt/Application.cpp.
    if (!backend)
        return {};

    backend->on_action = [weak_this = make_weak_ptr()](Web::Bindings::MediaSessionAction action, Optional<double> seek_offset, Optional<double> seek_time, Optional<bool> fast_seek) {
        if (!weak_this)
            return;
        weak_this->m_hub.async_media_session_action(action, seek_offset, seek_time, fast_seek);
    };
    return backend;
}

WebView::MediaSessionPlatformBackend* RuneSystemIntegration::media_session_platform_backend()
{
    if (!m_media_session_platform_backend && !m_media_session_platform_backend_is_unavailable) {
        m_media_session_platform_backend = create_media_session_platform_backend();
        m_media_session_platform_backend_is_unavailable = !m_media_session_platform_backend;
    }
    return m_media_session_platform_backend.ptr();
}

void RuneSystemIntegration::media_session_update(Optional<Web::MediaSession::MediaSessionState> state)
{
    if (auto* backend = media_session_platform_backend())
        backend->update(state);
}

} // namespace Ladybird
