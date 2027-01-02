#pragma once

#include <AK/HashMap.h>
#include <LibWeb/Page/DerpBirdValueProtocol.h>
#include <LibWebView/ViewImplementation.h>

namespace Ladybird {

// Owned by a browsing session: private and regular windows never share entries.
// The native view identity survives document and WebContent-process replacement.
class DerpBirdTabData {
public:
    using Protocol = Web::DerpBirdValueProtocol;
    ErrorOr<ByteBuffer> dispatch(WebView::ViewImplementation& view, String const& script, Protocol::Request const& request)
    {
        prune_expired();
        bool save = request.method == Protocol::Method::TabSave || request.method == Protocol::Method::TabSaveLegacy;
        bool all = request.method == Protocol::Method::TabsGet || request.method == Protocol::Method::TabsGetLegacy;
        auto view_id = view.view_id();
        if (save) {
            auto const& value = *request.updates[0].value;
            auto found = m_tabs.find(view_id);
            bool new_tab = found == m_tabs.end();
            if (new_tab && m_tabs.size() >= 1024)
                return Error::from_string_literal("Userscript tab-data limit reached");
            bool had_entry = false;
            size_t old_value_size = 0;
            if (!new_tab) {
                auto existing = found->value.values.find(script);
                if (existing != found->value.values.end()) {
                    had_entry = true;
                    if (existing->value.has_value())
                        old_value_size = existing->value->size();
                } else if (found->value.values.size() >= 256) {
                    return Error::from_string_literal("Userscript tab scope limit reached");
                }
            }
            size_t const old_scope = m_scope_bytes.get(script).value_or(0);
            size_t const new_total = m_total_bytes - old_value_size + value.size();
            size_t const new_scope = old_scope - (had_entry ? (32 + old_value_size) : 0) + 32 + value.size();
            if (new_total > 64 * 1024 * 1024 || new_scope > Protocol::max_values)
                return Error::from_string_literal("Userscript tab data exceeds quota");
            auto copy = TRY(ByteBuffer::copy(value.bytes()));
            if (new_tab) {
                TRY(m_tabs.try_set(view_id, Tab { view.make_weak_ptr(), {} }));
                found = m_tabs.find(view_id);
            }
            TRY(found->value.values.try_set(script, move(copy)));
            m_total_bytes = new_total;
            TRY(m_scope_bytes.try_set(script, new_scope));
            return Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 });
        }
        Protocol::Response response { all ? Protocol::Kind::TabSnapshot : Protocol::Kind::Value, {}, {}, {}, 0 };
        if (all) {
            bool saw_current = false;
            for (auto const& item : m_tabs) {
                auto value = item.value.values.find(script);
                if (value == item.value.values.end()) continue;
                if (item.key == view_id)
                    saw_current = true;
                TRY(response.entries.try_append({ String::number(item.key), value->value.has_value() ? Optional<ByteBuffer> { TRY(ByteBuffer::copy(value->value->bytes())) } : Optional<ByteBuffer> {} }));
            }
            if (!saw_current)
                TRY(response.entries.try_append({ String::number(view_id), Optional<ByteBuffer> {} }));
        } else if (auto found = m_tabs.find(view_id); found != m_tabs.end()) {
            if (auto value = found->value.values.find(script); value != found->value.values.end() && value->value.has_value())
                response.value = TRY(ByteBuffer::copy(value->value->bytes()));
        }
        return Protocol::encode(response);
    }
private:
    void prune_expired()
    {
        m_tabs.remove_all_matching([this](auto const&, auto const& tab) {
            if (tab.view)
                return false;
            for (auto const& [script, entry] : tab.values) {
                size_t bytes = entry.has_value() ? entry->size() : 0;
                m_total_bytes -= min(m_total_bytes, bytes);
                if (auto scope = m_scope_bytes.find(script); scope != m_scope_bytes.end()) {
                    size_t delta = 32 + bytes;
                    if (scope->value <= delta)
                        m_scope_bytes.remove(scope);
                    else
                        scope->value -= delta;
                }
            }
            return true;
        });
    }
    struct Tab {
        WeakPtr<WebView::ViewImplementation> view;
        HashMap<String, Optional<ByteBuffer>> values;
    };
    HashMap<u64, Tab> m_tabs;
    size_t m_total_bytes { 0 };
    HashMap<String, size_t> m_scope_bytes;
};
}
