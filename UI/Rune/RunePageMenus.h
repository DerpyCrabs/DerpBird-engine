/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGfx/Point.h>
#include <LibGfx/Rect.h>
#include <LibURL/URL.h>
#include <LibWebCommon/HTML/SelectItem.h>
#include <LibWebView/ContextMenuRequest.h>
#include <LibWebView/SearchEngine.h>
#include <LibWebView/ViewImplementation.h>

namespace Ladybird {

// Manages Web page context menus and <select> / <datalist> dropdowns for Rune chrome.
class RunePageMenus final : public Weakable<RunePageMenus> {
    AK_MAKE_NONCOPYABLE(RunePageMenus);
    AK_MAKE_NONMOVABLE(RunePageMenus);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RunePageMenus(HubServerEndpoint::Proxy& hub);
    ~RunePageMenus();

    Function<void()> on_change;
    Function<void(String)> on_copy;
    Function<void(JsonObject const&)> on_command;
    Function<void(u64, WebView::DictionaryLookup const&, Gfx::IntPoint)> on_dictionary_lookup;

    // Positioning & host context
    void set_viewport(Gfx::IntRect viewport_rect, float scale);
    void set_active_view(u64 view_id);
    void set_is_private(bool is_private);
    void set_supports_private_windows(bool supports_private_windows);
    void set_show_advanced_debug_menu(bool show_advanced_debug_menu);
    void set_search_engine(Optional<WebView::SearchEngine> search_engine);

    bool has_open_menu() const { return m_context_menu.has_value() || m_select_dropdown.has_value(); }
    void close_all();

    // Chrome snapshot & command interface
    bool command(JsonObject const& data);
    void append_snapshot(JsonObject& state) const;

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void view_state_changed(u64 view_id, Hub::ViewState const& state);
    void view_url_change(u64 view_id, URL::URL url);
    void view_request_context_menu(u64 view_id, WebView::ContextMenuRequest request);
    void view_did_make_link_to_highlight(u64 view_id, Optional<URL::URL> url);
    void view_request_select_dropdown(u64 view_id, u64 request_id, Gfx::IntRect select_rect, float item_font_size, Vector<Web::HTML::SelectItem> items);
    void view_close_select_dropdown(u64 view_id);
    void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason);
    void remove_view(u64 view_id);

private:
    struct ViewInfo {
        URL::URL url;
        bool can_navigate_back { false };
        bool can_navigate_forward { false };
        bool can_view_source { false };
        bool can_report_website_issue { false };
    };

    struct MenuItem {
        enum class Kind : u8 {
            Action,
            Separator,
            Submenu,
            PlaybackSpeed,
        };

        Kind kind { Kind::Action };
        String id {};
        String label {};
        bool enabled { true };
        bool checkable { false };
        bool checked { false };
        double playback_rate { 1.0 };
        Vector<MenuItem> children {};
    };

    struct ContextMenuState {
        String id;
        u64 view_id { 0 };
        double x { 0.0 };
        double y { 0.0 };
        Vector<MenuItem> items;
        HashMap<String, Function<void(u32 modifiers)>> actions;
        Optional<String> link_to_highlight_item_id;
        Optional<URL::URL> link_to_highlight_url;
    };

    struct SelectDropdownState {
        String id;
        u64 view_id { 0 };
        u64 request_id { 0 };
        bool is_datalist { false };
        double x { 0.0 };
        double y { 0.0 };
        double width { 0.0 };
        double height { 0.0 };
        float item_font_size { 13.0f };
        JsonArray items;
    };

    ViewInfo& ensure_view(u64 view_id);
    float effective_scale() const;
    void notify_change();
    void copy_text(ByteString const& text);
    void emit_command(JsonObject const& cmd);

    String next_item_id();
    void add_separator(Vector<MenuItem>& items);
    void add_action(ContextMenuState& menu, Vector<MenuItem>& items, String label, Function<void(u32)> callback, bool enabled = true, bool checkable = false, bool checked = false);
    static void normalize_separators(Vector<MenuItem>& items);
    static JsonArray serialize_items(Vector<MenuItem> const& items);
    static MenuItem* find_item_by_id(Vector<MenuItem>& items, StringView id);
    static bool update_playback_rate_item(Vector<MenuItem>& items, double rate);

    void add_copy_url_action(ContextMenuState& menu, Vector<MenuItem>& items, StringView label, URL::URL const& url);
    void add_open_in_new_tab_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, StringView label, URL::URL const& url, Optional<Web::HTML::PreparedNavigationDescriptor> const& navigation);
    void add_open_url_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, URL::URL const& url, Optional<Web::HTML::PreparedNavigationDescriptor> const& navigation);
    void add_link_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Web::HTML::PreparedNavigationDescriptor const& navigation);
    void add_text_edit_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, bool is_editable, bool has_selected_text);
    void add_look_up_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, WebView::ContextMenuRequest const& request);
    void add_search_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Optional<String> const& selected_text);
    void add_spelling_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, WebView::ContextMenuRequest const& request);
    void add_copy_link_to_highlight_action(ContextMenuState& menu, Vector<MenuItem>& items, WebView::ContextMenuRequest const& request);
    void add_inspect_element_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, WebView::ContextMenuRequest const& request);
    void add_extension_menu_items(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Vector<WebView::ExtensionMenuItem> const& extension_items);
    void add_extension_items(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, WebView::ContextMenuRequest const& request);

    void populate_page_menu(ContextMenuState& menu, u64 view_id, ViewInfo const& view, WebView::ContextMenuRequest const& request);
    void populate_selected_text_link_menu(ContextMenuState& menu, u64 view_id, WebView::ContextMenuRequest const& request, URL::URL const& url);
    void populate_link_menu(ContextMenuState& menu, u64 view_id, WebView::ContextMenuRequest const& request);
    void populate_image_menu(ContextMenuState& menu, u64 view_id, WebView::ContextMenuRequest const& request);
    void populate_media_menu(ContextMenuState& menu, u64 view_id, WebView::ContextMenuRequest const& request);

    void close_select_dropdown_and_report(Optional<u32> selected_item_id);
    void close_select_dropdown_without_reporting();

    HubServerEndpoint::Proxy& m_hub;
    Gfx::IntRect m_viewport_rect;
    float m_scale { 1.0f };
    u64 m_active_view { 0 };
    bool m_is_private { false };
    bool m_supports_private_windows { true };
    bool m_show_advanced_debug_menu { false };
    Optional<WebView::SearchEngine> m_search_engine;

    HashMap<u64, ViewInfo> m_views;
    Optional<ContextMenuState> m_context_menu;
    Optional<SelectDropdownState> m_select_dropdown;
    u64 m_next_menu_id { 1 };
    u64 m_next_item_id { 1 };
};

} // namespace Ladybird
