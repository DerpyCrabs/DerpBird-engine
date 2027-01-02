#pragma once
#include <LibWeb/DOM/Document.h>
#include <LibWeb/DOM/Element.h>
#include <LibWeb/DOM/Event.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/WebIDL/CallbackType.h>

namespace Web {
inline void install_derpbird_click_to_load(DOM::Document& document, URL::URL const& blocked_url)
{
    document.mark_derpbird_click_to_load();
    auto callback = WebIDL::create_native_callback(document.relevant_settings_object(), GC::create_function(GC::Heap::the(), GC::captures(document, blocked_url), [](DOM::Document& document, URL::URL& blocked_url, DOM::Event* event) {
        if (!document.is_derpbird_click_to_load() || !document.is_fully_active()) return;
        if (!event || !event->is_trusted()) return;
        auto* target = as_if<DOM::Node>(event->target().ptr());
        GC::Ptr<DOM::Element> element = is<DOM::Element>(target) ? GC::Ptr<DOM::Element> { as<DOM::Element>(target) } : (target ? target->parent_element() : GC::Ptr<DOM::Element> {});
        while (element && element->id() != "derpbird-click-to-load"_utf16_fly_string)
            element = element->parent_element();
        if (!element) return;
        auto navigable = document.navigable();
        auto window = document.window();
        if (!navigable || navigable->is_top_level_traversable() || !window || !window->has_transient_activation()) return;
        if (!blocked_url.scheme().is_one_of("http"sv, "https"sv)) return;
        window->consume_user_activation();
        navigable->derpbird_click_to_load_url = blocked_url;
        navigable->reload({}, HTML::UserNavigationInvolvement::Activation);
    }));
    document.add_event_listener("click"_utf16_fly_string, *callback, {});
}
}
