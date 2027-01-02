#include "HeadlessTest.h"
#include <AK/Array.h>
#include <AK/ByteBuffer.h>
#include <AK/JsonArray.h>
#include <AK/LexicalPath.h>
#include <AK/ScopeGuard.h>
#include <LibCore/Environment.h>
#include <LibCore/Socket.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <UI/Qt/DerpBirdAutomationBackend.h>
#include <UI/Qt/DerpBirdDevToolsSession.h>
#include <UI/Rune/RuneAutomation.h>
#include <errno.h>
#include <string.h>

namespace {

struct AutomationClient {
    AK_ALLOC_WITH_KMALLOC;
    NonnullOwnPtr<Core::LocalSocket> socket;
    ByteBuffer read_buffer;
    Vector<JsonObject> messages;

    static ErrorOr<NonnullOwnPtr<AutomationClient>> connect(ByteString const& path)
    {
        auto socket = TRY(Core::LocalSocket::connect(path));
        TRY(socket->set_blocking(false));
        auto client = make<AutomationClient>(move(socket));
        client->socket->on_ready_to_read = [raw = client.ptr()] {
            raw->drain();
        };
        return client;
    }

    void drain()
    {
        Array<u8, 65536> chunk;
        for (;;) {
            auto read_result = socket->read_some(chunk.span());
            if (read_result.is_error()) {
                auto const& error = read_result.error();
                if (error.is_errno() && error.code() == EINTR)
                    continue;
                if (error.is_errno() && (error.code() == EAGAIN || error.code() == EWOULDBLOCK))
                    break;
                socket->on_ready_to_read = nullptr;
                socket->close();
                return;
            }

            auto bytes = read_result.release_value();
            if (bytes.is_empty()) {
                socket->on_ready_to_read = nullptr;
                socket->close();
                return;
            }

            MUST(read_buffer.try_append(bytes));
            for (;;) {
                auto span = read_buffer.span();
                auto const* newline = static_cast<u8 const*>(::memchr(span.data(), '\n', span.size()));
                if (!newline)
                    break;
                auto const line_length = static_cast<size_t>(newline - span.data());
                StringView line { reinterpret_cast<char const*>(span.data()), line_length };
                auto value = MUST(JsonValue::from_string(line));
                messages.append(value.as_object());
                auto const remaining = span.size() - (line_length + 1);
                if (remaining > 0)
                    ::memmove(span.data(), span.data() + line_length + 1, remaining);
                read_buffer.resize(remaining);
            }
        }
    }
};

}

TEST_CASE(bidi_attach_evaluate_input_screenshot_and_shared_devtools)
{
    Test::HeadlessTestEnvironment environment { "TestDerpBirdAutomation"sv, 60 };
    auto app = TRY_OR_FAIL(environment.create_application());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    bool loaded = false;
    view->on_load_finish = [&](auto const&) { loaded = true; };
    Core::EventLoop::current().spin_until([&] { return loaded; });
    loaded = false;
    view->load_from_browser_ui(URL::Parser::basic_parse("data:text/html,<!doctype html><title>Agent fixture</title><input id=probe>"sv).release_value());
    Core::EventLoop::current().spin_until([&] { return loaded; });

    // Attach after a page already exists, while a human DevTools session owns its
    // callbacks. BiDi must not replace those callbacks or close this page on detach.
    Ladybird::DerpBirdDevToolsSession devtools(*view, [](auto) {});
    auto path = ByteString::formatted("{}/automation.sock", environment.directory());
    TRY_OR_FAIL(Core::Environment::set("DERPBIRD_AUTOMATION_SOCKET"sv, path, Core::Environment::Overwrite::Yes));
    ScopeGuard clear_env = [] { (void)Core::Environment::unset("DERPBIRD_AUTOMATION_SOCKET"sv); };

    OwnPtr<Ladybird::DerpBirdAutomationBackend> backend;
    Ladybird::RuneAutomation automation;
    automation.set_backend({
        .enable = [&](Ladybird::RuneAutomation::Completion done) {
            if (WebView::WebDriverBiDi::the())
                return done(Error::from_string_literal("This browser already has a WebDriver session"));
            backend = make<Ladybird::DerpBirdAutomationBackend>([&](JsonValue packet) {
                automation.publish_event(AK::move(packet));
            });
            Core::deferred_invoke([done = AK::move(done)]() mutable { done(JsonValue {}); });
        },
        .disable = [&] {
            backend.clear();
        },
        .command = [&](String const& method, JsonObject const& params, Ladybird::RuneAutomation::Completion done) {
            if (!backend) {
                done(Error::from_string_literal("Automation backend is not enabled"));
                return;
            }
            backend->request(method, JsonValue { params }, [done = AK::move(done)](JsonValue response) mutable {
                done(AK::move(response));
            });
        },
    });
    TRY_OR_FAIL(automation.enable());
    EXPECT(!WebView::WebDriverBiDi::the());

    auto first = TRY_OR_FAIL(AutomationClient::connect(path));
    auto second = TRY_OR_FAIL(AutomationClient::connect(path));
    Core::EventLoop::current().spin_until([&] { return automation.client_count() == 2; });

    u64 request_id = 0;
    auto request = [&](AutomationClient& client, String method, JsonObject params) {
        auto id = ++request_id;
        JsonObject packet;
        packet.set("id"sv, id);
        packet.set("method"sv, AK::move(method));
        packet.set("params"sv, AK::move(params));
        auto line = ByteString::formatted("{}\n", packet.serialized());
        MUST(client.socket->write_until_depleted(line.bytes()));
        Optional<JsonObject> response;
        Core::EventLoop::current().spin_until([&] {
            for (size_t i = 0; i < client.messages.size(); ++i) {
                if (client.messages[i].get_integer<u64>("id"sv) == id) {
                    response = client.messages.take(i);
                    return true;
                }
            }
            return false;
        });
        return response.release_value();
    };

    auto tree = request(*first, "browsingContext.getTree"_string, {});
    EXPECT_EQ(tree.get_string("type"sv), "success"sv);
    auto contexts = tree.get_object("result"sv)->get_array("contexts"sv).value();
    EXPECT_EQ(contexts.size(), 1u);
    auto context = contexts[0].as_object().get_string("context"sv).value();
    auto evaluate = [&](AutomationClient& client, String expression) {
        JsonObject target;
        target.set("context"sv, context);
        JsonObject params;
        params.set("target"sv, AK::move(target));
        params.set("expression"sv, AK::move(expression));
        params.set("awaitPromise"sv, true);
        return request(client, "script.evaluate"_string, AK::move(params));
    };
    auto result = evaluate(*first, "Promise.resolve(42)"_string);
    EXPECT_EQ(result.get_object("result"sv)->get_object("result"sv)->get_integer<int>("value"sv), 42);
    auto exception = evaluate(*second, "throw new Error('automation-test')"_string);
    EXPECT_EQ(exception.get_object("result"sv)->get_string("type"sv), "exception"sv);
    auto setup = evaluate(*first, "document.body.innerHTML='<input id=probe autofocus>';document.querySelector('input').focus();true"_string);
    EXPECT_EQ(setup.get_string("type"sv), "success"sv);
    JsonObject input_params;
    input_params.set("context"sv, context);
    input_params.set("actions"sv, MUST(JsonValue::from_string(R"JSON([{"type":"key","id":"keyboard","actions":[{"type":"keyDown","value":"x"},{"type":"keyUp","value":"x"}]}])JSON"sv)));
    auto input = request(*first, "input.performActions"_string, AK::move(input_params));
    EXPECT_EQ(input.get_string("type"sv), "success"sv);
    auto typed = evaluate(*second, "document.querySelector('input').value"_string);
    EXPECT_EQ(typed.get_object("result"sv)->get_object("result"sv)->get_string("value"sv), "x"sv);
    JsonObject screenshot_params;
    screenshot_params.set("context"sv, context);
    auto screenshot = request(*first, "browsingContext.captureScreenshot"_string, AK::move(screenshot_params));
    EXPECT_EQ(screenshot.get_string("type"sv), "success"sv);
    EXPECT(screenshot.get_object("result"sv)->get_string("data"sv)->bytes_as_string_view().starts_with("iVBOR"sv));
    Optional<JsonValue> console;
    devtools.request(MUST(JsonValue::from_string(R"({"type":"devtools.evaluate","expression":"6*7"})"sv)), [&](auto response) { VERIFY(!response.is_error()); console = response.release_value(); });
    Core::EventLoop::current().spin_until([&] { return console.has_value(); });
    EXPECT_EQ(console->as_string(), "42"sv);
    first->socket->close();
    Core::EventLoop::current().spin_until([&] { return automation.client_count() == 1; });
    EXPECT(WebView::WebDriverBiDi::the());
    EXPECT_EQ(evaluate(*second, "6*7"_string).get_string("type"sv), "success"sv);
    second->socket->close();
    Core::EventLoop::current().spin_until([&] { return automation.client_count() == 0; });
    EXPECT(!WebView::WebDriverBiDi::the());
    EXPECT(automation.enabled());
    auto third = TRY_OR_FAIL(AutomationClient::connect(path));
    EXPECT_EQ(request(*third, "browsingContext.getTree"_string, {}).get_string("type"sv), "success"sv);
    automation.disable();
    EXPECT(!WebView::WebDriverBiDi::the());
    EXPECT(!automation.enabled());
    EXPECT(view->has_traversable());
}
