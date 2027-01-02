#pragma once

#include <AK/Function.h>
#include <AK/JsonValue.h>
#include <LibURL/Parser.h>
#include <LibWeb/Page/DerpBirdValueProtocol.h>
#include <LibWebView/WebContentPage.h>
#include <AK/HashMap.h>
#include <AK/WeakPtr.h>
#include <LibCore/Timer.h>
#include <memory>

namespace Ladybird {

// Handles belong to the requesting script capability, never a page-supplied tab ID.
// A close notification is a bounded long-poll, not a repeating JavaScript timer.
class DerpBirdScriptTabs final : public Weakable<DerpBirdScriptTabs> {
public:
    struct Lifetime {
        ~Lifetime()
        {
            if (on_closed)
                on_closed();
        }
        Function<void()> on_closed;
    };
    struct Handle {
        std::weak_ptr<Lifetime> lifetime;
        Function<void()> close;
    };
    using Open = Function<ErrorOr<Handle>(WebView::WebContentPage&, URL::URL const&, JsonObject const&)>;
    using Completion = Function<void(ErrorOr<ByteBuffer>)>;
    Open on_open;
    Function<void(WebView::WebContentPage&, URL::URL const&, JsonObject const&, Function<void(ErrorOr<Handle>)>)> on_open_async;
    void prune()
    {
        m_handles.remove_all_matching([](auto const&, auto const& item) {
            if (!item->valid()) {
                if (item->watch) { item->watch->stop(); item->watch.clear(); }
                item->completion = nullptr;
                return true;
            }
            return false;
        });
    }
    ErrorOr<void> dispatch(WebView::WebContentPage& page, String const& token,
        Web::DerpBirdValueProtocol::Request const& request, Function<bool()> valid, Completion completion)
    {
        using Protocol = Web::DerpBirdValueProtocol;
        auto key = TRY(String::formatted("{}:{}", token, request.key));
        // Release revoked handles without closing their independent browser tabs.
        prune();
        if (request.method == Protocol::Method::TabOpen || request.method == Protocol::Method::TabOpenLegacy) {
            if (!on_open && !on_open_async) return Error::from_string_literal("Tab host is unavailable");
            if (m_handles.contains(key) || m_handles.size() >= 256) return Error::from_string_literal("Too many or duplicate userscript tabs");
            size_t count = 0;
            for (auto const& [_, item] : m_handles) if (item->token == token) ++count;
            if (count >= 32) return Error::from_string_literal("Userscript tab limit reached");
            auto json = TRY(JsonValue::from_string(request.updates[0].value->bytes()));
            if (!json.is_object()) return Error::from_string_literal("Invalid tab options");
            auto const& options = json.as_object();
            auto text = options.get_string("url"sv);
            auto url = text.has_value() ? URL::Parser::basic_parse(*text) : Optional<URL::URL> {};
            if (!url.has_value() || url->includes_credentials()
                || !(url->scheme() == "http"sv || url->scheme() == "https"sv || url->serialize() == "about:blank"sv))
                return Error::from_string_literal("Unsupported userscript tab URL");
            for (auto flag : { "active"sv, "setParent"sv, "incognito"sv })
                if (options.has(flag) && !options.get_bool(flag).has_value()) return Error::from_string_literal("Invalid tab option");
            if (auto insert = options.get("insert"sv); insert.has_value() && !insert->is_bool()
                && (!options.get_integer<int>("insert"sv).has_value() || *options.get_integer<int>("insert"sv) < 0))
                return Error::from_string_literal("Invalid tab insertion index");
            if (on_open_async) {
                auto entry = std::make_shared<Entry>(token, Handle {}, move(valid), true);
                m_handles.set(key, entry);
                on_open_async(page, *url, options, [self = make_weak_ptr(), entry, key, completion = move(completion)](ErrorOr<Handle> handle) mutable {
                    if (!self) return;
                    entry->opening = false;
                    if (handle.is_error()) {
                        self->m_handles.remove(key);
                        self->finish_watch(*entry, key, true);
                        completion(handle.release_error());
                        return;
                    }
                    entry->handle = handle.release_value();
                    if (entry->close_requested) {
                        if (!entry->handle.lifetime.expired() && entry->handle.close)
                            entry->handle.close();
                        self->m_handles.remove(key);
                        self->finish_watch(*entry, key, true);
                        if (entry->valid())
                            completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                        return;
                    }
                    if (!entry->valid()) {
                        self->m_handles.remove(key);
                        return;
                    }
                    if (entry->completion)
                        self->attach_watch(entry, key);
                    completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                });
            } else {
                auto handle = TRY(on_open(page, *url, options));
                m_handles.set(key, std::make_shared<Entry>(token, move(handle), move(valid), false));
                completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
            }
            return {};
        }
        auto entry = m_handles.get(key).value_or(nullptr);
        if (request.method == Protocol::Method::TabClose) {
            if (entry) {
                if (entry->opening)
                    entry->close_requested = true;
                else if (!entry->handle.lifetime.expired() && entry->handle.close)
                    entry->handle.close();
            }
            completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
            return {};
        }
        if (!entry || (!entry->opening && entry->handle.lifetime.expired()) || entry->close_requested) {
            if (entry && !entry->opening)
                m_handles.remove(key);
            completion(reply(true));
            return {};
        }
        if (entry->watch || entry->completion)
            return Error::from_string_literal("Tab already has a close observer");
        entry->completion = move(completion);
        if (entry->opening) {
            entry->watch = Core::Timer::create_single_shot(AK::Duration::from_seconds(20),
                [self = make_weak_ptr(), key, weak = std::weak_ptr<Entry>(entry)] {
                    if (auto current = weak.lock(); self && current)
                        self->finish_watch(*current, key, current->close_requested || (!current->opening && current->handle.lifetime.expired()));
                });
            entry->watch->start();
            return {};
        }
        attach_watch(entry, key);
    return {};
    }
private:
    struct Entry {
        Entry(String token, Handle handle, Function<bool()> valid, bool opening = false)
            : token(move(token)), handle(move(handle)), valid(move(valid)), opening(opening) { }
        ~Entry() { if (watch) watch->stop(); }
        String token;
        Handle handle;
        Function<bool()> valid;
        bool opening { false };
        bool close_requested { false };
        RefPtr<Core::Timer> watch;
        Completion completion;
    };
    void finish_watch(Entry& current, String const& key, bool closed)
    {
        if (!current.completion)
            return;
        if (current.watch) { current.watch->stop(); current.watch.clear(); }
        auto callback = move(current.completion);
        if (closed)
            m_handles.remove(key);
        if (current.valid())
            callback(reply(closed));
    }
    void attach_watch(std::shared_ptr<Entry> const& entry, String const& key)
    {
        auto lifetime = entry->handle.lifetime.lock();
        if (!lifetime) {
            finish_watch(*entry, key, true);
            return;
        }
        auto finish = [self = make_weak_ptr(), key, weak = std::weak_ptr<Entry>(entry)] {
            if (auto current = weak.lock(); self && current)
                self->finish_watch(*current, key, current->handle.lifetime.expired());
        };
        lifetime->on_closed = [finish] { finish(); };
        if (entry->watch)
            entry->watch->stop();
        entry->watch = Core::Timer::create_single_shot(AK::Duration::from_seconds(20), move(finish));
        entry->watch->start();
    }
    static ErrorOr<ByteBuffer> reply(bool closed)
    {
        using Protocol = Web::DerpBirdValueProtocol;
        return Protocol::encode(Protocol::Response { Protocol::Kind::Network, {},
            TRY(ByteBuffer::copy((closed ? "closed"sv : "open"sv).bytes())), {}, 0 });
    }
    HashMap<String, std::shared_ptr<Entry>> m_handles;
};

}
