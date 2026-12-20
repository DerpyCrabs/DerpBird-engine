/*
 * Copyright (c) 2022, networkException <networkexception@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibGC/Heap.h>
#include <LibWeb/CSS/CSSStyleSheet.h>
#include <LibWeb/CSS/StyleSheetState.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/HTML/Scripting/ModuleScript.h>
#include <LibWeb/HTML/Scripting/ScriptFetchOptions.h>

namespace Web::HTML {

extern "C" {
// Defined in Libraries/LibWeb/Bindings/Rust/src/html/running_scripts.rs.
WebIDL::Promise* web_html_run_a_module_script(ModuleScript&, bool prevent_error_reporting);

// Called by Libraries/LibWeb/Bindings/Rust/src/html/running_scripts.rs.
bool web_html_module_script_for_running(ModuleScript&, bool bypass_disabled_scripting, EnvironmentSettingsObject** settings_object);

// Called by Libraries/LibWeb/Bindings/Rust/src/html/scripts.rs.
ModuleScript* web_html_allocate_a_module_script(EnvironmentSettingsObject&, URL::FFI::RustUrl const* base_url, FlatPtr filename);
CSS::CSSStyleSheet* web_html_create_css_module_script_style_sheet(EnvironmentSettingsObject&, FlatPtr source, URL::FFI::RustUrl const* response_url, DerpBirdInsertionAuthority* authority);
}

GC_DEFINE_ALLOCATOR(ModuleScript);

ModuleScript::~ModuleScript() = default;

ModuleScript::ModuleScript(Optional<URL::URL> base_url, Utf16String filename, EnvironmentSettingsObject& settings)
    : Script(move(base_url), move(filename), settings)
{
}

ModuleScript* web_html_allocate_a_module_script(EnvironmentSettingsObject& settings, URL::FFI::RustUrl const* rust_base_url, FlatPtr filename)
{
    Optional<URL::URL> base_url;
    if (rust_base_url) {
        base_url = URL::URL {};
        base_url->set_from_rust(*rust_base_url);
    }
    return GC::Heap::the().allocate<ModuleScript>(move(base_url), Utf16String::from_raw(filename), settings).ptr();
}

// Steps 5 and 6 of https://html.spec.whatwg.org/multipage/webappapis.html#creating-a-css-module-script, given
// settings and source, which the caller lends.
CSS::CSSStyleSheet* web_html_create_css_module_script_style_sheet(EnvironmentSettingsObject& settings, FlatPtr source, URL::FFI::RustUrl const* rust_response_url, DerpBirdInsertionAuthority* authority)
{
    // 5. Let sheet be the result of running the steps to create a constructed CSSStyleSheet with an empty dictionary as
    //    the argument.
    auto sheet = CSS::StyleSheetState::create_constructed(*settings.responsible_document()).release_value_but_fixme_should_propagate_errors();

    // 6. Run the steps to synchronously replace the rules of a CSSStyleSheet on sheet given source.
    //    If this throws an exception, catch it, and set script's parse error to that exception, and return script.
    // NB: A new constructed sheet has the constructed flag and not the disallow modification flag, so this cannot throw.
    // Resolve relative images/fonts against the fetched module, including
    // redirects, rather than the importing document's URL.
    if (rust_response_url) {
        URL::URL response_url;
        response_url.set_from_rust(*rust_response_url);
        sheet->set_location(response_url);
        sheet->set_base_url(response_url);
    }
    auto source_text = Utf16String::from_raw(source);
    sheet->replace_rules(source_text.utf16_view());
    // replace_rules intentionally revokes old authority for CSSOM callers.
    // This is a fresh module sheet: assign its authority after initial parsing,
    // before it can be adopted or any of its resources registered by an owner.
    if (authority)
        sheet->set_derpbird_insertion_authority(RefPtr { authority });

    return &sheet->cssom_sheet();
}

// https://html.spec.whatwg.org/multipage/webappapis.html#run-a-module-script
// NB: The Rust bindings run the script, in Libraries/LibWeb/Bindings/Rust/src/html/running_scripts.rs.
GC::Ref<WebIDL::Promise> ModuleScript::run(PreventErrorReporting prevent_error_reporting)
{
    return *web_html_run_a_module_script(*this, prevent_error_reporting == PreventErrorReporting::Yes);
}

// Step 2 of https://html.spec.whatwg.org/multipage/webappapis.html#run-a-module-script, which checks if we can run
// script with the script's settings object, and what running the script reads of it.
bool web_html_module_script_for_running(ModuleScript& script, bool bypass_disabled_scripting, EnvironmentSettingsObject** settings_object)
{
    auto& settings = script.settings_object();
    *settings_object = &settings;
    if (auto authority = script.fetch_options().derpbird_insertion_authority; authority && !authority->active())
        return false;
    return can_run_script(settings, bypass_disabled_scripting ? BypassDisabledScripting::Yes : BypassDisabledScripting::No) != RunScriptDecision::DoNotRun;
}

}
