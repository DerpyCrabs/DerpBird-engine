#pragma once

#include <LibJS/HostClassBuilder.h>
#include <LibJS/Runtime/Realm.h>
#include <LibWeb/Page/DerpBirdScriptBindings.h>
#include <LibWeb/Page/DerpBirdValueKey.h>
#include <LibWeb/WebIDL/QuotaExceededError.h>

namespace Web {

inline JS::Completion derpbird_dom_error(JS::Realm& realm, WebIDL::DOMException& exception)
{
    return JS::throw_completion(derpbird_wrap(realm, exception));
}

// Use Ladybird's stable LBSC storage envelope/version (not its IPC format).
// This retains undefined, UTF-16 code units, numeric edge cases and object graphs.
// The storage service treats these bytes as opaque and never evaluates them.
// ToString can execute caller code. A privileged caller must check its world and
// document again after this returns, before dispatching a storage operation.
inline JS::ThrowCompletionOr<String> encode_derpbird_value_key(JS::VM& vm, JS::Value key)
{
    auto string = TRY(key.to_utf16_string(vm));
    auto encoded = DerpBirdValueKey::encode(string.utf16_view());
    if (encoded.is_error() && encoded.error().is_errno() && encoded.error().code() == E2BIG)
        return derpbird_dom_error(*vm.current_realm(), *WebIDL::QuotaExceededError::create("Userscript key exceeds its encoded storage quota"_utf16));
    return TRY_OR_THROW_OOM(vm, move(encoded));
}

inline constexpr size_t derpbird_max_value_bytes = 1024 * 1024;

inline JS::ThrowCompletionOr<ByteBuffer> encode_derpbird_value(JS::VM& vm, JS::Value value)
{
    ErrorOr<ByteBuffer> result = ByteBuffer {};
    auto completion = derpbird_serialize_value(*vm.current_realm(), JS::HostABI::value_to_abi(value), &result,
        [](void* output, u8 const* data, size_t size) {
            auto& result = *static_cast<ErrorOr<ByteBuffer>*>(output);
            if (size > derpbird_max_value_bytes)
                result = Error::from_errno(E2BIG);
            else
                result = ByteBuffer::copy(data, size);
        });
    TRY(JS::HostABI::completion_from_abi<void>(completion));
    if (result.is_error() && result.error().code() == E2BIG)
        return derpbird_dom_error(*vm.current_realm(), *WebIDL::QuotaExceededError::create("Userscript value exceeds 1 MiB"_utf16));
    return TRY_OR_THROW_OOM(vm, move(result));
}

inline JS::ThrowCompletionOr<JS::Value> decode_derpbird_value(JS::VM& vm, ReadonlyBytes bytes, JS::Realm& target_realm)
{
    if (bytes.size() > derpbird_max_value_bytes)
        return derpbird_dom_error(*vm.current_realm(), *WebIDL::QuotaExceededError::create("Stored userscript value exceeds 1 MiB"_utf16));
    return JS::HostABI::completion_from_abi<JS::Value>(derpbird_deserialize_value(target_realm, bytes.data(), bytes.size()));
}

}
