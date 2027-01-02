/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RunePageMenus.h"

#include <AK/AnyOf.h>
#include <AK/HashTable.h>
#include <LibURL/Parser.h>
#include <LibWebView/URL.h>
#include <cmath>

namespace Ladybird {

using WebView::ContextMenuKind;
using WebView::ContextMenuMediaAction;
using WebView::ContextMenuRequest;

RunePageMenus::RunePageMenus(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
{
}

RunePageMenus::~RunePageMenus()
{
    on_change = {};
    on_copy = {};
    on_command = {};
    on_dictionary_lookup = {};
    close_select_dropdown_and_report({});
    m_context_menu.clear();
}

void RunePageMenus::set_viewport(Gfx::IntRect viewport_rect, float scale)
{
    m_viewport_rect = viewport_rect;
    m_scale = scale > 0.0f ? scale : 1.0f;
}

void RunePageMenus::set_active_view(u64 view_id)
{
    if (m_active_view == view_id)
        return;
    m_active_view = view_id;

    bool changed = false;
    if (m_context_menu.has_value() && m_context_menu->view_id != view_id) {
        m_context_menu.clear();
        changed = true;
    }
    if (m_select_dropdown.has_value() && m_select_dropdown->view_id != view_id) {
        close_select_dropdown_and_report({});
        changed = true;
    }
    if (changed)
        notify_change();
}

void RunePageMenus::set_is_private(bool is_private)
{
    m_is_private = is_private;
}

void RunePageMenus::set_supports_private_windows(bool supports_private_windows)
{
    m_supports_private_windows = supports_private_windows;
}

void RunePageMenus::set_show_advanced_debug_menu(bool show_advanced_debug_menu)
{
    m_show_advanced_debug_menu = show_advanced_debug_menu;
}

void RunePageMenus::set_search_engine(Optional<WebView::SearchEngine> search_engine)
{
    m_search_engine = move(search_engine);
}

void RunePageMenus::close_all()
{
    bool changed = false;
    if (m_context_menu.has_value()) {
        m_context_menu.clear();
        changed = true;
    }
    if (m_select_dropdown.has_value()) {
        close_select_dropdown_and_report({});
        changed = true;
    }
    if (changed)
        notify_change();
}

RunePageMenus::ViewInfo& RunePageMenus::ensure_view(u64 view_id)
{
    return m_views.ensure(view_id, [] { return ViewInfo {}; });
}

float RunePageMenus::effective_scale() const
{
    return m_scale > 0.0f ? m_scale : 1.0f;
}

void RunePageMenus::notify_change()
{
    if (on_change)
        on_change();
}

void RunePageMenus::copy_text(ByteString const& text)
{
    if (text.is_empty() || !on_copy)
        return;
    on_copy(String::from_utf8_with_replacement_character(text.view()));
}

void RunePageMenus::emit_command(JsonObject const& cmd)
{
    if (on_command)
        on_command(cmd);
}

String RunePageMenus::next_item_id()
{
    return MUST(String::formatted("pm-{}", m_next_item_id++));
}

void RunePageMenus::add_separator(Vector<MenuItem>& items)
{
    if (items.is_empty() || items.last().kind == MenuItem::Kind::Separator)
        return;
    items.append(MenuItem { .kind = MenuItem::Kind::Separator });
}

void RunePageMenus::add_action(ContextMenuState& menu, Vector<MenuItem>& items, String label, Function<void(u32)> callback, bool enabled, bool checkable, bool checked)
{
    auto id = next_item_id();
    items.append(MenuItem {
        .kind = MenuItem::Kind::Action,
        .id = id,
        .label = move(label),
        .enabled = enabled,
        .checkable = checkable,
        .checked = checked,
    });
    if (callback)
        menu.actions.set(move(id), move(callback));
}

void RunePageMenus::normalize_separators(Vector<MenuItem>& items)
{
    Vector<MenuItem> cleaned;
    cleaned.ensure_capacity(items.size());
    for (auto& item : items) {
        if (item.kind == MenuItem::Kind::Submenu) {
            normalize_separators(item.children);
            if (item.children.is_empty())
                continue;
        }
        if (item.kind == MenuItem::Kind::Separator) {
            if (cleaned.is_empty() || cleaned.last().kind == MenuItem::Kind::Separator)
                continue;
        }
        cleaned.append(move(item));
    }
    while (!cleaned.is_empty() && cleaned.last().kind == MenuItem::Kind::Separator)
        cleaned.take_last();
    items = move(cleaned);
}

JsonArray RunePageMenus::serialize_items(Vector<MenuItem> const& items)
{
    JsonArray array;
    for (auto const& item : items) {
        JsonObject obj;
        switch (item.kind) {
        case MenuItem::Kind::Separator:
            obj.set("kind"sv, "separator"_string);
            break;
        case MenuItem::Kind::Action:
            obj.set("kind"sv, "action"_string);
            obj.set("id"sv, item.id);
            obj.set("label"sv, item.label);
            obj.set("enabled"sv, item.enabled);
            if (item.checkable) {
                obj.set("checkable"sv, true);
                obj.set("checked"sv, item.checked);
            }
            break;
        case MenuItem::Kind::Submenu:
            obj.set("kind"sv, "submenu"_string);
            obj.set("id"sv, item.id);
            obj.set("label"sv, item.label);
            obj.set("enabled"sv, item.enabled);
            obj.set("items"sv, serialize_items(item.children));
            break;
        case MenuItem::Kind::PlaybackSpeed:
            obj.set("kind"sv, "playback-speed"_string);
            obj.set("id"sv, item.id);
            obj.set("label"sv, item.label);
            obj.set("rate"sv, item.playback_rate);
            break;
        }
        array.must_append(move(obj));
    }
    return array;
}

RunePageMenus::MenuItem* RunePageMenus::find_item_by_id(Vector<MenuItem>& items, StringView id)
{
    for (auto& item : items) {
        if (item.id == id)
            return &item;
        if (item.kind == MenuItem::Kind::Submenu) {
            if (auto* found = find_item_by_id(item.children, id))
                return found;
        }
    }
    return nullptr;
}

bool RunePageMenus::update_playback_rate_item(Vector<MenuItem>& items, double rate)
{
    for (auto& item : items) {
        if (item.kind == MenuItem::Kind::PlaybackSpeed) {
            item.playback_rate = rate;
            return true;
        }
        if (item.kind == MenuItem::Kind::Submenu && update_playback_rate_item(item.children, rate))
            return true;
    }
    return false;
}

void RunePageMenus::add_copy_url_action(ContextMenuState& menu, Vector<MenuItem>& items, StringView label, URL::URL const& url)
{
    add_action(menu, items, MUST(String::from_utf8(label)), [this, url](u32) {
        copy_text(WebView::url_text_to_copy(url));
    });
}

void RunePageMenus::add_open_in_new_tab_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, StringView label, URL::URL const& url, Optional<Web::HTML::PreparedNavigationDescriptor> const& navigation)
{
    add_action(menu, items, MUST(String::from_utf8(label)), [this, view_id, url, navigation](u32) {
        if (navigation.has_value())
            m_hub.async_view_open_navigation_in_new_tab(view_id, *navigation, Web::HTML::ActivateTab::No);
        else
            m_hub.async_view_open_url_in_new_tab(view_id, url, Web::HTML::ActivateTab::No);
    });
}

void RunePageMenus::add_open_url_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, URL::URL const& url, Optional<Web::HTML::PreparedNavigationDescriptor> const& navigation)
{
    add_open_in_new_tab_action(menu, items, view_id, "Open Link in New Tab"sv, url, navigation);
    if (!m_is_private) {
        add_action(menu, items, "Open Link in New Window"_string, [this, view_id, url, navigation](u32) {
            if (navigation.has_value())
                m_hub.async_view_open_navigation_in_new_window(view_id, *navigation, WebView::IsPrivate::No);
            else
                m_hub.async_view_open_url_in_new_window(view_id, url, WebView::IsPrivate::No);
        });
    }
    if (m_supports_private_windows) {
        add_action(menu, items, "Open Link in Private Window"_string, [this, view_id, url, navigation](u32) {
            if (!navigation.has_value()) {
                m_hub.async_view_open_url_in_new_window(view_id, url, WebView::IsPrivate::Yes);
                return;
            }
            auto private_navigation = *navigation;
            private_navigation.referrer_policy = Web::ReferrerPolicy::ReferrerPolicy::NoReferrer;
            m_hub.async_view_open_navigation_in_new_window(view_id, private_navigation, WebView::IsPrivate::Yes);
        });
    }
}

void RunePageMenus::add_link_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Web::HTML::PreparedNavigationDescriptor const& navigation)
{
    auto url = navigation.url;
    auto copy_url_text = [&] {
        switch (WebView::url_type(url)) {
        case WebView::URLType::Email:
            return "Copy Email Address"sv;
        case WebView::URLType::Telephone:
            return "Copy Phone Number"sv;
        case WebView::URLType::Other:
            return "Copy Link"sv;
        }
        VERIFY_NOT_REACHED();
    }();

    add_open_url_actions(menu, items, view_id, url, navigation);
    add_separator(items);
    add_copy_url_action(menu, items, copy_url_text, url);
    add_action(menu, items, "Download Linked File"_string, [this, view_id, url](u32) {
        m_hub.async_view_download_url(view_id, url, false, {});
    });
    add_action(menu, items, "Save Link As…"_string, [this, view_id, url](u32) {
        m_hub.async_view_download_url(view_id, url, true, {});
    });
}

void RunePageMenus::add_text_edit_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, bool is_editable, bool has_selected_text)
{
    if (is_editable) {
        add_action(menu, items, "Cut"_string, [this, view_id](u32) {
            m_hub.async_view_cut_selection(view_id);
        });
    }
    if (is_editable || has_selected_text) {
        add_action(menu, items, "Copy"_string, [this, view_id](u32) {
            m_hub.async_view_copy_selection(view_id);
        });
    }
    if (is_editable) {
        add_action(menu, items, "Paste"_string, [this, view_id](u32) {
            m_hub.async_view_paste(view_id, Web::Clipboard::PasteMode::AllMimeTypes);
        });
        add_action(menu, items, "Paste and Match Style"_string, [this, view_id](u32) {
            m_hub.async_view_paste(view_id, Web::Clipboard::PasteMode::PlainTextOnly);
        });
        add_action(menu, items, "Select All"_string, [this, view_id](u32) {
            m_hub.async_view_select_all(view_id);
        });
    }
}

void RunePageMenus::add_look_up_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, ContextMenuRequest const& request)
{
    if (!request.dictionary_lookup.has_value())
        return;

    auto lookup = *request.dictionary_lookup;
    auto position = request.dictionary_lookup_position;
    add_action(menu, items, "Look Up"_string, [this, view_id, lookup = move(lookup), position](u32) {
        if (on_dictionary_lookup) {
            on_dictionary_lookup(view_id, lookup, position);
            return;
        }
        auto scale = effective_scale();
        JsonObject cmd;
        cmd.set("type"sv, "page.look-up"_string);
        cmd.set("tabId"sv, String::number(view_id));
        cmd.set("text"sv, lookup.text);
        cmd.set("x"sv, static_cast<double>(m_viewport_rect.x()) + static_cast<double>(position.x()) / static_cast<double>(scale));
        cmd.set("y"sv, static_cast<double>(m_viewport_rect.y()) + static_cast<double>(position.y()) / static_cast<double>(scale));
        emit_command(cmd);
    });
}

void RunePageMenus::add_search_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Optional<String> const& selected_text)
{
    if (!m_search_engine.has_value() || !selected_text.has_value())
        return;

    auto url = URL::Parser::basic_parse(m_search_engine->format_search_query_for_navigation(*selected_text));
    if (!url.has_value())
        return;

    auto label = m_search_engine->format_search_query_for_display(*selected_text);
    add_action(menu, items, move(label), [this, view_id, url = url.release_value()](u32) {
        m_hub.async_view_open_url_in_new_tab(view_id, url, Web::HTML::ActivateTab::Yes);
    });
}

void RunePageMenus::add_spelling_actions(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, ContextMenuRequest const& request)
{
    if (!request.misspelled_word.has_value())
        return;

    for (auto const& guess : request.spelling_guesses) {
        auto label = guess.to_utf8_but_should_be_ported_to_utf16();
        add_action(menu, items, move(label), [this, view_id, guess](u32) {
            m_hub.async_view_replace_context_menu_misspelling(view_id, guess);
        });
    }
    if (request.spelling_guesses.is_empty())
        add_action(menu, items, "No Guesses Found"_string, {}, false);

    add_separator(items);
    add_action(menu, items, "Ignore Spelling"_string, [this, view_id, word = *request.misspelled_word](u32) {
        m_hub.async_view_ignore_misspelling(view_id, word);
    });
    add_action(menu, items, "Learn Spelling"_string, [this, view_id, word = *request.misspelled_word](u32) {
        m_hub.async_view_learn_misspelling(view_id, word);
    });
}

void RunePageMenus::add_copy_link_to_highlight_action(ContextMenuState& menu, Vector<MenuItem>& items, ContextMenuRequest const& request)
{
    if (!request.makes_link_to_highlight)
        return;

    auto id = next_item_id();
    menu.link_to_highlight_item_id = id;
    items.append(MenuItem {
        .kind = MenuItem::Kind::Action,
        .id = id,
        .label = "Copy Link to Highlight"_string,
        .enabled = false,
    });
    menu.actions.set(move(id), [this](u32) {
        if (m_context_menu.has_value() && m_context_menu->link_to_highlight_url.has_value())
            copy_text(WebView::url_text_to_copy(*m_context_menu->link_to_highlight_url));
    });
}

void RunePageMenus::add_inspect_element_action(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, ContextMenuRequest const& request)
{
    if (!request.can_inspect_element)
        return;
    add_separator(items);
    add_action(menu, items, "Inspect"_string, [this, view_id](u32) {
        m_hub.async_view_inspect_context_menu_element(view_id);
    });
}

void RunePageMenus::add_extension_menu_items(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, Vector<WebView::ExtensionMenuItem> const& extension_items)
{
    HashMap<u64, size_t> index_by_id;
    index_by_id.ensure_capacity(extension_items.size());
    for (size_t i = 0; i < extension_items.size(); ++i)
        index_by_id.set(extension_items[i].id, i);

    Vector<size_t> root_indices;
    HashMap<u64, Vector<size_t>> children_by_parent;
    for (size_t i = 0; i < extension_items.size(); ++i) {
        auto const& item = extension_items[i];
        if (!item.parent_id.has_value()) {
            root_indices.append(i);
        } else if (index_by_id.contains(*item.parent_id)) {
            children_by_parent.ensure(*item.parent_id).append(i);
        }
    }

    HashTable<u64> visiting;
    auto build_subtree = [&](auto& self, Vector<size_t> const& indices, Vector<MenuItem>& target, size_t depth) -> void {
        if (depth >= 32)
            return;
        for (size_t idx : indices) {
            auto const& item = extension_items[idx];
            if (item.type == "separator"sv) {
                add_separator(target);
                continue;
            }
            if (auto children_it = children_by_parent.find(item.id); children_it != children_by_parent.end() && !children_it->value.is_empty()) {
                if (visiting.contains(item.id))
                    continue;
                visiting.set(item.id);
                MenuItem submenu {
                    .kind = MenuItem::Kind::Submenu,
                    .id = next_item_id(),
                    .label = item.title,
                    .enabled = item.enabled,
                };
                self(self, children_it->value, submenu.children, depth + 1);
                visiting.remove(item.id);
                target.append(move(submenu));
                continue;
            }

            bool checkable = item.type.is_one_of("checkbox"sv, "radio"sv);
            add_action(menu, target, item.title, [this, view_id, item_id = item.id](u32 modifiers) {
                m_hub.async_view_click_extension_menu_item(view_id, item_id, modifiers);
            }, item.enabled, checkable, checkable && item.checked);
        }
    };

    build_subtree(build_subtree, root_indices, items, 0);
}

void RunePageMenus::add_extension_items(ContextMenuState& menu, Vector<MenuItem>& items, u64 view_id, ContextMenuRequest const& request)
{
    for (auto const& extension_menu : request.extension_menus) {
        size_t top_level_count = 0;
        for (auto const& item : extension_menu.items)
            top_level_count += item.parent_id.has_value() ? 0 : 1;
        if (top_level_count == 0)
            continue;

        add_separator(items);
        if (top_level_count > 1) {
            MenuItem submenu {
                .kind = MenuItem::Kind::Submenu,
                .id = next_item_id(),
                .label = extension_menu.extension_name,
                .enabled = true,
            };
            add_extension_menu_items(menu, submenu.children, view_id, extension_menu.items);
            if (!submenu.children.is_empty())
                items.append(move(submenu));
        } else {
            add_extension_menu_items(menu, items, view_id, extension_menu.items);
        }
    }
}

void RunePageMenus::populate_page_menu(ContextMenuState& menu, u64 view_id, ViewInfo const& view, ContextMenuRequest const& request)
{
    auto is_about_page = !request.is_editable && !request.selected_text.has_value();

    add_spelling_actions(menu, menu.items, view_id, request);
    add_separator(menu.items);
    add_look_up_action(menu, menu.items, view_id, request);

    if (is_about_page) {
        add_action(menu, menu.items, "Back"_string, [this, view_id](u32) {
            m_hub.async_view_traverse_the_history_by_delta(view_id, -1);
        }, view.can_navigate_back);
        add_action(menu, menu.items, "Forward"_string, [this, view_id](u32) {
            m_hub.async_view_traverse_the_history_by_delta(view_id, 1);
        }, view.can_navigate_forward);
        add_action(menu, menu.items, "Reload"_string, [this, view_id](u32) {
            m_hub.async_view_reload(view_id, WebView::BypassCache::No);
        });
    }

    add_separator(menu.items);
    add_text_edit_actions(menu, menu.items, view_id, request.is_editable, request.selected_text.has_value());
    add_separator(menu.items);
    add_search_action(menu, menu.items, view_id, request.selected_text);
    add_copy_link_to_highlight_action(menu, menu.items, request);
    add_separator(menu.items);

    if (is_about_page) {
        add_action(menu, menu.items, "View Source"_string, [this, view_id](u32) {
            m_hub.async_view_get_source(view_id);
        }, view.can_view_source);
    }
    add_action(menu, menu.items, "Report Website Issue…"_string, [this, view_id](u32) {
        m_hub.async_view_report_website_issue(view_id);
    }, view.can_report_website_issue);

    add_separator(menu.items);
    if (is_about_page) {
        add_action(menu, menu.items, "Take Screenshot…"_string, [this, view_id](u32) {
            JsonObject cmd;
            cmd.set("type"sv, "page.screenshot"_string);
            cmd.set("tabId"sv, String::number(view_id));
            emit_command(cmd);
        });
    }
    add_inspect_element_action(menu, menu.items, view_id, request);
}

void RunePageMenus::populate_selected_text_link_menu(ContextMenuState& menu, u64 view_id, ContextMenuRequest const& request, URL::URL const& url)
{
    add_look_up_action(menu, menu.items, view_id, request);
    add_open_url_actions(menu, menu.items, view_id, url, {});
    add_separator(menu.items);
    add_text_edit_actions(menu, menu.items, view_id, request.is_editable, true);
    add_separator(menu.items);
    add_search_action(menu, menu.items, view_id, request.selected_text);
    add_copy_link_to_highlight_action(menu, menu.items, request);
    add_inspect_element_action(menu, menu.items, view_id, request);
}

void RunePageMenus::populate_link_menu(ContextMenuState& menu, u64 view_id, ContextMenuRequest const& request)
{
    add_link_actions(menu, menu.items, view_id, *request.link_navigation);
    add_copy_link_to_highlight_action(menu, menu.items, request);
    add_inspect_element_action(menu, menu.items, view_id, request);
}

void RunePageMenus::populate_image_menu(ContextMenuState& menu, u64 view_id, ContextMenuRequest const& request)
{
    auto const& navigation = *request.navigation;
    auto url = navigation.url;

    if (request.link_navigation.has_value()) {
        add_link_actions(menu, menu.items, view_id, *request.link_navigation);
        add_separator(menu.items);
    }
    add_open_in_new_tab_action(menu, menu.items, view_id, "Open Image in New Tab"sv, url, navigation);
    add_action(menu, menu.items, "Open Image"_string, [this, view_id, navigation](u32) {
        m_hub.async_view_load_navigation(view_id, navigation);
    });
    add_separator(menu.items);
    add_action(menu, menu.items, "Copy Image"_string, [this, view_id](u32) {
        m_hub.async_view_copy_context_menu_image(view_id);
    }, request.image_can_be_copied);
    add_copy_url_action(menu, menu.items, "Copy Image Address"sv, url);
    add_action(menu, menu.items, "Download Image"_string, [this, view_id, url, image_mime_type = request.image_mime_type](u32) {
        m_hub.async_view_download_url(view_id, url, false, image_mime_type);
    });
    add_action(menu, menu.items, "Save Image As…"_string, [this, view_id, url, image_mime_type = request.image_mime_type](u32) {
        m_hub.async_view_download_url(view_id, url, true, image_mime_type);
    });
    add_inspect_element_action(menu, menu.items, view_id, request);
}

void RunePageMenus::populate_media_menu(ContextMenuState& menu, u64 view_id, ContextMenuRequest const& request)
{
    auto const& media = *request.media;

    auto send = [this, view_id](ContextMenuMediaAction action) {
        return [this, view_id, action](u32) {
            m_hub.async_view_do_context_menu_media_action(view_id, action);
        };
    };

    add_action(menu, menu.items, media.is_playing ? "Pause"_string : "Play"_string, send(ContextMenuMediaAction::TogglePlay));
    add_action(menu, menu.items, media.is_muted ? "Unmute"_string : "Mute"_string, send(ContextMenuMediaAction::ToggleMute));
    add_action(menu, menu.items, media.has_user_agent_controls ? "Hide Controls"_string : "Show Controls"_string, send(ContextMenuMediaAction::ToggleControls));
    add_action(menu, menu.items, "Loop"_string, send(ContextMenuMediaAction::ToggleLoop), true, true, media.is_looping);

    if (media.playback_rate.has_value()) {
        menu.items.append(MenuItem {
            .kind = MenuItem::Kind::PlaybackSpeed,
            .id = next_item_id(),
            .label = "Playback Speed"_string,
            .playback_rate = *media.playback_rate,
        });
    }

    if (media.is_video && m_show_advanced_debug_menu)
        add_action(menu, menu.items, "Statistics"_string, send(ContextMenuMediaAction::ToggleStatistics), true, true, media.is_showing_statistics);

    add_separator(menu.items);
    if (media.is_picture_in_picture)
        add_action(menu, menu.items, "Exit Picture in Picture"_string, send(ContextMenuMediaAction::TogglePictureInPicture));
    else if (media.can_enter_picture_in_picture)
        add_action(menu, menu.items, "Picture in Picture"_string, send(ContextMenuMediaAction::TogglePictureInPicture));

    if (media.is_video && media.is_fullscreen)
        add_action(menu, menu.items, "Exit Full Screen"_string, send(ContextMenuMediaAction::ToggleFullscreen));
    else if (media.is_video)
        add_action(menu, menu.items, "Full Screen"_string, send(ContextMenuMediaAction::ToggleFullscreen));

    add_separator(menu.items);
    if (media.media_url.has_value()) {
        auto url = *media.media_url;
        if (request.navigation.has_value()) {
            add_open_in_new_tab_action(menu, menu.items, view_id, media.is_video ? "Open Video in New Tab"sv : "Open Audio in New Tab"sv, url, request.navigation);
            add_action(menu, menu.items, media.is_video ? "Open Video"_string : "Open Audio"_string, [this, view_id, navigation = *request.navigation](u32) {
                m_hub.async_view_load_navigation(view_id, navigation);
            });
        }
        add_copy_url_action(menu, menu.items, media.is_video ? "Copy Video Address"sv : "Copy Audio Address"sv, url);
    }
    add_inspect_element_action(menu, menu.items, view_id, request);
}

void RunePageMenus::close_select_dropdown_and_report(Optional<u32> selected_item_id)
{
    if (!m_select_dropdown.has_value())
        return;
    auto view_id = m_select_dropdown->view_id;
    auto request_id = m_select_dropdown->request_id;
    m_select_dropdown.clear();
    m_hub.async_view_select_dropdown_closed(view_id, request_id, selected_item_id);
}

void RunePageMenus::close_select_dropdown_without_reporting()
{
    m_select_dropdown.clear();
}

void RunePageMenus::view_state_changed(u64 view_id, Hub::ViewState const& state)
{
    auto& view = ensure_view(view_id);
    view.url = state.url;
    view.can_navigate_back = state.can_navigate_back;
    view.can_navigate_forward = state.can_navigate_forward;
    view.can_view_source = state.can_view_source;
    view.can_report_website_issue = state.can_report_website_issue;
}

void RunePageMenus::view_url_change(u64 view_id, URL::URL url)
{
    ensure_view(view_id).url = move(url);
}

void RunePageMenus::view_request_context_menu(u64 view_id, ContextMenuRequest request)
{
    auto const& view = ensure_view(view_id);
    if (view.url.scheme() == "about"sv && view.url != URL::about_blank() && view.url != URL::about_srcdoc())
        return;

    // Opening a context menu dismisses any open select dropdown first.
    close_select_dropdown_and_report({});

    auto scale = effective_scale();
    ContextMenuState menu;
    menu.id = MUST(String::formatted("ctx-{}", m_next_menu_id++));
    menu.view_id = view_id;
    menu.x = static_cast<double>(m_viewport_rect.x()) + static_cast<double>(request.widget_position.x()) / static_cast<double>(scale);
    menu.y = static_cast<double>(m_viewport_rect.y()) + static_cast<double>(request.widget_position.y()) / static_cast<double>(scale);

    switch (request.kind) {
    case ContextMenuKind::Page:
        if (request.selected_text.has_value()) {
            if (auto url = WebView::url_from_text(*request.selected_text); url.has_value()) {
                populate_selected_text_link_menu(menu, view_id, request, *url);
                break;
            }
        }
        populate_page_menu(menu, view_id, view, request);
        break;
    case ContextMenuKind::Link:
        if (request.link_navigation.has_value())
            populate_link_menu(menu, view_id, request);
        else
            populate_page_menu(menu, view_id, view, request);
        break;
    case ContextMenuKind::Image:
        if (request.navigation.has_value())
            populate_image_menu(menu, view_id, request);
        else
            populate_page_menu(menu, view_id, view, request);
        break;
    case ContextMenuKind::Media:
        if (request.media.has_value())
            populate_media_menu(menu, view_id, request);
        else
            populate_page_menu(menu, view_id, view, request);
        break;
    }

    add_extension_items(menu, menu.items, view_id, request);
    normalize_separators(menu.items);

    if (menu.items.is_empty()) {
        if (m_context_menu.has_value()) {
            m_context_menu.clear();
            notify_change();
        }
        return;
    }

    m_context_menu = move(menu);
    notify_change();
}

void RunePageMenus::view_did_make_link_to_highlight(u64 view_id, Optional<URL::URL> url)
{
    if (!m_context_menu.has_value() || m_context_menu->view_id != view_id)
        return;
    if (!m_context_menu->link_to_highlight_item_id.has_value())
        return;

    m_context_menu->link_to_highlight_url = move(url);
    bool enabled = m_context_menu->link_to_highlight_url.has_value();
    if (auto* item = find_item_by_id(m_context_menu->items, *m_context_menu->link_to_highlight_item_id)) {
        if (item->enabled != enabled) {
            item->enabled = enabled;
            notify_change();
        }
    }
}

void RunePageMenus::view_request_select_dropdown(u64 view_id, u64 request_id, Gfx::IntRect select_rect, float item_font_size, Vector<Web::HTML::SelectItem> items)
{
    bool is_datalist = !items.is_empty() && items.first().has<Web::HTML::DataListSuggestion>();

    // Dismiss any open context menu when a select dropdown opens.
    m_context_menu.clear();

    // If a dropdown for a *different* view was open, report it closed before replacing.
    if (m_select_dropdown.has_value() && m_select_dropdown->view_id != view_id)
        close_select_dropdown_and_report({});

    auto scale = effective_scale();
    SelectDropdownState dropdown;
    dropdown.id = (m_select_dropdown.has_value() && m_select_dropdown->view_id == view_id)
        ? m_select_dropdown->id
        : MUST(String::formatted("sel-{}", m_next_menu_id++));
    dropdown.view_id = view_id;
    dropdown.request_id = request_id;
    dropdown.is_datalist = is_datalist;
    dropdown.x = static_cast<double>(m_viewport_rect.x()) + static_cast<double>(select_rect.x()) / static_cast<double>(scale);
    dropdown.y = static_cast<double>(m_viewport_rect.y()) + static_cast<double>(select_rect.y()) / static_cast<double>(scale);
    dropdown.width = static_cast<double>(select_rect.width()) / static_cast<double>(scale);
    dropdown.height = static_cast<double>(select_rect.height()) / static_cast<double>(scale);
    dropdown.item_font_size = item_font_size > 0.0f ? item_font_size : 13.0f;

    auto append_option = [&](Web::HTML::SelectItemOption const& option, bool indented) {
        JsonObject obj;
        obj.set("kind"sv, "option"_string);
        obj.set("itemId"sv, static_cast<u64>(option.id));
        obj.set("label"sv, option.label.to_utf8_but_should_be_ported_to_utf16());
        obj.set("value"sv, option.value.to_utf8_but_should_be_ported_to_utf16());
        obj.set("selected"sv, option.selected);
        obj.set("disabled"sv, option.disabled);
        obj.set("indented"sv, indented);
        dropdown.items.must_append(move(obj));
    };

    for (auto const& item : items) {
        if (item.has<Web::HTML::SelectItemOptionGroup>()) {
            auto const& group = item.get<Web::HTML::SelectItemOptionGroup>();
            JsonObject header;
            header.set("kind"sv, "group"_string);
            header.set("label"sv, group.label.to_utf8_but_should_be_ported_to_utf16());
            dropdown.items.must_append(move(header));
            for (auto const& option : group.items)
                append_option(option, true);
        } else if (item.has<Web::HTML::SelectItemOption>()) {
            append_option(item.get<Web::HTML::SelectItemOption>(), false);
        } else if (item.has<Web::HTML::SelectItemSeparator>()) {
            JsonObject sep;
            sep.set("kind"sv, "separator"_string);
            dropdown.items.must_append(move(sep));
        } else if (item.has<Web::HTML::DataListSuggestion>()) {
            auto const& suggestion = item.get<Web::HTML::DataListSuggestion>();
            JsonObject obj;
            obj.set("kind"sv, "suggestion"_string);
            obj.set("itemId"sv, static_cast<u64>(suggestion.id));
            obj.set("value"sv, suggestion.value.to_utf8_but_should_be_ported_to_utf16());
            obj.set("label"sv, suggestion.label.to_utf8_but_should_be_ported_to_utf16());
            obj.set("highlighted"sv, suggestion.highlighted);
            dropdown.items.must_append(move(obj));
        }
    }

    m_select_dropdown = move(dropdown);
    notify_change();
}

void RunePageMenus::view_close_select_dropdown(u64 view_id)
{
    if (!m_select_dropdown.has_value() || m_select_dropdown->view_id != view_id)
        return;
    close_select_dropdown_without_reporting();
    notify_change();
}

void RunePageMenus::view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason)
{
    bool changed = false;
    if (m_context_menu.has_value() && m_context_menu->view_id == view_id) {
        m_context_menu.clear();
        changed = true;
    }
    if (m_select_dropdown.has_value() && m_select_dropdown->view_id == view_id) {
        close_select_dropdown_without_reporting();
        changed = true;
    }
    if (changed)
        notify_change();
}

void RunePageMenus::remove_view(u64 view_id)
{
    m_views.remove(view_id);
    bool changed = false;
    if (m_context_menu.has_value() && m_context_menu->view_id == view_id) {
        m_context_menu.clear();
        changed = true;
    }
    if (m_select_dropdown.has_value() && m_select_dropdown->view_id == view_id) {
        close_select_dropdown_without_reporting();
        changed = true;
    }
    if (changed)
        notify_change();
}

bool RunePageMenus::command(JsonObject const& data)
{
    auto type = data.get_string("type"sv).value_or(String {});
    if (!type.is_one_of("page-menu.invoke"sv, "page-menu.playback-rate"sv, "page-menu.close"sv, "page-select.choose"sv, "page-select.close"sv))
        return false;

    if (type == "page-menu.close"sv) {
        if (!m_context_menu.has_value())
            return true;
        auto id = data.get_string("id"sv);
        if (id.has_value() && !id->is_empty() && *id != m_context_menu->id)
            return true;
        m_context_menu.clear();
        notify_change();
        return true;
    }

    if (type == "page-menu.playback-rate"sv) {
        if (!m_context_menu.has_value())
            return true;
        auto id = data.get_string("id"sv);
        if (id.has_value() && !id->is_empty() && *id != m_context_menu->id)
            return true;
        auto rate_val = data.get("rate"sv);
        if (!rate_val.has_value())
            return true;
        auto rate = rate_val->get_double_with_precision_loss();
        if (!rate.has_value() || !std::isfinite(*rate) || !(*rate > 0.0) || *rate > 16.0)
            return true;
        m_hub.async_view_set_context_menu_media_playback_rate(m_context_menu->view_id, *rate);
        if (update_playback_rate_item(m_context_menu->items, *rate))
            notify_change();
        return true;
    }

    if (type == "page-menu.invoke"sv) {
        if (!m_context_menu.has_value())
            return true;
        auto id = data.get_string("id"sv);
        if (id.has_value() && !id->is_empty() && *id != m_context_menu->id)
            return true;
        auto item_id = data.get_string("itemId"sv);
        if (!item_id.has_value() || item_id->is_empty())
            return true;
        auto modifiers = data.get_integer<u32>("modifiers"sv).value_or(0u);

        auto* item = find_item_by_id(m_context_menu->items, *item_id);
        if (!item || !item->enabled)
            return true;

        auto action_it = m_context_menu->actions.find(*item_id);
        Function<void(u32)> action;
        if (action_it != m_context_menu->actions.end())
            action = move(action_it->value);

        // Keep link_to_highlight_url alive for the action if needed, then dismiss the menu.
        auto menu_copy_url = m_context_menu->link_to_highlight_url;
        auto is_highlight_item = m_context_menu->link_to_highlight_item_id == *item_id;
        m_context_menu.clear();
        notify_change();

        if (is_highlight_item) {
            if (menu_copy_url.has_value())
                copy_text(WebView::url_text_to_copy(*menu_copy_url));
            return true;
        }
        if (action)
            action(modifiers);
        return true;
    }

    if (type == "page-select.close"sv) {
        if (!m_select_dropdown.has_value())
            return true;
        auto id = data.get_string("id"sv);
        if (id.has_value() && !id->is_empty() && *id != m_select_dropdown->id)
            return true;
        close_select_dropdown_and_report({});
        notify_change();
        return true;
    }

    if (type == "page-select.choose"sv) {
        if (!m_select_dropdown.has_value())
            return true;
        auto id = data.get_string("id"sv);
        if (id.has_value() && !id->is_empty() && *id != m_select_dropdown->id)
            return true;
        auto item_id = data.get_integer<u32>("itemId"sv);
        if (!item_id.has_value())
            return true;
        close_select_dropdown_and_report(*item_id);
        notify_change();
        return true;
    }

    return false;
}

void RunePageMenus::append_snapshot(JsonObject& state) const
{
    if (m_context_menu.has_value() && (m_active_view == 0 || m_context_menu->view_id == m_active_view)) {
        JsonObject menu;
        menu.set("id"sv, m_context_menu->id);
        menu.set("tabId"sv, String::number(m_context_menu->view_id));
        menu.set("x"sv, m_context_menu->x);
        menu.set("y"sv, m_context_menu->y);
        menu.set("items"sv, serialize_items(m_context_menu->items));
        state.set("pageContextMenu"sv, move(menu));
    }

    if (m_select_dropdown.has_value() && (m_active_view == 0 || m_select_dropdown->view_id == m_active_view)) {
        JsonObject dropdown;
        dropdown.set("id"sv, m_select_dropdown->id);
        dropdown.set("tabId"sv, String::number(m_select_dropdown->view_id));
        dropdown.set("requestId"sv, m_select_dropdown->request_id);
        dropdown.set("kind"sv, m_select_dropdown->is_datalist ? "datalist"_string : "select"_string);
        dropdown.set("x"sv, m_select_dropdown->x);
        dropdown.set("y"sv, m_select_dropdown->y);
        dropdown.set("width"sv, m_select_dropdown->width);
        dropdown.set("height"sv, m_select_dropdown->height);
        dropdown.set("fontSize"sv, static_cast<double>(m_select_dropdown->item_font_size));
        dropdown.set("items"sv, m_select_dropdown->items);
        state.set("pageSelectDropdown"sv, move(dropdown));
    }
}

} // namespace Ladybird
