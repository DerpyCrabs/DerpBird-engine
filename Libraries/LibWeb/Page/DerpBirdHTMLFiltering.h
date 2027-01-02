#pragma once

#include <AK/ByteBuffer.h>
#include <AK/RefCounted.h>
#include <AK/Utf16StringBuilder.h>
#include <LibWeb/TrustedTypes/TrustedHTML.h>
#include <LibTextCodec/Decoder.h>
#include <LibWeb/DOM/Document.h>
#include <LibFetch/Fetch/Infrastructure/HTTP/Responses.h>
#include <LibWebCommon/Fetch/Infrastructure/HTTP/MIME.h>
#include <LibWeb/Fetch/Infrastructure/HTTP/ResponseView.h>
#include <LibWeb/HTML/HTMLLinkElement.h>
#include <LibWeb/HTML/Parser/HTMLEncodingDetection.h>
#include <LibWeb/HTML/Parser/HTMLParser.h>
#include <LibWeb/HTML/Scripting/TemporaryExecutionContext.h>
#include <LibWeb/Streams/ReadableStreamDefaultReader.h>
#include <LibFetch/Loader/ContentBlocker.h>
#include <LibWeb/Page/DerpBirdScriptWorld.h>

namespace Web {

// Only documents with applicable HTML rules use this buffered path. The normal
// incremental parser remains untouched for every other navigation.
class DerpBirdHTMLFiltering final : public RefCounted<DerpBirdHTMLFiltering> {
public:
    void visit_edges(GC::Cell::Visitor& visitor) { visitor.visit(m_document); visitor.visit(m_container); visitor.visit(m_reader); }
    static bool start(GC::Ref<DOM::Document> document, Fetch::Infrastructure::ResponseView const& response, GC::Ptr<DOM::Document> container)
    {
        if (!document->content_blocking_enabled() || !response.body()) return false;
        auto rules = ContentBlocker::the().html_filter_rules(document->url());
        if (rules.is_empty()) return false;
        auto state = adopt_ref(*new DerpBirdHTMLFiltering(document, container, response.header_list(), move(rules)));
        document->set_navigation_parser_is_pending(true);
        auto& settings = document->relevant_settings_object();
        auto reader = response.body()->incrementally_read(settings,
            GC::create_function(GC::Heap::the(), GC::captures(state), [](auto& state, ByteBuffer bytes) {
                if (state->m_failed) return;
                if (bytes.size() > maximum_body_size - state->m_bytes.size()) {
                    state->m_failed = true;
                    state->m_bytes.clear();
                    state->cancel_reader();
                    state->finish();
                    return;
                }
                if (state->m_bytes.try_append(bytes).is_error()) {
                    state->m_failed = true;
                    state->m_bytes.clear();
                    state->cancel_reader();
                    state->finish();
                }
            }),
            GC::create_function(GC::Heap::the(), GC::captures(state), [](auto& state) { state->m_reader = {}; state->finish(); }),
            GC::create_function(GC::Heap::the(), GC::captures(state), [](auto& state, Streams::StreamError) { state->m_reader = {}; state->m_failed = true; state->finish(); }),
            GC::Ref { settings });
        if (state->m_failed) {
            state->m_reader = reader;
            state->cancel_reader();
        } else if (!state->m_finished) {
            state->m_reader = reader;
        }
        return true;
    }

private:
    static constexpr size_t maximum_body_size = 16 * MiB;
    DerpBirdHTMLFiltering(GC::Ref<DOM::Document> document, GC::Ptr<DOM::Document> container, NonnullRefPtr<HTTP::HeaderList> headers, Utf16String rules)
        : m_document(document), m_container(container), m_headers(move(headers)), m_rules(move(rules)) { }

    ErrorOr<Utf16String> filter(Utf16String input)
    {
        auto world = TRY(DerpBirdScriptWorld::create(*m_document));
        auto& realm = world->realm();
        realm.global_object().define_direct_property("__derpbirdHTMLInput"_utf16_fly_string,
            // This is the browser-owned response filter, not a page injection sink.
            // Keep the page's Trusted Types policy intact for page and userscript code.
            derpbird_wrap_rust_interface(realm, to_underlying(TrustedTypes::TrustedHTML::s_interface_name), *TrustedTypes::TrustedHTML::create(move(input))), JS::default_attributes);
        Utf16StringBuilder script;
        script.append(ContentBlocker::html_filter_runtime());
        script.append_ascii("\n__derpbirdFilterHTML(__derpbirdHTMLInput,"sv);
        script.append(m_rules);
        script.append_ascii(");"sv);
        auto result = TRY(world->run(script.view()));
        if (result.type() != JS::Completion::Type::Normal || !result.value().is_string())
            return Error::from_string_literal("HTML response filtering failed");
        auto output = result.value().to_utf16_string(realm.vm());
        if (output.is_error())
            return Error::from_string_literal("HTML response filtering failed");
        return output.release_value();
    }

    void cancel_reader()
    {
        if (!m_reader)
            return;
        auto reader = m_reader;
        m_reader = {};
        HTML::TemporaryExecutionContext const execution_context { reader->closed_promise_settings_object(), HTML::TemporaryExecutionContext::CallbacksEnabled::Yes };
        (void)reader->cancel();
    }

    void finish()
    {
        if (m_finished) return;
        m_finished = true;
        m_reader = {};
        auto state = NonnullRefPtr { *this };
        auto parse = GC::create_function(GC::Heap::the(), GC::captures(state), [](auto& state) {
            auto& document = *state->m_document;
            document.set_navigation_parser_is_pending(false);
            if (!document.is_fully_active()) return;
            Utf16String source = "<!doctype html><title>Page unavailable</title><h1>Unable to load this page</h1><p>HTML response filtering failed or the response exceeded its size limit.</p>"_utf16;
            if (!state->m_failed) {
                auto mime = Fetch::Infrastructure::extract_mime_type(state->m_headers);
                ByteString transport_charset;
                if (mime.has_value()) {
                    if (auto charset = mime->parameters().get("charset"sv); charset.has_value())
                        transport_charset = charset->to_byte_string();
                }
                ByteString container_encoding;
                GC::Ptr<DOM::Document> container_document = state->m_container ? state->m_container : document.container_document();
                if (container_document && container_document->origin().is_same_origin(document.origin()))
                    container_encoding = container_document->character_set().to_byte_string();
                ByteString domain;
                if (auto const& host = document.url().host(); host.has_value() && host->is_domain())
                    domain = host->serialize().to_byte_string();
                u8 const* sniffed_encoding_data = nullptr;
                size_t sniffed_encoding_length = 0;
                derpbird_sniff_html_encoding(
                    state->m_bytes.data(), state->m_bytes.size(),
                    transport_charset.bytes().data(), transport_charset.bytes().size(),
                    document.is_scripting_enabled(),
                    container_encoding.bytes().data(), container_encoding.bytes().size(),
                    domain.bytes().data(), domain.bytes().size(),
                    document.url().scheme() == "file"sv,
                    &sniffed_encoding_data, &sniffed_encoding_length);
                StringView sniffed_encoding { sniffed_encoding_data, sniffed_encoding_length };
                auto decoder = TextCodec::decoder_for(sniffed_encoding);
                if (decoder.has_value()) {
                    auto decoded = TextCodec::decode_to_utf16(state->m_bytes, *decoder);
                    if (!decoded.is_error()) {
                        document.set_encoding(Utf16String::from_utf8(sniffed_encoding));
                        auto filtered = state->filter(decoded.release_value());
                        if (!filtered.is_error()) source = filtered.release_value();
                    }
                }
            }
            state->m_bytes.clear();
            document.set_source(source);
            auto source_encoding = document.encoding().value_or("UTF-8"_utf16);
            auto scripting_mode = document.is_scripting_enabled() ? HTML::ParserScriptingMode::Normal : HTML::ParserScriptingMode::Disabled;
            auto parser = HTML::HTMLParser::create_for_decoded_string(document, source.utf16_view(), scripting_mode, source_encoding.utf16_view());
            parser->set_allow_declarative_shadow_roots(HTML::HTMLParser::AllowDeclarativeShadowRoots::Yes);
            parser->run_and_record_source();
            HTML::HTMLLinkElement::process_link_headers(document, state->m_headers, document.url(), HTML::HTMLLinkElement::LinkHeaderPhase::Media);
        });
        if (m_document->ready_to_run_scripts()) parse->function()();
        else m_document->set_deferred_parser_start(parse);
    }

    GC::Ptr<DOM::Document> m_document;
    GC::Ptr<DOM::Document> m_container;
    GC::Ptr<Streams::ReadableStreamDefaultReader> m_reader;
    NonnullRefPtr<HTTP::HeaderList> m_headers;
    Utf16String m_rules;
    ByteBuffer m_bytes;
    bool m_failed { false };
    bool m_finished { false };
};

}
