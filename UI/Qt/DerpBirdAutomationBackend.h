#pragma once
#include <AK/JsonObject.h>
#include <LibWebView/ViewImplementation.h>
#include <LibWebView/WebDriverBiDi.h>
#include <LibCore/Timer.h>

namespace Ladybird {

// Lives alongside canonical traversables (in Hub in the Qt browser).
class DerpBirdAutomationBackend final {
    AK_ALLOC_WITH_KMALLOC;
public:
    using Reply = Function<void(JsonValue)>;
    explicit DerpBirdAutomationBackend(Function<void(JsonValue)> event)
        : m_bidi(WebView::WebDriverBiDi::Transport {
            .complete_command = [this](u64 id, Web::WebDriver::Response response) {
                JsonObject packet;
                if (response.is_error()) {
                    auto error = response.release_error();
                    packet.set("type"sv, "error"sv); packet.set("error"sv, AK::move(error.error)); packet.set("message"sv, AK::move(error.message));
                } else { packet.set("type"sv, "success"sv); packet.set("result"sv, response.release_value()); }
                complete(id, AK::move(packet));
            },
            .emit_event = [event = AK::move(event)](String name, JsonValue params, Vector<String>, Vector<String>) {
                JsonObject packet; packet.set("type"sv, "event"sv); packet.set("method"sv, AK::move(name)); packet.set("params"sv, AK::move(params));
                event(AK::move(packet));
            },
            .host_manages_tab_focus = true,
        })
    {
        Vector<String> events { "log.entryAdded"_string, "network.beforeRequestSent"_string,
            "network.responseStarted"_string, "network.responseCompleted"_string, "network.fetchError"_string,
            "browsingContext.contextCreated"_string, "browsingContext.contextDestroyed"_string,
            "browsingContext.navigationStarted"_string, "browsingContext.load"_string };
        HashMap<String, Optional<Vector<String>>> event_contexts;
        for (auto const& name : events)
            event_contexts.set(name, {});
        m_bidi.set_enabled_events(events, AK::move(event_contexts));
    }
    ~DerpBirdAutomationBackend()
    {
        // Complete Hub requests even if the last socket disappeared while a
        // content command was pending. Rune has already removed the client.
        for (auto id : m_replies.keys())
            fail(id, "invalid session id"sv, "Automation disconnected"sv);
    }
    void request(String method, JsonValue params, Reply reply)
    {
        if (m_replies.size() >= max_pending_replies) {
            JsonObject packet;
            packet.set("type"sv, "error"sv);
            packet.set("error"sv, "unknown error"sv);
            packet.set("message"sv, "Too many pending automation commands"sv);
            reply(JsonValue { AK::move(packet) });
            return;
        }
        auto id = ++m_next_id;
        auto timer = Core::Timer::create_single_shot(AK::Duration::from_seconds(55), [this, id] {
            fail(id, "timeout"sv, "Automation command timed out"sv);
        });
        timer->start();
        m_replies.set(id, Pending { AK::move(reply), AK::move(timer) });
        m_bidi.run_command(id, method, AK::move(params));
    }
private:
    static constexpr size_t max_pending_replies = 128;
    struct Pending {
        Reply reply;
        NonnullRefPtr<Core::Timer> timer;
    };

    void complete(u64 id, JsonValue value)
    {
        if (auto pending = m_replies.take(id); pending.has_value()) {
            pending->timer->stop();
            pending->reply(AK::move(value));
        }
    }
    void fail(u64 id, StringView error, StringView message) {
        JsonObject packet; packet.set("type"sv, "error"sv); packet.set("error"sv, error); packet.set("message"sv, message); complete(id, AK::move(packet));
    }
    HashMap<u64, Pending> m_replies;
    u64 m_next_id { 0 };
    WebView::WebDriverBiDi m_bidi;
};
}
