#pragma once

#include "RuneImage.h"
#include "RunePage.h"
#include "RuneWindow.h"
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <Hub/HubClientEndpoint.h>
#include <LibCore/Timer.h>
#include <LibWebView/ExtensionPopup.h>

namespace Ladybird {

struct RuneExtensionCatalog {
    Vector<Hub::ExtensionAction> actions;
    Vector<String> shortcuts;
    Vector<String> private_shortcuts;
    bool loaded { false };

    static Hub::ExtensionActionState const& state(Hub::ExtensionAction const& action, u64 id)
    {
        for (auto const& tab : action.tabs) {
            if (tab.tab_id == id)
                return tab.state;
        }
        return action.state;
    }

    // One extension can provide both a toolbar action and a side panel.
    static String key(Hub::ExtensionAction const& action)
    {
        return MUST(String::formatted("{}:{}", action.is_sidebar ? "side"sv : "button"sv, action.extension_id));
    }
};

class RuneExtensions {
public:
    RuneExtensions(HubServerEndpoint::Proxy& hub, RuneWindow& window, RuneExtensionCatalog const& catalog)
        : m_hub(hub)
        , m_window(window)
        , m_catalog(catalog)
    {
    }

    struct Panel {
        AK_ALLOC_WITH_KMALLOC;
        String extension;
        NonnullOwnPtr<RunePage> page;
        Gfx::IntSize size;
        Gfx::IntRect card {};
        bool shown { false };
        bool accepts_input { false };
        u64 id() const { return page->view_id(); }
    };

    Function<void()> on_change;
    Function<void(NonnullOwnPtr<RunePage> const&)> wire_page;
    Function<void(bool)> on_focus;
    Function<void()> on_manage;

    void shutdown()
    {
        m_delay->stop();
        if (m_popup)
            m_hub.async_extension_popup_dismissed(m_popup->id());
        for (auto& it : m_sidebars)
            m_hub.async_destroy_view(it.key);
        m_sidebars.clear();
        m_popup.clear();
        m_uploaded_icons.clear();
        m_uploaded_icons_ui = nullptr;
    }

    Panel* panel(u64 id)
    {
        if (m_popup && m_popup->id() == id)
            return m_popup.ptr();
        auto it = m_sidebars.find(id);
        return it == m_sidebars.end() ? nullptr : it->value.ptr();
    }

    Panel* popup() { return m_popup.ptr(); }
    Panel* sidebar() { return m_sidebar ? panel(m_sidebar) : nullptr; }
    u64 focused() const { return m_focused; }
    bool menu_open() const { return m_menu; }
    bool floating() const { return m_menu || m_popup; }

    void window_suspension_changed(bool suspended)
    {
        auto state = suspended ? Web::HTML::VisibilityState::Hidden : Web::HTML::VisibilityState::Visible;
        if (m_popup)
            m_hub.async_view_set_system_visibility_state(m_popup->id(), state);
        if (m_sidebar)
            m_hub.async_view_set_system_visibility_state(m_sidebar, state);
    }

    void focus(u64 id)
    {
        if (id == m_focused)
            return;
        if (m_focused)
            m_hub.async_view_set_has_system_focus(m_focused, false);
        m_focused = id;
        if (on_focus)
            on_focus(id != 0);
        if (id)
            m_hub.async_view_set_has_system_focus(id, m_window.is_focused());
    }

    void dismiss(bool notify = true)
    {
        bool changed = floating();
        m_menu = false;
        m_delay->stop();
        if (m_popup) {
            auto id = m_popup->id();
            if (m_focused == id)
                focus(0);
            m_popup.clear();
            m_hub.async_extension_popup_dismissed(id);
        }
        if (changed && notify && on_change)
            on_change();
    }

    void open_popup(u64 id, String extension, Gfx::IntSize size)
    {
        dismiss(false);
        m_popup = create_panel(id, move(extension), WebView::ExtensionPopup::clamped_size(size));
        // A popup must be able to render and run its initial animation frames
        // before Hub considers it ready to be shown.
        if (!m_window.is_suspended())
            m_hub.async_view_set_system_visibility_state(id, Web::HTML::VisibilityState::Visible);
        if (on_change)
            on_change();
    }

    void show_popup()
    {
        if (!m_popup || m_popup->shown)
            return;
        m_popup->shown = true;
        if (on_change)
            on_change();
        delay_input();
    }

    void resize_popup(Gfx::IntSize size)
    {
        if (!m_popup)
            return;
        m_popup->size = WebView::ExtensionPopup::clamped_size(size);
        if (on_change)
            on_change();
    }

    void open_sidebar(u64 id, String extension)
    {
        m_sidebars.set(id, create_panel(id, move(extension), {}));
        show_sidebar(id, true);
        m_hub.async_extension_sidebar_opened(id);
    }

    void show_sidebar(u64 id, bool visible)
    {
        if (visible && m_sidebar && m_sidebar != id)
            set_sidebar_visible(m_sidebar, false);
        set_sidebar_visible(id, visible);
        if (on_change)
            on_change();
    }

    void close_sidebar(u64 id)
    {
        if (m_focused == id)
            focus(0);
        if (id == m_sidebar)
            m_sidebar = 0;
        if (m_sidebars.remove(id))
            m_hub.async_destroy_view(id);
        if (on_change)
            on_change();
    }

    void update_icons(u8* ui, u64 view, bool priv)
    {
        if (!ui)
            return;
        if (m_uploaded_icons_ui != ui) {
            m_uploaded_icons.clear();
            m_uploaded_icons_ui = ui;
        }
        HashTable<String> active_keys;
        for (auto const& action : m_catalog.actions) {
            if (priv && !action.runs_in_private_windows)
                continue;
            auto const& icon = RuneExtensionCatalog::state(action, view).icon;
            if (!icon.has_value() || !icon->bitmap())
                continue;
            auto key = RuneExtensionCatalog::key(action);
            active_keys.set(key);
            auto const* bitmap = icon->bitmap();
            if (auto it = m_uploaded_icons.find(key); it != m_uploaded_icons.end()
                && it->value.bitmap.ptr() == bitmap
                && it->value.size == bitmap->size()) {
                continue;
            }
            if (!upload_image(ui, key, *bitmap).is_error())
                m_uploaded_icons.set(move(key), UploadedIcon { RefPtr<Gfx::Bitmap const> { bitmap }, bitmap->size() });
        }
        m_uploaded_icons.remove_all_matching([&](String const& key, UploadedIcon const&) {
            return !active_keys.contains(key);
        });
    }

    bool command(JsonObject const& data, u64 view, bool priv)
    {
        auto type = data.get_string("type"sv).value_or(String {});
        if (!type.bytes_as_string_view().starts_with("extension."sv))
            return false;
        if (type == "extension.menu"sv) {
            bool open = !m_menu;
            dismiss(false);
            m_menu = open;
            if (on_change)
                on_change();
        } else if (type == "extension.close-popup"sv) {
            dismiss();
        } else if (type == "extension.close-sidebar"sv && m_sidebar) {
            close_sidebar(m_sidebar);
        } else if (type == "extension.manage"sv) {
            dismiss();
            if (on_manage)
                on_manage();
        } else {
            auto key = data.get_string("id"sv);
            for (auto const& action : m_catalog.actions) {
                if (key != RuneExtensionCatalog::key(action) || (priv && !action.runs_in_private_windows))
                    continue;
                if (type == "extension.pin"sv && !action.is_sidebar) {
                    m_hub.async_set_extension_pinned(action.extension_id, !action.pinned);
                } else if (type == "extension.open"sv && RuneExtensionCatalog::state(action, view).enabled) {
                    dismiss();
                    m_hub.async_extension_action_clicked(view, action.extension_id, action.is_sidebar);
                } else if (type == "extension.options"sv && action.has_options_page) {
                    dismiss();
                    m_hub.async_open_extension_options_page(view, action.extension_id);
                }
                break;
            }
        }
        return true;
    }

    void append_snapshot(JsonObject& state, u64 view, bool priv)
    {
        if (!m_catalog.loaded && !floating() && !m_sidebar)
            return;
        JsonObject extensions;
        JsonArray actions;
        for (auto const& action : m_catalog.actions) {
            auto const& item = RuneExtensionCatalog::state(action, view);
            if ((priv && !action.runs_in_private_windows) || (action.is_page_action && !item.enabled))
                continue;
            JsonObject row;
            row.set("id"sv, RuneExtensionCatalog::key(action));
            if (item.icon.has_value() && item.icon->bitmap())
                row.set("iconKey"sv, fnv1a_64(RuneExtensionCatalog::key(action)));
            row.set("name"sv, action.is_sidebar ? MUST(String::formatted("{} — Sidebar", action.display_name)) : action.display_name);
            row.set("title"sv, item.title);
            row.set("enabled"sv, item.enabled);
            row.set("pinned"sv, action.pinned);
            row.set("canPin"sv, !action.is_sidebar);
            row.set("options"sv, action.has_options_page);
            row.set("badge"sv, item.badge_text);
            if (item.badge_background_color.has_value())
                row.set("badgeBackground"sv, rgba(*item.badge_background_color));
            if (item.badge_text_color.has_value())
                row.set("badgeColor"sv, rgba(*item.badge_text_color));
            actions.must_append(move(row));
        }
        extensions.set("loaded"sv, m_catalog.loaded && (!priv || !actions.is_empty()));
        if (m_menu) {
            m_menu_rect = floating_rect(336, max(1, (int)actions.size()) * 40 + 65);
            extensions.set("menu"sv, geometry(m_menu_rect));
        }
        extensions.set("actions"sv, move(actions));
        auto add_panel = [&](StringView field, Panel* panel) {
            if (!panel || !panel->shown || panel->card.is_empty())
                return;
            auto card = geometry(panel->card);
            String name = panel->extension;
            for (auto const& action : m_catalog.actions) {
                if (action.extension_id == panel->extension) {
                    name = action.display_name;
                    break;
                }
            }
            card.set("name"sv, name);
            extensions.set(field, move(card));
        };
        add_panel("popup"sv, popup());
        add_panel("sidebar"sv, sidebar());
        state.set("extensions"sv, move(extensions));
    }

    Gfx::IntRect layout(Gfx::IntRect rect, bool& changed, bool fullscreen)
    {
        if (m_viewport != rect && floating()) {
            changed = true;
            if (m_popup && m_popup->shown)
                delay_input();
        }
        m_viewport = rect;
        if (auto* side = sidebar()) {
            int width = min(336, rect.width() / 2);
            if (fullscreen || width < 100 || rect.height() <= 36) {
                side->page->set_visible(false);
                if (!side->card.is_empty()) {
                    side->card = {};
                    changed = true;
                }
            } else {
                rect.set_width(rect.width() - width);
                changed |= place(*side, { rect.x() + rect.width(), rect.y(), width, rect.height() });
            }
        }
        if (m_popup) {
            auto size = m_popup->size;
            changed |= place(*m_popup, floating_rect(max(168, size.width()), size.height() + 36));
        }
        return rect;
    }

    bool inside(float x, float y)
    {
        if (m_menu)
            return m_menu_rect.contains((int)x, (int)y);
        return m_popup && m_popup->shown && m_popup->card.contains((int)x, (int)y);
    }

    Panel* hit(float x, float y)
    {
        auto* p = m_menu ? nullptr : m_popup ? popup() : sidebar();
        if (p && p->shown && p->page->is_visible() && p->page->rect().contains((int)x, (int)y))
            return p;
        return nullptr;
    }

private:
    NonnullOwnPtr<Panel> create_panel(u64 id, String extension, Gfx::IntSize size)
    {
        auto page = make<RunePage>(m_window.display(), m_window.surface(), id, m_hub);
        if (wire_page)
            wire_page(page);
        m_hub.async_view_set_presents_from_cpu_memory(id, false);
        return adopt_own(*new Panel { move(extension), move(page), size });
    }

    void delay_input()
    {
        m_popup->accepts_input = false;
        m_delay->restart(AK::Duration::from_milliseconds(400));
    }

    void set_sidebar_visible(u64 id, bool visible)
    {
        auto* side = panel(id);
        if (!side)
            return;
        if (!visible && m_focused == id)
            focus(0);
        side->shown = side->accepts_input = visible;
        if (visible)
            m_sidebar = id;
        else if (m_sidebar == id)
            m_sidebar = 0;
        if (!visible)
            side->page->set_visible(false);
        m_hub.async_view_set_system_visibility_state(id, visible && !m_window.is_suspended() ? Web::HTML::VisibilityState::Visible : Web::HTML::VisibilityState::Hidden);
    }

    bool place(Panel& panel, Gfx::IntRect card)
    {
        auto scale = m_window.scale();
        bool changed = panel.card != card;
        panel.card = card;
        auto& page = *panel.page;
        Gfx::IntRect content { card.x(), card.y() + 36, card.width(), max(1, card.height() - 36) };
        if (page.rect() != content || page.device_pixel_ratio() != scale) {
            page.set_device_pixel_ratio(scale);
            page.set_rect(content);
            m_hub.async_view_set_window_size(panel.id(), { m_window.width(), m_window.height() });
            m_hub.async_view_set_viewport(panel.id(), { (int)(content.width() * scale), (int)(content.height() * scale) }, scale);
        }
        page.set_visible(panel.shown);
        return changed;
    }

    Gfx::IntRect floating_rect(int w, int h) const
    {
        w = min(w, max(1, m_viewport.width() - 16));
        h = min(h, max(37, m_viewport.height() - 16));
        auto x = m_viewport.x() + m_viewport.width() - w - 8;
        auto y = m_viewport.y() > 0 ? m_viewport.y() + 4 : m_viewport.y() + m_viewport.height() - h - 4;
        return { x, y, w, h };
    }

    static u32 rgba(Gfx::Color c) { return (c.value() << 8) | c.alpha(); }

    static JsonObject geometry(Gfx::IntRect rect)
    {
        JsonObject obj;
        obj.set("x"sv, rect.x());
        obj.set("y"sv, rect.y());
        obj.set("width"sv, rect.width());
        obj.set("height"sv, rect.height());
        return obj;
    }

    struct UploadedIcon {
        RefPtr<Gfx::Bitmap const> bitmap;
        Gfx::IntSize size;
    };

    HubServerEndpoint::Proxy& m_hub;
    RuneWindow& m_window;
    RuneExtensionCatalog const& m_catalog;
    Gfx::IntRect m_viewport;
    Gfx::IntRect m_menu_rect;
    bool m_menu { false };
    u64 m_sidebar { 0 };
    u64 m_focused { 0 };
    HashMap<u64, NonnullOwnPtr<Panel>> m_sidebars;
    OwnPtr<Panel> m_popup;
    u8* m_uploaded_icons_ui { nullptr };
    HashMap<String, UploadedIcon> m_uploaded_icons;
    NonnullRefPtr<Core::Timer> m_delay { Core::Timer::create_single_shot(AK::Duration::from_milliseconds(400), [this] {
        if (!m_popup || !m_popup->shown)
            return;
        m_popup->accepts_input = true;
        m_hub.async_extension_popup_did_show(m_popup->id());
        focus(m_popup->id());
    }) };
};

}
