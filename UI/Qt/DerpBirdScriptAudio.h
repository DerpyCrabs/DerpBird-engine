#pragma once
#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/String.h>
#include <AK/Weakable.h>
#include <LibCore/Timer.h>
#include <LibWeb/Page/DerpBirdValueProtocol.h>
#include <LibWebView/ViewImplementation.h>
#include <memory>

namespace Ladybird {
class DerpBirdScriptAudio final : public Weakable<DerpBirdScriptAudio> {
public:
    using Protocol = Web::DerpBirdValueProtocol;
    using Completion = Function<void(ErrorOr<ByteBuffer>)>;
    DerpBirdScriptAudio() = default;
    void prune() { m_waiters.remove_all_matching([](auto const&, auto const& value) { return !value->valid() || !value->view; }); }
    void shutdown() { m_waiters.clear(); }
    void changed(WebView::ViewImplementation& view) {
        auto entries = m_waiters;
        auto lifetime = make_weak_ptr();
        auto* changed_view = &view;
        for (auto const& [key, value] : entries) {
            if (!lifetime) return;
            if (value->view.ptr() == changed_view) finish(key, value);
        }
    }
    ErrorOr<void> dispatch(WebView::ViewImplementation& view, String token, Protocol::Request const& request, Function<bool()> valid, Completion completion) {
        prune();
        auto raw = TRY(JsonValue::from_string(request.updates[0].value->bytes()));
        if (!raw.is_object()) return Error::from_string_literal("Invalid audio options");
        auto const& options = raw.as_object();
        token = TRY(String::formatted("{}{}", token, request.method == Protocol::Method::Audio ? ":modern"sv : ":legacy"sv));
        if (request.key == "set"sv) {
            auto muted = options.get_bool("isMuted"sv);
            if (!muted.has_value()) return Error::from_string_literal("Expected isMuted boolean");
            auto lifetime = make_weak_ptr();
            auto target = view.make_weak_ptr();
            if (*muted != (view.page_mute_state() == Web::HTML::MuteState::Muted)) view.toggle_page_mute_state(true);
            if (!lifetime || !target) return Error::from_string_literal("Audio source closed during state change");
        }
        if (request.key == "cancel"sv) {
            auto response = reply(view);
            if (auto old = m_waiters.get(token); old.has_value()) {
                auto waiter = *old;
                finish(token, waiter, true);
            }
            completion(move(response));
            return {};
        }
        if (request.key != "watch"sv) { completion(reply(view)); return {}; }
        auto previous = options.get_string("previous"sv);
        if (!previous.has_value() || previous->bytes().size() > 512) return Error::from_string_literal("Invalid previous audio state");
        if (*previous != snapshot(view)) { completion(reply(view)); return {}; }
        if (m_waiters.contains(token) || m_waiters.size() >= 256) return Error::from_string_literal("Too many audio observers");
        auto entry = std::make_shared<Waiter>(view, move(valid), move(completion), *previous);
        entry->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(20000), [self = make_weak_ptr(), token, weak = std::weak_ptr(entry)] {
            if (auto entry = weak.lock(); self && entry) {
                auto timer = entry->timer;
                self->finish(token, entry, true);
            }
        });
        m_waiters.set(token, entry);
        entry->timer->start();
        return {};
    }
private:
    struct Waiter {
        Waiter(WebView::ViewImplementation& view, Function<bool()> valid, Completion done, String previous)
            : view(view.make_weak_ptr()), valid(move(valid)), done(move(done)), previous(move(previous)) { }
        ~Waiter() { if (timer) timer->stop(); }
        WeakPtr<WebView::ViewImplementation> view;
        Function<bool()> valid;
        Completion done;
        String previous;
        RefPtr<Core::Timer> timer;
    };
    static String snapshot(WebView::ViewImplementation const& view) {
        JsonObject state;
        bool muted = view.page_mute_state() == Web::HTML::MuteState::Muted;
        state.set("isMuted"sv, muted);
        state.set("isAudible"sv, view.is_playing_audio());
        if (muted) state.set("muteReason"sv, view.derpbird_muted_by_script() ? "extension"sv : "user"sv);
        return state.serialized();
    }
    static ErrorOr<ByteBuffer> reply(WebView::ViewImplementation const& view) {
        auto state = snapshot(view);
        return Protocol::encode(Protocol::Response { Protocol::Kind::Network, {}, TRY(ByteBuffer::copy(state.bytes())), {}, 0 });
    }
    void finish(String const& key, std::shared_ptr<Waiter> const& entry, bool force = false) {
        if (!entry->done) return;
        if (!entry->valid() || !entry->view) { m_waiters.remove(key); return; }
        if (!force && snapshot(*entry->view) == entry->previous) return;
        auto done = move(entry->done);
        auto response = reply(*entry->view);
        m_waiters.remove(key);
        done(move(response));
    }
    HashMap<String, std::shared_ptr<Waiter>> m_waiters;
};
}
