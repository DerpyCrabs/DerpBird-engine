/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Base64.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Random.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGfx/Color.h>
#include <LibURL/Origin.h>
#include <LibURL/URL.h>
#include <LibWebCommon/HTML/ColorPickerUpdateState.h>
#include <LibWebCommon/Permissions/Permissions.h>
#include <LibWebCommon/SecureContexts/AbstractOperations.h>
#include <LibWebView/PasskeyPrompts.h>
#include <LibWebView/ViewImplementation.h>
#include <LibWebView/WebUI.h>

namespace Ladybird {

// Manages per-view Hub dialog requests (JS dialogs, beforeunload, external URL,
// HTTP/navigation auth, permissions, color/date pickers, paste confirmation,
// and security key PIN) using Rune chrome dialog JSON and HubServerEndpoint::Proxy.
class RuneDialogs {
    AK_MAKE_NONCOPYABLE(RuneDialogs);
    AK_MAKE_NONMOVABLE(RuneDialogs);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneDialogs(HubServerEndpoint::Proxy& hub)
        : m_hub(hub)
    {
    }

    ~RuneDialogs()
    {
        on_change = {};
        auto notices = move(m_notices);
        for (auto& notice : notices) {
            if ((is_extension_prompt(notice) || notice.kind == Kind::Confirm) && notice.on_answer)
                notice.on_answer(false, {}, false);
        }
        for (auto& [view_id, view] : m_views) {
            if (view->page_dialog.has_value() && view->page_dialog->kind == Kind::HttpAuth)
                m_hub.async_view_http_authentication_closed(view->page_dialog->request_id, {});
        }
        m_views.clear();
    }

    Function<void()> on_change;

    void confirm_stop_downloads(Function<void(bool)> answer)
    {
        m_notices.append(make_dialog(Kind::Confirm, "downloads"_string, "Quit DerpBird?"_string,
            "Some downloads can’t be resumed. Quitting will cancel them."_string, {}, "Quit"_string, false, 0,
            [answer = move(answer)](bool accepted, String const&, bool) { answer(accepted); }));
        notify_change();
    }

    void show_saved_file(String name, ByteString path, Function<void()> reveal)
    {
        if (m_notices.size() >= 16)
            return;
        auto title = MUST(String::formatted("{} saved", name));
        m_notices.append(make_dialog(Kind::Alert, "download"_string, move(title), String::from_utf8_with_replacement_character(path), {}, "Open folder"_string, false, 0,
            [reveal = move(reveal)](bool accepted, String const&, bool) {
                if (accepted)
                    reveal();
            }));
        notify_change();
    }

    void extension_install_prompt(Hub::ExtensionInstallPrompt prompt)
    {
        if (m_notices.size() >= 16) {
            m_hub.async_answer_extension_install(prompt.request_id, false);
            return;
        }
        StringBuilder text;
        append_permissions(text, prompt.intro, prompt.groups);
        if (prompt.kept_intro.has_value())
            append_permissions(text, *prompt.kept_intro, prompt.kept_groups);
        StringBuilder warning;
        if (prompt.replaces_folder_copy)
            warning.append("Replaces the copy loaded from a folder and erases its data."sv);
        if (!prompt.notice.is_empty()) {
            if (!warning.is_empty())
                warning.append('\n');
            warning.append(prompt.notice);
        }
        auto action = prompt.is_reapproval ? "Allow"_string : prompt.is_update ? "Update"_string : "Add"_string;
        auto kind = prompt.is_signed ? "extension-install"_string : "extension-unsigned"_string;
        m_notices.append(make_dialog(Kind::ExtensionInstall, move(kind), move(prompt.title), MUST(text.to_string()), move(prompt.version_line), move(action), false, prompt.request_id,
            [this, id = prompt.request_id](bool accepted, String const&, bool) { m_hub.async_answer_extension_install(id, accepted); }));
        m_notices.last().state.set("warning"sv, MUST(warning.to_string()));
        notify_change();
    }

    void extension_permission_prompt(Hub::ExtensionPermissionPrompt prompt)
    {
        if (m_notices.size() >= 16) {
            m_hub.async_answer_extension_permission_prompt(prompt.request_id, false);
            return;
        }
        StringBuilder text;
        append_permissions(text, prompt.intro, prompt.groups);
        m_notices.append(make_dialog(Kind::ExtensionPermission, "extension-permission"_string, move(prompt.title), MUST(text.to_string()), {}, "Allow"_string, false, prompt.request_id,
            [this, id = prompt.request_id](bool accepted, String const&, bool) { m_hub.async_answer_extension_permission_prompt(id, accepted); }));
        notify_change();
    }

    void extension_permission_prompt_close(u64 id)
    {
        if (m_notices.remove_first_matching([&](auto& dialog) { return dialog.kind == Kind::ExtensionPermission && dialog.request_id == id; }))
            notify_change();
    }

    // Only the local chrome event path can grant an extension new privileges.
    bool handle_extension_answer(JsonObject const& data)
    {
        if (m_notices.is_empty() || data.get_string("type"sv) != "dialog.answer"sv)
            return false;
        auto& current = m_notices.first();
        if (!is_extension_prompt(current) || data.get_string("id"sv) != current.id)
            return false;
        bool accepted = data.get_bool("accepted"sv).value_or(false);
        if (accepted && current.state.get_string("kind"sv) == "extension-unsigned"sv && !data.get_bool("trusted"sv).value_or(false))
            return true;
        auto notice = m_notices.take_first();
        notice.on_answer(accepted, {}, false);
        notify_change();
        return true;
    }

    void show_application_error(String message, String title = "DerpBird"_string)
    {
        if (m_notices.size() >= 16)
            return;
        m_notices.append(make_dialog(Kind::Alert, "alert"_string, move(title), move(message), {}, "OK"_string, false, 0, {}));
        notify_change();
    }

    JsonValue state(u64 active_view) const
    {
        if (!m_notices.is_empty())
            return JsonValue { m_notices.first().state };
        auto it = m_views.find(active_view);
        if (it == m_views.end())
            return {};
        auto const& view = *it->value;
        if (view.page_dialog.has_value())
            return JsonValue { view.page_dialog->state };
        if (view.permission_dialog.has_value())
            return JsonValue { view.permission_dialog->state };
        return {};
    }

    void sign_in(u64 view_id, String const& id, String const& value)
    {
        auto it = m_views.find(view_id);
        if (!m_notices.is_empty() || it == m_views.end())
            return;
        auto& view = *it->value;
        if (view.page_dialog.has_value() && view.page_dialog->id == id
            && (view.page_dialog->kind == Kind::HttpAuth || view.page_dialog->kind == Kind::NavigationAuth))
            complete_page_dialog(view_id, view, true, value, false);
    }

    bool command(JsonObject const& data)
    {
        auto type = data.get_string("type"sv).value_or(String {});
        if (type == "dialog.auth-fill"sv)
            return true; // Only the local input queue may choose a saved login.
        if (!type.is_one_of("dialog.answer"sv, "dialog.edit"sv))
            return false;

        auto id = data.get_string("id"sv);
        if (!id.has_value() || id->is_empty())
            return true;

        if (!m_notices.is_empty() && *id == m_notices.first().id && type == "dialog.answer"sv) {
            if (is_extension_prompt(m_notices.first()))
                return true;
            auto notice = m_notices.take_first();
            if (notice.on_answer)
                notice.on_answer(data.get_bool("accepted"sv).value_or(false), {}, false);
            notify_change();
            return true;
        }

        for (auto& [view_id, view_ptr] : m_views) {
            auto& view = *view_ptr;
            bool is_page = view.page_dialog.has_value() && view.page_dialog->id == *id;
            bool is_perm = !is_page && view.permission_dialog.has_value() && view.permission_dialog->id == *id;
            if (!is_page && !is_perm)
                continue;

            if (type == "dialog.edit"sv) {
                if (auto text = data.get_string("value"sv); text.has_value()) {
                    auto& dialog = is_page ? *view.page_dialog : *view.permission_dialog;
                    dialog.value = *text;
                    dialog.state.set("value"sv, *text);
                    if (dialog.on_edit)
                        dialog.on_edit(*text);
                }
                return true;
            }

            auto accepted = data.get_bool("accepted"sv);
            if (!accepted.has_value())
                return true;

            auto value = data.get_string("value"sv).value_or(String {});
            auto block = data.get_bool("block"sv).value_or(false);
            if (is_page)
                complete_page_dialog(view_id, view, *accepted, value, block);
            else
                complete_permission_dialog(view_id, view, *accepted, value);
            return true;
        }
        return false;
    }

    void remove_view(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto view = move(it->value);
        m_views.remove(it);

        bool had_visible = view->page_dialog.has_value() || view->permission_dialog.has_value();
        if (view->page_dialog.has_value() && view->page_dialog->kind == Kind::HttpAuth)
            m_hub.async_view_http_authentication_closed(view->page_dialog->request_id, {});

        if (had_visible)
            notify_change();
    }

    // --- Incoming HubClientEndpoint view_* methods ---

    void view_state_changed(u64 view_id, Hub::ViewState const& state)
    {
        ensure_view(view_id).url = state.url;
    }

    void view_url_change(u64 view_id, URL::URL url)
    {
        ensure_view(view_id).url = move(url);
    }

    void view_load_finish(u64 view_id, URL::URL url)
    {
        auto& view = ensure_view(view_id);
        view.url = move(url);
        view.suppress_javascript_dialogs_until_navigation = false;
    }

    void view_top_level_navigation_commit(u64 view_id, bool commits_load)
    {
        if (!commits_load)
            return;
        auto& view = ensure_view(view_id);
        reset_document_dialog_state(view);
    }

    void view_browser_history_traversal_complete(u64 view_id)
    {
        auto& view = ensure_view(view_id);
        reset_document_dialog_state(view);
    }

    void view_before_browser_initiated_navigation(u64 view_id)
    {
        auto& view = ensure_view(view_id);
        view.suppress_javascript_dialogs_until_navigation = true;
        if (view.page_dialog.has_value() && is_javascript_dialog(view.page_dialog->kind))
            dismiss_page_dialog(view_id, view);
    }

    void view_page_cover_change(u64 view_id, bool is_covered)
    {
        ensure_view(view_id).page_covered = is_covered;
    }

    void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        view.suppress_javascript_dialogs_until_navigation = false;

        bool changed = false;
        if (view.page_dialog.has_value() && view.page_dialog->kind != Kind::NavigationAuth) {
            if (view.page_dialog->kind == Kind::HttpAuth)
                m_hub.async_view_http_authentication_closed(view.page_dialog->request_id, {});
            view.page_dialog.clear();
            changed = true;
            if (show_waiting_authentication(view_id, view))
                changed = true;
        }

        if (view.permission_dialog.has_value() || !view.queued_permissions.is_empty()) {
            auto pending = move(view.queued_permissions);
            if (view.active_permission.has_value()) {
                auto answer_id = view.active_permission->answer_id;
                view.active_permission.clear();
                view.permission_dialog.clear();
                changed = true;
                m_hub.async_view_answer_permission_request(view_id, answer_id, Web::Permissions::PromptOutcome::Ignored);
            }
            for (auto const& entry : pending)
                m_hub.async_view_answer_permission_request(view_id, entry.answer_id, Web::Permissions::PromptOutcome::Ignored);
        }

        if (changed)
            notify_change();
    }

    void view_request_alert(u64 view_id, Utf16String message)
    {
        auto& view = ensure_view(view_id);
        if (cannot_show_javascript_dialog(view)) {
            m_hub.async_view_alert_closed(view_id);
            return;
        }
        bool offer_block = should_offer_block_further_dialogs(view);
        open_page_dialog(view, Kind::Alert, "alert"_string, javascript_dialog_title(view),
            message.to_utf8_but_should_be_ported_to_utf16(), {}, {}, offer_block, 0,
            [this, view_id](bool, String const&, bool) {
                m_hub.async_view_alert_closed(view_id);
            });
        notify_change();
    }

    void view_request_confirm(u64 view_id, Utf16String message)
    {
        auto& view = ensure_view(view_id);
        if (cannot_show_javascript_dialog(view)) {
            m_hub.async_view_confirm_closed(view_id, false);
            return;
        }
        bool offer_block = should_offer_block_further_dialogs(view);
        open_page_dialog(view, Kind::Confirm, "confirm"_string, javascript_dialog_title(view),
            message.to_utf8_but_should_be_ported_to_utf16(), {}, {}, offer_block, 0,
            [this, view_id](bool accepted, String const&, bool) {
                m_hub.async_view_confirm_closed(view_id, accepted);
            });
        notify_change();
    }

    void view_request_prompt(u64 view_id, Utf16String message, Utf16String default_value)
    {
        auto& view = ensure_view(view_id);
        if (cannot_show_javascript_dialog(view)) {
            m_hub.async_view_prompt_closed(view_id, {});
            return;
        }
        bool offer_block = should_offer_block_further_dialogs(view);
        open_page_dialog(view, Kind::Prompt, "prompt"_string, javascript_dialog_title(view),
            message.to_utf8_but_should_be_ported_to_utf16(),
            default_value.to_utf8_but_should_be_ported_to_utf16(), {}, offer_block, 0,
            [this, view_id](bool accepted, String const& value, bool) {
                if (accepted)
                    m_hub.async_view_prompt_closed(view_id, Utf16String::from_utf8(value));
                else
                    m_hub.async_view_prompt_closed(view_id, {});
            });
        notify_change();
    }

    void view_request_set_prompt_text(u64 view_id, Utf16String message)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        if (!view.page_dialog.has_value() || view.page_dialog->kind != Kind::Prompt)
            return;
        auto text = message.to_utf8_but_should_be_ported_to_utf16();
        view.page_dialog->value = text;
        view.page_dialog->state.set("value"sv, move(text));
        notify_change();
    }

    void view_request_accept_dialog(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        if (!view.page_dialog.has_value())
            return;
        // Accepting an auth dialog programmatically would send empty credentials; dismiss instead.
        if (view.page_dialog->kind == Kind::NavigationAuth || view.page_dialog->kind == Kind::HttpAuth) {
            dismiss_page_dialog(view_id, view);
            return;
        }
        if (is_javascript_dialog(view.page_dialog->kind)) {
            auto value = view.page_dialog->value;
            complete_page_dialog(view_id, view, true, value, false);
        }
    }

    void view_request_dismiss_dialog(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        if (!view.page_dialog.has_value())
            return;
        if (is_javascript_dialog(view.page_dialog->kind)
            || view.page_dialog->kind == Kind::NavigationAuth
            || view.page_dialog->kind == Kind::HttpAuth) {
            dismiss_page_dialog(view_id, view);
        }
    }

    bool cancel_quit_prompt(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end() || !it->value->page_dialog.has_value() || it->value->page_dialog->kind != Kind::BeforeUnload)
            return false;
        complete_page_dialog(view_id, *it->value, false, {}, false);
        return true;
    }

    void view_request_before_unload(u64 view_id, u64 answer_id, String source, bool closing_window, bool quitting)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value() && view.page_dialog->kind == Kind::NavigationAuth)
            dismiss_page_dialog_without_notify(view_id, view);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_answer(view_id, answer_id, false);
            return;
        }
        open_page_dialog(view, Kind::BeforeUnload, closing_window ? "window-close"_string : "leave"_string, move(source),
            "Changes on this page may be lost."_string, {}, quitting ? "Quit"_string : String {}, false, answer_id,
            [this, view_id, answer_id](bool accepted, String const&, bool) {
                if (!accepted) {
                    if (auto it = m_views.find(view_id); it != m_views.end())
                        it->value->suppress_javascript_dialogs_until_navigation = false;
                }
                m_hub.async_view_answer(view_id, answer_id, accepted);
            });
        notify_change();
    }

    void view_request_external_url_confirmation(u64 view_id, u64 answer_id, URL::URL url, URL::Origin initiator_origin, String application_name)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_answer(view_id, answer_id, false);
            return;
        }
        auto initiator = initiator_origin.is_opaque() ? "This page"_string : initiator_origin.serialize();
        auto app = application_name.is_empty() ? "another application"sv : application_name.bytes_as_string_view();
        auto title = application_name.is_empty() ? "Open external application?"_string : MUST(String::formatted("Open {}?", app));
        auto message = MUST(String::formatted("{} wants to open a {} link with {}.\nURL: '{}'", initiator, url.scheme(), app, url));
        auto action = application_name.is_empty() ? "Open"_string : MUST(String::formatted("Open {}", app));

        open_page_dialog(view, Kind::ExternalURL, "external"_string, move(title), move(message), {}, move(action), false, answer_id,
            [this, view_id, answer_id](bool accepted, String const&, bool) {
                m_hub.async_view_answer(view_id, answer_id, accepted);
            });
        notify_change();
    }

    void view_http_authentication(u64 view_id, u64 challenge_id, String origin, bool retry)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_http_authentication_closed(challenge_id, {});
            return;
        }
        auto message = retry ? "Sign-in failed. Check your username and password."_string : String {};
        open_page_dialog(view, Kind::HttpAuth, "http-auth"_string, move(origin), move(message), {}, "Sign in"_string, false, challenge_id,
            [this, challenge_id](bool accepted, String const& value, bool) {
                if (!accepted || !value.contains(':')) {
                    m_hub.async_view_http_authentication_closed(challenge_id, {});
                    return;
                }
                auto encoded = encode_base64(value.bytes());
                if (encoded.is_error()) {
                    m_hub.async_view_http_authentication_closed(challenge_id, {});
                    return;
                }
                auto header = MUST(String::formatted("Basic {}", encoded.value()));
                m_hub.async_view_http_authentication_closed(challenge_id, move(header));
            });
        notify_change();
    }

    void view_request_authentication(u64 view_id, u64 request_id, URL::URL url, bool navigates_top_level_traversable)
    {
        auto& view = ensure_view(view_id);
        if (view.waiting_auth.has_value()) {
            auto old_id = view.waiting_auth->request_id;
            view.waiting_auth.clear();
            m_hub.async_view_authentication_closed(view_id, old_id, Optional<Utf16String> {}, Utf16String {});
        }
        view.waiting_auth = WaitingAuth { request_id, move(url), navigates_top_level_traversable };
        if (show_waiting_authentication(view_id, view))
            notify_change();
    }

    void view_cancel_authentication_request(u64 view_id, u64 request_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        if (view.waiting_auth.has_value() && view.waiting_auth->request_id == request_id)
            view.waiting_auth.clear();
        if (view.page_dialog.has_value()
            && view.page_dialog->kind == Kind::NavigationAuth
            && view.page_dialog->request_id == request_id) {
            view.page_dialog.clear();
            notify_change();
        }
    }

    void view_request_permission(u64 view_id, u64 answer_id, WebView::PermissionPromptRequest request)
    {
        auto& view = ensure_view(view_id);
        view.queued_permissions.append(PendingPermission { answer_id, move(request) });
        if (!view.permission_dialog.has_value()) {
            if (show_next_permission(view_id, view))
                notify_change();
        }
    }

    void view_cancel_permission_prompt(u64 view_id, WebView::PermissionPromptRequest request)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        view.queued_permissions.remove_all_matching([&](auto const& pending) {
            return pending.request.is_same_request_as(request);
        });
        if (view.active_permission.has_value() && view.active_permission->request.is_same_request_as(request)) {
            view.active_permission.clear();
            view.permission_dialog.clear();
            show_next_permission(view_id, view);
            notify_change();
        }
    }

    void view_request_color_picker(u64 view_id, Color current_color)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_color_picker_update(view_id, {}, Web::HTML::ColorPickerUpdateState::Closed);
            return;
        }
        auto initial = current_color.to_utf16_string_without_alpha().to_utf8_but_should_be_ported_to_utf16();
        open_page_dialog(view, Kind::ColorPicker, "color"_string, "Choose a color"_string, {}, move(initial), "Apply"_string, false, 0,
            [this, view_id](bool accepted, String const& value, bool) {
                auto picked = accepted ? Color::from_string(value) : Optional<Color> {};
                m_hub.async_view_color_picker_update(view_id, picked, Web::HTML::ColorPickerUpdateState::Closed);
            });
        view.page_dialog->on_edit = [this, view_id](String const& text) {
            if (auto color = Color::from_string(text); color.has_value())
                m_hub.async_view_color_picker_update(view_id, color, Web::HTML::ColorPickerUpdateState::Update);
        };
        notify_change();
    }

    void view_request_date_picker(u64 view_id, Utf16String input_type, Utf16String value, Utf16String minimum, Utf16String maximum)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_date_picker_closed(view_id, {});
            return;
        }
        auto kind = input_type.to_utf8_but_should_be_ported_to_utf16();
        auto title = kind == "time"sv ? "Choose a time"_string : "Choose a date"_string;
        open_page_dialog(view, Kind::DatePicker, move(kind), move(title), {},
            value.to_utf8_but_should_be_ported_to_utf16(), "Apply"_string, false, 0,
            [this, view_id](bool accepted, String const& text, bool) {
                if (accepted)
                    m_hub.async_view_date_picker_closed(view_id, Utf16String::from_utf8(text));
                else
                    m_hub.async_view_date_picker_closed(view_id, {});
            });
        view.page_dialog->state.set("minimum"sv, minimum.to_utf8_but_should_be_ported_to_utf16());
        view.page_dialog->state.set("maximum"sv, maximum.to_utf8_but_should_be_ported_to_utf16());
        notify_change();
    }

    void view_request_paste_confirmation(u64 view_id, u64 answer_id)
    {
        auto& view = ensure_view(view_id);
        if (view.page_dialog.has_value()) {
            m_hub.async_view_answer(view_id, answer_id, false);
            return;
        }
        open_page_dialog(view, Kind::PasteConfirmation, "confirm"_string, "Allow paste?"_string,
            "This page wants to read from your clipboard."_string, {}, "Paste"_string, false, answer_id,
            [this, view_id, answer_id](bool accepted, String const&, bool) {
                m_hub.async_view_answer(view_id, answer_id, accepted);
            });
        notify_change();
    }

    void view_cancel_paste_confirmation(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        auto& view = *it->value;
        if (view.page_dialog.has_value() && view.page_dialog->kind == Kind::PasteConfirmation)
            complete_page_dialog(view_id, view, false, {}, false);
    }

private:
    enum class Kind : u8 {
        ExtensionInstall,
        ExtensionPermission,
        Alert,
        Confirm,
        Prompt,
        BeforeUnload,
        ExternalURL,
        HttpAuth,
        NavigationAuth,
        ColorPicker,
        DatePicker,
        PasteConfirmation,
        Permission,
    };

    struct Dialog {
        Kind kind;
        String id;
        JsonObject state;
        String value;
        bool offer_block { false };
        u64 request_id { 0 };
        Function<void(bool accepted, String const& value, bool block)> on_answer;
        Function<void(String const& value)> on_edit;
    };

    static bool is_extension_prompt(Dialog const& dialog)
    {
        return dialog.kind == Kind::ExtensionInstall || dialog.kind == Kind::ExtensionPermission;
    }

    static void append_permissions(StringBuilder& text, String const& intro, Vector<Hub::ExtensionPermissionGroup> const& groups)
    {
        if (!text.is_empty())
            text.append("\n\n"sv);
        text.append(intro);
        for (auto const& group : groups) {
            if (!group.heading.is_empty())
                text.appendff("\n\n{}", group.heading);
            for (auto const& line : group.lines)
                text.appendff("\n• {}", line);
        }
    }

    struct WaitingAuth {
        u64 request_id { 0 };
        URL::URL url;
        bool navigates_top_level_traversable { false };
    };

    struct PendingPermission {
        u64 answer_id { 0 };
        WebView::PermissionPromptRequest request;
    };

    struct ViewDialogs {
        AK_ALLOC_WITH_KMALLOC;
        Optional<URL::URL> url;
        size_t dialogs_shown_by_document { 0 };
        bool dialogs_blocked_for_document { false };
        bool suppress_javascript_dialogs_until_navigation { false };
        bool page_covered { false };
        Optional<Dialog> page_dialog;
        Optional<WaitingAuth> waiting_auth;
        Optional<Dialog> permission_dialog;
        Optional<PendingPermission> active_permission;
        Vector<PendingPermission> queued_permissions;
    };

    static bool is_javascript_dialog(Kind kind)
    {
        return kind == Kind::Alert
            || kind == Kind::Confirm
            || kind == Kind::Prompt
            || kind == Kind::BeforeUnload;
    }

    ViewDialogs& ensure_view(u64 view_id)
    {
        if (auto it = m_views.find(view_id); it != m_views.end())
            return *it->value;
        auto view = make<ViewDialogs>();
        auto& ref = *view;
        m_views.set(view_id, move(view));
        return ref;
    }

    static void reset_document_dialog_state(ViewDialogs& view)
    {
        view.suppress_javascript_dialogs_until_navigation = false;
        view.dialogs_shown_by_document = 0;
        view.dialogs_blocked_for_document = false;
    }

    static bool cannot_show_javascript_dialog(ViewDialogs const& view)
    {
        return view.suppress_javascript_dialogs_until_navigation
            || view.dialogs_blocked_for_document
            || view.page_covered
            || view.page_dialog.has_value();
    }

    static String javascript_dialog_title(ViewDialogs const& view)
    {
        if (!view.url.has_value())
            return "This page says"_string;
        auto origin = view.url->origin();
        if (!origin.is_opaque())
            return MUST(String::formatted("{} says", origin.host().serialize()));
        return MUST(String::formatted("{}:// says", view.url->scheme()));
    }

    static bool should_offer_block_further_dialogs(ViewDialogs& view)
    {
        if (view.url.has_value()
            && view.url->scheme() == "about"sv
            && WebView::WebUI::page_for_host(view.url->serialize_path()).has_value()) {
            return false;
        }
        return view.dialogs_shown_by_document++ > 0;
    }

    static Dialog make_dialog(Kind kind, String chrome_kind, String title, String message, String value, String action, bool offer_block, u64 request_id,
        Function<void(bool, String const&, bool)> on_answer)
    {
        auto id = AK::generate_random_uuid();
        JsonObject state;
        state.set("id"sv, id);
        state.set("kind"sv, move(chrome_kind));
        state.set("title"sv, move(title));
        state.set("message"sv, move(message));
        state.set("value"sv, value);
        state.set("action"sv, move(action));
        if (offer_block)
            state.set("offerBlock"sv, true);
        return Dialog {
            .kind = kind,
            .id = move(id),
            .state = move(state),
            .value = move(value),
            .offer_block = offer_block,
            .request_id = request_id,
            .on_answer = move(on_answer),
            .on_edit = {},
        };
    }

    static void open_page_dialog(ViewDialogs& view, Kind kind, String chrome_kind, String title, String message, String value, String action,
        bool offer_block, u64 request_id, Function<void(bool, String const&, bool)> on_answer)
    {
        view.page_dialog = make_dialog(kind, move(chrome_kind), move(title), move(message), move(value), move(action), offer_block, request_id, move(on_answer));
    }

    void dismiss_page_dialog_without_notify(u64 view_id, ViewDialogs& view)
    {
        if (!view.page_dialog.has_value())
            return;
        auto dialog = view.page_dialog.release_value();
        bool accepted = dialog.kind == Kind::Alert;
        if (dialog.on_answer)
            dialog.on_answer(accepted, dialog.value, false);
        show_waiting_authentication(view_id, view);
    }

    void dismiss_page_dialog(u64 view_id, ViewDialogs& view)
    {
        if (!view.page_dialog.has_value())
            return;
        dismiss_page_dialog_without_notify(view_id, view);
        notify_change();
    }

    void complete_page_dialog(u64 view_id, ViewDialogs& view, bool accepted, String const& value, bool block)
    {
        if (!view.page_dialog.has_value())
            return;
        auto dialog = view.page_dialog.release_value();
        if (block && dialog.offer_block)
            view.dialogs_blocked_for_document = true;
        if (dialog.on_answer)
            dialog.on_answer(accepted, value, block);
        show_waiting_authentication(view_id, view);
        notify_change();
    }

    void complete_permission_dialog(u64 view_id, ViewDialogs& view, bool accepted, String const& value)
    {
        if (!view.permission_dialog.has_value())
            return;
        auto dialog = view.permission_dialog.release_value();
        view.active_permission.clear();
        if (dialog.on_answer)
            dialog.on_answer(accepted, value, false);
        show_next_permission(view_id, view);
        notify_change();
    }

    bool show_waiting_authentication(u64 view_id, ViewDialogs& view)
    {
        if (!view.waiting_auth.has_value() || view.page_dialog.has_value())
            return false;
        auto auth = view.waiting_auth.release_value();
        auto origin = auth.url.origin().serialize();
        bool same_site = auth.navigates_top_level_traversable
            || (view.url.has_value() && auth.url.origin().is_same_site(view.url->origin()));
        auto base_message = same_site
            ? "This site is asking you to sign in."sv
            : "Another site than the one in this tab is asking you to sign in."sv;
        String message;
        if (Web::SecureContexts::is_url_potentially_trustworthy(auth.url) != Web::SecureContexts::Trustworthiness::PotentiallyTrustworthy)
            message = MUST(String::formatted("{} Your connection to it is not private.", base_message));
        else
            message = MUST(String::from_utf8(base_message));

        auto request_id = auth.request_id;
        open_page_dialog(view, Kind::NavigationAuth, "http-auth"_string, move(origin), move(message), {}, "Sign in"_string, false, request_id,
            [this, view_id, request_id](bool accepted, String const& value, bool) {
                auto sv = value.bytes_as_string_view();
                auto colon = sv.find(':');
                if (!accepted || !colon.has_value()) {
                    m_hub.async_view_authentication_closed(view_id, request_id, Optional<Utf16String> {}, Utf16String {});
                    return;
                }
                auto username = Utf16String::from_utf8(sv.substring_view(0, *colon));
                auto password = Utf16String::from_utf8(sv.substring_view(*colon + 1));
                m_hub.async_view_authentication_closed(view_id, request_id, move(username), move(password));
            });
        return true;
    }

    bool show_next_permission(u64 view_id, ViewDialogs& view)
    {
        if (view.permission_dialog.has_value() || view.queued_permissions.is_empty())
            return false;

        auto next = view.queued_permissions.take_first();
        auto const& request = next.request;
        auto answer_id = next.answer_id;

        using Name = Web::Permissions::PermissionName;
        using Outcome = Web::Permissions::PromptOutcome;

        auto feature = request.name == Name::Geolocation ? "location access"sv
            : request.name == Name::Microphone           ? "microphone access"sv
            : request.name == Name::Camera               ? "camera access"sv
                                                         : "notifications"sv;
        auto origin = request.is_file                ? "This file"_string
            : request.top_level_origin.is_opaque()   ? "This page"_string
                                                     : request.top_level_origin.serialize();
        bool notice = request.kind == WebView::PermissionPromptKind::SystemDeniedNotice;
        bool once = request.name != Name::Notifications;

        auto title = MUST(String::formatted("Allow {}?", feature));
        auto message = move(origin);
        if (notice)
            message = MUST(String::formatted("{}\nYour system is blocking {}.", message, feature));
        else if (request.show_os_hint)
            message = MUST(String::formatted("{}\nYour system will also ask for permission.", message));
        auto action = notice ? "Open settings"_string : once ? "Allow while visiting"_string : "Allow"_string;

        view.permission_dialog = make_dialog(Kind::Permission,
            notice ? "permission-notice"_string : "permission"_string,
            move(title), move(message), {}, move(action), false, answer_id,
            [this, view_id, answer_id, notice, once](bool accepted, String const& choice, bool) {
                auto outcome = (!accepted || notice) ? Outcome::Dismissed
                    : choice == "block"sv            ? Outcome::Block
                    : (choice == "once"sv && once)   ? Outcome::AllowOnce
                                                     : Outcome::AllowAlways;
                m_hub.async_view_answer_permission_request(view_id, answer_id, outcome);
            });
        view.permission_dialog->state.set("once"sv, once);

        auto request_copy = next.request;
        view.active_permission = move(next);
        m_hub.async_view_did_show_permission_prompt(view_id, request_copy);
        return true;
    }

    void notify_change()
    {
        if (on_change)
            on_change();
    }

    HubServerEndpoint::Proxy& m_hub;
    Vector<Dialog> m_notices;
    HashMap<u64, NonnullOwnPtr<ViewDialogs>> m_views;
};

}
