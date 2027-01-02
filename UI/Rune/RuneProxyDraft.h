/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/CharacterTypes.h>
#include <AK/Error.h>
#include <AK/IPv4Address.h>
#include <AK/IPv6Address.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <LibHTTP/Proxy.h>

namespace Ladybird {

class RuneProxyDraft {
public:
    JsonObject options;
    String active;

    ErrorOr<void> edit(JsonObject const& cmd)
    {
        auto action = cmd.get_string("action"sv);
        if (!action.has_value())
            return Error::from_string_literal("Missing proxy edit action");

        JsonObject next_options = options;
        String next_active = active;

        if (*action == "create"sv)
            TRY(apply_create(next_options, cmd));
        else if (*action == "delete"sv)
            TRY(apply_delete(next_options, cmd));
        else if (*action == "rename"sv)
            TRY(apply_rename(next_options, next_active, cmd));
        else if (*action == "server"sv)
            TRY(apply_server(next_options, cmd));
        else if (*action == "default"sv)
            TRY(apply_default(next_options, cmd));
        else if (*action == "rule"sv)
            TRY(apply_rule(next_options, cmd));
        else if (*action == "remove-rule"sv)
            TRY(apply_remove_rule(next_options, cmd));
        else if (*action == "move-rule"sv)
            TRY(apply_move_rule(next_options, cmd));
        else if (*action == "bypass"sv)
            TRY(apply_bypass(next_options, cmd));
        else
            return Error::from_string_literal("Unsupported proxy edit action");

        HTTP::ProxyConfiguration validation;
        TRY(validation.set_omega(move(next_options), move(next_active)));
        options = validation.omega_options();
        active = validation.active_profile();
        return {};
    }

private:
    static ErrorOr<String> profile_key(StringView name)
    {
        if (name.is_empty() || name.length() > 256 || name.is_one_of("direct"sv, "system"sv))
            return Error::from_string_literal("Invalid or reserved proxy profile name");
        return String::formatted("+{}", name);
    }

    static ErrorOr<JsonObject*> find_profile(JsonObject& root, JsonObject const& cmd)
    {
        auto name = cmd.get_string("name"sv);
        if (!name.has_value())
            return Error::from_string_literal("Missing proxy profile name");
        auto key = TRY(profile_key(*name));
        auto profile = root.get_object(key);
        if (!profile.has_value())
            return Error::from_string_literal("Unknown proxy profile");
        return &profile.value();
    }

    static ErrorOr<u32> parse_port(JsonObject const& cmd)
    {
        auto raw = cmd.get("port"sv);
        if (!raw.has_value())
            return Error::from_string_literal("Missing proxy port");
        if (raw->is_string()) {
            auto text = raw->as_string().bytes_as_string_view();
            if (text.is_empty())
                return Error::from_string_literal("Invalid proxy port");
            for (auto ch : text) {
                if (!is_ascii_digit(ch))
                    return Error::from_string_literal("Invalid proxy port");
            }
            auto parsed = text.to_number<u32>();
            if (!parsed.has_value() || *parsed == 0 || *parsed > 65535)
                return Error::from_string_literal("Invalid proxy port");
            return *parsed;
        }
        if (raw->is_integer<u32>()) {
            auto parsed = raw->as_integer<u32>();
            if (parsed == 0 || parsed > 65535)
                return Error::from_string_literal("Invalid proxy port");
            return parsed;
        }
        return Error::from_string_literal("Invalid proxy port");
    }

    static ErrorOr<void> apply_create(JsonObject& root, JsonObject const& cmd)
    {
        auto name = cmd.get_string("name"sv);
        auto profile_type = cmd.get_string("profileType"sv);
        if (!name.has_value())
            return Error::from_string_literal("Missing proxy profile name");
        if (!profile_type.has_value() || !profile_type->is_one_of("FixedProfile"sv, "SwitchProfile"sv, "VirtualProfile"sv))
            return Error::from_string_literal("Unsupported proxy profile type");

        auto key = TRY(profile_key(*name));
        if (root.has(key))
            return Error::from_string_literal("Proxy profile already exists");

        JsonObject profile;
        profile.set("name"sv, *name);
        profile.set("profileType"sv, *profile_type);
        if (*profile_type == "FixedProfile"sv) {
            JsonObject fallback;
            fallback.set("scheme"sv, "http"sv);
            fallback.set("host"sv, "127.0.0.1"sv);
            fallback.set("port"sv, 8080u);
            profile.set("fallbackProxy"sv, move(fallback));
            profile.set("bypassList"sv, JsonArray {});
        } else {
            profile.set("defaultProfileName"sv, "direct"sv);
            if (*profile_type == "SwitchProfile"sv)
                profile.set("rules"sv, JsonArray {});
        }

        root.set(move(key), move(profile));
        return {};
    }

    static ErrorOr<void> apply_delete(JsonObject& root, JsonObject const& cmd)
    {
        auto name = cmd.get_string("name"sv);
        if (!name.has_value())
            return Error::from_string_literal("Missing proxy profile name");
        auto key = TRY(profile_key(*name));
        if (!root.get_object(key).has_value())
            return Error::from_string_literal("Unknown proxy profile");
        root.remove(key);
        return {};
    }

    static ErrorOr<void> apply_rename(JsonObject& root, String& next_active, JsonObject const& cmd)
    {
        auto name = cmd.get_string("name"sv);
        auto value = cmd.get_string("value"sv);
        if (!name.has_value() || !value.has_value())
            return Error::from_string_literal("Missing proxy rename arguments");

        auto old_key = TRY(profile_key(*name));
        auto new_key = TRY(profile_key(*value));
        auto existing = root.get_object(old_key);
        if (!existing.has_value())
            return Error::from_string_literal("Unknown proxy profile");

        if (*name == *value)
            return {};
        if (root.has(new_key))
            return Error::from_string_literal("Proxy profile already exists");

        JsonObject renamed = *existing;
        renamed.set("name"sv, *value);
        root.remove(old_key);
        root.set(move(new_key), move(renamed));

        if (next_active == *name)
            next_active = *value;
        if (auto startup = root.get_string("-startupProfileName"sv); startup.has_value() && *startup == *name)
            root.set("-startupProfileName"sv, *value);

        Vector<String> profile_keys;
        root.for_each_member([&](String const& key, JsonValue const& val) {
            if (key.starts_with('+') && val.is_object())
                profile_keys.append(key);
        });
        for (auto const& key : profile_keys) {
            auto profile = root.get_object(key);
            if (!profile.has_value())
                continue;
            if (auto def = profile->get_string("defaultProfileName"sv); def.has_value() && *def == *name)
                profile->set("defaultProfileName"sv, *value);
            if (auto rules = profile->get_array("rules"sv); rules.has_value()) {
                for (auto& entry : rules->values()) {
                    if (!entry.is_object())
                        continue;
                    auto& rule = entry.as_object();
                    if (auto target = rule.get_string("profileName"sv); target.has_value() && *target == *name)
                        rule.set("profileName"sv, *value);
                }
            }
        }

        if (auto domains = root.get_object("-derpbirdDomainRules"sv); domains.has_value()) {
            Vector<String> matching_hosts;
            domains->for_each_member([&](String const& host, JsonValue const& target) {
                if (target.is_string() && target.as_string() == *name)
                    matching_hosts.append(host);
            });
            for (auto const& host : matching_hosts)
                domains->set(host, *value);
        }

        return {};
    }

    static void clear_field_auth(JsonObject& profile, StringView field)
    {
        auto auth = profile.get_object("auth"sv);
        if (!auth.has_value())
            return;
        // Removing the override alone would silently re-enable shared auth.
        // Keep it only on the other endpoints that actually inherited it.
        if (auto shared = auth->get_object("all"sv); shared.has_value()) {
            for (auto key : { "fallbackProxy"sv, "proxyForHttp"sv, "proxyForHttps"sv, "proxyForFtp"sv }) {
                auto endpoint = profile.get_object(key);
                if (key != field && endpoint.has_value() && endpoint->get_string("scheme"sv) != "direct"sv && !auth->has(key))
                    auth->set(key, *shared);
            }
            auth->remove("all"sv);
        }
        auth->remove(field);
        if (auth->is_empty())
            profile.remove("auth"sv);
    }

    static ErrorOr<void> apply_server(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        if (profile->get_string("profileType"sv) != "FixedProfile"sv)
            return Error::from_string_literal("Proxy servers can only be edited on FixedProfile");

        auto field = cmd.get_string("field"sv);
        if (!field.has_value() || !field->is_one_of("fallbackProxy"sv, "proxyForHttp"sv, "proxyForHttps"sv, "proxyForFtp"sv))
            return Error::from_string_literal("Invalid proxy server field");

        auto scheme_val = cmd.get("scheme"sv);
        if (scheme_val.has_value() && !scheme_val->is_string())
            return Error::from_string_literal("Invalid proxy scheme");
        String scheme = scheme_val.has_value() ? scheme_val->as_string() : String {};

        if (scheme.is_empty()) {
            if (*field == "fallbackProxy"sv)
                return Error::from_string_literal("Fallback proxy scheme is required");
            profile->remove(*field);
            clear_field_auth(*profile, *field);
            return {};
        }

        JsonObject endpoint = profile->get_object(*field).value_or(JsonObject {});
        if (scheme == "direct"sv) {
            endpoint.set("scheme"sv, "direct"sv);
            endpoint.remove("host"sv);
            endpoint.remove("port"sv);
            profile->set(*field, move(endpoint));
            clear_field_auth(*profile, *field);
            return {};
        }

        auto host = cmd.get_string("host"sv);
        if (!host.has_value())
            return Error::from_string_literal("Missing proxy host");
        auto port = TRY(parse_port(cmd));

        endpoint.set("scheme"sv, scheme);
        endpoint.set("host"sv, *host);
        endpoint.set("port"sv, port);
        profile->set(*field, move(endpoint));

        bool has_username = cmd.has("username"sv);
        bool has_password = cmd.has("password"sv);
        if (has_username || has_password) {
            auto user_val = cmd.get("username"sv);
            auto pass_val = cmd.get("password"sv);
            if ((user_val.has_value() && !user_val->is_string()) || (pass_val.has_value() && !pass_val->is_string()))
                return Error::from_string_literal("Invalid proxy credentials");
            String username = user_val.has_value() ? user_val->as_string() : String {};
            String password = pass_val.has_value() ? pass_val->as_string() : String {};
            if (username.is_empty() && password.is_empty()) {
                clear_field_auth(*profile, *field);
            } else {
                JsonObject auth = profile->get_object("auth"sv).value_or(JsonObject {});
                JsonObject credentials = auth.get_object(*field).value_or(JsonObject {});
                credentials.set("username"sv, move(username));
                credentials.set("password"sv, move(password));
                auth.set(*field, move(credentials));
                profile->set("auth"sv, move(auth));
            }
        }

        return {};
    }

    static ErrorOr<void> apply_default(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        auto type = profile->get_string("profileType"sv);
        if (!type.has_value() || !type->is_one_of("SwitchProfile"sv, "VirtualProfile"sv))
            return Error::from_string_literal("Default profile can only be edited on SwitchProfile or VirtualProfile");

        auto target = cmd.get_string("profileName"sv);
        if (!target.has_value())
            return Error::from_string_literal("Missing default proxy profile");

        profile->set("defaultProfileName"sv, *target);
        return {};
    }

    static ErrorOr<void> apply_rule(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        auto type = profile->get_string("profileType"sv);
        if (!type.has_value() || !type->is_one_of("SwitchProfile"sv, "VirtualProfile"sv))
            return Error::from_string_literal("Rules can only be edited on SwitchProfile or VirtualProfile");

        auto index = cmd.get_integer<i64>("index"sv);
        auto condition_type = cmd.get_string("conditionType"sv);
        auto target = cmd.get_string("profileName"sv);
        if (!index.has_value() || !condition_type.has_value() || !target.has_value())
            return Error::from_string_literal("Missing proxy rule arguments");

        JsonArray rules = profile->get_array("rules"sv).value_or(JsonArray {});
        if (*index < 0 || static_cast<u64>(*index) > rules.size())
            return Error::from_string_literal("Proxy rule index out of range");

        auto idx = static_cast<size_t>(*index);
        JsonObject rule = (idx < rules.size() && rules.at(idx).is_object())
            ? rules.at(idx).as_object()
            : JsonObject {};
        JsonObject condition = rule.get_object("condition"sv).value_or(JsonObject {});
        condition.set("conditionType"sv, *condition_type);

        if (condition_type->is_one_of("TrueCondition"sv, "FalseCondition"sv)) {
            condition.remove("pattern"sv);
            condition.remove("ip"sv);
            condition.remove("prefixLength"sv);
        } else if (*condition_type == "IpCondition"sv) {
            auto pattern = cmd.get_string("pattern"sv);
            if (!pattern.has_value())
                return Error::from_string_literal("Missing IP condition pattern");
            auto view = pattern->bytes_as_string_view();
            String ip;
            u32 prefix = 0;
            if (auto slash = view.find('/'); slash.has_value()) {
                ip = TRY(String::from_utf8(view.substring_view(0, *slash)));
                auto prefix_view = view.substring_view(*slash + 1);
                if (prefix_view.is_empty())
                    return Error::from_string_literal("Invalid IP condition");
                for (auto ch : prefix_view) {
                    if (!is_ascii_digit(ch))
                        return Error::from_string_literal("Invalid IP condition");
                }
                auto parsed_prefix = prefix_view.to_number<u32>();
                if (!parsed_prefix.has_value())
                    return Error::from_string_literal("Invalid IP condition");
                prefix = *parsed_prefix;
            } else {
                ip = *pattern;
                if (IPv4Address::from_string(view).has_value())
                    prefix = 32;
                else if (IPv6Address::from_string(view).has_value())
                    prefix = 128;
                else
                    return Error::from_string_literal("Invalid IP condition");
            }
            condition.remove("pattern"sv);
            condition.set("ip"sv, move(ip));
            condition.set("prefixLength"sv, prefix);
        } else {
            auto pattern = cmd.get_string("pattern"sv);
            if (!pattern.has_value())
                return Error::from_string_literal("Missing proxy rule pattern");
            condition.remove("ip"sv);
            condition.remove("prefixLength"sv);
            condition.set("pattern"sv, *pattern);
        }

        rule.set("condition"sv, move(condition));
        rule.set("profileName"sv, *target);
        if (idx == rules.size())
            TRY(rules.append(move(rule)));
        else
            rules.set(idx, move(rule));

        profile->set("rules"sv, move(rules));
        return {};
    }

    static ErrorOr<void> apply_remove_rule(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        auto type = profile->get_string("profileType"sv);
        if (!type.has_value() || !type->is_one_of("SwitchProfile"sv, "VirtualProfile"sv))
            return Error::from_string_literal("Rules can only be edited on SwitchProfile or VirtualProfile");

        auto rules = profile->get_array("rules"sv);
        auto index = cmd.get_integer<i64>("index"sv);
        if (!rules.has_value() || !index.has_value() || *index < 0 || static_cast<u64>(*index) >= rules->size())
            return Error::from_string_literal("Proxy rule index out of range");

        (void)rules->take(static_cast<size_t>(*index));
        return {};
    }

    static ErrorOr<void> apply_move_rule(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        auto type = profile->get_string("profileType"sv);
        if (!type.has_value() || !type->is_one_of("SwitchProfile"sv, "VirtualProfile"sv))
            return Error::from_string_literal("Rules can only be edited on SwitchProfile or VirtualProfile");

        auto rules = profile->get_array("rules"sv);
        auto index = cmd.get_integer<i64>("index"sv);
        auto destination = cmd.get_integer<i64>("destination"sv);
        if (!rules.has_value() || !index.has_value() || !destination.has_value()
            || *index < 0 || static_cast<u64>(*index) >= rules->size()
            || *destination < 0 || static_cast<u64>(*destination) >= rules->size())
            return Error::from_string_literal("Proxy rule index out of range");

        if (*index != *destination) {
            auto item = rules->take(static_cast<size_t>(*index));
            TRY(rules->values().try_insert(static_cast<size_t>(*destination), move(item)));
        }
        return {};
    }

    static ErrorOr<void> apply_bypass(JsonObject& root, JsonObject const& cmd)
    {
        auto* profile = TRY(find_profile(root, cmd));
        if (profile->get_string("profileType"sv) != "FixedProfile"sv)
            return Error::from_string_literal("Bypass list can only be edited on FixedProfile");

        auto value = cmd.get_string("value"sv);
        if (!value.has_value())
            return Error::from_string_literal("Missing proxy bypass list");

        JsonArray bypass_list;
        for (auto line : value->bytes_as_string_view().split_view('\n', SplitBehavior::KeepEmpty)) {
            if (line.ends_with('\r'))
                line = line.substring_view(0, line.length() - 1);
            auto trimmed = line.trim_whitespace();
            if (trimmed.is_empty())
                continue;
            JsonObject condition;
            condition.set("conditionType"sv, "BypassCondition"sv);
            condition.set("pattern"sv, TRY(String::from_utf8(trimmed)));
            TRY(bypass_list.append(move(condition)));
        }

        profile->set("bypassList"sv, move(bypass_list));
        return {};
    }
};

}
