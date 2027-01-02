/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/Random.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Utf16View.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibURL/Origin.h>
#include <LibURL/URL.h>
#include <LibWebCommon/HTML/AutoplayPolicy.h>
#include <LibWebCommon/Loader/ContentBlocking.h>
#include <LibWebCommon/Permissions/Permissions.h>
#include <LibWebView/ContentBlocking.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/ViewImplementation.h>

namespace Ladybird {

// Hub-backed Rune port of UI/Qt/Tab.cpp show_site_settings_popover + SiteSettingsPopover.cpp.
class RuneSiteSettings {
    AK_MAKE_NONCOPYABLE(RuneSiteSettings);
    AK_MAKE_NONMOVABLE(RuneSiteSettings);

public:
    AK_ALLOC_WITH_KMALLOC;

    RuneSiteSettings(HubServerEndpoint::Proxy& hub, HashMap<String, bool>& private_force_dark_per_host)
        : m_hub(hub)
        , m_private_force_dark_per_host(private_force_dark_per_host)
    {
    }

    Function<void()> on_change;
    Function<void()> on_private_override_changed;
    Function<void(String)> on_open_url;
    Function<u64()> next_settings_change_id;

    void set_is_private(bool is_private)
    {
        if (m_is_private == is_private)
            return;
        m_is_private = is_private;
        if (m_open)
            notify_change();
    }

    void open(u64 view_id, Hub::ViewState const& state)
    {
        m_open = true;
        m_id = AK::generate_random_uuid();
        m_view_id = view_id;
        m_page_url = state.url;
        m_page_title = state.title.to_utf8_but_should_be_ported_to_utf16();
        m_can_report_website_issue = state.can_report_website_issue;

        if (!state.permission_origin.has_value() || state.permission_origin->is_opaque()) {
            m_has_site = false;
            m_origin = {};
            m_origin_serialized = {};
            m_host = {};
            m_content_blocking = {};
            m_permissions.clear();
        } else {
            m_has_site = true;
            m_origin = *state.permission_origin;
            m_origin_serialized = m_origin->serialize();
            m_host = state.host_for_settings;
            m_content_blocking = state.content_blocking_snapshot;
            capture_observed_permissions(state.site_permission_rows);
        }

        notify_change();
    }

    void update(u64 view_id, Hub::ViewState const& state)
    {
        if (!m_open || view_id != m_view_id)
            return;

        if (m_has_site) {
            if (!state.permission_origin.has_value() || state.permission_origin->is_opaque()
                || !m_origin.has_value() || !state.permission_origin->is_same_origin(*m_origin)) {
                close();
                return;
            }
            m_page_url = state.url;
            m_page_title = state.title.to_utf8_but_should_be_ported_to_utf16();
            m_host = state.host_for_settings;
            m_can_report_website_issue = state.can_report_website_issue;
            m_content_blocking = state.content_blocking_snapshot;
            capture_observed_permissions(state.site_permission_rows);
            notify_change();
            return;
        }

        if (state.url != m_page_url || (state.permission_origin.has_value() && !state.permission_origin->is_opaque())) {
            close();
            return;
        }

        auto next_title = state.title.to_utf8_but_should_be_ported_to_utf16();
        if (next_title != m_page_title) {
            m_page_title = move(next_title);
            notify_change();
        }
    }

    void remove_view(u64 view_id)
    {
        if (m_open && m_view_id == view_id)
            close();
    }

    void close()
    {
        if (!m_open)
            return;
        m_open = false;
        m_id = {};
        m_view_id = 0;
        m_has_site = false;
        m_origin = {};
        m_origin_serialized = {};
        m_host = {};
        m_page_url = {};
        m_page_title = {};
        m_can_report_website_issue = false;
        m_content_blocking = {};
        m_permissions.clear();
        notify_change();
    }

    bool is_open() const { return m_open; }

    void settings_changed(ByteString const& settings_json)
    {
        if (settings_json.is_empty())
            return;

        auto parsed = JsonValue::from_string(settings_json);
        if (parsed.is_error() || !parsed.value().is_object())
            return;

        auto const& root = parsed.value().as_object();

        auto next_autoplay_policy = Web::HTML::AutoplayPolicy::AllowAudioAndVideo;
        HashMap<String, Web::HTML::AutoplayPolicy> next_autoplay_filters;
        if (auto autoplay = root.get_object("autoplay"sv); autoplay.has_value()) {
            if (auto policy = autoplay->get_string("policy"sv); policy.has_value() && policy->is_ascii()) {
                if (auto parsed_policy = Web::HTML::autoplay_policy_from_string(Utf16View::from_ascii(*policy)); parsed_policy.has_value())
                    next_autoplay_policy = *parsed_policy;
            }
            if (auto filters = autoplay->get_array("siteFilters"sv); filters.has_value()) {
                filters->for_each([&](JsonValue const& entry) {
                    if (!entry.is_object())
                        return;
                    auto filter = entry.as_object().get_string("filter"sv);
                    auto policy = entry.as_object().get_string("policy"sv);
                    if (!filter.has_value() || filter->is_empty() || !policy.has_value() || !policy->is_ascii())
                        return;
                    if (auto parsed_policy = Web::HTML::autoplay_policy_from_string(Utf16View::from_ascii(*policy)); parsed_policy.has_value())
                        next_autoplay_filters.set(*filter, *parsed_policy);
                });
            }
        }

        bool next_enable_force_dark = false;
        HashMap<String, bool> next_force_dark_per_host;
        if (auto content_settings = root.get_object("contentSettings"sv); content_settings.has_value()) {
            next_enable_force_dark = content_settings->get_bool("enableForceDark"sv).value_or(false);
            if (auto per_host = content_settings->get_object("forceDarkPerHost"sv); per_host.has_value()) {
                per_host->for_each_member([&](String const& host, JsonValue const& value) {
                    if (!host.is_empty() && value.is_bool())
                        next_force_dark_per_host.set(host, value.as_bool());
                });
            }
        }

        HashTable<String> next_disabled_sites;
        if (auto content_blockers = root.get_object("contentBlockers"sv); content_blockers.has_value()) {
            if (auto sites = content_blockers->get_array("disabledSites"sv); sites.has_value()) {
                sites->for_each([&](JsonValue const& entry) {
                    if (!entry.is_string())
                        return;
                    if (auto host = Web::canonical_content_blocking_host(entry.as_string()); host.has_value())
                        next_disabled_sites.set(host.release_value());
                });
            }
        }

        m_autoplay_policy = next_autoplay_policy;
        m_autoplay_site_filters = move(next_autoplay_filters);
        m_enable_force_dark = next_enable_force_dark;
        m_force_dark_per_host = move(next_force_dark_per_host);
        m_content_blocker_disabled_sites = move(next_disabled_sites);

        if (m_open && m_has_site)
            notify_change();
    }

    JsonValue state() const
    {
        if (!m_open)
            return {};

        JsonObject result;
        result.set("id"sv, m_id);
        result.set("kind"sv, "site-settings"sv);

        if (!m_has_site) {
            auto title = !m_page_title.is_empty() ? m_page_title : m_page_url.serialize();
            result.set("title"sv, move(title));
            result.set("message"sv, explanation_for_page_without_site(m_page_url));

            JsonArray rows;
            rows.must_append(make_row("link.all-site-settings"_string, "All site settings"_string, {}, { "Open"_string }));
            result.set("rows"sv, move(rows));
            return JsonValue { move(result) };
        }

        result.set("title"sv, m_origin_serialized);
        bool insecure = m_origin.has_value()
            && m_origin->scheme() != "https"sv
            && !m_origin->host().is_loopback_or_localhost();
        result.set("message"sv, insecure ? "Connection is not secure"sv : ""sv);

        JsonArray rows;

        for (auto const& permission : m_permissions) {
            Vector<String> choices;
            choices.append("Allow"_string);
            if (permission.one_time_grant_is_live)
                choices.append("Allow this time"_string);
            choices.append("Ask"_string);
            choices.append("Block"_string);
            rows.must_append(make_row(
                permission_row_key(permission.name),
                permission_label(permission.name),
                permission_decision_name(permission.decision),
                move(choices)));
        }

        {
            auto effective_policy = m_autoplay_site_filters.get(m_origin_serialized).value_or(m_autoplay_policy);
            Vector<String> choices;
            if (!m_is_private) {
                choices.append("Allow"_string);
                choices.append("Block audio"_string);
                choices.append("Block"_string);
                choices.append("Default"_string);
            }
            rows.must_append(make_row(
                "autoplay"_string,
                m_is_private ? "Autoplay"_string : MUST(String::formatted("Autoplay · {} by default", autoplay_policy_name(m_autoplay_policy))),
                !m_is_private && !m_autoplay_site_filters.contains(m_origin_serialized) ? "Default"_string : autoplay_policy_name(effective_policy),
                move(choices)));
        }

        {
            Vector<String> choices;
            if (!m_host.is_empty()) {
                choices.append("On"_string);
                choices.append("Off"_string);
            }
            rows.must_append(make_row(
                "force-dark"_string,
                "Force dark mode"_string,
                effective_force_dark() ? "On"_string : "Off"_string,
                move(choices)));
        }

        {
            Vector<String> choices;
            if (!m_is_private && m_content_blocking.can_toggle()) {
                choices.append("On"_string);
                choices.append("Off"_string);
            }
            rows.must_append(make_row(
                "content-blocking"_string,
                "Content blocking"_string,
                m_content_blocking.enabled() ? "On"_string : "Off"_string,
                move(choices)));
        }

        if (m_content_blocking.enabled()) {
            rows.must_append(make_row(
                "blocked-count"_string,
                "Blocked on this page"_string,
                MUST(String::formatted("{}", m_content_blocking.blocked_resources.size())),
                {}));

            static constexpr size_t MAX_BLOCKED_RESOURCE_ROWS = 20;
            size_t count = min(m_content_blocking.blocked_resources.size(), MAX_BLOCKED_RESOURCE_ROWS);
            for (size_t i = 0; i < count; ++i) {
                auto const& resource = m_content_blocking.blocked_resources[i];
                rows.must_append(make_row(
                    MUST(String::formatted("blocked-resource.{}", i)),
                    resource.host,
                    resource.kind,
                    {}));
            }
        }

        if (has_anything_to_reset()) {
            Vector<String> choices;
            choices.append("Reset"_string);
            rows.must_append(make_row(
                "reset-permissions"_string,
                "Reset permissions"_string,
                {},
                move(choices)));
        }

        rows.must_append(make_row(
            "link.all-site-settings"_string,
            "All site settings"_string,
            {},
            { "Open"_string }));

        if (m_content_blocking.enabled()) {
            rows.must_append(make_row(
                "link.filter-lists"_string,
                "Filter lists"_string,
                {},
                { "Open"_string }));
        }

        if (m_can_report_website_issue) {
            rows.must_append(make_row(
                "link.report-broken-site"_string,
                "Report a broken site"_string,
                {},
                { "Report"_string }));
        }

        result.set("rows"sv, move(rows));
        return JsonValue { move(result) };
    }

    bool command(JsonObject const& data)
    {
        auto type = data.get_string("type"sv).value_or({});

        if (type == "dialog.answer"sv) {
            if (!m_open)
                return false;
            auto id = data.get_string("id"sv);
            if (!id.has_value() || *id != m_id)
                return false;
            close();
            return true;
        }

        if (type != "site.choose"sv)
            return false;

        if (!m_open)
            return true;

        auto id = data.get_string("id"sv);
        if (!id.has_value() || *id != m_id)
            return true;

        auto key = data.get_string("key"sv).value_or({});
        auto choice = data.get_string("choice"sv).value_or({});
        if (key.is_empty() || choice.is_empty())
            return true;

        if (key == "link.all-site-settings"sv) {
            if (choice != "Open"sv)
                return true;
            close();
            if (on_open_url)
                on_open_url("about:settings#permissions"_string);
            return true;
        }

        if (!m_has_site || !m_origin.has_value() || m_view_id == 0)
            return true;

        if (key == "link.filter-lists"sv) {
            if (choice != "Open"sv || !m_content_blocking.enabled())
                return true;
            close();
            if (on_open_url)
                on_open_url("about:settings#blocking"_string);
            return true;
        }

        if (key == "link.report-broken-site"sv) {
            if (choice != "Report"sv || !m_can_report_website_issue)
                return true;
            auto view_id = m_view_id;
            close();
            m_hub.async_view_report_website_issue(view_id);
            return true;
        }

        if (key == "content-blocking"sv) {
            if (m_is_private || !m_content_blocking.can_toggle() || !m_content_blocking.site.has_value())
                return true;
            if (!choice.is_one_of("On"sv, "Off"sv))
                return true;
            bool enabled = choice == "On"sv;
            apply_content_blocking_toggle(enabled);
            return true;
        }

        if (key == "force-dark"sv) {
            if (m_host.is_empty() || !choice.is_one_of("On"sv, "Off"sv))
                return true;
            bool enabled = choice == "On"sv;
            apply_force_dark_toggle(enabled);
            return true;
        }

        if (key == "autoplay"sv) {
            if (m_is_private || m_origin_serialized.is_empty())
                return true;
            apply_autoplay_choice(choice);
            return true;
        }

        if (key == "reset-permissions"sv) {
            if (choice != "Reset"sv || !has_anything_to_reset())
                return true;
            apply_reset_permissions();
            return true;
        }

        if (key.bytes_as_string_view().starts_with("permission."sv)) {
            apply_permission_choice(key, choice);
            return true;
        }

        return true;
    }

private:
    static StringView explanation_for_page_without_site(URL::URL const& url)
    {
        if (url.scheme() == "about"sv)
            return "DerpBird pages have no site settings."sv;
        if (url.scheme() == "file"sv)
            return "Files on this computer have no site settings."sv;
        if (url.scheme().is_one_of("http"sv, "https"sv))
            return "This page has no site settings."sv;
        return "Pages that are not from a website have no site settings."sv;
    }

    static String autoplay_policy_name(Web::HTML::AutoplayPolicy policy)
    {
        switch (policy) {
        case Web::HTML::AutoplayPolicy::AllowAudioAndVideo:
            return "Allow"_string;
        case Web::HTML::AutoplayPolicy::BlockAudio:
            return "Block audio"_string;
        case Web::HTML::AutoplayPolicy::BlockAudioAndVideo:
            return "Block"_string;
        }
        VERIFY_NOT_REACHED();
    }


    static String permission_label(Web::Permissions::PermissionName name)
    {
        switch (name) {
        case Web::Permissions::PermissionName::Camera:
            return "Camera"_string;
        case Web::Permissions::PermissionName::Geolocation:
            return "Location"_string;
        case Web::Permissions::PermissionName::Microphone:
            return "Microphone"_string;
        case Web::Permissions::PermissionName::Notifications:
            return "Notifications"_string;
        }
        VERIFY_NOT_REACHED();
    }

    static String permission_row_key(Web::Permissions::PermissionName name)
    {
        return MUST(String::formatted("permission.{}", Web::Permissions::to_string(name)));
    }

    static String permission_decision_name(Optional<WebView::PermissionDecision> decision)
    {
        if (!decision.has_value())
            return "Ask"_string;
        switch (*decision) {
        case WebView::PermissionDecision::Allow:
            return "Allow"_string;
        case WebView::PermissionDecision::AllowOnce:
            return "Allow this time"_string;
        case WebView::PermissionDecision::Block:
            return "Block"_string;
        }
        VERIFY_NOT_REACHED();
    }

    static JsonObject make_row(String key, String label, String value, Vector<String> choices)
    {
        JsonObject row;
        row.set("key"sv, move(key));
        row.set("label"sv, move(label));
        row.set("value"sv, move(value));
        JsonArray choices_array;
        choices_array.ensure_capacity(choices.size());
        for (auto& choice : choices)
            choices_array.must_append(move(choice));
        row.set("choices"sv, move(choices_array));
        return row;
    }

    void capture_observed_permissions(Vector<WebView::SitePermissionRow> const& rows)
    {
        m_permissions.clear();
        for (auto const& row : rows) {
            if (!row.decision.has_value() && !row.requested_by_page)
                continue;
            m_permissions.append(row);
        }
    }

    bool effective_force_dark() const
    {
        if (m_host.is_empty())
            return m_enable_force_dark;
        if (m_is_private) {
            if (auto enabled = m_private_force_dark_per_host.get(m_host); enabled.has_value())
                return *enabled;
        }
        return m_force_dark_per_host.get(m_host).value_or(m_enable_force_dark);
    }

    bool has_anything_to_reset() const
    {
        for (auto const& permission : m_permissions) {
            if (permission.decision.has_value())
                return true;
        }
        if (!m_is_private && m_autoplay_site_filters.contains(m_origin_serialized))
            return true;
        if (!m_host.is_empty()) {
            bool has_force_dark = m_is_private
                ? m_private_force_dark_per_host.contains(m_host)
                : m_force_dark_per_host.contains(m_host);
            if (has_force_dark)
                return true;
        }
        return false;
    }

    void send_settings_patch(JsonObject const& changes)
    {
        if (m_is_private || changes.is_empty())
            return;
        u64 change_id = next_settings_change_id ? next_settings_change_id() : ++m_local_settings_change_id;
        auto serialized = changes.serialized();
        m_hub.async_update_settings(change_id, serialized.bytes_as_string_view());
    }

    void apply_content_blocking_toggle(bool enabled)
    {
        auto host = Web::canonical_content_blocking_host(*m_content_blocking.site);
        if (!host.has_value())
            return;

        if (enabled)
            m_content_blocker_disabled_sites.remove(*host);
        else
            m_content_blocker_disabled_sites.set(*host);

        JsonArray disabled_sites;
        disabled_sites.ensure_capacity(m_content_blocker_disabled_sites.size());
        for (auto const& site : m_content_blocker_disabled_sites)
            disabled_sites.must_append(site);

        JsonObject content_blockers;
        content_blockers.set("disabledSites"sv, move(disabled_sites));
        JsonObject changes;
        changes.set("contentBlockers"sv, move(content_blockers));
        send_settings_patch(changes);

        m_content_blocking.state = enabled ? WebView::ContentBlockingState::Enabled : WebView::ContentBlockingState::SiteDisabled;
        if (!enabled)
            m_content_blocking.blocked_resources.clear();
        m_hub.async_view_reload(m_view_id, WebView::BypassCache::No);
        notify_change();
    }

    void apply_force_dark_toggle(bool enabled)
    {
        if (m_is_private) {
            m_private_force_dark_per_host.set(m_host, enabled);
            m_hub.async_set_private_force_dark_for_host(m_host, enabled);
            if (on_private_override_changed)
                on_private_override_changed();
            notify_change();
            return;
        }

        m_force_dark_per_host.set(m_host, enabled);
        JsonObject per_host;
        per_host.set(m_host, enabled);
        JsonObject content_settings;
        content_settings.set("forceDarkPerHost"sv, move(per_host));
        JsonObject changes;
        changes.set("contentSettings"sv, move(content_settings));
        send_settings_patch(changes);
        notify_change();
    }

    void apply_autoplay_choice(String const& choice)
    {
        Optional<Web::HTML::AutoplayPolicy> chosen_policy;
        bool use_default = false;
        if (choice == "Allow"sv)
            chosen_policy = Web::HTML::AutoplayPolicy::AllowAudioAndVideo;
        else if (choice == "Block audio"sv)
            chosen_policy = Web::HTML::AutoplayPolicy::BlockAudio;
        else if (choice == "Block"sv)
            chosen_policy = Web::HTML::AutoplayPolicy::BlockAudioAndVideo;
        else if (choice == "Default"sv)
            use_default = true;
        else
            return;

        if (use_default)
            m_autoplay_site_filters.remove(m_origin_serialized);
        else
            m_autoplay_site_filters.set(m_origin_serialized, *chosen_policy);

        JsonArray site_filters;
        site_filters.ensure_capacity(m_autoplay_site_filters.size());
        for (auto const& [filter, policy] : m_autoplay_site_filters) {
            JsonObject entry;
            entry.set("filter"sv, filter);
            entry.set("policy"sv, MUST(Web::HTML::autoplay_policy_to_string(policy).to_utf8()));
            site_filters.must_append(move(entry));
        }

        JsonObject autoplay;
        autoplay.set("siteFilters"sv, move(site_filters));
        JsonObject changes;
        changes.set("autoplay"sv, move(autoplay));
        send_settings_patch(changes);
        notify_change();
    }

    void apply_permission_choice(String const& key, String const& choice)
    {
        WebView::SitePermissionRow* target = nullptr;
        for (auto& permission : m_permissions) {
            if (permission_row_key(permission.name) == key) {
                target = &permission;
                break;
            }
        }
        if (!target)
            return;

        Optional<WebView::PermissionDecision> decision;
        if (choice == "Allow"sv) {
            decision = WebView::PermissionDecision::Allow;
        } else if (choice == "Allow this time"sv) {
            if (!target->one_time_grant_is_live)
                return;
            decision = WebView::PermissionDecision::AllowOnce;
        } else if (choice == "Ask"sv) {
            decision = {};
        } else if (choice == "Block"sv) {
            decision = WebView::PermissionDecision::Block;
        } else {
            return;
        }

        m_hub.async_view_set_site_permission(m_view_id, *m_origin, target->name, decision);
        target->decision = decision;
        if (decision != WebView::PermissionDecision::AllowOnce)
            target->one_time_grant_is_live = false;
        notify_change();
    }

    void apply_reset_permissions()
    {
        if (m_is_private) {
            if (!m_host.is_empty() && m_private_force_dark_per_host.remove(m_host)) {
                m_hub.async_set_private_force_dark_for_host(m_host, {});
                if (on_private_override_changed)
                    on_private_override_changed();
            }
        } else {
            JsonObject changes;
            if (m_autoplay_site_filters.remove(m_origin_serialized)) {
                JsonArray site_filters;
                site_filters.ensure_capacity(m_autoplay_site_filters.size());
                for (auto const& [filter, policy] : m_autoplay_site_filters) {
                    JsonObject entry;
                    entry.set("filter"sv, filter);
                    entry.set("policy"sv, MUST(Web::HTML::autoplay_policy_to_string(policy).to_utf8()));
                    site_filters.must_append(move(entry));
                }
                JsonObject autoplay;
                autoplay.set("siteFilters"sv, move(site_filters));
                changes.set("autoplay"sv, move(autoplay));
            }
            if (!m_host.is_empty() && m_force_dark_per_host.remove(m_host)) {
                JsonObject per_host;
                per_host.set(m_host, JsonValue {});
                JsonObject content_settings;
                content_settings.set("forceDarkPerHost"sv, move(per_host));
                changes.set("contentSettings"sv, move(content_settings));
            }
            send_settings_patch(changes);
        }

        m_hub.async_view_reset_site_permissions(m_view_id, *m_origin);
        for (auto& permission : m_permissions) {
            permission.decision = {};
            permission.one_time_grant_is_live = false;
        }
        m_permissions.remove_all_matching([](auto const& permission) {
            return !permission.decision.has_value() && !permission.requested_by_page;
        });
        notify_change();
    }

    void notify_change()
    {
        if (on_change)
            on_change();
    }

    HubServerEndpoint::Proxy& m_hub;
    bool m_is_private { false };
    bool m_open { false };
    String m_id {};
    u64 m_view_id { 0 };
    bool m_has_site { false };
    Optional<URL::Origin> m_origin {};
    String m_origin_serialized {};
    String m_host {};
    URL::URL m_page_url {};
    String m_page_title {};
    bool m_can_report_website_issue { false };
    WebView::ContentBlockingSnapshot m_content_blocking {};
    Vector<WebView::SitePermissionRow> m_permissions {};

    Web::HTML::AutoplayPolicy m_autoplay_policy { Web::HTML::AutoplayPolicy::AllowAudioAndVideo };
    HashMap<String, Web::HTML::AutoplayPolicy> m_autoplay_site_filters {};
    bool m_enable_force_dark { false };
    HashMap<String, bool> m_force_dark_per_host {};
    HashMap<String, bool>& m_private_force_dark_per_host;
    HashTable<String> m_content_blocker_disabled_sites {};
    u64 m_local_settings_change_id { 0 };
};

}
