#pragma once

#include <LibJS/Forward.h>
#include <LibJS/HostObjectABI.h>
#include <LibWeb/Forward.h>

namespace Web {

extern "C" JS::Realm* derpbird_realm_for_window(Bindings::Wrappable&, Bindings::WrapperWorld*);
extern "C" DOM::Node* derpbird_node_of_wrapper(JS::Object&, bool element_only);
extern "C" JS::Object* derpbird_wrap_rust_interface(JS::Realm&, u16, GC::ForeignCell&);
extern "C" JS::Object* derpbird_wrap(JS::Realm&, Bindings::Wrappable&);
extern "C" HTML::EnvironmentSettingsObject& derpbird_settings_for_realm(JS::Realm&);
extern "C" JSCompletion derpbird_serialize_value(JS::Realm&, JSValue, void*, void (*copy)(void*, u8 const*, size_t));
extern "C" JSCompletion derpbird_deserialize_value(JS::Realm&, u8 const*, size_t);
extern "C" void derpbird_report_exception(JS::Realm*, JSValue);

}
