use core::ffi::c_void;
use core::ptr::NonNull;

use libjs_rust::api::{
    Array, ArrayBuffer, ErrorKind, Gc, JSCompletion, JSValue, Must, Object, PrimitiveString, PromiseCapability,
    PropertyKey, Realm, Value, Vm, call, completion_into_abi, length_of_array_like, new_promise_capability,
};
use libweb_rust::dom::node_class::NodeClassId;

use super::dom_node::DomNode;
use super::interface::report_an_exception;
use super::lent_string::LentUtf16String;
use super::realm_data::WrapperWorld;
use super::world_realms::{principal_realm_of_window, realm_of_world_for_window};
use super::wrapper::wrap_wrappable_in_realm;

// The caller keeps the window and its optional extension world live for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn derpbird_realm_for_window(window: NonNull<c_void>, world: *mut c_void) -> *mut Realm {
    match NonNull::new(world) {
        Some(world) => unsafe {
            let vm = Vm::of_this_thread();
            let realm = realm_of_world_for_window(vm, WrapperWorld::other_than_main(world), window);
            crate::html::devtools_console::attach_content_script_console(vm, realm);
            realm
        },
        None => unsafe { principal_realm_of_window(window) },
    }
    .as_non_null()
    .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_node_of_wrapper(object: &Object, element_only: bool) -> *mut c_void {
    let class = if element_only {
        NodeClassId::Element
    } else {
        NodeClassId::Node
    };
    DomNode::of_wrapper(object, class).map_or(core::ptr::null_mut(), |node| node.as_ptr())
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_wrap(realm: NonNull<Realm>, object: NonNull<c_void>) -> *mut Object {
    // SAFETY: C++ lends a live realm and the start of a Wrappable.
    unsafe { wrap_wrappable_in_realm(Vm::of_this_thread(), Gc::from_non_null(realm), object) }
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_report_exception(realm: NonNull<Realm>, value: JSValue) {
    // SAFETY: Both arguments are live for the duration of this call.
    unsafe { report_an_exception(Gc::from_non_null(realm), Value::from_raw(value)) };
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_settings_for_realm(realm: NonNull<Realm>) -> *mut c_void {
    super::environment_settings_object::settings_object_of_realm(Vm::of_this_thread(), unsafe {
        Gc::from_non_null(realm)
    })
    .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_serialize_value(
    realm: NonNull<Realm>,
    value: JSValue,
    output: *mut c_void,
    copy: extern "C" fn(*mut c_void, *const u8, usize),
) -> JSCompletion {
    use crate::html::structured_serialize::structured_serialize_for_storage;
    let realm = unsafe { Gc::from_non_null(realm) };
    super::world::with_call_context(Vm::of_this_thread(), realm, |cx| {
        let result = structured_serialize_for_storage(cx, unsafe { Value::from_raw(value) })
            .map(|bytes| copy(output, bytes.as_ptr(), bytes.len()))
            .map_err(|error| error.throw(cx));
        completion_into_abi(result)
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_deserialize_value(
    realm: NonNull<Realm>,
    data: *const u8,
    size: usize,
) -> JSCompletion {
    use crate::html::structured_serialize::structured_deserialize_for_storage;
    let realm = unsafe { Gc::from_non_null(realm) };
    let bytes = unsafe { ak::slice_from_raw_parts(data, size) };
    super::world::with_call_context(Vm::of_this_thread(), realm, |cx| {
        completion_into_abi(structured_deserialize_for_storage(cx, bytes).map_err(|error| error.throw(cx)))
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_wrap_rust_interface(
    realm: *mut c_void,
    interface: u16,
    cell: *mut c_void,
) -> *mut c_void {
    unsafe { super::wrapper::wrap_rust_interface_object(realm, interface, cell) }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_current_wrapper_world() -> *mut c_void {
    let vm = Vm::of_this_thread();
    vm.current_realm().map_or(core::ptr::null_mut(), |realm| {
        super::realm_data::wrapper_world_of(vm, realm).as_ptr()
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_string(string: LentUtf16String<'_>) -> JSValue {
    let vm = Vm::of_this_thread();
    Value::from_string(PrimitiveString::create(vm, string.to_utf16_string())).to_raw()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_call(
    callee: JSValue,
    this_value: JSValue,
    arguments: *const JSValue,
    argument_count: usize,
) -> JSCompletion {
    let vm = Vm::of_this_thread();
    let callee = unsafe { Value::from_raw(callee) };
    let this_value = unsafe { Value::from_raw(this_value) };
    let arguments = if argument_count == 0 {
        &[]
    } else {
        unsafe { core::slice::from_raw_parts(arguments.cast::<Value>(), argument_count) }
    };
    completion_into_abi(call(vm, callee, this_value, arguments))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_create_promise(realm: NonNull<Realm>) -> *mut PromiseCapability {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let constructor = realm.intrinsics().promise_constructor(vm);
    new_promise_capability(vm, Value::from_object(constructor))
        .must()
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_promise_object(promise: NonNull<PromiseCapability>) -> *mut Object {
    unsafe { Gc::from_non_null(promise) }.promise().as_non_null().as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_resolve_promise(promise: NonNull<PromiseCapability>, value: JSValue) {
    let vm = Vm::of_this_thread();
    let promise = unsafe { Gc::from_non_null(promise) };
    let value = unsafe { Value::from_raw(value) };
    call(vm, Value::from_object(promise.resolve()), Value::UNDEFINED, &[value]).must();
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_reject_promise(promise: NonNull<PromiseCapability>, reason: JSValue) {
    let vm = Vm::of_this_thread();
    let promise = unsafe { Gc::from_non_null(promise) };
    let reason = unsafe { Value::from_raw(reason) };
    call(vm, Value::from_object(promise.reject()), Value::UNDEFINED, &[reason]).must();
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_type_error(realm: NonNull<Realm>, message: LentUtf16String<'_>) -> *mut Object {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    ErrorKind::TypeError
        .create(vm, realm, message.to_utf16_string())
        .upcast::<Object>()
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_internal_error(realm: NonNull<Realm>, message: LentUtf16String<'_>) -> *mut Object {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    ErrorKind::InternalError
        .create(vm, realm, message.to_utf16_string())
        .upcast::<Object>()
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_current_realm() -> *mut Realm {
    Vm::of_this_thread()
        .current_realm()
        .map_or(core::ptr::null_mut(), |realm| realm.as_non_null().as_ptr())
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_global_this(realm: NonNull<Realm>) -> *mut Object {
    unsafe { Gc::from_non_null(realm) }
        .global_environment()
        .global_this_value()
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_object_prototype(realm: NonNull<Realm>) -> *mut Object {
    let vm = Vm::of_this_thread();
    unsafe { Gc::from_non_null(realm) }
        .intrinsics()
        .object_prototype(vm)
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_array_prototype(realm: NonNull<Realm>) -> *mut Object {
    let vm = Vm::of_this_thread();
    unsafe { Gc::from_non_null(realm) }
        .intrinsics()
        .array_prototype(vm)
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_object_prototype_of(object: &Object) -> *mut Object {
    object
        .prototype()
        .map_or(core::ptr::null_mut(), |prototype| prototype.as_non_null().as_ptr())
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_create_array(
    realm: NonNull<Realm>,
    elements: *const JSValue,
    count: usize,
) -> *mut Object {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let elements = if count == 0 {
        &[]
    } else {
        unsafe { core::slice::from_raw_parts(elements.cast::<Value>(), count) }
    };
    Array::create_from(vm, realm, elements)
        .upcast::<Object>()
        .as_non_null()
        .as_ptr()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_is_function(value: JSValue) -> bool {
    unsafe { Value::from_raw(value) }.is_function()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_to_boolean(value: JSValue) -> bool {
    unsafe { Value::from_raw(value) }.to_boolean()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_is_array(value: JSValue) -> JSCompletion {
    let vm = Vm::of_this_thread();
    completion_into_abi(unsafe { Value::from_raw(value) }.is_array(vm))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_length_of_array_like(object: &Object, out_length: *mut u64) -> JSCompletion {
    let vm = Vm::of_this_thread();
    let result = length_of_array_like(vm, object).map(|length| unsafe {
        out_length.write(length);
    });
    completion_into_abi(result)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_own_string_keys(
    object: &Object,
    enumerable_only: bool,
    output: *mut c_void,
    append: extern "C" fn(*mut c_void, JSValue) -> bool,
) -> JSCompletion {
    let vm = Vm::of_this_thread();
    let result = (|| {
        let keys = object.internal_own_property_keys(vm)?;
        for index in 0..keys.len() {
            let key = keys.get(index).expect("the index is in bounds");
            if !key.is_string() {
                continue;
            }
            if enumerable_only {
                let property_key = PropertyKey::from_value(vm, key).must();
                let descriptor = object.internal_get_own_property(vm, &property_key)?;
                if !descriptor.is_some_and(|descriptor| descriptor.enumerable == Some(true)) {
                    continue;
                }
            }
            if !append(output, key.to_raw()) {
                break;
            }
        }
        Ok(())
    })();
    completion_into_abi(result)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_copy_array_buffer(
    value: JSValue,
    max_bytes: usize,
    output: *mut c_void,
    copy: extern "C" fn(*mut c_void, *const u8, usize),
) -> u8 {
    let value = unsafe { Value::from_raw(value) };
    let Some(buffer) = value
        .is_object()
        .then(|| value.as_object().downcast::<ArrayBuffer>())
        .flatten()
    else {
        return 1;
    };
    if buffer.is_detached() || buffer.is_shared_array_buffer() || buffer.byte_length() > max_bytes {
        return 2;
    }
    let bytes = buffer.copy_all_to_byte_buffer();
    copy(output, bytes.as_ptr(), bytes.len());
    0
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_execution_context_stack_size() -> usize {
    Vm::of_this_thread().execution_context_stack_size()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_save_execution_context_stack() {
    Vm::of_this_thread().save_execution_context_stack();
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_js_restore_execution_context_stack() {
    Vm::of_this_thread().restore_execution_context_stack();
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_dom_exception(
    realm: NonNull<Realm>,
    name: *const u8,
    name_length: usize,
    message: LentUtf16String<'_>,
) -> *mut Object {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let name = core::str::from_utf8(unsafe { ak::slice_from_raw_parts(name, name_length) })
        .expect("DOMException name is valid UTF-8");
    let message = message.to_utf16_string();
    if name == "QuotaExceededError" {
        return crate::webidl::quota_exceeded_error::create(realm, message)
            .as_non_null()
            .as_ptr();
    }
    let error = crate::bindings::interface::allocate(vm, |_| {
        crate::webidl::dom_exception::DOMException::new(ak::Utf16String::from_utf8(name), message)
    });
    super::world::with_call_context(vm, realm, |cx| crate::bindings::interface::wrap(cx, error))
        .as_non_null()
        .as_ptr()
}

fn derpbird_module_location(
    url: *const u8,
    url_length: usize,
    module_type: LentUtf16String<'_>,
    authority_id: u64,
) -> crate::html::module_map::ModuleLocationTuple {
    let url_str = core::str::from_utf8(unsafe { ak::slice_from_raw_parts(url, url_length) })
        .expect("module URL is valid UTF-8");
    let url = liburl_rust::basic_parse(url_str, liburl_rust::BasicParseOptions::new())
        .expect("module URL parses");
    crate::html::module_map::ModuleLocationTuple {
        url,
        module_type: module_type.to_utf16_string(),
        authority_id,
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_module_map_append_waiter(
    realm: NonNull<Realm>,
    url: *const u8,
    url_length: usize,
    module_type: LentUtf16String<'_>,
    authority_id: u64,
    on_complete: NonNull<c_void>,
) {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let location = derpbird_module_location(url, url_length, module_type, authority_id);
    let callback = crate::html::fetching::OnFetchScriptComplete::Cpp(unsafe {
        super::cpp_cell::CppCell::from_raw(on_complete.as_ptr())
    });
    let data = super::realm_data::realm_data(vm, realm);
    let mut module_map = data.module_map.borrow_mut(vm);
    if let Some(crate::html::module_map::ModuleMapEntry::Callbacks(callbacks)) = module_map.get_mut(&location) {
        callbacks.push(callback);
    } else {
        module_map.insert(location, crate::html::module_map::ModuleMapEntry::Callbacks(vec![callback]));
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_module_map_has_entry(
    realm: NonNull<Realm>,
    url: *const u8,
    url_length: usize,
    module_type: LentUtf16String<'_>,
    authority_id: u64,
) -> bool {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let location = derpbird_module_location(url, url_length, module_type, authority_id);
    super::realm_data::realm_data(vm, realm)
        .module_map
        .borrow()
        .contains_key(&location)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_module_map_complete_fetch_null(
    realm: NonNull<Realm>,
    url: *const u8,
    url_length: usize,
    module_type: LentUtf16String<'_>,
    authority_id: u64,
) {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let location = derpbird_module_location(url, url_length, module_type, authority_id);
    crate::html::module_map::complete_fetch(vm, realm, &location, None);
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_set_element_trusted_text(
    realm: NonNull<Realm>,
    element: NonNull<c_void>,
    is_html_script: bool,
    value: LentUtf16String<'_>,
) {
    let vm = Vm::of_this_thread();
    let realm = unsafe { Gc::from_non_null(realm) };
    let cell = unsafe { &*element.as_ptr().cast::<libweb_rust::dom::node::NodeCell>() };
    let value = value.to_utf16_string();
    super::world::with_call_context(vm, realm, |cx| {
        if is_html_script {
            // SAFETY: Caller checked that the element is an HTMLScriptElement.
            unsafe { libweb_rust::dom::bindings::set_script_element_script_text(cx, cell, &value) };
        }
        libweb_rust::dom::bindings::string_replace_all(cx, cell, &value);
    });
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_sniff_html_encoding(
    input: *const u8,
    input_length: usize,
    transport_charset: *const u8,
    transport_charset_length: usize,
    scripting_enabled: bool,
    container_encoding: *const u8,
    container_encoding_length: usize,
    domain: *const u8,
    domain_length: usize,
    is_file_url: bool,
    out_encoding: *mut *const u8,
    out_encoding_length: *mut usize,
) {
    let input = unsafe { ak::slice_from_raw_parts(input, input_length) };
    let transport_charset = (transport_charset_length > 0)
        .then(|| unsafe { ak::slice_from_raw_parts(transport_charset, transport_charset_length) });
    let container_encoding = (container_encoding_length > 0)
        .then(|| unsafe { ak::slice_from_raw_parts(container_encoding, container_encoding_length) });
    let domain = (domain_length > 0).then(|| unsafe { ak::slice_from_raw_parts(domain, domain_length) });
    let facts = libweb_rust::encoding_sniffing::DocumentFacts {
        same_origin_container_document_encoding: container_encoding,
        domain,
        is_file_url,
    };
    let sniffed = libweb_rust::encoding_sniffing::run_encoding_sniffing_algorithm(
        input,
        transport_charset,
        scripting_enabled,
        &facts,
    );
    unsafe {
        out_encoding.write(sniffed.encoding.as_ptr());
        out_encoding_length.write(sniffed.encoding.len());
    }
}
