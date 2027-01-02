#include <LibFetch/Loader/DerpBirdFilterPreprocessor.h>
#include <LibFetch/Loader/DerpBirdRegexResponseReplacement.h>
#include <AK/JsonValue.h>
#include <AK/JsonObject.h>
#include <AK/JsonArray.h>
/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/ScopeGuard.h>
#include <AK/Utf16String.h>
#include <AK/NeverDestroyed.h>
#include <LibRegex/ECMAScriptRegex.h>
#include <mutex>
#include <AK/StringBuilder.h>
#include <AK/Vector.h>
#include <LibFetch/ContentBlockerRustFFI.h>
#include <LibFetch/Loader/ContentBlocker.h>
#include <LibHTTP/Header.h>
#include <LibTextCodec/Decoder.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/Fetch/Infrastructure/DataURL.h>

namespace Web {

ContentBlocker& ContentBlocker::the()
{
    static ContentBlocker& blocker = *new ContentBlocker;
    return blocker;
}

// A bounded cache shared by all engines; compilation and VM execution are serialized.
// Fast linear Rust regexes never cross this bridge.
static i8 evaluate_host_regex(u8 const* source, size_t source_length, bool ignore_case, u8 const* subject, size_t subject_length, u8 mode, u64* remaining, u8* output, size_t output_capacity, size_t* output_length)
{
    if ((!source && source_length > 0) || source_length > 4096 || subject_length > 16384)
        return -2;
    struct Entry {
        Optional<regex::ECMAScriptRegex> compiled;
        size_t expansion;
    };
    struct Cache {
        OrderedHashMap<String, Entry> entries;
        size_t expansion { 0 };
    };
    // A profile may contain more than a hundred frequently used host patterns.
    // Bound the expanded source as well as the number of entries. Keep the two
    // case modes separate so lookups can borrow the original UTF-8 bytes.
    static std::mutex mutex;
    static NeverDestroyed<Array<Cache, 2>> caches;
    std::lock_guard lock(mutex);
    auto& cache = (*caches)[ignore_case ? 1 : 0];
    StringView pattern_view { source, source_length };
    auto it = cache.entries.find(pattern_view);
    if (it != cache.entries.end()) {
        auto next = it;
        ++next;
        if (next != cache.entries.end()) {
            auto key = it->key;
            auto value = move(it->value);
            cache.entries.remove(it);
            cache.entries.set(move(key), move(value));
            it = cache.entries.find(pattern_view);
        }
    } else {
        auto expansion = filter_regex_expansion(pattern_view.bytes());
        auto pattern = String::from_utf8(pattern_view);
        if (pattern.is_error() || expansion.is_error())
            return -2;

        while (cache.entries.size() >= 192 || cache.expansion + expansion.value() > 256 * KiB) {
            cache.expansion -= cache.entries.begin()->value.expansion;
            cache.entries.remove(cache.entries.begin());
        }
        auto utf16 = Utf16String::from_utf8(pattern.value());
        auto compiled = regex::ECMAScriptRegex::compile(utf16.utf16_view(), { .ignore_case = ignore_case });
        Entry entry { {}, expansion.value() };
        if (!compiled.is_error())
            entry.compiled = compiled.release_value();
        cache.expansion += entry.expansion;
        cache.entries.set(pattern.release_value(), move(entry));
        it = cache.entries.find(pattern_view);
    }
    auto& entry = it->value;
    if (!entry.compiled.has_value())
        return -2;
    if (mode == 1)
        return 1;
    if (!remaining || (!subject && subject_length > 0))
        return -2;
    StringView input { subject, subject_length };
    Utf16String storage_for_input;
    Utf16View view;
    if (input.is_ascii()) {
        view = Utf16View::from_latin1(input.bytes(), true);
    } else {
        auto utf16 = Utf16String::try_from_utf8(input);
        if (utf16.is_error())
            return -2;
        storage_for_input = utf16.release_value();
        view = storage_for_input.utf16_view();
    }

    // Keep the entire subject for anchors, capture offsets and lookbehind.
    switch (entry.compiled->search_budgeted(view, 0, *remaining)) {
    case regex::MatchResult::NoMatch:
        return 0;
    case regex::MatchResult::LimitExceeded:
        return -1;
    case regex::MatchResult::Match:
        break;
    }
    // Modes: 0 test, 1 validate, 2 first capture, 3 full-match byte range.
    if (mode == 3) {
        if (!output || !output_length || output_capacity < 16) return -2;
        auto start = entry.compiled->capture_slot(0);
        auto end = entry.compiled->capture_slot(1);
        if (start < 0 || end < start || static_cast<size_t>(end) > view.length_in_code_units()) return -2;
        auto splits_surrogate_pair = [&](size_t index) {
            return index > 0 && index < view.length_in_code_units()
                && view.code_unit_at(index - 1) >= 0xd800 && view.code_unit_at(index - 1) <= 0xdbff
                && view.code_unit_at(index) >= 0xdc00 && view.code_unit_at(index) <= 0xdfff;
        };
        if (splits_surrogate_pair(static_cast<size_t>(start)) || splits_surrogate_pair(static_cast<size_t>(end)))
            return -2;
        auto prefix = view.substring_view(0, start).to_utf8();
        auto matched = view.substring_view(start, end - start).to_utf8();
        if (prefix.is_error() || matched.is_error()) return -2;
        u64 first = prefix.value().bytes().size();
        u64 last = first + matched.value().bytes().size();
        if (last > subject_length)
            return -2;
        for (size_t i = 0; i < 8; ++i) { output[i] = (first >> (8 * i)) & 255; output[8 + i] = (last >> (8 * i)) & 255; }
        *output_length = 16;
        return 1;
    }
    if (output) {
        if (!output_length || entry.compiled->capture_count() < 1) return -2;
        auto start = entry.compiled->capture_slot(2);
        auto end = entry.compiled->capture_slot(3);
        if (start < 0 || end < start || static_cast<size_t>(end) > view.length_in_code_units()) return -2;
        auto capture = view.substring_view(start, end - start).to_utf8();
        if (capture.is_error() || capture.value().bytes().size() > output_capacity) return -2;
        *output_length = capture.value().bytes().size();
        memcpy(output, capture.value().bytes().data(), *output_length);
    }
    return 1;
}



ContentBlocker::ContentBlocker()
{
    ContentBlocking::FFI::rust_content_blocker_install_regex(evaluate_host_regex);
}

ContentBlocker::~ContentBlocker()
{
    ContentBlocking::FFI::rust_content_blocker_free(m_engine.load());
}

static StringView resource_type_to_adblock_request_type(ContentBlocker::ResourceType type)
{
    switch (type) {
    case ContentBlocker::ResourceType::Document:
        return "document"sv;
    case ContentBlocker::ResourceType::Popunder:
        return "popunder"sv;
    case ContentBlocker::ResourceType::Popup:
        return "popup"sv;
    case ContentBlocker::ResourceType::Font:
        return "font"sv;
    case ContentBlocker::ResourceType::Image:
        return "image"sv;
    case ContentBlocker::ResourceType::Media:
        return "media"sv;
    case ContentBlocker::ResourceType::Object:
        return "object"sv;
    case ContentBlocker::ResourceType::Other:
        return "other"sv;
    case ContentBlocker::ResourceType::Ping:
        return "ping"sv;
    case ContentBlocker::ResourceType::Script:
        return "script"sv;
    case ContentBlocker::ResourceType::Stylesheet:
        return "stylesheet"sv;
    case ContentBlocker::ResourceType::Subdocument:
        return "subdocument"sv;
    case ContentBlocker::ResourceType::WebSocket:
        return "websocket"sv;
    case ContentBlocker::ResourceType::XMLHttpRequest:
        return "xmlhttprequest"sv;
    }
    VERIFY_NOT_REACHED();
}

static ByteString serialized_url(URL::URL const& url)
{
    return url.serialize().to_byte_string();
}

static ByteString serialized_url_for_matching(URL::URL const& url)
{
    if (url.scheme() == "file"sv)
        return ByteString::formatted("http://local-file.invalid/{}", serialized_url(url));
    return serialized_url(url);
}

static Utf16String take_rust_utf16_string(ContentBlocking::FFI::ContentBlockerString rust_string)
{
    if (!rust_string.data)
        return {};

    ArmedScopeGuard free_string = [&] {
        ContentBlocking::FFI::rust_content_blocker_free_string(rust_string.data, rust_string.length);
    };

    auto maybe_string = Utf16String::try_from_utf8({ reinterpret_cast<char const*>(rust_string.data), rust_string.length });
    if (maybe_string.is_error())
        return {};
    return maybe_string.release_value();
}

static ErrorOr<String> join_lines(ReadonlySpan<Utf16FlyString> lines)
{
    StringBuilder builder;
    for (auto const& line : lines) {
        builder.append(TRY(line.view().to_utf8()));
        builder.append('\n');
    }
    return builder.to_string();
}

ErrorOr<void> ContentBlocker::set_patterns(ReadonlySpan<String> patterns)
{
    StringBuilder builder;
    for (auto const& pattern : patterns) {
        if (pattern.is_empty())
            continue;
        builder.append(pattern);
        builder.append('\n');
    }

    auto patterns_string = TRY(builder.to_string());
    auto patterns_bytes = patterns_string.bytes_as_string_view().bytes();
    return set_rules_from_bytes(patterns_bytes);
}

Core::Handle ContentBlocker::compile_rules(ReadonlyBytes rules_bytes, size_t& compiled_size) const
{
    compiled_size = 0;
#if defined(AK_OS_LINUX)
    if (!rules_bytes.is_empty()) {
        auto compiled = ContentBlocking::FFI::rust_content_blocker_compile(rules_bytes);
        if (compiled.fd >= 0) {
            compiled_size = compiled.size;
            return Core::Handle::adopt(compiled.fd);
        }
    }
#else
    (void)rules_bytes;
#endif
    return {};
}

ErrorOr<void> ContentBlocker::set_rules_from_bytes(ReadonlyBytes rules_bytes, [[maybe_unused]] Core::Handle compiled, [[maybe_unused]] size_t compiled_size)
{
    // OPTIMIZATION: Building an engine costs the same tokenizing and flatbuffer work whether or not there are any
    //               rules to put in it, and every caller already treats a missing engine as "nothing is blocked".
    //               Drop the engine instead of rebuilding an empty one.
    if (rules_bytes.is_empty()) {
        MutexLocker locker(m_mutex);
        ContentBlocking::FFI::rust_content_blocker_free(m_engine.exchange(nullptr));
        m_has_cosmetic_rules = false;
        m_has_csp_filters = false;
        m_has_header_filters = false;
        m_has_request_header_filters = false;
        m_has_ip_address_filters = false;
        m_has_permissions_filters = false;
        m_has_replacement_filters = false;
        m_has_response_header_removals = false;
        return {};
    }

    String prepared;
    auto input = StringView { rules_bytes };
    // Fast-path bundles already preprocessed once by the browser process, avoiding
    // two 6+ MiB JSON parse/reserialize round-trips in every renderer process.
    if (input.starts_with(R"({"derpbirdFilterBundle":1,"preprocessed":true,)"sv)) {
        // Use rules_bytes directly.
    } else if (input.trim_whitespace().starts_with('{')) {
        auto bundle = TRY(JsonValue::from_string(input));
        if (!bundle.is_object()) return Error::from_string_literal("Invalid filter bundle");
        auto lists = bundle.as_object().get_array("lists"sv);
        if (!lists.has_value()) return Error::from_string_literal("Missing filter lists");
        JsonArray processed;
        for (auto const& value : lists->values()) {
            if (!value.is_object()) return Error::from_string_literal("Invalid filter source");
            auto item = value.as_object();
            auto text = item.get_string("text"sv);
            if (!text.has_value()) return Error::from_string_literal("Missing filter text");
            item.set("text"sv, TRY(preprocess_derpbird_filter_list(text->bytes_as_string_view())));
            TRY(processed.append(move(item)));
        }
        bundle.as_object().set("lists"sv, move(processed));
        prepared = bundle.serialized();
        rules_bytes = prepared.bytes();
    } else {
        prepared = TRY(preprocess_derpbird_filter_list(input));
        rules_bytes = prepared.bytes();
    }
    ContentBlocking::FFI::CompiledContentBlocker snapshot { -1, 0 };
#if defined(AK_OS_LINUX)
    if (compiled.is_valid())
        snapshot = { compiled.release(), compiled_size };
#endif
    auto* engine = ContentBlocking::FFI::rust_content_blocker_create(rules_bytes, snapshot);
    if (!engine)
        return Error::from_string_literal("Failed to create content blocker");

    auto has_cosmetic_rules = ContentBlocking::FFI::rust_content_blocker_has_cosmetic_rules(engine);
    auto has_csp_filters = ContentBlocking::FFI::rust_content_blocker_has_csp_filters(engine);
    auto has_header_filters = ContentBlocking::FFI::rust_content_blocker_has_header_filters(engine);
    auto has_request_header_filters = ContentBlocking::FFI::rust_content_blocker_has_request_header_filters(engine);
    auto has_ip_address_filters = ContentBlocking::FFI::rust_content_blocker_has_ip_address_filters(engine);
    auto has_permissions_filters = ContentBlocking::FFI::rust_content_blocker_has_permissions_filters(engine);
    auto has_replacement_filters = ContentBlocking::FFI::rust_content_blocker_has_replacement_filters(engine);
    auto has_response_header_removals = ContentBlocking::FFI::rust_content_blocker_has_response_header_removals(engine);

    MutexLocker locker(m_mutex);
    ContentBlocking::FFI::rust_content_blocker_free(m_engine.exchange(engine));
    m_has_cosmetic_rules = has_cosmetic_rules;
    m_has_csp_filters = has_csp_filters;
    m_has_header_filters = has_header_filters;
    m_has_request_header_filters = has_request_header_filters;
    m_has_ip_address_filters = has_ip_address_filters;
    m_has_permissions_filters = has_permissions_filters;
    m_has_replacement_filters = has_replacement_filters;
    m_has_response_header_removals = has_response_header_removals;
    return {};
}

bool ContentBlocker::is_filtered(URL::URL const& url) const
{
    return is_filtered(url, url, ResourceType::Other);
}

bool ContentBlocker::is_filtered(URL::URL const& url, URL::URL const& source_url, Optional<Fetch::Infrastructure::Request::Destination> const& destination, Optional<Fetch::Infrastructure::Request::InitiatorType> const& initiator_type, Fetch::Infrastructure::Request::Mode mode, StringView method) const
{
    return is_filtered(url, source_url_for_matching(source_url), resource_type_from_fetch_metadata(destination, initiator_type, mode), method);
}

bool ContentBlocker::is_filtered(URL::URL const& url, URL::URL const& source_url, ResourceType resource_type, StringView method) const
{
    return check(url, source_url, resource_type, method).blocked;
}

static ByteString take_rust_string(ContentBlocking::FFI::ContentBlockerString string)
{
    if (!string.data)
        return {};
    ByteString result { reinterpret_cast<char const*>(string.data), string.length };
    ContentBlocking::FFI::rust_content_blocker_free_string(string.data, string.length);
    return result;
}

static ByteString serialized_top_context(URL::URL const& url, URL::URL const& source, ContentBlocker::ResourceType type, Optional<URL::URL> const& top)
{
    // A top-level navigation establishes its own context, including redirects.
    auto context = type == ContentBlocker::ResourceType::Document ? url : top.value_or(source);
    return serialized_url_for_matching(ContentBlocker::source_url_for_matching(context));
}

ByteString ContentBlocker::csp_directives(URL::URL const& url, URL::URL const& source_url, ResourceType resource_type, StringView method) const
{
    if (!has_rules() || (resource_type != ResourceType::Document && resource_type != ResourceType::Subdocument))
        return {};

    auto url_string = serialized_url_for_matching(url);
    auto source_url_string = serialized_url_for_matching(source_url_for_matching(source_url));
    auto request_type = resource_type_to_adblock_request_type(resource_type);

    MutexLocker locker(m_mutex);
    return take_rust_string(ContentBlocking::FFI::rust_content_blocker_csp_directives(m_engine.load(), url_string.bytes(), source_url_string.bytes(), request_type.bytes(), method.bytes()));
}

ContentBlocker::Result ContentBlocker::check_request(URL::URL const& url, URL::URL const& source_url, ResourceType resource_type, StringView method) const
{
    if (!has_rules() || url.scheme() == "data"sv)
        return {};

    auto url_string = serialized_url_for_matching(url);
    auto source_url_string = serialized_url_for_matching(source_url_for_matching(source_url));
    auto request_type = resource_type_to_adblock_request_type(resource_type);
    auto top_context = serialized_top_context(url, source_url, resource_type, {});

    auto result = [&] {
        MutexLocker locker(m_mutex);
        return ContentBlocking::FFI::rust_content_blocker_check(m_engine.load(), url_string.bytes(), source_url_string.bytes(), request_type.bytes(), method.bytes(), top_context.bytes(), {}, nullptr);
    }();

    ContentBlocking::FFI::rust_content_blocker_free_string(result.matched_rule.data, result.matched_rule.length);
    auto take_url = [](ContentBlocking::FFI::ContentBlockerString string) -> Optional<URL::URL> {
        if (!string.data)
            return {};
        auto parsed = URL::Parser::basic_parse(StringView { reinterpret_cast<char const*>(string.data), string.length });
        ContentBlocking::FFI::rust_content_blocker_free_string(string.data, string.length);
        return parsed;
    };
    return { result.blocked, take_url(result.rewritten_url), take_url(result.redirect_data_url) };
}

ContentBlocker::Decision ContentBlocker::check(URL::URL const& url, URL::URL const& source_url, ResourceType resource_type, StringView method, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!has_rules())
        return {};

    if (url.scheme() == "data"sv)
        return {};

    auto url_string = serialized_url_for_matching(url);
    auto source_url_string = serialized_url_for_matching(source_url_for_matching(source_url));
    auto request_type = resource_type_to_adblock_request_type(resource_type);

    auto top_context = serialized_top_context(url, source_url, resource_type, top_url);
    ContentBlocking::FFI::ContentBlockerString transforms {};
    auto maybe_result = [&]() -> Optional<ContentBlocking::FFI::ContentBlockerDecision> {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        if (!engine)
            return {};
        return ContentBlocking::FFI::rust_content_blocker_check(
            engine,
            url_string.bytes(),
            source_url_string.bytes(),
            request_type.bytes(),
            method.bytes(), top_context.bytes(), ip_addresses.bytes(), url.scheme().is_one_of("http"sv, "https"sv) ? &transforms : nullptr);
    }();
    if (!maybe_result.has_value())
        return {};
    auto result = maybe_result.release_value();
    ScopeGuard free_url = [&] {
        if (transforms.data)
            ContentBlocking::FFI::rust_content_blocker_free_string(transforms.data, transforms.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.matched_rule.data, result.matched_rule.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.rewritten_url.data, result.rewritten_url.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.redirect_data_url.data, result.redirect_data_url.length);
    };
    Decision decision { .blocked = result.blocked };
    if (result.matched_rule.length)
        decision.matched_rule = MUST(String::from_utf8({ result.matched_rule.data, result.matched_rule.length }));
    if (result.blocked && result.redirect_data_url.length && url.scheme().is_one_of("http"sv, "https"sv)) {
        auto data_url = URL::Parser::basic_parse(StringView { result.redirect_data_url.data, result.redirect_data_url.length });
        if (data_url.has_value() && data_url->scheme() == "data"sv) {
            auto data = Fetch::Infrastructure::process_data_url(*data_url);
            if (!data.is_error()) {
                auto mime = data.value().mime_type.serialized();
                bool click_to_load = mime == "application/x-derpbird-click-to-load"sv;
                if (!click_to_load || resource_type == ResourceType::Subdocument)
                    decision.substitute = SubstituteResource { move(data.value().body), click_to_load ? "text/html"_string : move(mime), click_to_load };
            }
        }
    }
    if (transforms.length && transforms.length <= 512 * KiB) {
        auto parsed = JsonValue::from_string(StringView { transforms.data, transforms.length });
        if (!parsed.is_error() && parsed.value().is_array()) {
            u64 transform_budget = 4'000'000;
            for (auto const& operation : parsed.value().as_array().values()) {
                if (transform_budget == 0)
                    break;
                JsonArray single;
                single.must_append(operation);
                auto transformed = replace_derpbird_regex_response(Utf16String::from_utf8(url.serialize()), single, &transform_budget);
                if (transformed.is_error()) continue;
                auto text = transformed.value().to_utf8();
                if (text.bytes().size() > 16384) continue;
                auto target = URL::Parser::basic_parse(text);
                if (!target.has_value() || target == url || target->includes_credentials() || !target->scheme().is_one_of("http"sv, "https"sv)) continue;
                decision.rewritten_url = target.release_value();
                decision.trusted_url_skip = true;
                decision.matched_rule = operation.as_object().get_string("matched_rule"sv).value_or("uritransform"_string);
                return decision;
            }
        }
    }

    if (result.blocked || !result.rewritten_url.length || !url.scheme().is_one_of("http"sv, "https"sv))
        return decision;
    auto rewritten = URL::Parser::basic_parse(StringView { result.rewritten_url.data, result.rewritten_url.length });
    if (!rewritten.has_value() || rewritten == url)
        return decision;
    if (result.trusted_url_skip && rewritten->scheme().is_one_of("http"sv, "https"sv)) {
        decision.trusted_url_skip = true;
        decision.rewritten_url = rewritten.release_value();
        return decision;
    }
    // removeparam may change only the query. Never accept a different origin,
    // path, credentials or fragment from the filtering engine.
    auto query_only = url;
    query_only.set_query(rewritten->query());
    if (query_only == *rewritten)
        decision.rewritten_url = rewritten.release_value();
    return decision;
}

ContentBlocker::Decision ContentBlocker::check_canonical_hosts(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, StringView names, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (names.is_empty())
        return {};
    if (canonical_url_exempt(url, source, type, method, top_url, ip_addresses)) return {};
    size_t count = 0;
    Decision combined;
    auto effective_url = url;
    for (auto name : names.split_view('\n')) {
        if (name.is_empty()) continue;
        auto parsed = URL::Parser::basic_parse(MUST(String::formatted("https://{}/", name)));
        if (++count > 16 || names.length() > 4096 || !parsed.has_value() || !parsed->host().has_value()
            || parsed->includes_credentials() || !parsed->serialized_host().equals_ignoring_ascii_case(name)) {
            Decision rejected;
            rejected.blocked = true;
            rejected.matched_rule = "Invalid cached canonical provenance"_string;
            return rejected;
        }
        auto alias = effective_url;
        alias.set_host(*parsed->host());
        auto decision = check(alias, source, type, method, top_url, ip_addresses);
        if (decision.blocked) {
            decision.matched_rule = MUST(String::formatted("{}\n! CNAME: {}", decision.matched_rule, name));
            return decision;
        }
        if (decision.rewritten_url.has_value()) {
            // DNS aliases only select rules; never navigate to the alias host.
            if (decision.trusted_url_skip) {
                decision.matched_rule = MUST(String::formatted("{}\n! CNAME: {}", decision.matched_rule, name));
                return decision;
            }
            effective_url.set_query(decision.rewritten_url->query());
            combined.rewritten_url = effective_url;
            combined.matched_rule = MUST(String::formatted("{}\n! CNAME: {}", decision.matched_rule, name));
        }
    }
    return combined;
}

bool ContentBlocker::canonical_url_exempt(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!has_rules())
        return true;
    auto address = serialized_url_for_matching(url);
    auto source_address = serialized_url_for_matching(source_url_for_matching(source));
    auto request_type = resource_type_to_adblock_request_type(type);
    auto top_context = serialized_top_context(url, source, type, top_url);
    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine) return true;
    return ContentBlocking::FFI::rust_content_blocker_canonical_url_exempt(engine, address.bytes(), source_address.bytes(), request_type.bytes(), method.bytes(), top_context.bytes(), ip_addresses.bytes());
}

Utf16String ContentBlocker::html_filter_rules(URL::URL const& url) const
{
    if (!has_rules() || !url.scheme().is_one_of("http"sv, "https"sv)) return {};
    auto address = serialized_url_for_matching(url);
    auto raw = [&] {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        return engine ? ContentBlocking::FFI::rust_content_blocker_html_rules(engine, address.bytes()) : ContentBlocking::FFI::ContentBlockerString {};
    }();
    return take_rust_utf16_string(raw);
}

Utf16String ContentBlocker::html_filter_runtime()
{
    return take_rust_utf16_string(ContentBlocking::FFI::rust_content_blocker_html_runtime());
}

bool ContentBlocker::has_request_header_filters() const
{
    return m_has_request_header_filters.load(AK::MemoryOrder::memory_order_relaxed);
}

bool ContentBlocker::has_header_filters() const
{
    return m_has_header_filters.load(AK::MemoryOrder::memory_order_relaxed);
}

bool ContentBlocker::may_match_header_filter(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url) const
{
    if (!has_header_filters() || !url.scheme().is_one_of("http"sv, "https"sv))
        return false;
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine)
        return false;
    return ContentBlocking::FFI::rust_content_blocker_may_match_header_filter(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), top_context.bytes());
}

bool ContentBlocker::may_match_request_header_filter(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url) const
{
    if (!has_request_header_filters() || !url.scheme().is_one_of("http"sv, "https"sv))
        return false;
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine)
        return false;
    return ContentBlocking::FFI::rust_content_blocker_may_match_request_header_filter(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), top_context.bytes());
}

bool ContentBlocker::may_match_ip_address_filter(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url) const
{
    if (!has_ip_address_filters() || !url.scheme().is_one_of("http"sv, "https"sv))
        return false;
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine)
        return false;
    return ContentBlocking::FFI::rust_content_blocker_may_match_ip_address_filter(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), top_context.bytes());
}

ContentBlocker::Decision ContentBlocker::check_response(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, HTTP::HeaderList const& headers, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!has_header_filters())
        return {};
    JsonArray pairs;
    for (auto const& header : headers) {
        JsonArray pair;
        pair.must_append(TextCodec::isomorphic_decode(header.name));
        pair.must_append(TextCodec::isomorphic_decode(header.value));
        pairs.must_append(move(pair));
    }
    auto serialized = pairs.serialized();
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    auto maybe_result = [&]() -> Optional<ContentBlocking::FFI::ContentBlockerDecision> {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        if (!engine || !ContentBlocking::FFI::rust_content_blocker_has_header_filters(engine))
            return {};
        return ContentBlocking::FFI::rust_content_blocker_block_response(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), serialized.bytes(), top_context.bytes(), ip_addresses.bytes());
    }();
    if (!maybe_result.has_value())
        return {};
    auto result = maybe_result.release_value();
    ScopeGuard release = [&] {
        ContentBlocking::FFI::rust_content_blocker_free_string(result.matched_rule.data, result.matched_rule.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.rewritten_url.data, result.rewritten_url.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.redirect_data_url.data, result.redirect_data_url.length);
    };
    Decision decision { .blocked = result.blocked };
    if (result.matched_rule.length)
        decision.matched_rule = MUST(String::from_utf8({ result.matched_rule.data, result.matched_rule.length }));
    return decision;
}

ContentBlocker::Decision ContentBlocker::check_request_headers(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, HTTP::HeaderList const& headers, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!has_request_header_filters())
        return {};
    JsonArray pairs;
    for (auto const& header : headers) {
        JsonArray pair;
        pair.must_append(TextCodec::isomorphic_decode(header.name));
        pair.must_append(TextCodec::isomorphic_decode(header.value));
        pairs.must_append(move(pair));
    }
    auto serialized = pairs.serialized();
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    auto maybe_result = [&]() -> Optional<ContentBlocking::FFI::ContentBlockerDecision> {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        if (!engine || !ContentBlocking::FFI::rust_content_blocker_has_request_header_filters(engine))
            return {};
        return ContentBlocking::FFI::rust_content_blocker_block_request_headers(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), serialized.bytes(), top_context.bytes(), ip_addresses.bytes());
    }();
    if (!maybe_result.has_value())
        return {};
    auto result = maybe_result.release_value();
    ScopeGuard release = [&] {
        ContentBlocking::FFI::rust_content_blocker_free_string(result.matched_rule.data, result.matched_rule.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.rewritten_url.data, result.rewritten_url.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.redirect_data_url.data, result.redirect_data_url.length);
    };
    Decision decision { .blocked = result.blocked };
    if (result.matched_rule.length)
        decision.matched_rule = MUST(String::from_utf8({ result.matched_rule.data, result.matched_rule.length }));
    return decision;
}

bool ContentBlocker::has_ip_address_filters() const
{
    return m_has_ip_address_filters.load(AK::MemoryOrder::memory_order_relaxed);
}

ContentBlocker::Decision ContentBlocker::check_ip_address(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, StringView ip_address, Optional<URL::URL> const& top_url) const
{
    if (!has_ip_address_filters())
        return {};
    auto address = serialized_url_for_matching(url);
    auto origin = serialized_url_for_matching(source_url_for_matching(source));
    auto top_context = serialized_top_context(url, source, type, top_url);
    auto maybe_result = [&]() -> Optional<ContentBlocking::FFI::ContentBlockerDecision> {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        if (!engine || !ContentBlocking::FFI::rust_content_blocker_has_ip_address_filters(engine))
            return {};
        return ContentBlocking::FFI::rust_content_blocker_check_ip_address(engine, address.bytes(), origin.bytes(), resource_type_to_adblock_request_type(type).bytes(), method.bytes(), ip_address.bytes(), top_context.bytes());
    }();
    if (!maybe_result.has_value())
        return {};
    auto result = maybe_result.release_value();
    ScopeGuard release = [&] {
        ContentBlocking::FFI::rust_content_blocker_free_string(result.matched_rule.data, result.matched_rule.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.rewritten_url.data, result.rewritten_url.length);
        ContentBlocking::FFI::rust_content_blocker_free_string(result.redirect_data_url.data, result.redirect_data_url.length);
    };
    Decision decision { .blocked = result.blocked };
    if (result.matched_rule.length)
        decision.matched_rule = MUST(String::from_utf8({ result.matched_rule.data, result.matched_rule.length }));
    return decision;
}

Vector<String> ContentBlocker::action_rules(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url, u8 action, StringView ip_addresses) const
{
    Vector<String> rules;
    if (!has_rules() || !url.scheme().is_one_of("http"sv, "https"sv)) return rules;
    auto address = serialized_url_for_matching(url);
    auto initiator = serialized_url_for_matching(source_url_for_matching(source));
    auto kind = resource_type_to_adblock_request_type(type);
    auto top = serialized_top_context(url, source, type, top_url);
    auto result = [&] {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        return engine ? ContentBlocking::FFI::rust_content_blocker_action_rules(engine, address.bytes(), initiator.bytes(), kind.bytes(), method.bytes(), top.bytes(), action, ip_addresses.bytes()) : ContentBlocking::FFI::ContentBlockerString {};
    }();
    ScopeGuard release = [&] { ContentBlocking::FFI::rust_content_blocker_free_string(result.data, result.length); };
    if (!result.length || result.length > 1 * MiB) return rules;
    auto value = JsonValue::from_string(StringView { result.data, result.length });
    if (value.is_error() || !value.value().is_array()) return rules;
    for (auto const& rule : value.value().as_array().values()) {
        if (rule.is_string()) rules.append(rule.as_string());
    }
    return rules;
}

u8 ContentBlocker::response_header_removals(URL::URL const& url, ResourceType type) const
{
    if (!m_has_response_header_removals.load(AK::MemoryOrder::memory_order_relaxed)
        || !url.scheme().is_one_of("http"sv, "https"sv)
        || (type != ResourceType::Document && type != ResourceType::Subdocument)) return 0;
    auto address = serialized_url_for_matching(url);
    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine) return 0;
    return ContentBlocking::FFI::rust_content_blocker_response_headers(engine, address.bytes()) & 15;
}

String ContentBlocker::response_modifiers(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, bool permissions, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!(permissions ? m_has_permissions_filters.load(AK::MemoryOrder::memory_order_relaxed) : m_has_replacement_filters.load(AK::MemoryOrder::memory_order_relaxed))
        || !url.scheme().is_one_of("http"sv, "https"sv)) return {};
    auto address = serialized_url_for_matching(url);
    auto initiator = serialized_url_for_matching(source_url_for_matching(source));
    auto kind = resource_type_to_adblock_request_type(type);
    auto top_context = serialized_top_context(url, source, type, top_url);
    auto result = [&] {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        return engine ? ContentBlocking::FFI::rust_content_blocker_response_modifiers(engine, address.bytes(), initiator.bytes(), kind.bytes(), method.bytes(), permissions, top_context.bytes(), ip_addresses.bytes()) : ContentBlocking::FFI::ContentBlockerString {};
    }();
    ScopeGuard release = [&] { ContentBlocking::FFI::rust_content_blocker_free_string(result.data, result.length); };
    if (!result.length || result.length > 512 * KiB) return {};
    auto text = String::from_utf8(StringView { result.data, result.length });
    if (text.is_error() || (permissions && !HTTP::is_header_value(text.value()))) return {};
    return text.release_value();
}

JsonArray ContentBlocker::response_replacements(URL::URL const& url, URL::URL const& source, ResourceType type, StringView method, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    auto text = response_modifiers(url, source, type, method, false, top_url, ip_addresses);
    if (text.is_empty()) return {};
    auto value = JsonValue::from_string(text);
    if (value.is_error() || !value.value().is_array()) return {};
    return value.value().as_array();
}

String ContentBlocker::csp_for_response(URL::URL const& url, URL::URL const& source_url, ResourceType type, StringView method, Optional<URL::URL> const& top_url, StringView ip_addresses) const
{
    if (!has_csp_filters() || !url.scheme().is_one_of("http"sv, "https"sv)
        || (type != ResourceType::Document && type != ResourceType::Subdocument))
        return {};
    auto address = serialized_url_for_matching(url);
    auto source = serialized_url_for_matching(source_url_for_matching(source_url));
    auto request_type = resource_type_to_adblock_request_type(type);
    auto top_context = serialized_top_context(url, source_url, type, top_url);
    auto result = [&] {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        return engine ? ContentBlocking::FFI::rust_content_blocker_csp(engine, address.bytes(), source.bytes(), request_type.bytes(), method.bytes(), top_context.bytes(), ip_addresses.bytes()) : ContentBlocking::FFI::ContentBlockerString {};
    }();
    ScopeGuard release = [&] { ContentBlocking::FFI::rust_content_blocker_free_string(result.data, result.length); };
    if (!result.length || result.length > 64 * KiB)
        return {};
    StringView value { result.data, result.length };
    if (!HTTP::is_header_value(value))
        return {};
    auto text = String::from_utf8(value);
    if (text.is_error())
        return {};
    return text.release_value();
}

Utf16String ContentBlocker::scriptlets_for_url(URL::URL const& url, bool isolated) const
{
    if (!has_rules() || !url.scheme().is_one_of("http"sv, "https"sv))
        return {};
    auto address = serialized_url(url);
    auto raw = [&] {
        MutexLocker locker(m_mutex);
        auto* engine = m_engine.load();
        return engine ? ContentBlocking::FFI::rust_content_blocker_scriptlets(engine, address.bytes(), isolated) : ContentBlocking::FFI::ContentBlockerString {};
    }();
    return take_rust_utf16_string(raw);
}

Utf16String ContentBlocker::cosmetic_style_sheet_for_url(URL::URL const& url) const
{
    return cosmetic_style_sheet_for_url(url, {}, {});
}

Utf16String ContentBlocker::cosmetic_style_sheet_for_url(URL::URL const& url, ReadonlySpan<Utf16FlyString> classes, ReadonlySpan<Utf16FlyString> ids) const
{
    if (!has_cosmetic_rules())
        return {};

    auto url_string = serialized_url(url);
    auto classes_string = join_lines(classes);
    if (classes_string.is_error())
        return {};

    auto ids_string = join_lines(ids);
    if (ids_string.is_error())
        return {};

    auto classes_bytes = classes_string.value().bytes_as_string_view();
    auto ids_bytes = ids_string.value().bytes_as_string_view();

    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine)
        return {};
    return take_rust_utf16_string(ContentBlocking::FFI::rust_content_blocker_cosmetic_css(
        engine,
        url_string.bytes(),
        classes_bytes.bytes(),
        ids_bytes.bytes()));
}

bool ContentBlocker::has_generic_cosmetic_selectors_for_url(URL::URL const& url, ReadonlySpan<Utf16FlyString> classes, ReadonlySpan<Utf16FlyString> ids) const
{
    if (!has_cosmetic_rules())
        return false;

    auto url_string = serialized_url(url);
    auto classes_string = join_lines(classes);
    if (classes_string.is_error())
        return false;

    auto ids_string = join_lines(ids);
    if (ids_string.is_error())
        return false;

    auto classes_bytes = classes_string.value().bytes_as_string_view();
    auto ids_bytes = ids_string.value().bytes_as_string_view();

    MutexLocker locker(m_mutex);
    auto* engine = m_engine.load();
    if (!engine)
        return false;
    return ContentBlocking::FFI::rust_content_blocker_has_generic_cosmetic_selectors(
        engine,
        url_string.bytes(),
        classes_bytes.bytes(),
        ids_bytes.bytes());
}

ContentBlocker::ResourceType ContentBlocker::resource_type_from_fetch_metadata(Optional<Fetch::Infrastructure::Request::Destination> const& destination, Optional<Fetch::Infrastructure::Request::InitiatorType> const& initiator_type, Fetch::Infrastructure::Request::Mode mode)
{
    using Fetch::Infrastructure::Request;

    if (mode == Request::Mode::WebSocket)
        return ResourceType::WebSocket;

    if (destination.has_value()) {
        switch (*destination) {
        case Request::Destination::Audio:
        case Request::Destination::Track:
        case Request::Destination::Video:
            return ResourceType::Media;
        case Request::Destination::Document:
            return ResourceType::Document;
        case Request::Destination::Embed:
        case Request::Destination::Object:
            return ResourceType::Object;
        case Request::Destination::Font:
            return ResourceType::Font;
        case Request::Destination::Frame:
        case Request::Destination::IFrame:
            return ResourceType::Subdocument;
        case Request::Destination::Image:
            return ResourceType::Image;
        case Request::Destination::AudioWorklet:
        case Request::Destination::PaintWorklet:
        case Request::Destination::Script:
        case Request::Destination::ServiceWorker:
        case Request::Destination::SharedWorker:
        case Request::Destination::Worker:
            return ResourceType::Script;
        case Request::Destination::Style:
            return ResourceType::Stylesheet;
        case Request::Destination::Text:
            return ResourceType::Other;
        case Request::Destination::JSON:
        case Request::Destination::Manifest:
        case Request::Destination::Report:
        case Request::Destination::WebIdentity:
        case Request::Destination::XSLT:
            return ResourceType::Other;
        }
        VERIFY_NOT_REACHED();
    }

    if (initiator_type.has_value()) {
        switch (*initiator_type) {
        case Request::InitiatorType::Audio:
        case Request::InitiatorType::Video:
        case Request::InitiatorType::Track:
            return ResourceType::Media;
        case Request::InitiatorType::Beacon:
        case Request::InitiatorType::Ping:
            return ResourceType::Ping;
        case Request::InitiatorType::Embed:
        case Request::InitiatorType::Object:
            return ResourceType::Object;
        case Request::InitiatorType::Fetch:
        case Request::InitiatorType::XMLHttpRequest:
            return ResourceType::XMLHttpRequest;
        case Request::InitiatorType::Font:
            return ResourceType::Font;
        case Request::InitiatorType::Frame:
        case Request::InitiatorType::IFrame:
            return ResourceType::Subdocument;
        case Request::InitiatorType::Image:
        case Request::InitiatorType::IMG:
            return ResourceType::Image;
        case Request::InitiatorType::Script:
            return ResourceType::Script;
        case Request::InitiatorType::CSS:
            return ResourceType::Stylesheet;
        case Request::InitiatorType::EarlyHint:
        case Request::InitiatorType::Body:
        case Request::InitiatorType::Input:
        case Request::InitiatorType::Link:
        case Request::InitiatorType::Other:
            return ResourceType::Other;
        }
        VERIFY_NOT_REACHED();
    }

    return ResourceType::Other;
}

// https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/webRequest/ResourceType
StringView ContentBlocker::web_request_type_from_fetch_metadata(Optional<Fetch::Infrastructure::Request::Destination> const& destination, Optional<Fetch::Infrastructure::Request::InitiatorType> const& initiator_type, Fetch::Infrastructure::Request::Mode mode)
{
    using Fetch::Infrastructure::Request;
    // NB: The webRequest API tells apart some types that the content blocker does not.
    if (destination.has_value()) {
        switch (*destination) {
        case Request::Destination::Manifest:
            return "web_manifest"sv;
        case Request::Destination::Report:
            return "csp_report"sv;
        case Request::Destination::XSLT:
            return "xslt"sv;
        default:
            break;
        }
    } else if (initiator_type == Request::InitiatorType::Beacon) {
        return "beacon"sv;
    }

    auto type = resource_type_from_fetch_metadata(destination, initiator_type, mode);
    switch (type) {
    case ResourceType::Document:
        return "main_frame"sv;
    case ResourceType::Subdocument:
        return "sub_frame"sv;
    default:
        // NB: The other types have the names that the content blocker gives them.
        return resource_type_to_adblock_request_type(type);
    }
}

URL::URL ContentBlocker::source_url_for_matching(URL::URL const& source_url)
{
    if (source_url.scheme() != "blob"sv)
        return source_url;

    auto parsed_url = URL::Parser::basic_parse(source_url.serialize_path());
    if (!parsed_url.has_value())
        return source_url;

    return parsed_url.release_value();
}

}
