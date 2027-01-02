#include "HeadlessTest.h"
#include <AK/JsonObject.h>
#include <LibWebView/Settings.h>
#include <LibCore/StandardPaths.h>
#include <LibFileSystem/FileSystem.h>
#include <AK/JsonArray.h>
#include <LibCore/Environment.h>
#include <LibCore/System.h>
#include <LibHTTP/Proxy.h>
#include <AK/LexicalPath.h>
#include <LibCore/EventLoop.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentPage.h>
#include <LibWebView/WebUI.h>
#include <LibWebCommon/WebView/ConsoleOutput.h>

extern "C" {
#include <UI/Rune/derpbird_ui.h>
}

TEST_CASE(derpbird_rune_layout_and_address_focus)
{
    auto* ui = derpbird_ui_create(0, 1280, 800, 1);
    VERIFY(ui);
    unsigned revision = 0;
    for (auto preset : { "classic"sv, "sidebar"sv, "compact"sv, "bottom"sv }) {
        for (auto side : { "left"sv, "right"sv }) {
            for (auto address : { "top"sv, "bottom"sv }) {
                auto state = MUST(JsonValue::from_string(R"({"version":1,"activeTabId":"1","tabs":[{"id":"1","title":"Notes","url":"https://example.test/Notes"},{"id":"2","title":"Child","parentId":"1"}]})"sv));
                JsonObject layout;
                layout.set("preset"sv, preset);
                layout.set("side"sv, side);
                layout.set("address"sv, address);
                JsonObject prefs;
                prefs.set("chromeLayout"sv, move(layout));
                state.as_object().set("preferences"sv, move(prefs));
                state.as_object().set("revision"sv, ++revision);
                auto data = state.serialized();
                EXPECT_EQ(derpbird_ui_push_json(ui, 0, data.bytes().data(), data.bytes().size()), 0);
                derpbird_ui_update(ui);
                UiFrameInfo frame {};
                derpbird_ui_info(ui, &frame);
                EXPECT(frame.viewport_h > 600 && frame.viewport_w > 700);
                if (preset == "sidebar"sv || preset == "compact"sv) {
                    EXPECT(frame.viewport_w < 1280);
                    EXPECT_EQ(frame.viewport_x > 0, side == "left"sv);
                    EXPECT_EQ(frame.viewport_h == 800, preset == "compact"sv);
                } else {
                    EXPECT_EQ(frame.viewport_w, 1280);
                    EXPECT(frame.viewport_h < 800);
                }
            }
        }
    }
    derpbird_ui_focus_changed(ui, 1);
    derpbird_ui_push_json(ui, 12, nullptr, 0);
    derpbird_ui_update(ui);
    derpbird_ui_key(ui, 46, 'c', 1, 0, 2, nullptr, 0);
    derpbird_ui_update(ui);
    size_t length = 0;
    auto* text = derpbird_ui_clipboard_ptr(ui, &length);
    VERIFY(text);
    EXPECT_EQ(StringView(reinterpret_cast<char const*>(text), length), "https://example.test/Notes"sv);
    derpbird_ui_destroy(ui);
}

// The privileged document transport has a separate lifetime from Rune chrome.
TEST_CASE(derpbird_document_scoped_webui)
{
    Test::HeadlessTestEnvironment environment { "TestDerpBirdShell"sv };
    auto app = TRY_OR_FAIL(environment.create_application());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(move(theme), Core::Environment::has("DERPBIRD_PROXY_NARROW"sv) ? Web::DevicePixelSize { 1000, 700 } : Web::DevicePixelSize { 2000, 1100 });
    if (auto scale = Core::Environment::get("DERPBIRD_PROXY_SCALE"sv); scale.has_value())
        view->set_device_pixel_ratio_for_testing(view->page(), scale->to_number<double>().value());
    view->on_console_message = [](WebView::ConsoleOutput message) {
        if (auto* error = message.output.get_pointer<WebView::ConsoleError>())
            warnln("Shell JavaScript error: {}: {}", error->name, error->message);
    };
    view->start_sending_console_output(false, true);
    size_t loads = 0;
    bool crashed = false;
    view->on_load_finish = [&](auto const& url) { ++loads; warnln("Shell load {}: {}", loads, url); };
    view->on_web_content_crashed = [&](auto) { crashed = true; };
    Core::EventLoop::current().spin_until([&] { return loads > 0 || crashed; });
    VERIFY(!crashed);
    Vector<WebView::ViewImplementation::DerpBirdCompletion> held;
    view->on_derpbird_request = [&](JsonValue const& request, auto completion) {
        if (request.as_object().get_string("type"sv) == "hold"sv) {
            held.append(move(completion));
            return;
        }
        ErrorOr<JsonValue> result = Error::from_string_literal("Unknown request");
        // Real deferred completion: the request handler returns before sending
        // a response, as required by the worker-backed credential service.
        Core::deferred_invoke([completion = move(completion), result = move(result)]() mutable {
            completion(move(result));
        });
    };
    auto url = URL::Parser::basic_parse("about:derpbird"sv).release_value();
    view->load_from_browser_ui(url);
    Core::EventLoop::current().spin_until([&] { return loads > 1 || crashed; });
    VERIFY(!crashed && view->page().web_ui());
    Vector<String> replies;
    view->on_console_message = [&](WebView::ConsoleOutput message) {
        if (auto* log = message.output.get_pointer<WebView::ConsoleLog>(); log && log->arguments.size() == 1 && log->arguments[0].is_string()) {
            auto text = log->arguments[0].as_string();
            if (text.bytes_as_string_view().starts_with("RPC:"sv)) replies.append(move(text));
        }
    };
    view->start_sending_console_output(true, true);
    auto watch = "document.addEventListener('WebUIMessage',e=>{if(e.detail.name==='derpbird.response'&&e.detail.data.requestId>=10000)console.log('RPC:'+e.detail.data.requestId+':'+e.detail.data.ok)})"_string;
    view->run_javascript(watch);
    // Fill native admission, attempt duplicate IDs, and observe an explicit
    // overflow response rather than allocating a 129th pending operation.
    view->run_javascript("for(let i=0;i<129;i++)ladybird.sendMessage('derpbird.request',{requestId:10000+i,payload:{type:'hold'}});ladybird.sendMessage('derpbird.request',{requestId:10000,payload:{type:'hold'}})"_string);
    Core::EventLoop::current().spin_until([&] { return !replies.is_empty() || crashed; });
    VERIFY(!crashed);
    EXPECT_EQ(held.size(), 128u);
    EXPECT_EQ(replies[0], "RPC:10128:false"sv);
    held[0](JsonValue {});
    held[0](JsonValue {}); // A backend bug must not send a second response.
    Core::EventLoop::current().spin_until([&] { return replies.size() > 1 || crashed; });
    VERIFY(!crashed);
    EXPECT_EQ(replies[1], "RPC:10000:true"sv);
    auto previous_loads = loads;
    view->load_from_browser_ui(url);
    Core::EventLoop::current().spin_until([&] { return loads > previous_loads || crashed; });
    VERIFY(!crashed);
    view->run_javascript(watch);
    for (size_t i = 1; i < held.size(); ++i) held[i](JsonValue {});
    held.clear();
    // A new-document reply is the ordering barrier for old-document replies.
    view->run_javascript("ladybird.sendMessage('derpbird.request',{requestId:20000,payload:{type:'unknown'}})"_string);
    Core::EventLoop::current().spin_until([&] { return replies.size() > 2 || crashed; });
    VERIFY(!crashed);
    EXPECT_EQ(replies.size(), 3u);
    EXPECT_EQ(replies[2], "RPC:20000:false"sv);

    // A normal content view cannot acquire the browser-control channel merely
    // by navigating to the shell URL. Keep the authorized view alive as well:
    // its capability must not authorize another view implicitly.
    warnln("Testing unprivileged content view");
    auto content_theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto content = WebView::HeadlessWebView::create(move(content_theme), { 800, 600 });
    bool content_loaded_shell = false;
    content->on_load_finish = [&](auto const& loaded_url) { content_loaded_shell = loaded_url == url; };
    content->on_web_content_crashed = [&](auto) { crashed = true; };
    content->load_from_browser_ui(url);
    Core::EventLoop::current().spin_until([&] { return content_loaded_shell || crashed; });
    VERIFY(!crashed);
    EXPECT(!content->page().web_ui());
    EXPECT(view->page().web_ui());

}

TEST_CASE(derpbird_layout_settings_survive_restart)
{
    auto path = LexicalPath::join(Core::StandardPaths::tempfile_directory(), ByteString::formatted("test-derpbird-layout-{}.json", Core::System::getpid())).string();
    if (FileSystem::exists(path)) MUST(FileSystem::remove(path, FileSystem::RecursionMode::Disallowed));
    for (bool vertical : { false, true }) {
        for (bool compact : { false, true }) {
            for (bool bottom : { false, true }) {
                for (auto side : { WebView::VerticalTabsPosition::Left, WebView::VerticalTabsPosition::Right }) {
                    {
                        auto settings = WebView::Settings::create(path);
                        auto tabs = settings.tab_settings();
                        tabs.vertical_tabs_enabled = vertical;
                        tabs.everything_in_sidebar = compact;
                        tabs.address_bar_on_bottom = bottom;
                        tabs.auto_hide_chrome = vertical != bottom;
                        tabs.vertical_tabs_position = side;
                        tabs.vertical_tabs_expanded_width = 275;
                        settings.set_tab_settings(tabs);
                    }
                    auto restored = WebView::Settings::create(path);
                    auto const& tabs = restored.tab_settings();
                    EXPECT_EQ(tabs.vertical_tabs_enabled, vertical);
                    EXPECT_EQ(tabs.everything_in_sidebar, compact);
                    EXPECT_EQ(tabs.address_bar_on_bottom, bottom);
                    EXPECT_EQ(tabs.auto_hide_chrome, vertical != bottom);
                    EXPECT_EQ(tabs.vertical_tabs_position, side);
                    EXPECT_EQ(tabs.vertical_tabs_expanded_width.value(), 275);
                }
            }
        }
    }
    auto legacy = WebView::Settings::parse_tab_settings(MUST(JsonValue::from_string(R"({"verticalTabsEnabled":true,"everythingInSidebar":true,"verticalTabsPosition":"right"})"sv)));
    EXPECT(legacy.vertical_tabs_enabled);
    EXPECT(legacy.everything_in_sidebar);
    EXPECT_EQ(legacy.vertical_tabs_position, WebView::VerticalTabsPosition::Right);
    EXPECT(!legacy.address_bar_on_bottom);
    EXPECT(!legacy.auto_hide_chrome);
    auto invalid = WebView::Settings::parse_tab_settings(MUST(JsonValue::from_string(R"({"addressBarOnBottom":"true","autoHideChrome":"true"})"sv)));
    EXPECT(!invalid.address_bar_on_bottom);
    EXPECT(!invalid.auto_hide_chrome);
    MUST(FileSystem::remove(path, FileSystem::RecursionMode::Disallowed));
}
