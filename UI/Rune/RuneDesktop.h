/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibCore/GeolocationProvider.h>
#include <LibURL/URL.h>
#include <LibWebView/ExternalURLHandler.h>
#include <LibWebView/NotificationBackend.h>

namespace Ladybird {

class RuneDesktop final : public Weakable<RuneDesktop> {
    AK_MAKE_NONCOPYABLE(RuneDesktop);
    AK_MAKE_NONMOVABLE(RuneDesktop);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneDesktop(HubServerEndpoint::Proxy& hub);
    ~RuneDesktop();

    void set_desktop_id(String desktop_id) { m_desktop_id = move(desktop_id); }

    Function<void(StringView desktop_id, Function<void(Optional<String>)>)> on_request_activation_token;

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void notification_show(u64 id, u64 page_id, Optional<u64> replaces, Web::NotificationsAPI::NotificationData data, String attribution, Optional<Gfx::ShareableBitmap> icon);
    void notification_close(u64 id);

    void geolocation_start();
    void geolocation_request_position(u64 id);
    void geolocation_cancel_position_request(u64 id);
    void geolocation_start_watching(u64 id);
    void geolocation_stop_watching(u64 id);

    void external_url_resolve_handler(u64 request_id, URL::URL url);
    void external_url_launch(u64 handler_id, u64 request_id, URL::URL url);
    void external_url_release_handler(u64 handler_id);

private:
    struct GlibState;

    WebView::NotificationBackend& ensure_notification_backend();
    Core::GeolocationProvider* ensure_geolocation_provider();

    String normalized_desktop_id() const;
    void request_activation_token(StringView desktop_id, Function<void(Optional<String>)> callback) const;
    void finish_external_url_handler_resolution(u64 request_id, RefPtr<WebView::ExternalURLHandler> handler);

    bool ensure_glib_context();
    void schedule_glib_pump();
    void disarm_glib_sources();

    friend class RuneGIOExternalURLHandler;
    friend class RunePortalExternalURLHandler;

    HubServerEndpoint::Proxy& m_hub;
    String m_desktop_id;

    OwnPtr<WebView::NotificationBackend> m_notification_backend;

    OwnPtr<Core::GeolocationProvider> m_geolocation_provider;
    HashMap<u64, Core::GeolocationProvider::RequestId> m_geolocation_requests;
    HashMap<u64, Core::GeolocationProvider::WatchId> m_geolocation_watches;

    HashMap<u64, NonnullRefPtr<WebView::ExternalURLHandler>> m_external_url_handlers;
    u64 m_next_external_url_handler_id { 1 };

    OwnPtr<GlibState> m_glib;
    u64 m_next_task_token { 1 };
};

} // namespace Ladybird
