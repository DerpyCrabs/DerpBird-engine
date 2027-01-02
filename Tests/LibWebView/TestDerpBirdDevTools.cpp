#include "HeadlessTest.h"
#include <AK/JsonObject.h>
#include <AK/Base64.h>
#include <AK/JsonArray.h>
#include <AK/LexicalPath.h>
#include <LibCore/TCPServer.h>
#include <LibCore/Timer.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentPage.h>
#include <AK/ScopeGuard.h>
extern "C" {
#include <UI/Rune/derpbird_ui.h>
}
#include <UI/Qt/DerpBirdDevToolsSession.h>

namespace {
class DevToolsHTTPServer {
public:
    DevToolsHTTPServer()
        : m_server(MUST(Core::TCPServer::try_create()))
    {
        MUST(m_server->listen(IPv4Address { 127, 0, 0, 1 }, 0));
        m_server->on_ready_to_accept = [this] {
            auto socket = MUST(m_server->accept());
            MUST(socket->set_blocking(false));
            m_connections.append(make<Connection>(move(socket)));
            auto& connection = *m_connections.last();
            connection.socket->on_ready_to_read = [&connection] {
                u8 buffer[4096];
                auto received = connection.socket->read_some(buffer);
                if (received.is_error() || received.value().is_empty()) {
                    connection.socket->on_ready_to_read = nullptr;
                    return;
                }
                connection.request.append(received.value());
                if (!StringView { connection.request.bytes() }.contains("\r\n\r\n"sv))
                    return;
                connection.socket->on_ready_to_read = nullptr;
                if (StringView { connection.request.bytes() }.starts_with("GET /image.png"sv)) {
                    auto png = MUST(decode_base64("iVBORw0KGgoAAAANSUhEUgAAABAAAAAMCAIAAADkharWAAAAF0lEQVR4nGMMmHaCgRTARJLqUQ0jSAMA9d0BxosrUzEAAAAASUVORK5CYII="sv));
                    auto header = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", png.size());
                    MUST(connection.socket->set_blocking(true));
                    MUST(connection.socket->write_until_depleted(header.bytes()));
                    MUST(connection.socket->write_until_depleted(png.bytes())); connection.socket->close(); return;
                }
                bool json = StringView { connection.request.bytes() }.starts_with("GET /data"sv);
                auto body = json ? "{\"data\":{\"nested\":{\"needle\":\"native-search-result\"}}}"sv : "<!doctype html><title>Native tools</title><div id=probe style='color:rgb(1,2,3)'>Probe</div><img src='/image.png'><script>console.log('native-console-ready');fetch('/data').then(r=>r.json()).then(data=>window.result=data)</script>"sv;
                auto response = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", json ? "application/json"sv : "text/html"sv, body.length(), body);
                MUST(connection.socket->set_blocking(true));
                MUST(connection.socket->write_until_depleted(response.bytes()));
                connection.socket->close();
            };
        };
    }
    ByteString endpoint() const { return ByteString::formatted("http://127.0.0.1:{}", *m_server->local_port()); }

private:
    struct Connection {
        AK_ALLOC_WITH_KMALLOC;
        NonnullOwnPtr<Core::TCPSocket> socket;
        ByteBuffer request {};
    };
    NonnullRefPtr<Core::TCPServer> m_server;
    Vector<NonnullOwnPtr<Connection>> m_connections;
};

}
TEST_CASE(native_devtools_capture_and_shipped_ui)
{
    Test::HeadlessTestEnvironment environment { "TestDerpBirdDevTools"sv, 90 };
    auto app = TRY_OR_FAIL(environment.create_application());
    DevToolsHTTPServer server;
    auto theme_path=LexicalPath::join(WebView::s_ladybird_resource_root,"themes"sv,"Default.ini"sv);
    auto theme=TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto target=WebView::HeadlessWebView::create(theme,{1000,700});
    size_t loads=0; target->on_load_finish=[&](auto const&){++loads;};
    Core::EventLoop::current().spin_until([&]{return loads>0;});
    warnln("Tools phase: target ready");
    auto* ui = derpbird_ui_create(2, 1100, 720, 1);
    VERIFY(ui);
    ScopeGuard destroy_ui = [&] { derpbird_ui_destroy(ui); };
    auto push = [&](u32 kind, JsonValue const& packet) {
        auto bytes = packet.serialized();
        EXPECT_EQ(derpbird_ui_push_json(ui, kind, bytes.bytes().data(), bytes.bytes().size()), 0);
    };
    Ladybird::DerpBirdDevToolsSession session(*target, [&](JsonValue packet) { push(1, packet); });
    auto request=[&](StringView json)->JsonValue{
        Optional<JsonValue> result;
        session.request(MUST(JsonValue::from_string(json)),[&](auto value){VERIFY(!value.is_error());result=value.release_value();});
        Core::EventLoop::current().spin_until([&]{return result.has_value();});return result.release_value();
    };
    target->load_from_browser_ui(URL::Parser::basic_parse(server.endpoint()).release_value());
    Core::EventLoop::current().spin_until([&]{return loads>=2;});
    warnln("Tools phase: HTTP page loaded");
    JsonValue snapshot;
    Core::EventLoop::current().spin_until([&]{
        snapshot=request(R"({"type":"devtools.bootstrap"})"sv);
        auto rows=snapshot.as_object().get_array("requests"sv).value();
        for(auto const& row:rows.values()) if(row.as_object().get_string("url"sv)->bytes_as_string_view().ends_with("/data"sv)&&row.as_object().get_bool("complete"sv).value_or(false))return true;
        return false;
    });
    warnln("Tools phase: network complete");
    String response_id;
    for(auto const& row:snapshot.as_object().get_array("requests"sv)->values())if(row.as_object().get_string("url"sv)->bytes_as_string_view().ends_with("/data"sv))response_id=row.as_object().get_string("id"sv).value();
    auto response_command=MUST(String::formatted(R"({{"type":"devtools.response","id":"{}"}})",response_id));
    auto body=request(response_command.bytes_as_string_view());
    EXPECT(body.as_string().contains("native-search-result"sv));
    EXPECT_EQ(request(R"({"type":"devtools.evaluate","expression":"document.title"})"sv).as_string(),"Native tools"sv);
    Core::EventLoop::current().spin_until([&]{snapshot=request(R"({"type":"devtools.bootstrap"})"sv);return snapshot.as_object().get_array("sources"sv)->size()>0&&snapshot.as_object().get_object("dom"sv)->size() > 0;});
    auto source_id=snapshot.as_object().get_array("sources"sv)->at(0).as_object().get_string("id"sv).value();
    auto source_command=MUST(String::formatted(R"({{"type":"devtools.source","id":"{}"}})",source_id));
    EXPECT(request(source_command.bytes_as_string_view()).as_string().contains("native-console-ready"sv));
    auto preview = MUST(String::formatted(R"({{"type":"devtools.preview","id":"{}","query":"native-search-result","locate":true}})", response_id));
    auto page = request(preview.bytes_as_string_view());
    EXPECT_EQ(page.as_object().get_integer<int>("matches"sv).value(), 1);
    EXPECT(page.as_object().get_array("rows"sv)->serialized().contains("native-search-result"sv));
    bool found_image = false;
    for (auto const& row : snapshot.as_object().get_array("requests"sv)->values()) {
        auto const& entry = row.as_object();
        if (!entry.get_string("url"sv)->bytes_as_string_view().ends_with("/image.png"sv))
            continue;
        auto command = MUST(String::formatted(R"({{"type":"devtools.response","id":"{}"}})", *entry.get_string("id"sv)));
        auto image = request(command.bytes_as_string_view());
        EXPECT_EQ(image.as_object().get_string("mimeType"sv).value(), "image/png"sv);
        auto png = MUST(decode_base64(image.as_object().get_string("data"sv)->bytes_as_string_view()));
        VERIFY(png.size() > 24);
        EXPECT_EQ(png[19], 16);
        EXPECT_EQ(png[23], 12);
        found_image = true;
    }
    EXPECT(found_image);

    auto probe_id = [](this auto const& find, JsonObject const& node) -> Optional<i64> {
        if (auto attrs = node.get_object("attributes"sv); attrs.has_value() && attrs->get_string("id"sv) == "probe"sv)
            return node.get_integer<i64>("id"sv);
        if (auto children = node.get_array("children"sv); children.has_value()) {
            for (auto const& child : children->values()) {
                if (auto id = find(child.as_object()); id.has_value())
                    return id;
            }
        }
        return {};
    };
    auto id = probe_id(*snapshot.as_object().get_object("dom"sv));
    VERIFY(id.has_value());
    auto select = MUST(String::formatted(R"({{"type":"devtools.select","id":"{}"}})", *id));
    request(select.bytes_as_string_view());
    Core::EventLoop::current().spin_until([&] {
        auto current = request(R"({"type":"devtools.snapshot"})"sv);
        return current.as_object().get_object("styles"sv)->serialized().contains("rgb(1, 2, 3)"sv);
    });
    push(0, snapshot);
    EXPECT(derpbird_ui_update(ui));
    auto select_panel = [&](float x, StringView panel) {
        derpbird_ui_commands_clear(ui);
        derpbird_ui_pointer_move(ui, x, 16, 0);
        derpbird_ui_update(ui);
        derpbird_ui_pointer_button(ui, x, 16, 0, 1, 0);
        derpbird_ui_update(ui);
        derpbird_ui_pointer_button(ui, x, 16, 0, 0, 0);
        derpbird_ui_update(ui);
        size_t length = 0;
        auto* commands = derpbird_ui_commands_ptr(ui, &length);
        StringView data { reinterpret_cast<char const*>(commands), length };
        EXPECT(data.contains("devtools.panel"sv));
        EXPECT(data.contains(panel));
        u32 width = 0, height = 0;
        EXPECT(derpbird_ui_pixels(ui, &width, &height));
        EXPECT_EQ(width, 1100u);
        EXPECT_EQ(height, 720u);
        request(data.substring_view(0, data.find('\n').value_or(data.length())));
    };
    select_panel(138, "Console"sv);
    auto suggestions = request(R"({"type":"devtools.complete","expression":"window.docum"})"sv);
    EXPECT_EQ(suggestions.as_object().get_string("prefix"sv).value(), "docum"sv);
    EXPECT(suggestions.as_object().get_array("items"sv)->size() > 0);
    EXPECT(request(R"({"type":"devtools.evaluate","expression":"window."})"sv).is_null());
    auto result = request(R"({"type":"devtools.evaluate","expression":"6 * 7"})"sv);
    EXPECT_EQ(result.as_string(), "42"sv);
    select_panel(280, "Network"sv);
    request(R"js({"type":"devtools.evaluate","expression":"document.querySelector('#probe').setAttribute('data-live', 'updated')"})js"sv);
    select_panel(65, "Elements"sv);
    Core::EventLoop::current().spin_until([&] {
        auto current = request(R"({"type":"devtools.bootstrap"})"sv);
        return current.as_object().get_object("dom"sv)->serialized().contains("data-live"sv);
    });
    select_panel(207, "Sources"sv);
    request(R"({"type":"devtools.clear"})"sv);
    EXPECT_EQ(request(R"({"type":"devtools.bootstrap"})"sv).as_object().get_array("requests"sv)->size(),0u);
}

TEST_CASE(devtools_unicode_response_search)
{
    StringBuilder body;
    for (size_t i = 0; i < 2044; ++i)
        body.append('x');
    body.append("ПрИвЕт Kомната"sv);
    Ladybird::DerpBirdJSONPreview preview(MUST(body.to_string()));
    auto lookup = [&](String query, bool sensitive) {
        auto page = preview.page(query, sensitive, 0, 0, 64, -1, true);
        return page.get_integer<int>("matches"sv).value();
    };
    EXPECT_EQ(lookup("привет"_string, false), 1);
    EXPECT_EQ(lookup("привет"_string, true), 0);
    EXPECT_EQ(lookup("kомната"_string, false), 1);
}
