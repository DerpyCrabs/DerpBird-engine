/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibFetch/Fetch/Engine/FetchExecutor.h>
#include <LibURL/URL.h>
#include <LibWebView/Application.h>
#include <LibWebView/BlobURLStore.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/CookieJar.h>
#include <LibWebView/ExtensionDownloads.h>
#include <LibWebView/FetchController.h>
#include <LibWebView/FileSystemStore.h>
#include <LibWebView/HSTSStore.h>
#include <LibWebView/IndexedDBRegistry.h>
#include <LibWebView/IndexedDBStore.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/ServiceWorkerCacheStore.h>
#include <LibWebView/ServiceWorkerRegistry.h>
#include <LibWebView/ServiceWorkerStore.h>
#include <LibWebView/StorageJar.h>

namespace WebView {

static u64 s_next_id { 1 };

// RFC 7617 section 2.2. Match the longest directory prefix within the exact origin.
static String protection_space(URL::URL const& url)
{
    auto path = url.serialize_path();
    return MUST(String::formatted("{}{}", url.origin().serialize(), path.substring_view(0, path.find_last('/').value_or(0) + 1)));
}

BrowsingSession::BasicCredentials BrowsingSession::http_basic_authorization(URL::URL const& url, bool allow_challenge) const
{
    if (http_basic_credentials.is_empty() || !url.scheme().is_one_of("http"sv, "https"sv))
        return {};
    auto resource = protection_space(url);
    auto origin = MUST(String::formatted("{}/", url.origin().serialize()));
    size_t longest = 0;
    BasicCredentials result;
    bool ambiguous = false;
    for (auto const& entry : http_basic_credentials) {
        if (entry.key.bytes().size() > longest && resource.bytes_as_string_view().starts_with(entry.key.bytes_as_string_view())) {
            longest = entry.key.bytes().size();
            result = { entry.value.authorization, {} };
        } else if (allow_challenge && !longest && entry.key.bytes_as_string_view().starts_with(origin.bytes_as_string_view())) {
            // Sibling directories (e.g. /topics and /assets) must first issue the same challenge.
            if (!result.authorization.is_empty() && (result.authorization != entry.value.authorization || result.challenge != entry.value.challenge))
                ambiguous = true;
            result = entry.value;
        }
    }
    if (!longest && ambiguous)
        return {};
    return result;
}

void BrowsingSession::set_http_basic_authorization(URL::URL const& url, String value, String challenge)
{
    auto key = protection_space(url);
    if (value.is_empty())
        http_basic_credentials.remove(key);
    else
        http_basic_credentials.set(move(key), BasicCredentials { move(value), move(challenge) });
}

BrowsingSession::BrowsingSession(IsPrivate is_private)
    : service_worker_registry(make<ServiceWorkerRegistry>(*this))
    , m_id(s_next_id++)
    , m_is_private(is_private)
{
}

BrowsingSession::~BrowsingSession()
{
    if (on_derpbird_values_close)
        on_derpbird_values_close();
    // A session that a reset replaced outlives it until its views are gone, and the overrides by then are the new one's.
    if (m_is_private == IsPrivate::Yes && Application::is_initialized()) {
        if (!Application::the().another_private_session_is_current(*this))
            Application::settings().forget_private_host_settings();
        ExtensionDownloads::private_session_did_end(m_id);
    }
    if (fetch_executor)
        fetch_executor->shutdown();
    IndexedDBRegistry::the().remove_session(m_id);
}

NonnullRefPtr<BrowsingSession> BrowsingSession::create(IsPrivate is_private)
{
    auto session = adopt_ref(*new BrowsingSession(is_private));

    if (is_private == IsPrivate::Yes) {
        session->cookie_jar = CookieJar::create(IsPrivate::Yes);
        session->storage_jar = StorageJar::create();
        session->blob_url_store = make<BlobURLStore>();
        if (auto store = FileSystemStore::create_temporary(); store.is_error())
            warnln("Unable to create a file system store for a private session: {}", store.error());
        else
            session->file_system_store = store.release_value();
        session->hsts_store = HSTSStore::create();
    }

    return session;
}

}
