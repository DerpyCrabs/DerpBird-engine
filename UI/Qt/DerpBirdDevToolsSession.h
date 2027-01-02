#pragma once

#include "DerpBirdJSONPreview.h"
#include <AK/Base64.h>
#include <AK/ByteBuffer.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/OwnPtr.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <LibCore/ElapsedTimer.h>
#include <LibCore/Timer.h>
#include <LibRequests/RequestTimingInfo.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/WebView/ConsoleOutput.h>
#include <LibWebCommon/WebView/DOMNodeProperties.h>
#include <LibWebCommon/WebView/Debugger.h>
#include <LibWebCommon/WebView/Mutation.h>
#include <LibWebView/ViewImplementation.h>
#include <memory>
#include <utility>

namespace Ladybird {

// One trusted tools document owns one inspected view. Nothing is exposed to page JS.
class DerpBirdDevToolsSession final : public Weakable<DerpBirdDevToolsSession> {
    AK_MAKE_NONCOPYABLE(DerpBirdDevToolsSession);
    AK_MAKE_NONMOVABLE(DerpBirdDevToolsSession);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit DerpBirdDevToolsSession(WebView::ViewImplementation& target, Function<void(JsonValue)> publish)
        : m_target(target.make_weak_ptr())
        , m_publish(AK::move(publish))
    {
        m_clock.start();
        m_flush->set_single_shot(true);
        m_flush->set_interval(AK::Duration::from_milliseconds(50));
        m_flush->on_timeout = [weak = make_weak_ptr()] {
            if (weak)
                weak->flush();
        };
        m_dom_refresh->set_single_shot(true);
        m_dom_refresh->set_interval(AK::Duration::from_milliseconds(100));
        m_dom_refresh->on_timeout = [weak = make_weak_ptr()] {
            if (!weak)
                return;
            if (weak->m_target && weak->m_elements_active && !weak->m_node.is_empty()) {
                if (auto number = weak->m_node.to_number<i64>(); number.has_value())
                    weak->inspect(Web::UniqueNodeID { *number }, false);
            }
        };
        m_evaluation_timer->set_single_shot(true);
        target.on_dom_mutation_received = [weak = make_weak_ptr()](auto mutation) {
            if (!weak || !weak->m_elements_active)
                return;
            auto parsed = JsonValue::from_string(mutation.serialized_target);
            auto replacement = (!parsed.is_error() && parsed.value().is_object()) ? parsed.value().as_object() : JsonObject {};
            // Detached/removed nodes are absent from the inspected tree. Their
            // insertion is delivered as a replacement of the connected parent.
            if (!weak->replace_dom_node(replacement))
                return;
            if (!weak->m_node.is_empty() && !weak->m_dom_paths.contains(weak->m_node)) {
                weak->m_node = {};
                weak->m_styles = {};
                weak->m_styles_dirty = true;
                weak->m_style_loading = false;
            }
            if (!weak->m_dom_dirty) {
                if (weak->m_dom_mutations.append(JsonValue(AK::move(replacement))).is_error()
                    || weak->m_dom_mutations.size() >= 256) {
                    weak->m_dom_dirty = true;
                    weak->m_dom_mutations = {};
                }
            }
            if (!weak->m_node.is_empty() && !weak->m_dom_refresh->is_active())
                weak->m_dom_refresh->start();
            weak->schedule();
        };
        target.on_received_dom_tree = [weak = make_weak_ptr()](JsonObject tree) {
            if (!weak)
                return;
            weak->m_dom = AK::move(tree);
            weak->m_dom_request_pending = false;
            weak->m_dom_paths.clear();
            weak->index_dom(weak->m_dom, {});
            weak->m_dom_mutations = {};
            weak->m_dom_dirty = true;
            weak->schedule();
        };
        target.on_received_dom_node_properties = [weak = make_weak_ptr()](WebView::DOMNodeProperties properties) {
            if (!weak || properties.type != WebView::DOMNodeProperties::Type::ComputedStyle)
                return;
            weak->m_style_loading = false;
            if (weak->m_style_node != weak->m_node) {
                if (auto number = weak->m_node.to_number<i64>(); number.has_value())
                    weak->inspect(Web::UniqueNodeID { *number }, false);
                return;
            }
            weak->m_styles = properties.properties.is_object() ? properties.properties.as_object() : JsonObject {};
            weak->m_styles_dirty = true;
            weak->schedule();
        };
        target.on_console_message = [weak = make_weak_ptr()](WebView::ConsoleOutput output) {
            if (!weak)
                return;
            output.output.visit(
                [&](WebView::ConsoleLog const& log) {
                    StringBuilder parts;
                    bool truncated = false;
                    for (size_t i = 0; i < log.arguments.size(); ++i) {
                        if (parts.length() >= max_console_message_bytes) {
                            truncated = true;
                            break;
                        }
                        if (i > 0)
                            parts.append(' ');
                        auto const& argument = log.arguments[i];
                        auto piece = argument.is_string() ? argument.as_string() : argument.serialized();
                        auto view = piece.bytes_as_string_view();
                        auto remaining = max_console_message_bytes - parts.length();
                        if (view.length() > remaining) {
                            auto cut = floor_utf8_boundary(view, remaining);
                            parts.append(view.substring_view(0, cut));
                            truncated = true;
                            break;
                        }
                        parts.append(view);
                    }
                    if (truncated)
                        parts.append("… (truncated)"sv);
                    auto text = parts.to_string();
                    weak->message(
                        log.level == WebView::ConsoleLogLevel::Error ? "error"_string : log.level == WebView::ConsoleLogLevel::Warn ? "warning"_string : "info"_string,
                        text.is_error() ? "(message allocation failed)"_string : text.release_value());
                },
                [&](WebView::ConsoleError const& error) {
                    auto formatted = String::formatted("{}: {}", error.name, error.message);
                    weak->message("error"_string, formatted.is_error() ? error.name : formatted.release_value());
                },
                [&](WebView::ConsoleTrace const& trace) {
                    weak->message("info"_string, trace.label);
                },
                [](WebView::ConsoleGroupEnd const&) {});
        };
        target.on_received_js_console_result = [weak = make_weak_ptr()](WebView::DebuggerValue value) {
            if (!weak)
                return;
            weak->m_evaluation_waiting = false;
            weak->m_evaluation_timer->stop();
            String text;
            switch (value.type) {
            case WebView::DebuggerValueType::Uninitialized:
                if (auto done = std::exchange(weak->m_evaluation, {}))
                    (*done)(JsonValue {});
                return;
            case WebView::DebuggerValueType::Undefined:
                text = "undefined"_string;
                break;
            case WebView::DebuggerValueType::Null:
                text = "null"_string;
                break;
            case WebView::DebuggerValueType::Boolean:
                text = value.boolean_value ? "true"_string : "false"_string;
                break;
            case WebView::DebuggerValueType::Number:
                text = String::number(value.number_value);
                break;
            case WebView::DebuggerValueType::Object: {
                auto formatted = String::formatted("{} {}", value.object_class, value.grip_fields.serialized());
                text = formatted.is_error() ? value.object_class : formatted.release_value();
                break;
            }
            default:
                text = value.text.to_utf8();
                break;
            }
            if (auto done = std::exchange(weak->m_evaluation, {}))
                (*done)(JsonValue(AK::move(text)));
        };
        target.on_network_request_started = [weak = make_weak_ptr()](u64 id, URL::URL const& url, ByteString const& method, auto const& headers, ByteBuffer body, Optional<String> initiator, String, bool navigation, auto) {
            if (!weak)
                return;
            if (weak->m_requests.size() >= 10000) {
                if (!weak->m_limit_reported) {
                    weak->m_limit_reported = true;
                    weak->message("warning"_string, "Network capture reached 10,000 requests. Clear the log to continue."_string);
                }
                return;
            }
            auto key = String::number(id);
            auto kind = initiator.value_or(String {});
            auto type = navigation ? "Doc"_string : (kind == "fetch"sv || kind == "xmlhttprequest"sv) ? "Fetch/XHR"_string : "Other"_string;
            String payload;
            if (body.size() > 1024 * 1024) {
                payload = "Request payload exceeds 1 MiB capture limit"_string;
            } else if (!body.is_empty()) {
                weak->evict_request_payloads_for(body.size());
                payload = String::from_utf8_with_replacement_character(StringView(body.bytes()), String::WithBOMHandling::No);
                weak->m_request_payload_bytes += body.size();
                weak->m_payload_order.append({ key, body.size() });
            }
            JsonObject record;
            record.set("id"sv, key);
            record.set("url"sv, url.serialize());
            record.set("method"sv, String::from_utf8_with_replacement_character(method.view(), String::WithBOMHandling::No));
            record.set("status"sv, 0);
            record.set("type"sv, AK::move(type));
            record.set("bytes"sv, 0);
            record.set("start"sv, weak->m_clock.elapsed_milliseconds());
            record.set("duration"sv, 0);
            record.set("initiator"sv, AK::move(kind));
            record.set("requestHeaders"sv, header_object(headers));
            record.set("headers"sv, JsonObject {});
            record.set("payload"sv, AK::move(payload));
            record.set("complete"sv, false);
            weak->m_requests.set(key, AK::move(record));
            weak->m_dirty.set(key);
            weak->schedule();
        };
        target.on_network_response_headers_received = [weak = make_weak_ptr()](u64 id, u32 status, auto const&, auto const& headers, auto) {
            if (!weak)
                return;
            auto key = String::number(id);
            auto found = weak->m_requests.find(key);
            if (found == weak->m_requests.end())
                return;
            auto values = header_object(headers);
            auto mime = values.get_string("content-type"sv).value_or(String {});
            auto& request = found->value;
            request.set("status"sv, static_cast<int>(status));
            request.set("headers"sv, AK::move(values));
            auto current_type = request.get_string("type"sv);
            if (current_type != "Fetch/XHR"sv && current_type != "Doc"sv) {
                auto mime_view = mime.bytes_as_string_view();
                request.set("type"sv,
                    mime_view.contains("javascript"sv) ? "JS"_string
                        : mime_view.contains("css"sv) ? "CSS"_string
                        : mime_view.starts_with("image/"sv) ? "Img"_string
                        : mime_view.contains("font"sv) ? "Font"_string
                        : "Other"_string);
            }
            weak->m_dirty.set(key);
            weak->schedule();
        };
        target.on_network_response_body_received = [weak = make_weak_ptr()](u64 id, ByteBuffer bytes) {
            if (!weak)
                return;
            auto key = String::number(id);
            if (!weak->m_requests.contains(key))
                return;
            if (weak->m_body_errors.contains(key))
                return;
            auto& body = weak->m_pending_bodies.ensure(key);
            auto image = weak->response_mime(key).starts_with_bytes("image/"sv);
            StringView error;
            if (bytes.size() > 64 * 1024 * 1024 - weak->m_body_bytes)
                error = "Network capture exceeds 64 MiB. Clear the log and retry."sv;
            else if (image && bytes.size() > 8 * 1024 * 1024 - body.size())
                error = "Image exceeds 8 MiB capture limit"sv;
            if (!error.is_empty()) {
                weak->m_body_bytes -= body.size();
                weak->m_pending_bodies.remove(key);
                weak->m_body_errors.set(key, error);
                return;
            }
            body.append(bytes.bytes());
            weak->m_body_bytes += bytes.size();
        };
        target.on_network_request_finished = [weak = make_weak_ptr()](u64 id, u64 size, Requests::RequestTimingInfo const& timing, auto const& error) {
            if (!weak)
                return;
            auto key = String::number(id);
            auto found = weak->m_requests.find(key);
            if (found == weak->m_requests.end())
                return;
            auto& request = found->value;
            request.set("bytes"sv, static_cast<double>(size));
            request.set("complete"sv, true);
            auto start_ms = request.get_double_with_precision_loss("start"sv).value_or(0.0);
            request.set("duration"sv,
                timing.response_end_microseconds > timing.request_start_microseconds
                    ? static_cast<double>(timing.response_end_microseconds - timing.request_start_microseconds) / 1000.0
                    : static_cast<double>(weak->m_clock.elapsed_milliseconds()) - start_ms);
            auto body = weak->m_pending_bodies.take(key).value_or(ByteBuffer {});
            auto mime = weak->response_mime(key);
            if (error.has_value()) {
                request.set("failed"sv, true);
                weak->m_body_errors.set(key, "Network request failed"sv);
            } else if (!weak->m_body_errors.contains(key)) {
                if (mime.starts_with_bytes("image/"sv)) {
                    if (auto encoded = encode_base64(body.bytes()); !encoded.is_error()) {
                        JsonObject image_obj;
                        image_obj.set("encoding"sv, "base64"_string);
                        image_obj.set("mimeType"sv, mime);
                        image_obj.set("data"sv, encoded.release_value());
                        image_obj.set("bytes"sv, static_cast<double>(body.size()));
                        weak->m_images.set(key, AK::move(image_obj));
                    } else {
                        weak->m_body_errors.set(key, "Failed to encode image response"sv);
                    }
                } else if (auto text = String::from_utf8(StringView(body.bytes())); !text.is_error()) {
                    weak->m_bodies.set(key, text.release_value());
                } else {
                    weak->m_body_errors.set(key, "Response is not UTF-8 text"sv);
                }
            }
            if (weak->m_body_errors.contains(key))
                weak->m_body_bytes -= body.size();
            else
                request.set("capturedBytes"sv, static_cast<double>(body.size()));
            weak->m_dirty.set(key);
            weak->schedule();
        };
        target.on_devtools_source_available = [weak = make_weak_ptr()](auto source) {
            if (!weak)
                return;
            weak->add_source(source);
            weak->schedule();
        };
        WebView::ViewImplementation::NavigationListener navigation;
        navigation.on_load_start = [weak = make_weak_ptr()](auto const&) {
            if (!weak)
                return;
            weak->m_dom_request_pending = false;
            weak->m_dom_paths.clear();
            weak->m_dom_mutations = {};
            ++weak->m_generation;
            weak->m_evaluation_waiting = false;
            weak->m_evaluation_timer->stop();
            weak->m_style_loading = false;
            weak->m_dom = {};
            weak->m_styles = {};
            weak->m_node = {};
            weak->m_sources = {};
            weak->m_source_ids.clear();
            weak->m_dom_dirty = weak->m_styles_dirty = weak->m_sources_dirty = true;
            if (auto done = std::exchange(weak->m_evaluation, {}))
                (*done)(Error::from_string_literal("Page navigated"));
            weak->fail_pending_sources("Page navigated"sv);
            weak->schedule();
        };
        navigation.on_load_finish = [weak = make_weak_ptr()](auto const&) {
            if (!weak)
                return;
            if (weak->m_target)
                weak->m_target->set_listen_for_dom_mutations(weak->m_elements_active);
            weak->refresh();
        };
        m_navigation = target.add_navigation_listener(AK::move(navigation));
        target.did_connect_devtools_client();
        target.start_sending_console_output(true, true);
    }

    void request(JsonValue const& value, WebView::ViewImplementation::DerpBirdCompletion completion)
    {
        if (!m_target || !value.is_object()) {
            completion(Error::from_string_literal("Inspected tab closed"));
            return;
        }
        auto const& request = value.as_object();
        auto type = request.get_string("type"sv);
        if (type == "devtools.panel"sv) {
            auto panel = request.get_string("panel"sv);
            if (!panel.has_value() || !panel->is_one_of("Elements"sv, "Console"sv, "Sources"sv, "Network"sv)) {
                completion(Error::from_string_literal("Invalid developer tools panel"));
                return;
            }
            auto active = panel == "Elements"sv;
            if (active != m_elements_active) {
                m_elements_active = active;
                m_target->set_listen_for_dom_mutations(active);
                if (active)
                    request_dom();
                else
                    m_dom_refresh->stop();
            }
            completion(JsonValue {});
        } else if (type == "devtools.snapshot"sv) {
            if (!m_elements_active) {
                m_elements_active = true;
                m_target->set_listen_for_dom_mutations(true);
            }
            // Reading through automation must not consume the UI's pending updates.
            completion(JsonValue(snapshot()));
            refresh();
        } else if (type == "devtools.bootstrap"sv) {
            m_ready = true;
            if (!m_elements_active) {
                m_elements_active = true;
                m_target->set_listen_for_dom_mutations(true);
            }
            auto initial = snapshot();
            initial.set("pagedPreview"sv, true);
            completion(JsonValue(AK::move(initial)));
            m_new_messages.clear();
            m_new_messages_head = 0;
            m_dirty.clear();
            refresh();
        } else if (type == "devtools.preview"sv) {
            auto id = request.get_string("id"sv).value_or(String {});
            if (auto error = m_body_errors.get(id); error.has_value()) {
                completion(Error::from_string_view(*error));
                return;
            }
            auto raw = request.get_bool("raw"sv).value_or(false);
            if (m_preview_id != id || raw != m_preview_raw || !m_preview) {
                m_preview.clear();
                auto body = m_bodies.get(id);
                if (!body.has_value()) {
                    completion(JsonValue {});
                    return;
                }
                if (!raw) {
                    auto parsed = JsonValue::from_string(body->bytes_as_string_view());
                    if (!parsed.is_error())
                        m_preview = make<DerpBirdJSONPreview>(parsed.value());
                }
                if (!m_preview)
                    m_preview = make<DerpBirdJSONPreview>(*body);
                m_preview_raw = raw;
                m_preview_id = id;
            }
            completion(JsonValue(m_preview->page(
                request.get_string("query"sv).value_or(String {}),
                request.get_bool("sensitive"sv).value_or(false),
                request.get_integer<int>("match"sv).value_or(0),
                request.get_integer<int>("start"sv).value_or(0),
                request.get_integer<int>("count"sv).value_or(64),
                request.get_integer<int>("toggle"sv).value_or(-1),
                request.get_bool("locate"sv).value_or(false))));
        } else if (type == "devtools.response"sv) {
            auto id = request.get_string("id"sv).value_or(String {});
            auto req = m_requests.get(id);
            if (!req.has_value() || !req->get_bool("complete"sv).value_or(false)) {
                completion(Error::from_string_literal("Response is not complete"));
                return;
            }
            if (auto error = m_body_errors.get(id); error.has_value()) {
                completion(Error::from_string_view(*error));
                return;
            }
            if (auto image = m_images.get(id); image.has_value()) {
                completion(JsonValue(*image));
            } else if (request.has("offset"sv)) {
                auto offset = request.get_integer<i64>("offset"sv);
                auto body = m_bodies.get(id).value_or(String {});
                auto body_view = body.bytes_as_string_view();
                if (!offset.has_value() || *offset < 0 || static_cast<size_t>(*offset) > body_view.length()) {
                    completion(Error::from_string_literal("Invalid response offset"));
                    return;
                }
                auto start = static_cast<size_t>(*offset);
                if (start < body_view.length() && (static_cast<u8>(body_view[start]) & 0xC0) == 0x80) {
                    completion(Error::from_string_literal("Invalid response offset"));
                    return;
                }
                auto end = min<size_t>(body_view.length(), start + 1024 * 1024);
                while (end > start && end < body_view.length() && (static_cast<u8>(body_view[end]) & 0xC0) == 0x80)
                    --end;
                auto slice = String::from_utf8(body_view.substring_view(start, end - start));
                if (slice.is_error()) {
                    completion(slice.release_error());
                    return;
                }
                JsonObject chunk;
                chunk.set("text"sv, slice.release_value());
                chunk.set("complete"sv, end == body_view.length());
                completion(JsonValue(AK::move(chunk)));
            } else {
                completion(JsonValue(m_bodies.get(id).value_or(String {})));
            }
        } else if (type == "devtools.complete"sv) {
            auto input = value.as_object().get_string("expression"sv).value_or(String {});
            if (input.is_empty() || input.bytes().size() > 4096) {
                completion(JsonValue {});
                return;
            }
            m_target->complete_js_console_input(input, [query = input, done = AK::move(completion)](auto result) {
                JsonObject reply;
                reply.set("query"sv, query);
                JsonArray items;
                if (!result.is_error()) {
                    auto const& data = result.value();
                    reply.set("prefix"sv, data.match_prop);
                    if (data.matches.has_value()) {
                        for (auto const& name : *data.matches) {
                            if (name == data.match_prop || name.bytes().size() > 512
                                || (data.match_prop.is_empty() && StringView(name).starts_with("__"sv)))
                                continue;
                            if (items.append(name).is_error())
                                break;
                            if (items.size() >= 128)
                                break;
                        }
                    }
                }
                reply.set("items"sv, AK::move(items));
                done(JsonValue(AK::move(reply)));
            });
        } else if (type == "devtools.evaluate"sv) {
            auto expression = request.get_string("expression"sv);
            if (!expression.has_value() || expression->bytes().size() > 65536 || m_evaluation_waiting) {
                completion(Error::from_string_literal("Invalid or concurrent console evaluation"));
                return;
            }
            m_evaluation_waiting = true;
            m_evaluation = std::make_shared<WebView::ViewImplementation::DerpBirdCompletion>(AK::move(completion));
            m_target->js_console_input(*expression);
            auto pending = m_evaluation;
            m_evaluation_timer->on_timeout = [weak = make_weak_ptr(), pending] {
                if (!weak)
                    return;
                if (weak->m_evaluation == pending) {
                    weak->m_evaluation.reset();
                    weak->m_evaluation_waiting = false;
                    (*pending)(Error::from_string_literal("Console evaluation timed out"));
                }
            };
            m_evaluation_timer->restart(AK::Duration::from_milliseconds(10000));
        } else if (type == "devtools.clearHighlight"sv) {
            m_target->clear_highlighted_dom_node();
            completion(JsonValue {});
        } else if (type == "devtools.select"sv) {
            auto id = request.get_string("id"sv);
            auto number = id.has_value() ? id->to_number<i64>() : Optional<i64> {};
            if (!number.has_value() || *number <= 0) {
                completion(Error::from_string_literal("Invalid DOM node"));
                return;
            }
            if (!m_elements_active) {
                m_elements_active = true;
                m_target->set_listen_for_dom_mutations(true);
            }
            inspect(Web::UniqueNodeID { *number });
            completion(JsonValue {});
        } else if (type == "devtools.source"sv) {
            auto key = request.get_string("id"sv).value_or(String {});
            auto found = m_source_ids.get(key);
            if (!found.has_value()) {
                completion(Error::from_string_literal("Source no longer exists"));
                return;
            }
            auto id = *found;
            if (m_pending_sources.contains(id) || m_target->on_received_devtools_source.contains(id)) {
                completion(Error::from_string_literal("Source is already loading"));
                return;
            }
            auto done = std::make_shared<WebView::ViewImplementation::DerpBirdCompletion>(AK::move(completion));
            m_pending_sources.set(id, done);
            m_target->on_received_devtools_source.set(id, [weak = make_weak_ptr(), id, done](auto source) {
                if (weak)
                    weak->m_pending_sources.remove(id);
                if (!source.has_value())
                    (*done)(Error::from_string_literal("Source is unavailable"));
                else
                    (*done)(JsonValue(source->text.to_utf8()));
            });
            m_target->request_devtools_source(id);
        } else if (type == "devtools.clear"sv) {
            m_preview.clear();
            m_requests.clear();
            m_payload_order.clear();
            m_payload_head = 0;
            m_request_payload_bytes = 0;
            m_pending_bodies.clear();
            m_bodies.clear();
            m_images.clear();
            m_body_errors.clear();
            m_dirty.clear();
            m_body_bytes = 0;
            m_limit_reported = false;
            completion(JsonValue {});
        } else if (type == "devtools.refresh"sv) {
            refresh();
            completion(JsonValue {});
        } else {
            completion(Error::from_string_literal("Unknown developer tools request"));
        }
    }

    ~DerpBirdDevToolsSession()
    {
        m_flush->stop();
        m_dom_refresh->stop();
        m_evaluation_timer->stop();
        if (m_evaluation)
            (*m_evaluation)(Error::from_string_literal("Developer tools closed"));
        fail_pending_sources("Developer tools closed"sv);
        if (!m_target)
            return;
        m_target->remove_navigation_listener(m_navigation);
        m_target->set_listen_for_dom_mutations(false);
        m_target->on_dom_mutation_received = nullptr;
        m_target->on_received_dom_tree = nullptr;
        m_target->on_received_dom_node_properties = nullptr;
        m_target->on_console_message = nullptr;
        m_target->on_received_js_console_result = nullptr;
        m_target->on_network_request_started = nullptr;
        m_target->on_network_response_headers_received = nullptr;
        m_target->on_network_response_body_received = nullptr;
        m_target->on_network_request_finished = nullptr;
        m_target->on_devtools_source_available = nullptr;
        m_target->clear_highlighted_dom_node();
        m_target->did_disconnect_devtools_client();
    }

    void inspect(Optional<Web::UniqueNodeID> node = {}, bool reveal = true)
    {
        if (node.has_value() && m_target) {
            m_node = String::number(node->value());
            m_reveal_node |= reveal;
            m_styles = {};
            m_styles_dirty = true;
            if (m_style_loading)
                return;
            m_style_loading = true;
            m_style_node = m_node;
            m_target->inspect_dom_node(*node, WebView::DOMNodeProperties::Type::ComputedStyle, {});
            schedule();
        }
    }

private:
    static constexpr size_t max_request_payload_bytes = 16 * 1024 * 1024;
    static constexpr size_t max_console_message_bytes = 64 * 1024;

    static size_t floor_utf8_boundary(StringView text, size_t offset)
    {
        if (offset >= text.length())
            return text.length();
        while (offset > 0 && (static_cast<u8>(text[offset]) & 0xC0) == 0x80)
            --offset;
        return offset;
    }

    static String from_latin1(StringView bytes)
    {
        StringBuilder builder;
        for (auto byte : bytes.bytes()) {
            if (byte < 0x80)
                builder.append(static_cast<char>(byte));
            else
                builder.append_code_point(byte);
        }
        auto result = builder.to_string();
        return result.is_error() ? String {} : result.release_value();
    }

    template<typename Headers>
    static JsonObject header_object(Headers const& headers)
    {
        JsonObject values;
        for (auto const& header : headers) {
            auto name = from_latin1(header.name.view()).to_ascii_lowercase();
            auto value = from_latin1(header.value.view());
            if (auto existing = values.get_string(name); existing.has_value()) {
                if (auto combined = String::formatted("{}\n{}", *existing, value); !combined.is_error())
                    values.set(AK::move(name), combined.release_value());
            } else {
                values.set(AK::move(name), AK::move(value));
            }
        }
        return values;
    }

    void evict_request_payloads_for(size_t incoming_bytes)
    {
        while (m_request_payload_bytes + incoming_bytes > max_request_payload_bytes && m_payload_head < m_payload_order.size()) {
            auto& oldest = m_payload_order[m_payload_head++];
            m_request_payload_bytes -= min(m_request_payload_bytes, oldest.bytes);
            if (auto found = m_requests.find(oldest.key); found != m_requests.end()) {
                found->value.set("payload"sv, "Request payload evicted (16 MiB capture limit)"_string);
                m_dirty.set(oldest.key);
            }
        }
        if (m_payload_head >= 512) {
            m_payload_order.remove(0, m_payload_head);
            m_payload_head = 0;
        }
    }

    void fail_pending_sources(StringView reason)
    {
        auto pending = move(m_pending_sources);
        for (auto& [id, done] : pending) {
            if (m_target)
                m_target->on_received_devtools_source.remove(id);
            if (done)
                (*done)(Error::from_string_view(reason));
        }
    }

    static void append_ring_message(Vector<JsonObject>& ring, size_t& head, JsonObject entry)
    {
        if (ring.size() - head >= 2000) {
            ++head;
            if (head >= 512) {
                ring.remove(0, head);
                head = 0;
            }
        }
        ring.append(AK::move(entry));
    }

    static JsonArray ring_to_json_array(Vector<JsonObject> const& ring, size_t head)
    {
        JsonArray out;
        for (size_t i = head; i < ring.size(); ++i)
            out.must_append(ring[i]);
        return out;
    }

    void message(String level, String text)
    {
        auto view = text.bytes_as_string_view();
        if (view.length() > max_console_message_bytes) {
            auto cut = floor_utf8_boundary(view, max_console_message_bytes);
            if (auto truncated = String::formatted("{}… (truncated)", view.substring_view(0, cut)); !truncated.is_error())
                text = truncated.release_value();
            else
                text = "(message truncated)"_string;
        }
        JsonObject entry;
        entry.set("level"sv, AK::move(level));
        entry.set("text"sv, AK::move(text));
        append_ring_message(m_messages, m_messages_head, entry);
        append_ring_message(m_new_messages, m_new_messages_head, AK::move(entry));
        schedule();
    }

    void add_source(Web::HTML::ScriptRegistryDescription const& source)
    {
        auto key_or_error = String::formatted("{}:{}", source.id.document_id.value(), source.id.script_id);
        if (key_or_error.is_error())
            return;
        auto key = key_or_error.release_value();
        if (m_source_ids.contains(key) || m_source_ids.size() >= 5000)
            return;
        m_source_ids.set(key, source.id);
        auto name = source.url.has_value() ? source.url->serialize() : source.display_url.to_utf8();
        if (name.is_empty())
            name = "(inline script)"_string;
        JsonObject entry;
        entry.set("id"sv, AK::move(key));
        entry.set("name"sv, AK::move(name));
        entry.set("text"sv, String {});
        if (m_sources.append(AK::move(entry)).is_error())
            return;
        m_sources_dirty = true;
    }

    void request_dom()
    {
        if (!m_target || m_dom_request_pending)
            return;
        m_dom_request_pending = true;
        m_target->inspect_dom_tree();
    }

    static String dom_id(JsonObject const& node)
    {
        return String::number(node.get_i64("id"sv).value_or(0));
    }

    void index_dom(JsonObject const& root, Vector<size_t> path, bool remove = false)
    {
        struct Entry {
            JsonObject const* node;
            Vector<size_t> path;
        };
        Vector<Entry> pending;
        pending.append({ &root, AK::move(path) });
        while (!pending.is_empty()) {
            auto entry = pending.take_last();
            if (entry.node->has("id"sv)) {
                auto id = dom_id(*entry.node);
                if (remove)
                    m_dom_paths.remove(id);
                else
                    m_dom_paths.set(AK::move(id), entry.path);
            }
            if (auto children = entry.node->get_array("children"sv); children.has_value()) {
                for (size_t i = 0; i < children->size(); ++i) {
                    auto const& child = children->at(i);
                    if (!child.is_object())
                        continue;
                    auto child_path = entry.path;
                    child_path.append(i);
                    pending.append({ &child.as_object(), AK::move(child_path) });
                }
            }
        }
    }

    bool replace_dom_node(JsonObject const& replacement)
    {
        if (!replacement.has("id"sv))
            return false;
        auto found = m_dom_paths.get(dom_id(replacement));
        if (!found.has_value())
            return false;
        auto path = *found;
        if (path.is_empty()) {
            index_dom(m_dom, {}, true);
            m_dom = replacement;
            index_dom(m_dom, {});
            return true;
        }
        JsonObject* node = &m_dom;
        for (size_t depth = 0; depth + 1 < path.size(); ++depth) {
            auto children = node->get_array("children"sv);
            if (!children.has_value() || path[depth] >= children->size())
                return false;
            auto& child = children->values()[path[depth]];
            if (!child.is_object())
                return false;
            node = &child.as_object();
        }
        auto children = node->get_array("children"sv);
        if (!children.has_value() || path.last() >= children->size())
            return false;
        auto& target_slot = children->values()[path.last()];
        if (target_slot.is_object())
            index_dom(target_slot.as_object(), path, true);
        target_slot = JsonValue(replacement);
        index_dom(target_slot.as_object(), path);
        return true;
    }

    void refresh()
    {
        if (!m_target)
            return;
        if (m_elements_active)
            request_dom();
        auto generation = m_generation;
        m_target->retrieve_devtools_sources([weak = make_weak_ptr(), generation](auto result) {
            if (!weak || weak->m_generation != generation || result.is_error())
                return;
            for (auto const& source : result.value())
                weak->add_source(source);
            weak->schedule();
        });
    }

    JsonObject snapshot() const
    {
        JsonArray requests;
        for (auto const& [_, record] : m_requests)
            requests.must_append(record);
        JsonObject out;
        out.set("requests"sv, AK::move(requests));
        out.set("dom"sv, m_dom);
        out.set("messages"sv, ring_to_json_array(m_messages, m_messages_head));
        out.set("sources"sv, m_sources);
        out.set("nodeId"sv, m_node);
        out.set("styles"sv, m_styles);
        return out;
    }

    void schedule()
    {
        if (!m_flush->is_active())
            m_flush->start();
    }

    void flush()
    {
        if (!m_ready)
            return;
        JsonObject update;
        if (!m_dirty.is_empty()) {
            JsonArray rows;
            for (auto const& id : m_dirty) {
                if (auto record = m_requests.get(id); record.has_value())
                    rows.must_append(*record);
            }
            update.set("requests"sv, AK::move(rows));
            m_dirty.clear();
        }
        if (m_new_messages_head < m_new_messages.size()) {
            update.set("messages"sv, ring_to_json_array(m_new_messages, m_new_messages_head));
            m_new_messages.clear();
            m_new_messages_head = 0;
        }
        if (m_dom_dirty) {
            update.set("dom"sv, m_dom);
            m_dom_dirty = false;
            m_dom_mutations = {};
        } else if (!m_dom_mutations.is_empty()) {
            update.set("domMutations"sv, AK::move(m_dom_mutations));
            m_dom_mutations = {};
        }
        if (m_sources_dirty) {
            update.set("sources"sv, m_sources);
            m_sources_dirty = false;
        }
        if (m_styles_dirty) {
            update.set("styles"sv, m_styles);
            update.set("nodeId"sv, m_node);
            m_styles_dirty = false;
        }
        if (m_reveal_node) {
            update.set("revealElement"sv, true);
            m_reveal_node = false;
        }
        if (!update.is_empty())
            m_publish(JsonValue(AK::move(update)));
    }

    String response_mime(String const& key) const
    {
        auto request = m_requests.get(key);
        if (!request.has_value())
            return {};
        auto headers = request->get_object("headers"sv);
        if (!headers.has_value())
            return {};
        auto content_type = headers->get_string("content-type"sv);
        if (!content_type.has_value())
            return {};
        return content_type->bytes_as_string_view().find_first_split_view(';').trim_whitespace().to_ascii_lowercase_string();
    }

    WeakPtr<WebView::ViewImplementation> m_target;
    Function<void(JsonValue)> m_publish;
    NonnullRefPtr<Core::Timer> m_flush { Core::Timer::create() };
    NonnullRefPtr<Core::Timer> m_dom_refresh { Core::Timer::create() };
    NonnullRefPtr<Core::Timer> m_evaluation_timer { Core::Timer::create() };
    Core::ElapsedTimer m_clock;
    struct StoredPayload {
        String key;
        size_t bytes { 0 };
    };
    HashMap<String, JsonObject> m_requests;
    Vector<StoredPayload> m_payload_order;
    size_t m_payload_head { 0 };
    size_t m_request_payload_bytes { 0 };
    String m_preview_id;
    bool m_preview_raw { false };
    OwnPtr<DerpBirdJSONPreview> m_preview;
    HashMap<String, ByteBuffer> m_pending_bodies;
    HashMap<String, String> m_bodies;
    HashMap<String, JsonObject> m_images;
    HashMap<String, StringView> m_body_errors;
    HashTable<String> m_dirty;
    HashMap<String, Web::HTML::ScriptRegistryIdentifier> m_source_ids;
    HashMap<Web::HTML::ScriptRegistryIdentifier, std::shared_ptr<WebView::ViewImplementation::DerpBirdCompletion>> m_pending_sources;
    Vector<JsonObject> m_messages, m_new_messages;
    size_t m_messages_head { 0 }, m_new_messages_head { 0 };
    JsonArray m_sources;
    JsonObject m_dom, m_styles;
    HashMap<String, Vector<size_t>> m_dom_paths;
    JsonArray m_dom_mutations;
    bool m_elements_active { false }, m_dom_request_pending { false };
    String m_node, m_style_node;
    bool m_reveal_node { false };
    bool m_style_loading { false }, m_evaluation_waiting { false };
    size_t m_body_bytes { 0 };
    u64 m_navigation { 0 }, m_generation { 0 };
    bool m_ready { false }, m_dom_dirty { false }, m_sources_dirty { false }, m_styles_dirty { false }, m_limit_reported { false };
    std::shared_ptr<WebView::ViewImplementation::DerpBirdCompletion> m_evaluation;
};

}
