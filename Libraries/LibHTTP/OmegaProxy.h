#pragma once

// Included by Proxy.cpp: ZeroOmega schema 2 routing shared by all RequestServers.
// Keep the original options intact so export preserves extension metadata.
namespace HTTP {

static bool omega_glob(StringView text, StringView pattern)
{
    size_t t = 0, p = 0, star = 0, retry = 0;
    bool has_star = false;
    while (t < text.length()) {
        if (p < pattern.length() && (pattern[p] == '?' || pattern[p] == text[t])) { ++p; ++t; }
        else if (p < pattern.length() && pattern[p] == '*') { has_star = true; star = ++p; retry = t; }
        else if (has_star) { p = star; t = ++retry; }
        else return false;
    }
    while (p < pattern.length() && pattern[p] == '*') ++p;
    return p == pattern.length();
}

struct OmegaMatchContext {
    URL::URL const& url;
    ByteString lowered_host;
    StringView host;
    mutable Optional<String> address;
    mutable Optional<Utf16String> host_utf16;
    mutable Optional<Utf16String> address_utf16;
    mutable Optional<Optional<IPv4Address>> ipv4;
    mutable Optional<Optional<IPv6Address>> ipv6;
    mutable u64 regex_budget { 200'000 };

    explicit OmegaMatchContext(URL::URL const& u)
        : url(u)
    {
        auto view = u.serialized_host();
        bool needs_lowercase = false;
        for (char ch : view) {
            if (ch >= 'A' && ch <= 'Z') {
                needs_lowercase = true;
                break;
            }
        }
        if (needs_lowercase) {
            lowered_host = view.to_byte_string().to_lowercase();
            view = lowered_host.view();
        }
        if (view.starts_with('[') && view.ends_with(']'))
            view = view.substring_view(1, view.length() - 2);
        host = view;
    }

    StringView url_address() const
    {
        if (!address.has_value())
            address = url.serialize();
        return address->bytes_as_string_view();
    }

    Utf16String const& host_utf16_value() const
    {
        if (!host_utf16.has_value())
            host_utf16 = Utf16String::from_utf8(host);
        return *host_utf16;
    }

    Utf16String const& url_address_utf16() const
    {
        if (!address_utf16.has_value())
            address_utf16 = Utf16String::from_utf8(url_address());
        return *address_utf16;
    }

    Optional<IPv4Address> const& host_ipv4() const
    {
        if (!ipv4.has_value())
            ipv4 = IPv4Address::from_string(host);
        return *ipv4;
    }

    Optional<IPv6Address> const& host_ipv6() const
    {
        if (!ipv6.has_value())
            ipv6 = IPv6Address::from_string(host);
        return *ipv6;
    }
};

struct CompiledOmegaCondition {
    enum class Type : u8 {
        True,
        False,
        Keyword,
        HostRegex,
        UrlRegex,
        Ip,
        Bypass,
        HostWildcard,
        UrlWildcard,
    };

    Type type { Type::False };
    ByteString pattern;
    Vector<ByteString> alternatives;
    Optional<regex::ECMAScriptRegex> regex;
    Optional<ByteString> bypass_scheme;
    Optional<u16> bypass_port;
    bool bypass_is_local { false };
    bool bypass_is_cidr { false };
    bool bypass_invalid_port { false };
    bool bypass_leading_dot { false };

    bool matches(OmegaMatchContext const& ctx) const
    {
        switch (type) {
        case Type::True:
            return true;
        case Type::False:
            return false;
        case Type::Keyword:
            return ctx.url.scheme() == "http"sv && ctx.url_address().contains(pattern.view());
        case Type::HostRegex:
            if (!regex.has_value() || ctx.regex_budget == 0)
                return false;
            return regex->search_budgeted(ctx.host_utf16_value(), 0, ctx.regex_budget) == regex::MatchResult::Match;
        case Type::UrlRegex:
            if (!regex.has_value() || ctx.regex_budget == 0)
                return false;
            return regex->search_budgeted(ctx.url_address_utf16(), 0, ctx.regex_budget) == regex::MatchResult::Match;
        case Type::Ip:
            if (auto const& v4 = ctx.host_ipv4(); v4.has_value())
                return address_matches(*v4, pattern.view());
            if (auto const& v6 = ctx.host_ipv6(); v6.has_value())
                return address_matches(*v6, pattern.view());
            return false;
        case Type::Bypass: {
            if (bypass_is_local) {
                if (auto const& v6 = ctx.host_ipv6(); v6.has_value())
                    return *v6 == IPv6Address::loopback();
                return (!ctx.host.contains('.') && !ctx.host.contains(':')) || ctx.host == "127.0.0.1"sv;
            }
            if (bypass_scheme.has_value() && ctx.url.scheme() != bypass_scheme->view())
                return false;
            if (bypass_is_cidr) {
                if (auto const& v4 = ctx.host_ipv4(); v4.has_value())
                    return address_matches(*v4, pattern.view());
                if (auto const& v6 = ctx.host_ipv6(); v6.has_value())
                    return address_matches(*v6, pattern.view());
                return false;
            }
            if (bypass_invalid_port)
                return false;
            if (bypass_port.has_value()) {
                auto actual = ctx.url.port().value_or(ctx.url.scheme().is_one_of("https"sv, "wss"sv) ? 443 : 80);
                if (*bypass_port != actual)
                    return false;
            }
            if (bypass_leading_dot)
                return ctx.host.ends_with(pattern.view());
            return omega_glob(ctx.host, pattern.view());
        }
        case Type::UrlWildcard: {
            auto address = ctx.url_address();
            for (auto const& alternative : alternatives) {
                if (omega_glob(address, alternative.view()))
                    return true;
            }
            return false;
        }
        case Type::HostWildcard:
            for (auto const& alt : alternatives) {
                auto alternative = alt.view();
                if (alternative.starts_with("**."sv)) {
                    if (omega_glob(ctx.host, alternative.substring_view(1)))
                        return true;
                } else if (alternative.starts_with("*."sv) || alternative.starts_with('.')) {
                    auto suffix = alternative.substring_view(alternative.starts_with('.') ? 1 : 2);
                    if (omega_glob(ctx.host, suffix))
                        return true;
                    for (size_t i = 0; i < ctx.host.length(); ++i)
                        if (ctx.host[i] == '.' && omega_glob(ctx.host.substring_view(i + 1), suffix))
                            return true;
                } else if (omega_glob(ctx.host, alternative)) {
                    return true;
                }
            }
            return false;
        }
        return false;
    }
};

static ErrorOr<size_t> omega_regex_expansion(ReadonlyBytes bytes)
{
    constexpr size_t limit = 16384;
    if (bytes.size() > 4096)
        return Error::from_string_literal("Proxy regex size limit");
    size_t groups[64] {};
    size_t depth = 0;
    size_t extra = 0;
    size_t atom_size = 1;
    for (size_t i = 0; i < bytes.size(); ++i) {
        auto ch = bytes[i];
        if (ch == '\\') {
            ++i;
            atom_size = 2;
            continue;
        }
        if (ch == '[') {
            auto start = i;
            while (++i < bytes.size() && bytes[i] != ']') {
                if (bytes[i] == '\\')
                    ++i;
            }
            atom_size = i - start + 1;
            continue;
        }
        if (ch == '(') {
            if (depth == 64)
                return Error::from_string_literal("Proxy regex nesting limit");
            groups[depth++] = i + extra;
        }
        if (ch == ')' && depth) {
            atom_size = i + extra + 1 - groups[--depth];
            continue;
        }
        if (ch != '{') {
            atom_size = 1;
            continue;
        }

        size_t largest = 1;
        size_t count = 0;
        size_t end = i + 1;
        for (; end < bytes.size(); ++end) {
            if (bytes[end] >= '0' && bytes[end] <= '9') {
                count = count * 10 + bytes[end] - '0';
                if (count > limit)
                    return Error::from_string_literal("Proxy regex repetition limit");
                largest = max(largest, count);
            } else if (bytes[end] == ',') {
                count = 0;
            } else {
                break;
            }
        }
        if (end == bytes.size() || bytes[end] != '}')
            continue;
        if (largest - 1 > (limit - bytes.size() - extra) / atom_size)
            return Error::from_string_literal("Proxy regex compilation limit");
        extra += (largest - 1) * atom_size;
        i = end;
    }
    return bytes.size() + extra;
}

static ErrorOr<CompiledOmegaCondition> compile_omega_condition(JsonValue const& value)
{
    if (!value.is_object())
        return Error::from_string_literal("Invalid proxy condition");
    auto const& condition = value.as_object();
    CompiledOmegaCondition compiled;
    auto type = condition.get_string("conditionType"sv).value_or(String {});
    if (type == "TrueCondition"sv) {
        compiled.type = CompiledOmegaCondition::Type::True;
        return compiled;
    }
    if (type == "FalseCondition"sv) {
        compiled.type = CompiledOmegaCondition::Type::False;
        return compiled;
    }
    if (type == "IpCondition"sv) {
        auto ip = condition.get_string("ip"sv);
        auto prefix = condition.get_u32("prefixLength"sv);
        if (!ip.has_value() || !prefix.has_value())
            return Error::from_string_literal("Invalid IP condition");
        bool valid = (IPv4Address::from_string(*ip).has_value() && *prefix <= 32)
            || (IPv6Address::from_string(*ip).has_value() && *prefix <= 128);
        if (!valid)
            return Error::from_string_literal("Invalid IP condition");
        compiled.type = CompiledOmegaCondition::Type::Ip;
        compiled.pattern = ByteString::formatted("{}/{}", *ip, *prefix);
        return compiled;
    }
    if (!type.is_one_of("HostWildcardCondition"sv, "UrlWildcardCondition"sv, "HostRegexCondition"sv, "UrlRegexCondition"sv, "KeywordCondition"sv, "BypassCondition"sv))
        return Error::from_string_literal("Unsupported ZeroOmega condition type");
    auto pattern_string = condition.get_string("pattern"sv);
    if (!pattern_string.has_value() || pattern_string->is_empty() || pattern_string->bytes().size() > 4096)
        return Error::from_string_literal("Invalid proxy condition pattern");
    auto pattern = pattern_string->bytes_as_string_view();
    if (type == "KeywordCondition"sv) {
        compiled.type = CompiledOmegaCondition::Type::Keyword;
        compiled.pattern = pattern;
        return compiled;
    }
    if (type == "HostRegexCondition"sv || type == "UrlRegexCondition"sv) {
        (void)TRY(omega_regex_expansion(pattern.bytes()));
        compiled.type = type == "HostRegexCondition"sv ? CompiledOmegaCondition::Type::HostRegex : CompiledOmegaCondition::Type::UrlRegex;
        auto maybe_regex = regex::ECMAScriptRegex::compile(Utf16String::from_utf8(pattern), {});
        if (maybe_regex.is_error())
            return Error::from_string_literal("Invalid proxy regular expression");
        compiled.regex = maybe_regex.release_value();
        return compiled;
    }
    if (type == "BypassCondition"sv) {
        compiled.type = CompiledOmegaCondition::Type::Bypass;
        if (pattern.equals_ignoring_ascii_case("<local>"sv)) {
            compiled.bypass_is_local = true;
            return compiled;
        }
        if (auto scheme = pattern.find("://"sv); scheme.has_value()) {
            compiled.bypass_scheme = pattern.substring_view(0, *scheme).to_byte_string().to_lowercase();
            pattern = pattern.substring_view(*scheme + 3);
        }
        if (auto slash = pattern.find('/'); slash.has_value()) {
            auto network = pattern.substring_view(0, *slash);
            auto prefix = pattern.substring_view(*slash + 1).to_number<u32>();
            auto network_unbracketed = network;
            if (network_unbracketed.starts_with('[') && network_unbracketed.ends_with(']'))
                network_unbracketed = network_unbracketed.substring_view(1, network_unbracketed.length() - 2);
            bool valid_cidr = prefix.has_value()
                && ((IPv4Address::from_string(network).has_value() && *prefix <= 32)
                    || (IPv6Address::from_string(network_unbracketed).has_value() && *prefix <= 128));
            if (valid_cidr) {
                compiled.bypass_is_cidr = true;
                compiled.pattern = pattern.to_byte_string().to_lowercase();
                return compiled;
            }
        }
        if (!IPv6Address::from_string(pattern).has_value()) {
            auto colon = pattern.find_last(':');
            auto bracket = pattern.find(']');
            if (colon.has_value() && (!bracket.has_value() || *colon > *bracket)) {
                auto port = pattern.substring_view(*colon + 1).to_number<u16>();
                if (!port.has_value()) {
                    compiled.bypass_invalid_port = true;
                    return compiled;
                }
                compiled.bypass_port = *port;
                pattern = pattern.substring_view(0, *colon);
            }
        }
        if (pattern.starts_with('[') && pattern.ends_with(']'))
            pattern = pattern.substring_view(1, pattern.length() - 2);
        compiled.bypass_leading_dot = pattern.starts_with('.') && !pattern.contains('*') && !pattern.contains('?');
        compiled.pattern = pattern.to_byte_string().to_lowercase();
        return compiled;
    }
    bool is_url_wildcard = type == "UrlWildcardCondition"sv;
    compiled.type = is_url_wildcard ? CompiledOmegaCondition::Type::UrlWildcard : CompiledOmegaCondition::Type::HostWildcard;
    for (auto alternative : pattern.split_view('|'))
        compiled.alternatives.append(is_url_wildcard ? ByteString { alternative } : alternative.to_byte_string().to_lowercase());
    return compiled;
}

struct CompiledOmegaProfile {
    enum class Type : u8 {
        Direct,
        System,
        Fixed,
        Switch,
    };

    struct LinearRule {
        size_t rule_index { 0 };
        CompiledOmegaCondition condition;
    };

    String name;
    Type type { Type::Direct };
    size_t default_profile { 0 };
    Vector<size_t> rule_targets;
    HashMap<ByteString, size_t> exact_host_rules;
    HashMap<ByteString, size_t> suffix_host_rules;
    Vector<LinearRule> linear_rules;

    Vector<CompiledOmegaCondition> bypass_list;
    Optional<Proxy> proxy_for_http;
    Optional<Proxy> proxy_for_https;
    Optional<Proxy> fallback_proxy;
    bool has_proxy_for_http { false };
    bool has_proxy_for_https { false };
};

struct CompiledOmega : public RefCounted<CompiledOmega> {
    static constexpr size_t DIRECT_PROFILE = NumericLimits<size_t>::max();
    static constexpr size_t SYSTEM_PROFILE = NumericLimits<size_t>::max() - 1;

    size_t active_profile_index { SYSTEM_PROFILE };
    Vector<CompiledOmegaProfile> profiles;
    HashMap<String, size_t> domain_rules;
};

ProxyConfiguration::ProxyConfiguration() = default;
ProxyConfiguration::ProxyConfiguration(Optional<Proxy> http_proxy, Optional<Proxy> https_proxy, Vector<ByteString> no_proxy)
    : m_http_proxy(move(http_proxy))
    , m_https_proxy(move(https_proxy))
    , m_no_proxy(move(no_proxy))
{
}
ProxyConfiguration::ProxyConfiguration(ProxyConfiguration const&) = default;
ProxyConfiguration::ProxyConfiguration(ProxyConfiguration&&) = default;
ProxyConfiguration& ProxyConfiguration::operator=(ProxyConfiguration const&) = default;
ProxyConfiguration& ProxyConfiguration::operator=(ProxyConfiguration&&) = default;
ProxyConfiguration::~ProxyConfiguration() = default;

ErrorOr<void> ProxyConfiguration::set_omega(JsonObject options, String active)
{
    if (options.get_u32("schemaVersion"sv) != 2u) return Error::from_string_literal("Expected a ZeroOmega schema 2 backup");
    HashMap<String, Proxy> endpoints;
    HashTable<String> names;
    Optional<Error> error;
    options.for_each_member([&](auto const& key, auto const& value) {
        if (!key.starts_with('+') || error.has_value()) return;
        auto validate = [&]() -> ErrorOr<void> {
            if (!value.is_object()) return Error::from_string_literal("Invalid proxy profile");
            auto const& profile = value.as_object();
            auto name = profile.get_string("name"sv);
            auto type = profile.get_string("profileType"sv);
            if (!name.has_value() || name->is_empty() || name->bytes().size() > 256 || key != TRY(String::formatted("+{}", *name)) || name->is_one_of("direct"sv, "system"sv))
                return Error::from_string_literal("Invalid or reserved proxy profile name");
            if (!type.has_value() || !type->is_one_of("FixedProfile"sv, "SwitchProfile"sv, "VirtualProfile"sv, "DirectProfile"sv, "SystemProfile"sv))
                return Error::from_string_literal("Unsupported ZeroOmega profile: PAC scripts and subscription lists are not supported");
            names.set(*name);
            if (names.size() > 128) return Error::from_string_literal("Too many proxy profiles");
            if (type == "SwitchProfile"sv || type == "VirtualProfile"sv) {
                auto rules = profile.get_array("rules"sv);
                if (type == "SwitchProfile"sv && !rules.has_value()) return Error::from_string_literal("Missing proxy rules");
                if (rules.has_value()) {
                    if (rules->size() > 20000) return Error::from_string_literal("Too many proxy rules");
                    for (auto const& rule : rules->values()) {
                        if (!rule.is_object() || !rule.as_object().has("condition"sv)) return Error::from_string_literal("Invalid proxy rule");
                    }
                }
            }
            if (type != "FixedProfile"sv) return {};
            if (profile.has("bypassList"sv)) {
                auto bypass = profile.get_array("bypassList"sv);
                if (!bypass.has_value() || bypass->size() > 20000) return Error::from_string_literal("Invalid proxy bypass list");
            }
            for (auto field : { "fallbackProxy"sv, "proxyForHttp"sv, "proxyForHttps"sv, "proxyForFtp"sv }) {
                if (!profile.has(field)) continue;
                auto endpoint = profile.get_object(field);
                if (!endpoint.has_value()) return Error::from_string_literal("Invalid proxy endpoint");
                auto scheme = endpoint->get_string("scheme"sv);
                if (scheme == "direct"sv) continue;
                auto host = endpoint->get_string("host"sv);
                auto port = endpoint->get_u32("port"sv);
                if (!scheme.has_value() || !scheme->is_one_of("http"sv, "https"sv, "socks4"sv, "socks5"sv) || !host.has_value() || host->is_empty() || !port.has_value() || *port == 0 || *port > 65535)
                    return Error::from_string_literal("Invalid proxy server, scheme or port");
                auto host_view = host->bytes_as_string_view();
                for (auto ch : host_view) if (is_ascii_space(ch) || ch == '/' || ch == '@' || ch == '?' || ch == '#' || ch == '\\') return Error::from_string_literal("Invalid proxy hostname");
                auto normalized_host = host_view.contains(':') && !host_view.starts_with('[') ? TRY(String::formatted("[{}]", *host)) : *host;
                auto server = TRY(String::formatted("{}://{}", scheme == "socks5"sv ? "socks5h"sv : scheme->bytes_as_string_view(), normalized_host));
                auto proxy = Proxy::parse(TRY(String::formatted("{}:{}", server, *port)));
                if (!proxy.has_value()) return Error::from_string_literal("Invalid proxy server");
                if (auto auth = profile.get_object("auth"sv); auth.has_value()) {
                    auto credentials = auth->get_object(field);
                    if (!credentials.has_value()) credentials = auth->get_object("all"sv);
                    if (credentials.has_value()) {
                        auto user = credentials->get_string("username"sv);
                        auto password = credentials->get_string("password"sv);
                        if (!user.has_value() || !password.has_value()) return Error::from_string_literal("Invalid proxy credentials");
                        // Percent-encode userinfo to preserve delimiters and non-ASCII bytes.
                        StringBuilder encoded;
                        auto append = [&](String const& text) { for (auto byte : text.bytes()) { if (is_ascii_alphanumeric(byte) || byte == '-' || byte == '_' || byte == '.' || byte == '~') encoded.append(static_cast<char>(byte)); else encoded.appendff("%{:02X}", byte); } };
                        append(*user); encoded.append(':'); append(*password);
                        proxy->userinfo = encoded.to_byte_string();
                    }
                }
                endpoints.set(TRY(String::formatted("{}:{}", *name, field)), proxy.release_value());
            }
            return {};
        };
        auto result = validate();
        if (result.is_error()) error = result.release_error();
    });
    if (error.has_value()) return error.release_value();
    auto exists = [&](String const& name) { return name.is_one_of("direct"sv, "system"sv) || names.contains(name); };
    if (!exists(active)) return Error::from_string_literal("Unknown active proxy profile");
    HashTable<String> visiting, visited;
    Function<ErrorOr<void>(String const&, size_t)> visit = [&](String const& name, size_t depth) -> ErrorOr<void> {
        if (!exists(name)) return Error::from_string_literal("Proxy rule references an unknown profile");
        if (visiting.contains(name) || depth > 128) return Error::from_string_literal("Proxy profiles contain a cycle");
        if (name.is_one_of("direct"sv, "system"sv) || visited.contains(name)) return {};
        visiting.set(name);
        auto const& profile = options.get_object(TRY(String::formatted("+{}", name))).value();
        auto type = profile.get_string("profileType"sv).value();
        if (type.is_one_of("SwitchProfile"sv, "VirtualProfile"sv)) {
            auto fallback = profile.get_string("defaultProfileName"sv);
            if (!fallback.has_value()) return Error::from_string_literal("Missing default proxy profile");
            TRY(visit(*fallback, depth + 1));
            if (auto rules = profile.get_array("rules"sv); rules.has_value()) for (auto const& rule : rules->values()) {
                auto target = rule.as_object().get_string("profileName"sv);
                if (!target.has_value()) return Error::from_string_literal("Missing rule target");
                TRY(visit(*target, depth + 1));
            }
        }
        visiting.remove(name); visited.set(name);
        return {};
    };
    for (auto const& name : names) TRY(visit(name, 0));
    if (options.has("-derpbirdDomainRules"sv)) {
        auto rules = options.get_object("-derpbirdDomainRules"sv);
        if (!rules.has_value() || rules->size() > 20000) return Error::from_string_literal("Invalid domain proxy rules");
        Optional<Error> rule_error;
        rules->for_each_member([&](auto const& host, auto const& target) {
            auto address = MUST(String::formatted("https://{}/", host));
            auto parsed = URL::Parser::basic_parse(address);
            if (host.bytes_as_string_view().contains('*') || host.bytes_as_string_view().contains('|') || host.bytes().size() > 253 || !parsed.has_value() || parsed->serialized_host() != host || !target.is_string() || !exists(target.as_string()))
                rule_error = Error::from_string_literal("Invalid domain proxy rule");
        });
        if (rule_error.has_value()) return rule_error.release_value();
    }

    auto compiled = make_ref_counted<CompiledOmega>();
    HashMap<String, size_t> profile_indices;
    Vector<String> ordered_names;
    ordered_names.ensure_capacity(names.size());
    for (auto const& name : names) {
        profile_indices.set(name, ordered_names.size());
        ordered_names.append(name);
    }
    auto resolve_index = [&](String const& name) -> size_t {
        if (name == "direct"sv) return CompiledOmega::DIRECT_PROFILE;
        if (name == "system"sv) return CompiledOmega::SYSTEM_PROFILE;
        return profile_indices.get(name).value_or(CompiledOmega::DIRECT_PROFILE);
    };
    compiled->active_profile_index = resolve_index(active);
    compiled->profiles.ensure_capacity(ordered_names.size());
    for (auto const& name : ordered_names) {
        auto const& profile = options.get_object(TRY(String::formatted("+{}", name))).value();
        auto type = profile.get_string("profileType"sv).value();
        CompiledOmegaProfile entry;
        entry.name = name;
        if (type == "DirectProfile"sv) {
            entry.type = CompiledOmegaProfile::Type::Direct;
        } else if (type == "SystemProfile"sv) {
            entry.type = CompiledOmegaProfile::Type::System;
        } else if (type.is_one_of("SwitchProfile"sv, "VirtualProfile"sv)) {
            entry.type = CompiledOmegaProfile::Type::Switch;
            entry.default_profile = resolve_index(profile.get_string("defaultProfileName"sv).value());
            if (auto rules = profile.get_array("rules"sv); rules.has_value()) {
                entry.rule_targets.ensure_capacity(rules->size());
                for (size_t rule_index = 0; rule_index < rules->size(); ++rule_index) {
                    auto const& rule = rules->at(rule_index).as_object();
                    entry.rule_targets.append(resolve_index(rule.get_string("profileName"sv).value()));
                    auto const& condition_value = rule.get("condition"sv).value();
                    if (condition_value.is_object() && condition_value.as_object().get_string("conditionType"sv) == "HostWildcardCondition"sv) {
                        auto pattern = condition_value.as_object().get_string("pattern"sv);
                        if (!pattern.has_value() || pattern->is_empty() || pattern->bytes().size() > 4096)
                            return Error::from_string_literal("Invalid proxy condition pattern");
                        Vector<ByteString> fallback_alternatives;
                        for (auto raw_alt : pattern->bytes_as_string_view().split_view('|')) {
                            auto lowered_alt = raw_alt.to_byte_string().to_lowercase();
                            auto alt = lowered_alt.view();
                            if (alt.starts_with("**."sv)) {
                                fallback_alternatives.append(move(lowered_alt));
                            } else if (alt.starts_with("*."sv) || alt.starts_with('.')) {
                                auto suffix = alt.substring_view(alt.starts_with('.') ? 1 : 2);
                                if (!suffix.is_empty() && !suffix.contains('*') && !suffix.contains('?')) {
                                    ByteString key { suffix };
                                    if (!entry.suffix_host_rules.contains(key))
                                        entry.suffix_host_rules.set(move(key), rule_index);
                                } else {
                                    fallback_alternatives.append(move(lowered_alt));
                                }
                            } else if (!alt.is_empty() && !alt.contains('*') && !alt.contains('?')) {
                                if (!entry.exact_host_rules.contains(lowered_alt))
                                    entry.exact_host_rules.set(move(lowered_alt), rule_index);
                            } else {
                                fallback_alternatives.append(move(lowered_alt));
                            }
                        }
                        if (!fallback_alternatives.is_empty()) {
                            CompiledOmegaCondition cond;
                            cond.type = CompiledOmegaCondition::Type::HostWildcard;
                            cond.alternatives = move(fallback_alternatives);
                            entry.linear_rules.append({ rule_index, move(cond) });
                        }
                    } else {
                        entry.linear_rules.append({ rule_index, TRY(compile_omega_condition(condition_value)) });
                    }
                }
            }
        } else {
            entry.type = CompiledOmegaProfile::Type::Fixed;
            if (auto bypass = profile.get_array("bypassList"sv); bypass.has_value()) {
                entry.bypass_list.ensure_capacity(bypass->size());
                for (auto const& condition : bypass->values())
                    entry.bypass_list.append(TRY(compile_omega_condition(condition)));
            }
            entry.has_proxy_for_http = profile.has("proxyForHttp"sv);
            entry.has_proxy_for_https = profile.has("proxyForHttps"sv);
            if (auto p = endpoints.get(TRY(String::formatted("{}:proxyForHttp", name))); p.has_value())
                entry.proxy_for_http = *p;
            if (auto p = endpoints.get(TRY(String::formatted("{}:proxyForHttps", name))); p.has_value())
                entry.proxy_for_https = *p;
            if (auto p = endpoints.get(TRY(String::formatted("{}:fallbackProxy", name))); p.has_value())
                entry.fallback_proxy = *p;
        }
        compiled->profiles.append(move(entry));
    }
    if (auto rules = options.get_object("-derpbirdDomainRules"sv); rules.has_value()) {
        rules->for_each_member([&](auto const& host, auto const& target) {
            compiled->domain_rules.set(host, resolve_index(target.as_string()));
        });
    }

    m_omega_options = move(options);
    m_active_profile = move(active);
    m_compiled_omega = move(compiled);
    return {};
}

ProxyConfiguration::OmegaResolution ProxyConfiguration::resolve_omega(URL::URL const& url, size_t current) const
{
    if (!m_compiled_omega || !url.scheme().is_one_of("http"sv, "https"sv, "ws"sv, "wss"sv))
        return {};
    Optional<OmegaMatchContext> match_context;
    auto& compiled = *m_compiled_omega;
    auto const& get_context = [&]() -> OmegaMatchContext const& {
        if (!match_context.has_value())
            match_context.emplace(url);
        return *match_context;
    };

    for (size_t depth = 0; depth <= 128; ++depth) {
        if (current == CompiledOmega::DIRECT_PROFILE)
            return {};
        if (current == CompiledOmega::SYSTEM_PROFILE) {
            if (is_excluded(url.serialized_host()))
                return {};
            auto const& proxy = url.scheme().is_one_of("https"sv, "wss"sv) ? m_https_proxy : m_http_proxy;
            if (proxy.has_value())
                return { *proxy, "system"sv };
            return {};
        }
        if (current >= compiled.profiles.size())
            return {};
        auto const& profile = compiled.profiles[current];
        switch (profile.type) {
        case CompiledOmegaProfile::Type::Direct:
            return {};
        case CompiledOmegaProfile::Type::System:
            current = CompiledOmega::SYSTEM_PROFILE;
            continue;
        case CompiledOmegaProfile::Type::Switch: {
            size_t best_rule = profile.rule_targets.size();
            if (!profile.exact_host_rules.is_empty() || !profile.suffix_host_rules.is_empty() || !profile.linear_rules.is_empty()) {
                auto const& ctx = get_context();
                if (!profile.exact_host_rules.is_empty()) {
                    if (auto found = profile.exact_host_rules.get(ctx.host); found.has_value())
                        best_rule = min(best_rule, *found);
                }
                if (!profile.suffix_host_rules.is_empty()) {
                    if (auto found = profile.suffix_host_rules.get(ctx.host); found.has_value())
                        best_rule = min(best_rule, *found);
                    for (size_t i = 0; i < ctx.host.length(); ++i) {
                        if (ctx.host[i] == '.') {
                            if (auto found = profile.suffix_host_rules.get(ctx.host.substring_view(i + 1)); found.has_value())
                                best_rule = min(best_rule, *found);
                        }
                    }
                }
                for (auto const& rule : profile.linear_rules) {
                    if (rule.rule_index >= best_rule)
                        break;
                    if (rule.condition.matches(ctx)) {
                        best_rule = rule.rule_index;
                        break;
                    }
                }
            }
            current = best_rule < profile.rule_targets.size() ? profile.rule_targets[best_rule] : profile.default_profile;
            continue;
        }
        case CompiledOmegaProfile::Type::Fixed: {
            if (!profile.bypass_list.is_empty()) {
                auto const& ctx = get_context();
                for (auto const& condition : profile.bypass_list) {
                    if (condition.matches(ctx))
                        return {};
                }
            }
            bool is_https = url.scheme().is_one_of("https"sv, "wss"sv);
            Optional<Proxy> const* selected = nullptr;
            if (is_https)
                selected = profile.has_proxy_for_https ? &profile.proxy_for_https : &profile.fallback_proxy;
            else
                selected = profile.has_proxy_for_http ? &profile.proxy_for_http : &profile.fallback_proxy;
            if (selected && selected->has_value())
                return { **selected, profile.name.bytes_as_string_view() };
            return {};
        }
        }
    }
    return {};
}

Optional<Proxy const&> ProxyConfiguration::proxy_for(URL::URL const& url) const
{
    if (m_compiled_omega) {
        if (url.scheme().is_one_of("http"sv, "https"sv, "ws"sv, "wss"sv)) {
            if (!m_compiled_omega->domain_rules.is_empty()) {
                if (auto target = m_compiled_omega->domain_rules.get(url.serialized_host()); target.has_value())
                    return resolve_omega(url, *target).proxy;
            }
        }
        if (m_active_profile != "system"sv)
            return resolve_omega(url, m_compiled_omega->active_profile_index).proxy;
    }
    Optional<Proxy> const* proxy = nullptr;
    if (url.scheme().is_one_of("http"sv, "ws"sv))
        proxy = &m_http_proxy;
    else if (url.scheme().is_one_of("https"sv, "wss"sv))
        proxy = &m_https_proxy;

    if (!proxy || !proxy->has_value() || !url.host().has_value())
        return {};
    if (is_excluded(url.serialized_host()))
        return {};
    return **proxy;
}

String ProxyConfiguration::profile_for(URL::URL const& url) const
{
    if (m_compiled_omega) {
        if (url.scheme().is_one_of("http"sv, "https"sv, "ws"sv, "wss"sv)) {
            if (!m_compiled_omega->domain_rules.is_empty()) {
                if (auto target = m_compiled_omega->domain_rules.get(url.serialized_host()); target.has_value()) {
                    auto resolved = resolve_omega(url, *target);
                    return resolved.proxy.has_value() ? MUST(String::from_utf8(resolved.profile_name)) : "direct"_string;
                }
            }
        }
        if (m_active_profile != "system"sv) {
            auto resolved = resolve_omega(url, m_compiled_omega->active_profile_index);
            return resolved.proxy.has_value() ? MUST(String::from_utf8(resolved.profile_name)) : "direct"_string;
        }
    }
    return proxy_for(url).has_value() ? "system"_string : "direct"_string;
}

bool ProxyConfiguration::is_direct_only() const
{
    if (m_compiled_omega) {
        if (!m_compiled_omega->domain_rules.is_empty())
            return false;
        if (m_active_profile == "direct"sv)
            return true;
        if (m_active_profile != "system"sv)
            return false;
    }
    return !m_http_proxy.has_value() && !m_https_proxy.has_value();
}

}
