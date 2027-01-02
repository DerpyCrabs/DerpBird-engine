/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Variant.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGfx/Bitmap.h>
#include <LibWebView/Autocomplete.h>
#include <LibWebView/AutocompleteService.h>
#include <LibWebView/FaviconStore.h>
#include <LibWebView/HistoryStore.h>
#include <LibWebView/Settings.h>

namespace Ladybird {

class RuneBookmarks final : public Weakable<RuneBookmarks> {
    AK_MAKE_NONCOPYABLE(RuneBookmarks);
    AK_MAKE_NONMOVABLE(RuneBookmarks);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneBookmarks(HubServerEndpoint::Proxy&);
    ~RuneBookmarks();
    WebView::Settings const& settings() const { return *m_settings; }

    void start(Hub::InitialState const& state, bool is_private);
    bool command(JsonObject const& data, u64 view_id, JsonObject const& tab_info);
    void append_snapshot(JsonObject& state, u64 view_id, JsonObject const& tab_info);

    // Hub client endpoint forwarders
    void request_finished(u64 request_id, bool had_network_error, Optional<u32> response_code, Vector<HTTP::Header> response_headers, ByteString body);
    void view_visited_page(u64 view_id, URL::URL const& url, Optional<String> const& title, WebView::HistoryVisitTransition transition);
    void view_visited_page_title_change(u64 view_id, URL::URL const& url, String const& title);
    void view_favicon_change(u64 view_id, Optional<Gfx::ShareableBitmap> const& favicon, Optional<URL::URL> const& icon_url, ReadonlySpan<URL::URL> redirect_sources, Optional<URL::URL> const& page_url = {});
    void view_load_finish(u64 view_id, URL::URL const& url);
    void app_did_clear_history_since(UnixDateTime since);
    void extension_bookmarks_read(u64 request_id);
    void extension_history_search(WebView::ExtensionHistorySearch search);
    void settings_changed(ByteString const& settings_json);
    void web_ui_opened(u64 web_ui_id, String const& host, WebView::IsPrivate is_private);
    void web_ui_message(u64 web_ui_id, String const& name, JsonValue const& data);
    void web_ui_closed(u64 web_ui_id);
    void handle_view_closed(u64 view_id);
    Optional<String> history_title(URL::URL const&) const;

    Function<void()> on_change;

    struct BookmarkItem {
        struct Bookmark {
            URL::URL url;
            Optional<String> title;
            Optional<String> favicon_hash;
            bool favicon_is_site_fallback { false };
        };

        struct Folder {
            Optional<String> title;
            Vector<BookmarkItem> children;
        };

        String id;
        UnixDateTime date_added;
        UnixDateTime last_modified;
        Variant<Bookmark, Folder> data;

        bool is_bookmark() const { return data.has<Bookmark>(); }
        bool is_folder() const { return data.has<Folder>(); }
        Bookmark const& bookmark() const { return data.get<Bookmark>(); }
        Bookmark& bookmark() { return data.get<Bookmark>(); }
        Folder const& folder() const { return data.get<Folder>(); }
        Folder& folder() { return data.get<Folder>(); }
    };

private:
    struct SharedStore;

    struct ViewFavicon {
        Optional<URL::URL> url;
        Optional<String> hash;
        RefPtr<Gfx::Bitmap const> last_bitmap;
        bool is_root { false };
    };

    struct WebUIPage {
        enum class Kind : u8 {
            Bookmarks,
            History,
        };
        Kind kind { Kind::Bookmarks };
        WebView::IsPrivate is_private { WebView::IsPrivate::No };
    };

    class AutocompleteHostImpl final : public WebView::AutocompleteHost {
    public:
        AK_ALLOC_WITH_KMALLOC;

        explicit AutocompleteHostImpl(RuneBookmarks& owner)
            : m_owner(owner)
        {
        }

        virtual WebView::AutocompleteService& autocomplete_service() override;
        virtual WebView::Settings& autocomplete_settings() override { return *m_owner.m_settings; }
        virtual void resolve_external_url_handler(URL::URL const&, WebView::ExternalURLHandlerCallback callback) const override { callback(nullptr); }
        virtual Function<void()> fetch_remote_suggestions(WebView::SearchEngine const&, String const& query, WebView::IsPrivate, Function<void(RemoteResponse)> on_response) override;

    private:
        RuneBookmarks& m_owner;
    };

    void teardown(bool clear_on_change);
    void handle_shared_bookmarks_changed();

    // Autocomplete & history
    Vector<WebView::AutocompleteSuggestion> bookmark_suggestions_for(StringView query, size_t max_suggestions) const;
    void record_address_engagement(JsonObject const& data, String const& committed_text, URL::URL const& parsed);

    // Bookmark dialog
    void open_bookmark_dialog(u64 view_id, JsonObject const& tab_info);
    bool handle_dialog_answer(JsonObject const& data);
    void close_dialog();

    // WebUI pages (about:bookmarks, about:history)
    void send_bookmarks_page_state(u64 web_ui_id, WebView::IsPrivate);
    void handle_bookmarks_web_ui_message(u64 web_ui_id, WebView::IsPrivate, String const& name, JsonValue const& data);
    void handle_history_web_ui_message(u64 web_ui_id, WebView::IsPrivate, String const& name, JsonValue const& data);

    void notify_change();
    WebView::FaviconStore& active_favicon_store();

    HubServerEndpoint::Proxy& m_hub;
    bool m_started { false };
    bool m_is_private { false };

    RefPtr<SharedStore> m_shared;
    OwnPtr<WebView::Settings> m_settings;
    OwnPtr<WebView::FaviconStore> m_private_favicon_store;

    HashMap<u64, ViewFavicon> m_view_favicons;
    HashMap<u64, Function<void(WebView::AutocompleteHost::RemoteResponse)>> m_pending_requests;

    OwnPtr<AutocompleteHostImpl> m_autocomplete_host;
    OwnPtr<WebView::Autocomplete> m_autocomplete;

    u64 m_suggestion_query { 0 };
    JsonValue m_address_suggestions;

    u64 m_dialog_view_id { 0 };
    String m_dialog_id;
    String m_dialog_bookmark_id;
    Optional<String> m_dialog_initial_folder;
    JsonObject m_dialog_state;
};

}
