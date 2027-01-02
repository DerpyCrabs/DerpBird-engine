#pragma once
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/NeverDestroyed.h>
#include <AK/RefCounted.h>
#include <AK/ScopeGuard.h>
#include <AK/StringBuilder.h>
#include <AK/Utf16StringBuilder.h>
#include <LibFetch/Loader/DerpBirdRegexResponseReplacement.h>
#include <LibGC/Root.h>
#include <LibJS/Runtime/NativeFunction.h>
#include <LibJS/Runtime/Realm.h>
#include <LibJS/Runtime/VM.h>
#include <LibJS/Script.h>
#include <LibRegex/ECMAScriptRegex.h>
#include <LibWeb/Page/DerpBirdJSONResponseRuntime.h>
#include <LibWeb/Page/DerpBirdScriptBindings.h>

namespace Web {

namespace Detail {

struct DerpBirdJSONSharedBudget final : public RefCounted<DerpBirdJSONSharedBudget> {
    GC_HOLDS_NO_CELL_EDGES;
    struct CompiledRegex {
        regex::ECMAScriptRegex regex;
        bool global { false };
        bool unicode { false };
    };
    explicit DerpBirdJSONSharedBudget(u64 initial)
        : remaining(initial)
    {
    }
    u64 remaining;
    HashMap<String, CompiledRegex> regex_cache;
};

inline ErrorOr<Utf16String> apply_compiled_regex_replacement(
    regex::ECMAScriptRegex const& regex,
    Utf16View text,
    Utf16View format,
    bool global,
    bool unicode,
    u64& remaining,
    size_t maximum_output = 16 * MiB)
{
    Utf16StringBuilder output;
    size_t consumed = 0;
    for (size_t offset = 0; offset <= text.length_in_code_units(); ++offset) {
        auto result = regex.search_budgeted(text, offset, remaining);
        if (result == regex::MatchResult::LimitExceeded)
            return Error::from_string_literal("Response regex execution limit");
        if (result != regex::MatchResult::Match)
            break;
        auto begin = regex.capture_slot(0), end = regex.capture_slot(1);
        if (begin < 0 || end < begin || static_cast<size_t>(end) > text.length_in_code_units())
            return Error::from_string_literal("Invalid regex capture");
        output.append(text.substring_view(consumed, begin - consumed));
        auto append_capture = [&](unsigned index) {
            auto start = regex.capture_slot(index * 2), finish = regex.capture_slot(index * 2 + 1);
            if (start >= 0 && finish >= start && static_cast<size_t>(finish) <= text.length_in_code_units())
                output.append(text.substring_view(start, finish - start));
        };
        for (size_t i = 0; i < format.length_in_code_units(); ++i) {
            auto ch = format.code_unit_at(i);
            if (ch != '$' || i + 1 == format.length_in_code_units()) {
                output.append_code_unit(ch);
                continue;
            }
            auto next = format.code_unit_at(i + 1);
            if (next == '$') {
                output.append_code_unit('$');
                ++i;
            } else if (next == '&') {
                append_capture(0);
                ++i;
            } else if (next == '`') {
                output.append(text.substring_view(0, begin));
                ++i;
            } else if (next == '\'') {
                output.append(text.substring_view(end));
                ++i;
            } else if (next >= '0' && next <= '9') {
                unsigned group = next - '0';
                size_t digits = 1;
                if (i + 2 < format.length_in_code_units()) {
                    auto second = format.code_unit_at(i + 2);
                    if (second >= '0' && second <= '9' && group * 10 + second - '0' <= regex.capture_count()) {
                        group = group * 10 + second - '0';
                        digits = 2;
                    }
                }
                if (group > 0 && group <= regex.capture_count()) {
                    append_capture(group);
                    i += digits;
                } else {
                    output.append_code_unit('$');
                }
            } else if (next == '<' && !regex.named_groups().is_empty()) {
                size_t end_name = i + 2;
                while (end_name < format.length_in_code_units() && format.code_unit_at(end_name) != '>')
                    ++end_name;
                if (end_name == format.length_in_code_units()) {
                    output.append_code_unit('$');
                } else {
                    auto name = format.substring_view(i + 2, end_name - i - 2);
                    for (auto const& group : regex.named_groups()) {
                        if (group.name == name) {
                            append_capture(group.index);
                            break;
                        }
                    }
                    i = end_name;
                }
            } else {
                output.append_code_unit('$');
            }
            if (output.length_in_code_units() > maximum_output)
                return Error::from_string_literal("Response replacement output limit");
        }
        if (output.length_in_code_units() > maximum_output)
            return Error::from_string_literal("Response replacement output limit");
        consumed = end;
        if (!global)
            break;
        offset = static_cast<size_t>(end);
        if (end > begin)
            --offset;
        else if (unicode && offset + 1 < text.length_in_code_units()
            && text.code_unit_at(offset) >= 0xd800 && text.code_unit_at(offset) <= 0xdbff
            && text.code_unit_at(offset + 1) >= 0xdc00 && text.code_unit_at(offset + 1) <= 0xdfff)
            ++offset;
    }
    output.append(text.substring_view(consumed));
    if (output.length_in_code_units() > maximum_output)
        return Error::from_string_literal("Response replacement output limit");
    return output.to_string();
}

inline Utf16String const& compiled_json_response_runtime_source()
{
    static NeverDestroyed<Utf16String> runtime = [] {
        auto source = MUST(String::from_utf8(derpbird_json_response_runtime));
        source = MUST(source.replace("let __remaining = 200000;"sv, "let __remaining = 200000;\nlet __writeCost = 1;"sv, ReplaceMode::FirstOnly));
        source = MUST(source.replace("case 're': return step.rval.test(`${v}`);"sv, "case 're': return step.rval.test(`${v}`) === target;"sv, ReplaceMode::FirstOnly));
        source = MUST(source.replace("const query = JSONPath.create(__query);"sv, "return (__input, __kind, __query) => {\n__remaining = 200000;\nconst query = JSONPath.create(__query);"sv, ReplaceMode::FirstOnly));
        source = MUST(source.replace("const __writeCost = 1 + (JSON.stringify(query.value)?.length ?? 0);"sv, "__writeCost = 1 + (JSON.stringify(query.value)?.length ?? 0);"sv, ReplaceMode::FirstOnly));
        source = MUST(source.replace("return output.join('');\n})()"sv, "return output.join('');\n};\n})()"sv, ReplaceMode::FirstOnly));
        return Utf16String::from_utf8(source);
    }();
    return *runtime;
}

class DerpBirdJSONResponseSession {
    AK_ALLOC_WITH_KMALLOC;
    AK_MAKE_NONCOPYABLE(DerpBirdJSONResponseSession);
    AK_MAKE_NONMOVABLE(DerpBirdJSONResponseSession);

public:
    static ErrorOr<NonnullOwnPtr<DerpBirdJSONResponseSession>> create(u64 budget)
    {
        auto& vm = JS::VM::the();
        auto context_result = JS::Realm::initialize_host_defined_realm(vm, nullptr, nullptr);
        if (context_result.is_error())
            return Error::from_string_literal("Unable to create JSON filtering realm");
        auto session = adopt_own(*new DerpBirdJSONResponseSession(vm, context_result.release_value(), budget));
        auto& realm = *session->m_context->realm();
        auto& global = realm.global_object();
        auto shared_budget = session->m_shared_budget;
        auto native_regex = JS::NativeFunction::create(realm, GC::create_function(GC::Heap::the(), GC::captures(shared_budget), [](auto& shared_budget, JS::VM& vm) -> JS::ThrowCompletionOr<JS::Value> {
            for (size_t i = 0; i < 4; ++i) {
                if (!vm.argument(i).is_string())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid JSON regex input"_utf16);
            }
            auto input = TRY(vm.argument(0).to_utf16_string(vm));
            auto pattern = TRY(vm.argument(1).to_utf16_string(vm)).to_utf8();
            auto flags = TRY(vm.argument(2).to_utf16_string(vm)).to_utf8();
            auto substitute = TRY(vm.argument(3).to_utf16_string(vm));
            auto test_only = vm.argument(4).is_boolean() && vm.argument(4).as_bool();
            if (pattern.bytes().size() > 4096 || substitute.length_in_code_units() > 8192)
                return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
            u8 seen_flags = 0;
            for (auto flag : flags.bytes()) {
                auto position = "gimsu"sv.find(static_cast<char>(flag));
                if (!position.has_value() || (seen_flags & (1u << *position)))
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
                seen_flags |= 1u << *position;
            }
            StringBuilder key_builder;
            key_builder.append(flags);
            key_builder.append('\0');
            key_builder.append(pattern);
            auto cache_key = key_builder.to_string();
            if (cache_key.is_error())
                return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
            auto cached = shared_budget->regex_cache.find(cache_key.value());
            if (cached == shared_budget->regex_cache.end()) {
                if (filter_regex_expansion(pattern.bytes()).is_error())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
                auto pattern_utf16 = Utf16String::from_utf8(pattern);
                auto compiled = regex::ECMAScriptRegex::compile(pattern_utf16.utf16_view(), {
                    .ignore_case = flags.contains('i'),
                    .multiline = flags.contains('m'),
                    .dot_all = flags.contains('s'),
                    .unicode = flags.contains('u'),
                });
                if (compiled.is_error())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
                if (shared_budget->regex_cache.size() >= 64)
                    shared_budget->regex_cache.clear();
                shared_budget->regex_cache.set(cache_key.value(), { compiled.release_value(), flags.contains('g'), flags.contains('u') });
                cached = shared_budget->regex_cache.find(cache_key.value());
            }
            auto const& entry = cached->value;
            if (test_only) {
                auto match = entry.regex.search_budgeted(input.utf16_view(), 0, shared_budget->remaining);
                if (match == regex::MatchResult::LimitExceeded)
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
                return JS::Value(match == regex::MatchResult::Match);
            }
            auto replaced = apply_compiled_regex_replacement(entry.regex, input.utf16_view(), substitute.utf16_view(), entry.global, entry.unicode, shared_budget->remaining);
            if (replaced.is_error())
                return derpbird_throw_type_error(*derpbird_js_current_realm(), "JSON regex limit or invalid pattern"_utf16);
            return derpbird_make_js_string(replaced.value());
        }), 5, "__nativeRegex"_utf16_fly_string, GC::Ptr<JS::Realm> { &realm });
        global.define_direct_property("__nativeRegex"_utf16_fly_string, native_regex, JS::default_attributes);
        auto script = JS::Script::parse(compiled_json_response_runtime_source().utf16_view(), realm);
        if (script.is_error())
            return Error::from_string_literal("Invalid JSON filtering runtime");
        auto runner = vm.run(script.value());
        if (runner.is_error() || !runner.value().is_object())
            return Error::from_string_literal("Invalid JSON filtering runtime");
        session->m_runner = runner.release_value().as_object();
        return session;
    }

    ~DerpBirdJSONResponseSession()
    {
        m_runner = {};
        if (m_context) {
            m_vm.pop_execution_context();
            m_context.clear();
        }
    }

    ErrorOr<Utf16String> run(Utf16String input, String const& kind, String const& query, u64& budget)
    {
        m_shared_budget->remaining = budget;
        ScopeGuard sync_budget = [&] { budget = m_shared_budget->remaining; };
        GC::RootVector<JS::Value> args;
        args.append(derpbird_make_js_string(input));
        args.append(derpbird_make_js_string(Utf16String::from_utf8(kind)));
        args.append(derpbird_make_js_string(Utf16String::from_utf8(query)));
        auto result = derpbird_call_js(JS::Value(m_runner.ptr()), JS::js_undefined(), args.span());
        if (result.is_error() || !result.value().is_string())
            return Error::from_string_literal("JSON response filtering failed");
        auto output = result.value().to_utf16_string(m_vm);
        if (output.is_error())
            return Error::from_string_literal("JSON response filtering failed");
        if (output.value().length_in_code_units() > 16 * MiB)
            return Error::from_string_literal("JSON response output limit");
        return output.release_value();
    }

private:
    DerpBirdJSONResponseSession(JS::VM& vm, NonnullOwnPtr<JS::ExecutionContext> context, u64 budget)
        : m_vm(vm)
        , m_context(move(context))
        , m_shared_budget(make_ref_counted<DerpBirdJSONSharedBudget>(budget))
    {
    }

    JS::VM& m_vm;
    OwnPtr<JS::ExecutionContext> m_context;
    NonnullRefPtr<DerpBirdJSONSharedBudget> m_shared_budget;
    GC::Root<JS::Object> m_runner;
};

} // namespace Detail

inline ErrorOr<Utf16String> replace_derpbird_json_response(Utf16String input, String const& kind, String const& query, u64& budget)
{
    auto session = TRY(Detail::DerpBirdJSONResponseSession::create(budget));
    return session->run(move(input), kind, query, budget);
}

inline ErrorOr<Utf16String> replace_derpbird_response(Utf16String input, JsonArray const& operations, u64* shared_budget = nullptr)
{
    u64 local_budget = 4'000'000;
    auto& remaining = shared_budget ? *shared_budget : local_budget;
    // Reuse a single bare realm and compiled JSONPath runtime across all JSON
    // operations in this response replacement pass.
    OwnPtr<Detail::DerpBirdJSONResponseSession> json_session;
    for (auto const& raw : operations.values()) {
        if (!raw.is_object()) return Error::from_string_literal("Invalid response replacement");
        auto const& operation = raw.as_object();
        if (auto kind = operation.get_string("json_kind"sv); kind.has_value()) {
            auto query = operation.get_string("query"sv);
            if (!query.has_value() || query->bytes().size() > 8192 || !kind->is_one_of("json"sv, "jsonl"sv))
                return Error::from_string_literal("Invalid JSON response replacement");
            if (!json_session)
                json_session = TRY(Detail::DerpBirdJSONResponseSession::create(remaining));
            input = TRY(json_session->run(move(input), *kind, *query, remaining));
        } else {
            JsonArray single;
            single.must_append(raw);
            input = TRY(replace_derpbird_regex_response(move(input), single, &remaining));
        }
    }
    return input;
}

}
