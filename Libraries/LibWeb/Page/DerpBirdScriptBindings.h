#pragma once

#include <AK/Error.h>
#include <AK/Span.h>
#include <AK/Utf16String.h>
#include <LibGC/RootVector.h>
#include <LibJS/Forward.h>
#include <LibJS/HostClassBuilder.h>
#include <LibJS/HostObjectABI.h>
#include <LibJS/Runtime/Completion.h>
#include <LibJS/Runtime/Object.h>
#include <LibJS/Runtime/VM.h>
#include <LibJS/Runtime/Value.h>
#include <LibWeb/Forward.h>

namespace Web {

extern "C" JS::Realm* derpbird_realm_for_window(Bindings::Wrappable&, Bindings::WrapperWorld*);
extern "C" DOM::Node* derpbird_node_of_wrapper(JS::Object&, bool element_only);
extern "C" JS::Object* derpbird_wrap_rust_interface(JS::Realm&, u16, GC::ForeignCell&);
extern "C" JS::Object* derpbird_wrap(JS::Realm&, Bindings::Wrappable&);
extern "C" HTML::EnvironmentSettingsObject& derpbird_settings_for_realm(JS::Realm&);
extern "C" void web_html_prepare_to_run_script(HTML::EnvironmentSettingsObject&);
extern "C" JSCompletion derpbird_serialize_value(JS::Realm&, JSValue, void*, void (*copy)(void*, u8 const*, size_t));
extern "C" JSCompletion derpbird_deserialize_value(JS::Realm&, u8 const*, size_t);
extern "C" void derpbird_report_exception(JS::Realm*, JSValue);

extern "C" JSValue derpbird_js_string(FlatPtr utf16_string_raw);
extern "C" JSCompletion derpbird_js_call(JSValue callee, JSValue this_value, JSValue const* arguments, size_t argument_count);
extern "C" WebIDL::Promise* derpbird_js_create_promise(JS::Realm&);
extern "C" JS::Object* derpbird_js_promise_object(WebIDL::Promise&);
extern "C" void derpbird_js_resolve_promise(WebIDL::Promise&, JSValue);
extern "C" void derpbird_js_reject_promise(WebIDL::Promise&, JSValue);
extern "C" JS::Object* derpbird_js_type_error(JS::Realm&, FlatPtr message_raw);
extern "C" JS::Object* derpbird_js_internal_error(JS::Realm&, FlatPtr message_raw);
extern "C" JS::Realm* derpbird_js_current_realm();
extern "C" JS::Object* derpbird_js_global_this(JS::Realm&);
extern "C" JS::Object* derpbird_js_object_prototype(JS::Realm&);
extern "C" JS::Object* derpbird_js_array_prototype(JS::Realm&);
extern "C" JS::Object* derpbird_js_object_prototype_of(JS::Object const&);
extern "C" JS::Object* derpbird_js_create_array(JS::Realm&, JSValue const* elements, size_t count);
extern "C" bool derpbird_js_is_function(JSValue);
extern "C" bool derpbird_js_to_boolean(JSValue);
extern "C" JSCompletion derpbird_js_is_array(JSValue);
extern "C" JSCompletion derpbird_js_length_of_array_like(JS::Object const&, u64* out_length);
extern "C" JSCompletion derpbird_js_own_string_keys(JS::Object const&, bool enumerable_only, void* output, bool (*append)(void*, JSValue));
extern "C" u8 derpbird_js_copy_array_buffer(JSValue, size_t max_bytes, void* output, void (*copy)(void*, u8 const*, size_t));
extern "C" size_t derpbird_js_execution_context_stack_size();
extern "C" void derpbird_js_save_execution_context_stack();
extern "C" void derpbird_js_restore_execution_context_stack();
extern "C" JS::Object* derpbird_dom_exception(JS::Realm&, u8 const* name, size_t name_length, FlatPtr message_raw);
extern "C" void derpbird_module_map_append_waiter(JS::Realm&, u8 const* url, size_t url_length, FlatPtr module_type_raw, u64 authority_id, GC::Cell* on_complete);
extern "C" bool derpbird_module_map_has_entry(JS::Realm&, u8 const* url, size_t url_length, FlatPtr module_type_raw, u64 authority_id);
extern "C" void derpbird_module_map_complete_fetch_null(JS::Realm&, u8 const* url, size_t url_length, FlatPtr module_type_raw, u64 authority_id);
extern "C" void derpbird_set_element_trusted_text(JS::Realm&, DOM::Element&, bool is_html_script, FlatPtr value_raw);
extern "C" void derpbird_sniff_html_encoding(
    u8 const* input, size_t input_length,
    u8 const* transport_charset, size_t transport_charset_length,
    bool scripting_enabled,
    u8 const* container_encoding, size_t container_encoding_length,
    u8 const* domain, size_t domain_length,
    bool is_file_url,
    u8 const** out_encoding, size_t* out_encoding_length);

template<typename T>
inline JS::ThrowCompletionOr<T> derpbird_completion_from_abi(JSCompletion completion)
{
    if (completion.variant == JS_COMPLETION_THROW)
        return JS::throw_completion(JS::HostABI::value_from_abi(completion.payload));
    VERIFY(completion.variant == JS_COMPLETION_NORMAL);
    if constexpr (IsSame<T, void>)
        return {};
    else if constexpr (IsSame<T, bool>)
        return completion.payload != 0;
    else if constexpr (IsSame<T, JS::Value>)
        return JS::HostABI::value_from_abi(completion.payload);
    else
        static_assert(DependentFalse<T>);
}

inline JS::Value derpbird_make_js_string(Utf16String const& string)
{
    return JS::HostABI::value_from_abi(derpbird_js_string(string.raw_identity()));
}

inline JS::Completion derpbird_throw_type_error(JS::Realm& realm, Utf16String const& message)
{
    return JS::throw_completion(derpbird_js_type_error(realm, message.raw_identity()));
}

inline JS::Completion derpbird_throw_internal_error(JS::Realm& realm, Utf16String const& message)
{
    return JS::throw_completion(derpbird_js_internal_error(realm, message.raw_identity()));
}

inline JS::Object& derpbird_make_dom_exception(JS::Realm& realm, StringView name, Utf16String const& message)
{
    return *derpbird_dom_exception(realm, reinterpret_cast<u8 const*>(name.characters_without_null_termination()), name.length(), message.raw_identity());
}

inline JS::Completion derpbird_throw_dom_exception(JS::Realm& realm, StringView name, Utf16String const& message)
{
    return JS::throw_completion(&derpbird_make_dom_exception(realm, name, message));
}

template<typename T>
inline JS::ThrowCompletionOr<T> derpbird_try_or_throw_oom(JS::Realm& realm, ErrorOr<T> result)
{
    if (result.is_error())
        return derpbird_throw_internal_error(realm, "Out of memory"_utf16);
    return result.release_value();
}

inline JS::ThrowCompletionOr<JS::Value> derpbird_call_js(JS::Value callee, JS::Value this_value, ReadonlySpan<JS::Value> arguments = {})
{
    static_assert(sizeof(JS::Value) == sizeof(JSValue));
    return derpbird_completion_from_abi<JS::Value>(derpbird_js_call(
        JS::HostABI::value_to_abi(callee),
        JS::HostABI::value_to_abi(this_value),
        reinterpret_cast<JSValue const*>(arguments.data()),
        arguments.size()));
}

inline JS::Object& derpbird_make_js_array(JS::Realm& realm, ReadonlySpan<JS::Value> elements)
{
    static_assert(sizeof(JS::Value) == sizeof(JSValue));
    return *derpbird_js_create_array(realm, reinterpret_cast<JSValue const*>(elements.data()), elements.size());
}

inline bool derpbird_value_is_function(JS::Value value)
{
    return derpbird_js_is_function(JS::HostABI::value_to_abi(value));
}

inline bool derpbird_value_to_boolean(JS::Value value)
{
    return derpbird_js_to_boolean(JS::HostABI::value_to_abi(value));
}

inline JS::ThrowCompletionOr<bool> derpbird_value_is_array(JS::Value value)
{
    return derpbird_completion_from_abi<bool>(derpbird_js_is_array(JS::HostABI::value_to_abi(value)));
}

inline JS::ThrowCompletionOr<u64> derpbird_length_of_array_like(JS::Object const& object)
{
    u64 length = 0;
    TRY(derpbird_completion_from_abi<void>(derpbird_js_length_of_array_like(object, &length)));
    return length;
}

inline JS::ThrowCompletionOr<void> derpbird_own_string_keys(JS::Object const& object, bool enumerable_only, size_t max_keys, GC::RootVector<JS::Value>& keys)
{
    struct Context {
        GC::RootVector<JS::Value>* keys;
        size_t max_keys;
    } context { &keys, max_keys };
    return derpbird_completion_from_abi<void>(derpbird_js_own_string_keys(object, enumerable_only, &context,
        [](void* raw_context, JSValue raw_key) -> bool {
            auto& context = *static_cast<Context*>(raw_context);
            context.keys->append(JS::HostABI::value_from_abi(raw_key));
            return context.keys->size() <= context.max_keys;
        }));
}

}
