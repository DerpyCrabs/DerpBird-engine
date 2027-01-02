#pragma once

#include <AK/NonnullOwnPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/Weakable.h>
#include <LibFetch/Loader/DerpBirdInsertionAuthority.h>
#include <AK/Utf16StringBuilder.h>
#include <LibWeb/Page/DerpBirdScriptValues.h>
#include <LibWeb/Page/DerpBirdWebRequestRegistration.h>
#include <LibGC/Root.h>
#include <LibJS/HostClassBuilder.h>
#include <LibJS/Script.h>
#include <LibWeb/Page/DerpBirdScriptBindings.h>
#include <LibWeb/Bindings/HostDefined.h>
#include <LibJS/Runtime/Realm.h>
#include <LibWeb/Bindings/MainThreadVM.h>
#include <LibWeb/Bindings/Module.h>
#include <LibWeb/Bindings/WrapperWorld.h>
#include <LibWeb/Bindings/PrincipalHostDefined.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/DOM/Element.h>
#include <LibWeb/Bindings/Wrappable.h>
#include <LibWeb/DOM/DocumentObserver.h>
#include <LibWeb/HTML/BrowsingContext.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/HTML/HTMLImageElement.h>
#include <LibWeb/HTML/HTMLScriptElement.h>
#include <LibWeb/Namespace.h>
#include <LibWeb/HTML/WindowProxy.h>

namespace Web {

// A native-owned execution world for one script in one document. This class
// installs privileged APIs only through a native capability-checked transport.
// Document inactivity revokes the world; owners also close it on script removal.
class DerpBirdScriptWorld : public Weakable<DerpBirdScriptWorld> {
    AK_MAKE_NONCOPYABLE(DerpBirdScriptWorld);
    AK_MAKE_NONMOVABLE(DerpBirdScriptWorld);

public:
    AK_ALLOC_WITH_KMALLOC;

    static ErrorOr<NonnullOwnPtr<DerpBirdScriptWorld>> create(DOM::Document& document, bool raw = false)
    {
        auto context = document.browsing_context();
        if (!context || !document.is_fully_active())
            return Error::from_string_literal("Userscript document is not active");
        auto window = document.window();
        auto active_flag = make_ref_counted<ActiveFlag>();
        if (raw) {
            auto& principal = *derpbird_realm_for_window(*window, nullptr);
            GC::Root<JS::Object> bindings = JS::Object::create(principal, nullptr);
            auto owner = adopt_own(*new DerpBirdScriptWorld(document, principal, {}, {}, bindings, active_flag));
            auto is_active = JS::NativeFunction::create(principal,
                GC::create_function(GC::Heap::the(), GC::captures(active_flag, GC::Root { &document }), [](auto& active_flag, auto& document, JS::VM&) -> JS::ThrowCompletionOr<JS::Value> {
                    return JS::Value { active_flag->active && document->is_fully_active() };
                }), 0, "__derpbirdIsActive"_utf16_fly_string, GC::Ptr<JS::Realm> { &principal });
            bindings->define_direct_property("__derpbirdIsActive"_utf16_fly_string, is_active, JS::default_attributes);
            return owner;
        }
        GC::Root<Bindings::WrapperWorld> world = GC::Heap::the().allocate<Bindings::WrapperWorld>(Bindings::WrapperWorld::Type::Extension);
        auto execution = Bindings::realm_execution_context_of_wrapper_world_for_window(*window, *world);
        auto& realm = *derpbird_realm_for_window(*window, world.ptr());
        auto owner = adopt_own(*new DerpBirdScriptWorld(document, realm, world, execution, {}, active_flag));
        auto is_active = JS::NativeFunction::create(realm,
            GC::create_function(GC::Heap::the(), GC::captures(world, active_flag, GC::Root { &document }), [](auto& world, auto& active_flag, auto& document, JS::VM&) -> JS::ThrowCompletionOr<JS::Value> {
                return JS::Value { active_flag->active && !world->is_detached() && document->is_fully_active() };
            }), 0, "__derpbirdIsActive"_utf16_fly_string, GC::Ptr<JS::Realm> { &realm });
        realm.global_object().define_direct_property("__derpbirdIsActive"_utf16_fly_string, is_active, JS::default_attributes);
        return owner;
    }

    ~DerpBirdScriptWorld() { close(); }

    JS::Realm& realm() { return *m_realm; }

    void close()
    {
        if (!m_closed) {
            m_closed = true;
            m_active_flag->active = false;
            if (m_values) m_values->close();
            m_observer->set_observes_derpbird_url_changes(false);
            m_observer->set_document_became_inactive(nullptr);
            m_observer = {};
            if (m_world) m_world->detach();
            m_raw_bindings = {};
        }
    }

    // Explicit unsafeWindow grant: expose the page's WindowProxy, not this
    // extension world's DOM wrapper. GM capabilities stay in the isolated realm.
    void expose_unsafe_window()
    {
        VERIFY(!m_closed && m_document->is_fully_active());
        auto& principal = *derpbird_realm_for_window(*m_document->window(), nullptr);
        bindings_object().define_direct_property("unsafeWindow"_utf16_fly_string,
            derpbird_js_global_this(principal), JS::Attribute::Enumerable);
    }

    ErrorOr<void> expose_url_changes(bool raw = false)
    {
        auto setup = uR"JS((() => {
            if (Object.getOwnPropertyDescriptor(window, "onurlchange")) return;
            let handler = null;
            const add = window.addEventListener.bind(window);
            const remove = window.removeEventListener.bind(window);
            Object.defineProperty(window, 'onurlchange', {
                configurable: true, enumerable: true,
                get() { return handler; },
                set(value) {
                    if (handler) remove('urlchange', handler);
                    handler = typeof value === 'function' ? value : null;
                    if (handler) add('urlchange', handler);
                }
            });
        })())JS"sv;
        auto result = TRY(raw ? run_raw(setup) : run(setup));
        if (result.type() != JS::Completion::Type::Normal) return Error::from_string_literal("Cannot install URL change events");
        m_observer->set_observes_derpbird_url_changes(true);
        return {};
    }

    void install_values(String script_id, Vector<String> const& grants, DerpBirdScriptValues::Send send, bool raw = false)
    {
        VERIFY(!m_values && !m_closed);
        auto world = m_world;
        auto active_flag = m_active_flag;
        auto& api_realm = raw ? *derpbird_realm_for_window(*m_document->window(), nullptr) : *m_realm;
        m_values = DerpBirdScriptValues::create(api_realm, move(script_id), move(send),
            [world, active_flag, document = m_document] {
                return active_flag->active && (!world || !world->is_detached()) && document->is_fully_active();
            });
        auto gm = JS::Object::create(api_realm, derpbird_js_object_prototype(api_realm));
        m_values->install(*gm, grants);
        m_values->install_legacy(grants, &bindings_object());
        bindings_object().define_direct_property("GM"_utf16_fly_string, gm, JS::default_attributes);
        m_observer->set_document_became_inactive(GC::create_function(GC::Heap::the(), GC::captures(world, active_flag, m_values->make_weak_ptr()), [](auto& world, auto& active_flag, auto& values) {
            active_flag->active = false;
            if (values) values->close();
            if (world) world->detach();
        }));
    }

    void install_element_insertion(Vector<String> const& grants, bool raw)
    {
        bool elements = grants.contains_slow("GM_addElement"sv) || grants.contains_slow("GM.addElement"sv);
        bool styles = grants.contains_slow("GM_addStyle"sv) || grants.contains_slow("GM.addStyle"sv);
        if (!elements && !styles) return;
        auto world = m_world;
        auto active_flag = m_active_flag;
        auto& realm = raw ? *derpbird_realm_for_window(*m_document->window(), nullptr) : *m_realm;
        auto authority = DerpBirdInsertionAuthority::create([owner = make_weak_ptr()] {
            return owner && owner->is_active();
        });
        // GM insertion supplies trusted extension input without invoking the
        // page's Trusted Types default policy. Accept only primitive strings:
        // conversions/getters must run before entering the native operation.
        auto configure = JS::NativeFunction::create(realm,
            GC::create_function(GC::Heap::the(), GC::captures(world, active_flag, m_document, elements, styles, authority), [](auto& world, auto& active_flag, auto& document, auto& elements, auto& styles, auto& authority, JS::VM& vm) -> JS::ThrowCompletionOr<JS::Value> {
                if (!active_flag->active || (world && world->is_detached()) || !authority->active())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Userscript was revoked"_utf16);
                if (!vm.argument(0).is_object() || !vm.argument(1).is_string() || !vm.argument(2).is_string())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid userscript element configuration"_utf16);
                auto* element = static_cast<DOM::Element*>(derpbird_node_of_wrapper(vm.argument(0).as_object(), true));
                if (!element || &element->document() != document.ptr() || element->parent() || element->is_connected()
                    || (!elements && !(styles && element->namespace_uri() == Namespace::HTML && element->local_name() == u"style"sv)))
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Userscript configuration is outside its grant or document"_utf16);
                auto name = TRY(vm.argument(1).to_utf16_string(vm));
                auto value = TRY(vm.argument(2).to_utf16_string(vm));
                if (name == u"textContent"sv) {
                    derpbird_set_element_trusted_text(*derpbird_js_current_realm(), *element, is<HTML::HTMLScriptElement>(*element), value.raw_identity());
                } else {
                    if (!DOM::is_valid_attribute_local_name(name.utf16_view()))
                        return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid userscript attribute name"_utf16);
                    auto qualified_name = Utf16FlyString::from_utf16(name.utf16_view());
                    if (element->namespace_uri() == Namespace::HTML && document->document_type() == DOM::Document::Type::HTML)
                        qualified_name = qualified_name.to_ascii_lowercase();
                    element->set_attribute_value(qualified_name, value);
                }
                return vm.argument(0);
            }), 3, "__derpbirdConfigureElement"_utf16_fly_string, GC::Ptr<JS::Realm> { &realm });
        bindings_object().define_direct_property("__derpbirdConfigureElement"_utf16_fly_string, configure, JS::default_attributes);
        auto function = JS::NativeFunction::create(realm,
            GC::create_function(GC::Heap::the(), GC::captures(world, active_flag, m_document, elements, styles, authority), [](auto& world, auto& active_flag, auto& document, auto& elements, auto& styles, auto& authority, JS::VM& vm) -> JS::ThrowCompletionOr<JS::Value> {
                if (!active_flag->active || (world && world->is_detached()) || !authority->active())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Userscript was revoked"_utf16);
                if (!vm.argument(0).is_object() || !vm.argument(1).is_object())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid userscript insertion"_utf16);
                auto* element = static_cast<DOM::Element*>(derpbird_node_of_wrapper(vm.argument(0).as_object(), true));
                auto* parent = derpbird_node_of_wrapper(vm.argument(1).as_object(), false);
                if (!element || !parent || &element->document() != document.ptr() || &parent->document() != document.ptr()
                    || element->parent() || element->is_connected()
                    || (!elements && !(styles && element->namespace_uri() == Namespace::HTML && element->local_name() == u"style"sv)))
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Userscript insertion is outside its grant or document"_utf16);
                auto previous = element->derpbird_userscript_insertion_active();
                auto previous_authority = element->derpbird_insertion_authority();
                auto insertion_authority = DerpBirdInsertionAuthority::create([authority] { return authority->active(); });
                element->set_derpbird_insertion_authority(insertion_authority);
                element->set_derpbird_userscript_insertion_active(true);
                bool pending_connection = false;
                ScopeGuard restore = [&] {
                    if (pending_connection) return;
                    element->set_derpbird_userscript_insertion_active(previous);
                    element->set_derpbird_insertion_authority(move(previous_authority));
                };
                auto result = parent->append_child(*element);
                if (result.is_exception())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Unable to insert userscript element"_utf16);
                // Setting src before insertion queued an unprivileged image
                // update. Replace that generation while this operation's
                // authority is available; its microtask snapshots the token.
                if (auto* image = as_if<HTML::HTMLImageElement>(element))
                    image->update_the_image_data();
                if (!element->is_connected() && element->parent() == parent) {
                    element->set_derpbird_insertion_pending(true);
                    pending_connection = true;
                }
                return vm.argument(0);
            }), 2, "__derpbirdInsertElement"_utf16_fly_string, GC::Ptr<JS::Realm> { &realm });
        bindings_object().define_direct_property("__derpbirdInsertElement"_utf16_fly_string, function, JS::default_attributes);
    }

    bool receive_value_event(DerpBirdValueProtocol::Event const& event)
    {
        return !m_closed && m_values && m_values->receive_event(event);
    }

    void install_web_requests(DerpBirdWebRequestRegistration& registration, bool raw)
    {
        auto& realm = raw ? *derpbird_realm_for_window(*m_document->window(), nullptr) : *m_realm;
        auto function = JS::NativeFunction::create(realm,
            GC::create_function(GC::Heap::the(), GC::captures(registration.make_weak_ptr(), GC::Root { &realm }), [](auto& owner, auto& realm, JS::VM& vm) -> JS::ThrowCompletionOr<JS::Value> {
                if (!owner || !owner->active()) return derpbird_throw_type_error(*derpbird_js_current_realm(), "webRequest registration revoked"_utf16);
                if (!vm.argument(0).is_string() || (!vm.argument(1).is_undefined() && !derpbird_value_is_function(vm.argument(1))))
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid webRequest registration"_utf16);
                auto text = TRY(vm.argument(0).to_utf16_string(vm)).to_utf8();
                if (text.bytes().size() > 65536) return derpbird_throw_type_error(*derpbird_js_current_realm(), "webRequest registration exceeds quota"_utf16);
                auto rules = JsonValue::from_string(text);
                if (rules.is_error() || owner->replace(rules.value()).is_error())
                    return derpbird_throw_type_error(*derpbird_js_current_realm(), "Invalid webRequest rules"_utf16);
                owner->on_event = nullptr;
                if (derpbird_value_is_function(vm.argument(1))) {
                    auto revision = owner->revision;
                    owner->on_event = [owner, realm, revision, callback = GC::Root { &vm.argument(1).as_object() }](JsonObject event) {
                        if (!owner || !owner->active() || owner->pending_events >= 32) return;
                        ++owner->pending_events;
                        auto text = event.serialized();
                        HTML::queue_global_task(HTML::Task::Source::Unspecified, derpbird_settings_for_realm(*realm),
                            GC::create_function(GC::Heap::the(), GC::captures(owner, realm, revision, callback, move(text)), [](auto& owner, auto& realm, auto& revision, auto& callback, auto& text) {
                                if (!owner) return;
                                --owner->pending_events;
                                if (!owner->active() || owner->revision != revision) return;
                                HTML::TemporaryExecutionContext context(derpbird_settings_for_realm(*realm));
                                auto argument = derpbird_make_js_string(Utf16String::from_utf8(text));
                                auto result = derpbird_call_js(JS::Value(callback.ptr()), JS::js_undefined(), { &argument, 1 });
                                if (result.is_error()) derpbird_report_exception(realm.ptr(), JS::HostABI::value_to_abi(result.release_error().value()));
                            }));
                    };
                }
                return JS::js_undefined();
            }), 2, "__derpbirdWebRequest"_utf16_fly_string, GC::Ptr<JS::Realm> { &realm });
        bindings_object().define_direct_property("__derpbirdWebRequest"_utf16_fly_string, function, JS::default_attributes);
    }

    ErrorOr<JS::Completion> run_raw(Utf16View source)
    {
        if (!is_active())
            return Error::from_string_literal("Userscript world was revoked");
        auto& principal = *derpbird_realm_for_window(*m_document->window(), nullptr);
        auto& settings = m_document->relevant_settings_object();
        if (HTML::can_run_script(settings) != HTML::RunScriptDecision::Run)
            return Error::from_string_literal("Page scripting is disabled");
        HTML::TemporaryExecutionContext context(settings);
        auto& vm = principal.vm();
        auto& bindings = bindings_object();
        Utf16StringBuilder factory;
        factory.append_ascii("(function(__derpbirdGM"sv);
        GC::RootVector<JS::Value> arguments;
        auto gm = bindings.get("GM"_utf16_fly_string);
        if (gm.is_error()) return gm.release_error();
        auto gm_value = gm.release_value();
        if (gm_value.is_undefined()) gm_value = JS::Object::create(principal, derpbird_js_object_prototype(principal));
        arguments.append(gm_value);
        for (auto name : { "GM_getValue"sv, "GM_setValue"sv, "GM_deleteValue"sv, "GM_listValues"sv,
                 "GM_getValues"sv, "GM_setValues"sv, "GM_deleteValues"sv, "GM_addValueChangeListener"sv,
                 "GM_removeValueChangeListener"sv, "__derpbirdNetworkSync"sv, "__derpbirdWebRequest"sv, "__derpbirdIsActive"sv, "__derpbirdInsertElement"sv, "__derpbirdConfigureElement"sv, "unsafeWindow"sv }) {
            factory.append_ascii(","sv);
            auto parameter_name = Utf16String::from_utf8(name);
            factory.append(parameter_name.utf16_view());
            auto value = bindings.get(parameter_name);
            if (value.is_error()) return value.release_error();
            arguments.append(value.release_value());
        }
        // Native call bridge so raw_with_grants never invokes page-mutable Function.prototype.call.
        auto native_call = JS::NativeFunction::create(principal,
            GC::create_function(GC::Heap::the(), [](JS::VM& vm) -> JS::ThrowCompletionOr<JS::Value> {
                auto callee = vm.argument(0);
                auto this_value = vm.argument(1);
                GC::RootVector<JS::Value> call_args;
                for (size_t i = 2; i < vm.argument_count(); ++i)
                    call_args.append(vm.argument(i));
                return derpbird_call_js(callee, this_value, call_args.span());
            }), 2, "__derpbirdCall"_utf16_fly_string, GC::Ptr<JS::Realm> { &principal });
        factory.append_ascii(",__derpbirdCall){return "sv);
        arguments.append(native_call);
        factory.append(source);
        factory.append_ascii("\n})"sv);
        auto script = JS::Script::parse(factory.view(), principal);
        if (script.is_error()) {
            for (auto const& error : script.error())
                warnln("Raw userscript syntax error: {}", error.message.to_utf8());
            return Error::from_string_literal("Invalid raw userscript");
        }
        auto callable = vm.run(script.value());
        if (callable.is_error()) return callable.release_error();
        auto result = derpbird_call_js(callable.release_value(), derpbird_js_global_this(principal), arguments.span());
        if (result.is_error()) return result.release_error();
        return JS::Completion { result.release_value() };
    }

    ErrorOr<JS::Completion> run(Utf16View source)
    {
        if (!is_active() || !m_world || !m_execution)
            return Error::from_string_literal("Userscript world is closed or inactive");
        auto script = JS::Script::parse(source, *m_realm);
        if (script.is_error()) {
            for (auto const& error : script.error())
                warnln("Isolated userscript syntax error: {}", error.message.to_utf8());
            return Error::from_string_literal("Unable to parse userscript");
        }
        auto& vm = m_realm->vm();
        // HTML entry-realm lookup needs the document's context below the
        // isolated realm. Leave the microtask checkpoint to the enclosing task.
        web_html_prepare_to_run_script(m_document->relevant_settings_object());
        ScopeGuard pop_entry = [&] { vm.pop_execution_context(); };
        Bindings::push_realm_execution_context(*m_execution);
        ScopeGuard pop_context = [&] { vm.pop_execution_context(); };
        auto result = vm.run(script.value());
        if (result.is_error())
            return result.release_error();
        return JS::Completion { result.release_value() };
    }

private:
    struct ActiveFlag final : RefCounted<ActiveFlag> {
        GC_HOLDS_NO_CELL_EDGES;
        bool active { true };
    };

    bool is_active() const
    {
        return !m_closed && m_active_flag->active && (!m_world || !m_world->is_detached()) && m_document->is_fully_active();
    }

    JS::Object& bindings_object()
    {
        return m_raw_bindings ? *m_raw_bindings : m_realm->global_object();
    }

    DerpBirdScriptWorld(DOM::Document& document, JS::Realm& realm, GC::Root<Bindings::WrapperWorld> world, GC::Root<GC::Cell> execution, GC::Root<JS::Object> raw_bindings, NonnullRefPtr<ActiveFlag> active_flag)
        : m_document(document)
        , m_realm(realm)
        , m_world(move(world))
        , m_execution(move(execution))
        , m_raw_bindings(move(raw_bindings))
        , m_active_flag(move(active_flag))
        , m_observer(DOM::DocumentObserver::create(document))
    {
        // The callback can outlive this native owner; never capture its address.
        m_observer->set_document_became_inactive(GC::create_function(GC::Heap::the(), GC::captures(m_world, m_active_flag), [](auto& world, auto& active_flag) {
            active_flag->active = false;
            if (world) world->detach();
        }));
    }

    GC::Root<DOM::Document> m_document;
    GC::Root<JS::Realm> m_realm;
    GC::Root<Bindings::WrapperWorld> m_world;
    GC::Root<GC::Cell> m_execution;
    GC::Root<JS::Object> m_raw_bindings;
    NonnullRefPtr<ActiveFlag> m_active_flag;
    GC::Root<DOM::DocumentObserver> m_observer;
    RefPtr<DerpBirdScriptValues> m_values;
    bool m_closed { false };
};

}
