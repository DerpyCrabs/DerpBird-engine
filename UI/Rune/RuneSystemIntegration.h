/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubServerEndpoint.h>
#include <LibWebCommon/MediaSession/MediaSessionState.h>
#include <LibWebView/DefaultBrowser.h>
#include <LibWebView/MediaSessionCoordinator.h>

namespace Ladybird {

class RuneSystemIntegration final : public Weakable<RuneSystemIntegration> {
    AK_MAKE_NONCOPYABLE(RuneSystemIntegration);
    AK_MAKE_NONMOVABLE(RuneSystemIntegration);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneSystemIntegration(HubServerEndpoint::Proxy& hub);
    ~RuneSystemIntegration();

    void start();
    void refresh();

    void default_browser_make_default();
    void media_session_update(Optional<Web::MediaSession::MediaSessionState> state);

private:
    static ByteString default_desktop_id();
    static OwnPtr<WebView::DefaultBrowser> create_default_browser();

    OwnPtr<WebView::MediaSessionPlatformBackend> create_media_session_platform_backend();
    WebView::MediaSessionPlatformBackend* media_session_platform_backend();

    HubServerEndpoint::Proxy& m_hub;
    OwnPtr<WebView::DefaultBrowser> m_default_browser;
    OwnPtr<WebView::MediaSessionPlatformBackend> m_media_session_platform_backend;
    bool m_media_session_platform_backend_is_unavailable { false };
    bool m_started { false };
};

} // namespace Ladybird
