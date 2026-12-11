use core::ffi::c_void;
use core::ptr::NonNull;

use libjs_rust::api::{Gc, JSValue, Object, Realm, Value, Vm};
use libweb_rust::dom::node_class::NodeClassId;

use super::dom_node::DomNode;
use super::interface::report_an_exception;
use super::realm_data::WrapperWorld;
use super::world_realms::{principal_realm_of_window, realm_of_world_for_window};
use super::wrapper::wrap_wrappable_in_realm;

// The caller keeps the window and its optional extension world live for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn derpbird_realm_for_window(window: NonNull<c_void>, world: *mut c_void) -> *mut Realm {
    match NonNull::new(world) {
        Some(world) => unsafe {
            realm_of_world_for_window(Vm::of_this_thread(), WrapperWorld::other_than_main(world), window)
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
) -> libjs_rust::api::JSCompletion {
    use crate::html::structured_serialize::structured_serialize_for_storage;
    let realm = unsafe { Gc::from_non_null(realm) };
    super::world::with_call_context(Vm::of_this_thread(), realm, |cx| {
        let result = structured_serialize_for_storage(cx, unsafe { Value::from_raw(value) })
            .map(|bytes| copy(output, bytes.as_ptr(), bytes.len()))
            .map_err(|error| error.throw(cx));
        libjs_rust::api::completion_into_abi(result)
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn derpbird_deserialize_value(
    realm: NonNull<Realm>,
    data: *const u8,
    size: usize,
) -> libjs_rust::api::JSCompletion {
    use crate::html::structured_serialize::structured_deserialize_for_storage;
    let realm = unsafe { Gc::from_non_null(realm) };
    let bytes = unsafe { ak::slice_from_raw_parts(data, size) };
    super::world::with_call_context(Vm::of_this_thread(), realm, |cx| {
        libjs_rust::api::completion_into_abi(
            structured_deserialize_for_storage(cx, bytes).map_err(|error| error.throw(cx)),
        )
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
