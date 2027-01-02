#include "RuneAutomation.h"
#include "RuneAccessibility.h"
#include "RuneBookmarks.h"
#include "RuneDesktop.h"
#include "RuneDevTools.h"
#include "RuneDialogs.h"
#include "RuneSystemIntegration.h"
#include "RunePasskeys.h"
#include "RuneEndpoint.h"
#include "RuneFilePicker.h"
#include "RuneProxyEditor.h"
#include "RuneExtensionShortcut.h"
#include "RuneExtensions.h"
#include "RuneGamepads.h"
#include "RuneImage.h"
#include "RuneInput.h"
#include "RuneIME.h"
#include "RuneLanguage.h"
#include "RuneLatency.h"
#include "RunePage.h"
#include "RunePip.h"
#include "RunePageCapture.h"
#include "RunePasswordDialog.h"
#include "RunePageMenus.h"
#include "RunePointerLock.h"
#include "RunePreferences.h"
#include "RuneScreenSharing.h"
#include "RuneScreenshot.h"
#include "RuneServices.h"
#include "RuneSiteSettings.h"
#include "RuneSession.h"
#include "RuneSources.h"
#include "RuneWaylandSurface.h"
#include "RuneWebKey.h"
#include "RuneWindow.h"
#include "RuneWebsiteReport.h"
#include "RuneCrashReport.h"
#include <AK/Hex.h>
#include <openssl/sha.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/LexicalPath.h>
#include <AK/Random.h>
#include <AK/ScopeGuard.h>
#include <AK/WeakPtr.h>
#include <AK/Weakable.h>
#include <Hub/HubServerEndpoint.h>
#include <Hub/LaunchArguments.h>
#include <LibCore/ElapsedTimer.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Process.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/WebCompatReport.h>
#include <LibGfx/SystemTheme.h>
#include <LibGfx/VulkanContext.h>
#include <LibIPC/ConnectionToServer.h>
#include <LibMain/Main.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/UIEvents/PhysicalKey.h>
#include <LibWebCommon/WebView/Utilities.h>
#include <LibWebView/URL.h>
#include <LibWakeLock/DisplaySleepInhibitor.h>
#include <LibWebView/Utilities.h>
#include <UI/Qt/DerpBirdTabPolicy.h>
#include <UI/Qt/NavigationPolicy.h>
#include <UI/Qt/WaylandGpu.h>
#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <xkbcommon/xkbcommon.h>

namespace Ladybird {

// Match the Wayland compositor to the GPU process by DRM node, including
// compositors naming a primary node instead of its associated render node.
static void set_presentation_gpu(Hub::UIInfo& info, wl_display* display, VkInstance& startup_instance)
{
    auto device = wayland_compositor_main_device(display);
    if (!device.has_value())
        return;
    VkApplicationInfo app {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo create_info {};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app;
    VkInstance instance {};
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
        return;
    startup_instance = instance;
    u32 count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS)
        return;
    Vector<VkPhysicalDevice> devices;
    devices.resize(count);
    if (vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS)
        return;
    for (auto gpu : devices) {
        VkPhysicalDeviceDrmPropertiesEXT drm {};
        drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 properties {};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &drm;
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        if ((drm.hasPrimary && makedev(drm.primaryMajor, drm.primaryMinor) == device->device)
            || (drm.hasRender && makedev(drm.renderMajor, drm.renderMinor) == device->device)) {
            if (drm.hasRender)
                info.presentation_render_node = Gfx::DrmRenderNode { static_cast<u32>(drm.renderMajor), static_cast<u32>(drm.renderMinor) };
            info.presentation_gpu_device = Gfx::gpu_device_identity_of(gpu);
            info.presentation_drm_format_modifiers = move(device->xrgb8888_modifiers);
            return;
        }
    }
}

class RuneBrowser;

class RuneApplication final
    : public IPC::ConnectionToServer<HubClientEndpoint, HubServerEndpoint, RuneEndpoint>
    , public HubClientEndpoint {
    C_OBJECT_ABSTRACT(RuneApplication)
    friend class RuneBrowser;
    using Completion = Function<void(ErrorOr<JsonValue>)>;

public:
    explicit RuneApplication(NonnullOwnPtr<IPC::Transport> transport);
    ~RuneApplication() override;
    ErrorOr<void> start(Hub::InitialState, ByteString, NonnullOwnPtr<RuneWindow>);
    void finish();
    void populate_language_info(Hub::UIInfo& info) const { m_language.populate_ui_info(info); }

private:
    ErrorOr<void> open(Vector<URL::URL>, bool is_private, String agent_id = {}, Optional<RestoredSessionWindow> = {}, OwnPtr<RuneWindow> = {}, bool app = false, bool receiving_tabs = false, bool popup = false);
    void schedule_close(RuneBrowser&);
    void request_quit();
    void continue_quit();
    void quit_reply(bool);
    void handle_display_lost();
    bool m_quitting { false };
    bool m_stop_downloads { false };
    u64 m_quit_view { 0 };
    u64 m_quit_request { 0 };
    RefPtr<Core::Timer> m_shutdown_timer;
    HashTable<u64> m_approved_views;
    RuneBrowser* owner(u64);
    RuneBrowser* active();
    RuneBrowser* tab_destination(RuneBrowser*, WebView::IsPrivate);
    virtual void die() override { Core::EventLoop::current().quit(m_session.is_clean_shutdown_finished() ? 0 : 1); }
    virtual void app_open_url_in_new_window(URL::URL, WebView::IsPrivate) override;
    virtual void app_open_navigation_in_new_window(Web::HTML::PreparedNavigationDescriptor, WebView::IsPrivate) override;
    virtual void app_open_new_window(Vector<URL::URL>, WebView::IsPrivate, bool) override;
    struct Pending {
        RuneBrowser* owner;
        Completion done;
    };

    u64 request(u64 id, String method, JsonValue data, Completion done, RuneBrowser* owner = nullptr)
    {
        auto key = ++m_request_id;
        if (done)
            m_pending.set(key, Pending { owner, move(done) });
        async_derpbird_command(key, id, move(method), move(data));
        return key;
    }

    virtual void derpbird_result(u64 id, JsonValue data, Optional<String> error) override
    {
        if (auto callback = m_pending.take(id); callback.has_value()) {
            if (error.has_value())
                callback->done(Error::from_string_view(error->bytes_as_string_view()));
            else
                callback->done(move(data));
        }
    }

    virtual void app_quit_for_signal() override;
    virtual void view_session_history_changed(u64 id, WebView::SessionHistorySnapshot history, URL::URL url) override;
    virtual void view_close_preflight_finished(u64 id, u64 request_id, bool may_close) override;
    virtual void view_activate_tab(u64 id) override;
    virtual void view_activate_tab_and_window(u64 id) override;
    virtual void app_open_navigation_in_new_tab(Web::HTML::PreparedNavigationDescriptor navigation, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate is_private) override;
    virtual void app_focus_view_from_notification(u64 id) override;
    virtual void app_open_url_in_new_tab_from_notification(URL::URL url, Optional<u64> source, WebView::IsPrivate is_private) override;
    virtual void app_open_view_in_new_tab(u64 id, Optional<u64> source, WebView::IsPrivate is_private, Web::HTML::ActivateTab active) override;
    virtual Messages::HubClient::ViewSetPointerLockResponse view_set_pointer_lock(u64, bool, bool) override;
    virtual void view_pointer_lock_change(u64, bool, String, bool) override;
    virtual void view_fullscreen_window(u64) override;
    virtual void view_exit_fullscreen_window(u64) override;
    virtual void view_resize_window(u64, Gfx::IntSize) override;
    virtual void view_maximize_window(u64 id) override;
    virtual void view_restore_window(u64 id) override;
    virtual void view_minimize_window(u64 id) override;
    RunePip* pip(u64);
    RunePage* page_for_view(u64);
    virtual void pip_open(u64, u64, Gfx::IntSize) override;
    virtual void pip_hide(u64) override;
    virtual void pip_set_video_size(u64, Gfx::IntSize) override;
    virtual void pip_close(u64) override;
    virtual void view_picture_in_picture_control_activated(u64, Compositing::PictureInPictureControl) override;
    virtual void view_finish_handling_drag_event(u64, u64, Web::DragEvent) override;
    virtual void view_release_input(u64, u64) override;
    virtual void view_finish_handling_key_event(u64, u64, Web::KeyEvent) override;
    virtual void view_finish_handling_mouse_event(u64, u64, Web::MouseEvent, Web::EventResult, Web::MouseInputTiming) override;
    virtual void view_link_hover(u64, URL::URL) override;
    virtual void view_link_unhover(u64) override;
    virtual void view_enter_tooltip_area(u64, ByteString) override;
    virtual void view_leave_tooltip_area(u64) override;
    virtual void view_show_validation_message(u64, Gfx::IntPoint, Utf16String) override;
    virtual void view_cursor_change(u64 id, Gfx::Cursor cursor) override;
    virtual void view_display_capture(u64, IPC::File) override;
    virtual void capture_request_authorization(WebView::CaptureDevice device) override
    {
        // Linux device access is mediated by the browser permission prompt
        // and the portal. There is no separate OS capture authorizer.
        async_capture_authorization_changed(device, WebView::CaptureAuthorization::Authorized);
    }
    virtual void crash_reports_changed() override { RuneCrashReport::notify_crash_reports_changed(); }
    virtual void view_crash_report_saved(u64) override;
    virtual void view_crash_overlay_state_change(u64, bool) override;
    virtual void view_request_screenshot(u64) override;
    virtual void view_did_take_frame_snapshot(u64, u64, Optional<Gfx::ShareableBitmap>) override;
    virtual void view_discard(u64 id) override;
    virtual void view_close(u64 id) override;
    virtual void view_open_new_view(u64 source, u64 id, Hub::ViewState state, Web::HTML::ActivateTab active, Web::HTML::WebViewHints hints) override;
    virtual void app_open_new_tab(Vector<URL::URL> urls, ByteString token) override;
    virtual void app_open_named_window(String, Vector<URL::URL>, ByteString) override;
    ErrorOr<void> open_named_window(String, Vector<URL::URL>, ByteString, OwnPtr<RuneWindow> = {});
    virtual void app_open_urls_in_new_tabs(Vector<URL::URL> urls) override;
    virtual void app_open_url_in_new_tab(URL::URL url, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate privacy) override;
    virtual void view_url_change(u64 view_id, URL::URL url) override;
    virtual void view_load_finish(u64 view_id, URL::URL url) override;
    virtual void view_top_level_navigation_commit(u64 view_id, bool commits_load) override;
    virtual void view_browser_history_traversal_complete(u64 view_id) override;
    virtual void view_before_browser_initiated_navigation(u64 view_id) override;
    virtual void view_page_cover_change(u64 view_id, bool is_covered) override;
    virtual void view_screen_wake_lock_state_changed(u64, Web::ScreenWakeLockState) override;
    virtual void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason) override;
    virtual void view_request_alert(u64 view_id, Utf16String message) override;
    virtual void view_request_confirm(u64 view_id, Utf16String message) override;
    virtual void view_request_prompt(u64 view_id, Utf16String message, Utf16String default_value) override;
    virtual void view_request_set_prompt_text(u64 view_id, Utf16String message) override;
    virtual void view_request_accept_dialog(u64 view_id) override;
    virtual void view_request_dismiss_dialog(u64 view_id) override;
    virtual void app_display_error_dialog(String message) override;
    virtual void app_display_openssl_mismatch(String curl_version, String linked_version) override;
    virtual void view_request_before_unload(u64 view_id, u64 answer_id, String source) override;
    virtual void view_request_external_url_confirmation(u64 view_id, u64 answer_id, URL::URL url, URL::Origin initiator_origin, String application_name) override;
    virtual void view_http_authentication_succeeded(u64, String, String) override;
    virtual void view_http_authentication(u64 view_id, u64 challenge_id, String origin, bool retry) override;
    virtual void view_request_authentication(u64 view_id, u64 request_id, URL::URL url, bool navigates_top_level_traversable) override;
    virtual void view_cancel_authentication_request(u64 view_id, u64 request_id) override;
    virtual void view_request_permission(u64 view_id, u64 answer_id, WebView::PermissionPromptRequest request) override;
    virtual void view_cancel_permission_prompt(u64 view_id, WebView::PermissionPromptRequest request) override;
    virtual void view_request_color_picker(u64 view_id, Color current_color) override;
    virtual void view_request_date_picker(u64 view_id, Utf16String input_type, Utf16String value, Utf16String minimum, Utf16String maximum) override;
    virtual void view_request_paste_confirmation(u64 view_id, u64 answer_id) override;
    virtual void view_cancel_paste_confirmation(u64 view_id) override;
    virtual void view_request_pin(u64 view, u64 id, WebView::PinPromptReason reason, String site) override;
    virtual void view_request_passkey_choice(u64 view, u64 id, WebView::PasskeyChoiceKind kind, String site, Vector<Utf16String> options) override;
    virtual void view_request_security_key_prompt(u64 view, u64 id, WebView::SecurityKeyPromptKind kind, String site, ByteBuffer code) override;
    virtual void view_update_phone_prompt(u64 view, WebView::PhonePromptState state) override;
    virtual void view_dismiss_passkey_prompt(u64 view) override;
    virtual void view_show_passkey_message(u64 view, WebView::PasskeyMessage reason, String site) override;
    virtual void download_added(Hub::DownloadState download) override;
    virtual void download_updated(Hub::DownloadState download) override;
    virtual void download_removed(u64 id, WebView::IsPrivate is_private) override;
    virtual void app_display_download_confirmation_dialog(String download_name, ByteString path) override;
    virtual void video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms) override;
    virtual void settings_changed(ByteString settings_json, u64 last_applied_change_id) override;
    virtual void request_finished(u64 request_id, bool had_network_error, Optional<u32> response_code, Vector<HTTP::Header> response_headers, ByteString body) override;
    virtual void view_visited_page(u64 view_id, URL::URL url, Optional<String> title, WebView::HistoryVisitTransition transition) override;
    virtual void view_visited_page_title_change(u64 view_id, URL::URL url, String title) override;
    virtual void app_did_clear_history_since(UnixDateTime since) override;
    virtual void extension_bookmarks_read(u64 request_id) override;
    virtual void extension_history_search(WebView::ExtensionHistorySearch search) override;
    virtual void web_ui_opened(u64 web_ui_id, String host, WebView::IsPrivate is_private) override;
    virtual void web_ui_message(u64 web_ui_id, String name, JsonValue data) override;
    virtual void web_ui_closed(u64 web_ui_id) override;
    virtual void app_ask_user_for_download_path(u64 id, ByteString file, Optional<ByteString> directory) override;
    virtual void view_request_file_picker(u64 id, Web::HTML::FileFilter filter, Web::HTML::AllowMultipleFiles multiple) override;
    virtual void view_request_context_menu(u64 view_id, WebView::ContextMenuRequest request) override;
    virtual void view_did_make_link_to_highlight(u64 view_id, Optional<URL::URL> url) override;
    virtual void view_request_select_dropdown(u64 view_id, u64 id, Gfx::IntRect rect, float font_size, Vector<Web::HTML::SelectItem> items) override;
    virtual void view_close_select_dropdown(u64 view_id) override;
    virtual void view_favicon_change(u64 id, Optional<Gfx::ShareableBitmap> icon, Optional<URL::URL> icon_url, Vector<URL::URL> redirects) override;
    virtual void view_state_changed(u64 id, Hub::ViewState state) override;
    virtual void view_tab_indicator_change(u64, WebView::TabIndicator, bool) override;
    virtual void derpbird_shell_request(u64 id, u64 request_id, JsonValue data) override;
    virtual void derpbird_ui_request(u64 request_id, u64 id, String operation, JsonValue payload) override;
    virtual void derpbird_ui_event(u64 id, String name, JsonValue data) override;
    virtual void view_selected_text(u64, u64, Optional<ByteString>) override;
    virtual void view_find_in_page(u64 id, size_t index, Optional<size_t> count) override;
    virtual void app_read_clipboard_item(u64 id) override;
    virtual void view_install_backing_stores(u64 view_id, u64 page_id, Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores) override;
    virtual void view_add_backing_stores(u64 view_id, Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores) override;
    virtual void view_retire_backing_stores(u64 view_id, Vector<i32> bitmap_ids) override;
    virtual void view_present_backing_store(u64 view_id, u64 page_id, i32 bitmap_id, Gfx::IntSize size, double device_pixel_ratio) override;
    virtual void view_accept_presented_backing_store(u64 view_id, i32 bitmap_id, Gfx::IntRect damage_rect) override;
    virtual void view_keep_front_backing_store_as_backup(u64 view_id) override;
    virtual void view_clear_backup_backing_store(u64 view_id) override;
    virtual void view_clear_backing_stores(u64 view_id) override;
    virtual void view_did_present_frame_in_remote_layer(u64 view_id, Gfx::IntSize size, double device_pixel_ratio) override;
    virtual void app_set_clipboard_text(String text, WebView::Application::ClipboardType type) override;
    virtual void app_insert_clipboard_item(Web::Clipboard::SystemClipboardItem item) override;
    virtual void app_read_clipboard_text(u64 id, WebView::Application::ClipboardType type) override;
    virtual void notification_show(u64 id, u64 page_id, Optional<u64> replaces, Web::NotificationsAPI::NotificationData data, String attribution, Optional<Gfx::ShareableBitmap> icon) override { m_desktop.notification_show(move(id), move(page_id), move(replaces), move(data), move(attribution), move(icon)); }
    virtual void notification_close(u64 id) override { m_desktop.notification_close(move(id)); }
    virtual void geolocation_start() override { m_desktop.geolocation_start(); }
    virtual void geolocation_request_position(u64 id) override { m_desktop.geolocation_request_position(move(id)); }
    virtual void geolocation_cancel_position_request(u64 id) override { m_desktop.geolocation_cancel_position_request(move(id)); }
    virtual void geolocation_start_watching(u64 id) override { m_desktop.geolocation_start_watching(move(id)); }
    virtual void geolocation_stop_watching(u64 id) override { m_desktop.geolocation_stop_watching(move(id)); }
    virtual void external_url_resolve_handler(u64 request_id, URL::URL url) override { m_desktop.external_url_resolve_handler(move(request_id), move(url)); }
    virtual void external_url_launch(u64 handler_id, u64 request_id, URL::URL url) override { m_desktop.external_url_launch(move(handler_id), move(request_id), move(url)); }
    virtual void external_url_release_handler(u64 handler_id) override { m_desktop.external_url_release_handler(move(handler_id)); }
    virtual void gamepad_start(bool ignore_system) override { m_gamepads.gamepad_start(ignore_system); }
    virtual void gamepad_set_polling(bool polling) override { m_gamepads.gamepad_set_polling(polling); }
    virtual void gamepad_rumble(u32 handle, u16 low, u16 high, u32 ms) override { m_gamepads.gamepad_rumble(handle, low, high, ms); }
    virtual void gamepad_rumble_triggers(u32 handle, u16 left, u16 right, u32 ms) override { m_gamepads.gamepad_rumble_triggers(handle, left, right, ms); }
    RuneExtensions* extension_host(u64);
    virtual void extension_shortcuts_changed(Vector<String>, Vector<String>) override;
    virtual void extension_actions_changed(Vector<Hub::ExtensionAction>, bool) override;
    virtual void extension_sidebar_open(u64, u64, String) override;
    virtual void extension_sidebar_visibility(u64, bool) override;
    virtual void extension_sidebar_close(u64) override;
    virtual void extension_popup_open(u64, u64, String, Gfx::IntSize) override;
    virtual void extension_popup_resize(u64, Gfx::IntSize) override;
    virtual void extension_popup_show(u64) override;
    virtual void extension_popup_close(u64) override;
    virtual void extension_install_prompt(Hub::ExtensionInstallPrompt) override;
    virtual void extension_permission_prompt(Hub::ExtensionPermissionPrompt) override;
    virtual void extension_permission_prompt_close(u64) override;
    virtual void extension_notice(String, String) override;
    virtual void choose_extension_to_install() override;
    virtual void extension_sessions_request(u64, bool, Optional<u64>) override;
    virtual void window_request(WebView::WindowRequest) override;
    u64 m_next_window_key { 0 };
    // Hub view IDs start at 1. Keep session placeholders in a disjoint range
    // that remains exactly representable even by numeric automation clients.
    u64 m_next_deferred_tab_id { 1ull << 52 };
    virtual void translator_detect_language(u64 request_id, Web::TranslationLanguageSample sample) override { m_language.translator_detect_language(request_id, move(sample)); }
    virtual void translator_target_languages(u64 request_id, String source_language, Vector<String> candidates) override { m_language.translator_target_languages(request_id, move(source_language), move(candidates)); }
    virtual void translator_create_session(u64 session_id, String source_language, String target_language, bool prefer_higher_quality) override { m_language.translator_create_session(session_id, move(source_language), move(target_language), prefer_higher_quality); }
    virtual void translator_choose_session_model_again(u64 session_id, bool prefer_higher_quality) override { m_language.translator_choose_session_model_again(session_id, prefer_higher_quality); }
    virtual void translator_close_session(u64 session_id) override { m_language.translator_close_session(session_id); }
    virtual void translator_translate(u64 request_id, u64 session_id, Web::TranslationUnit unit) override { m_language.translator_translate(request_id, session_id, move(unit)); }
    virtual void translator_open_language_download_settings() override { m_language.translator_open_language_download_settings(); }
    virtual void spell_checker_close_document(i64 document_tag) override { m_language.spell_checker_close_document(document_tag); }
    virtual void spell_checker_check(u64 request_id, i64 document_tag, Utf16String text) override { m_language.spell_checker_check(request_id, document_tag, move(text)); }
    virtual void spell_checker_guesses(u64 request_id, i64 document_tag, Utf16String word) override { m_language.spell_checker_guesses(request_id, document_tag, move(word)); }
    virtual void spell_checker_ignore(i64 document_tag, Utf16String word) override { m_language.spell_checker_ignore(document_tag, move(word)); }
    virtual void spell_checker_learn(i64 document_tag, Utf16String word) override { m_language.spell_checker_learn(document_tag, move(word)); }
    virtual void spell_checker_suggest(u64 request_id, i64 document_tag, Utf16String text, u32 caret_offset) override { m_language.spell_checker_suggest(request_id, document_tag, move(text), caret_offset); }
    virtual void spell_checker_find_text_replacement(u64 request_id, i64 document_tag, Utf16String text) override { m_language.spell_checker_find_text_replacement(request_id, document_tag, move(text)); }
    ErrorOr<u64> restore_extension_tab(SessionWindowId);
    RuneSystemIntegration m_system { *this };
    virtual void default_browser_make_default() override { m_system.default_browser_make_default(); }
    virtual void media_session_update(Optional<Web::MediaSession::MediaSessionState> state) override { m_system.media_session_update(move(state)); }
    RuneLanguage m_language { *this };
    RuneGamepads m_gamepads { *this };
    RuneDesktop m_desktop { *this };
    void refresh_notices();
    virtual void app_did_enable_devtools(u16) override;
    virtual void app_did_disable_devtools() override;
    virtual void app_gpu_painting_changed(bool) override;
    bool m_cpu_notice_dismissed { false };
    bool m_disabling_devtools { false };
    bool m_can_launch_client { !FileSystem::exists("/.flatpak-info"sv) };
    Hub::InitialState m_state {};
    RuneServices::Downloads m_downloads;
    ByteString m_theme_path;
    u64 m_request_id { 0 };
    u64 m_settings_change_id { 0 };
    HashMap<u64, Pending> m_pending;
    virtual void view_request_website_issue_report(u64) override;
    virtual void view_page_dumps(u64, u64, Optional<String>) override;
    virtual void platform_features_description(u64, ByteString) override;
    // Keep report request IDs disjoint from the autocomplete request sequence.
    u64 m_next_report_id { 1ull << 63 };
    HashMap<u64, Function<void(WebView::ReportSubmission::PostResponse)>> m_report_requests;
    RuneSession m_session { *this };
    RuneAutomation m_automation;
    struct ScriptTab {
        u64 source;
        u64 target;
    };

    HashMap<String, ScriptTab> m_script_tabs;
    virtual void view_accessibility_tree_received(u64 id, u64 sequence, WebView::EncodedAccessibilityTree tree) override { m_accessibility.receive(id, sequence, tree); }
    virtual void view_accessibility_tree_changed(u64 id, u64 base, u64 sequence, WebView::EncodedAccessibilityTreeDelta delta) override { m_accessibility.change(id, base, sequence, delta); }
    virtual void view_accessibility_focus_changed(u64 id, i64 node) override { m_accessibility.focus(id, node); }
    RuneAccessibility m_accessibility { *this };
    RuneScreenSharing m_sharing;
    RuneSources m_sources;
    OwnPtr<DerpBirdCredentialManager> m_credentials;
    RuneBrowser* m_active { nullptr };
    RuneExtensionCatalog m_extensions;
    // Hub owns one private session for all windows in this profile.
    virtual void private_host_settings_forgotten() override;
    void refresh_private_settings(RuneBrowser* source);
    HashMap<String, bool> m_private_force_dark_per_host;
    Vector<NonnullOwnPtr<RuneBrowser>> m_windows;
    HashMap<u64, NonnullOwnPtr<RunePip>> m_pips;
};

class RuneBrowser final
    : public HubServerEndpoint::Proxy
    , public Weakable<RuneBrowser> {
    friend class RuneApplication;

public:
    AK_ALLOC_WITH_KMALLOC;
    RuneBrowser(RuneApplication& app, NonnullOwnPtr<RuneWindow> window, String agent_id)
        : HubServerEndpoint::Proxy(app, {})
        , m_app(app)
        , m_owned_window(move(window))
        , m_window(*m_owned_window)
        , m_agent_id(move(agent_id))
    {
    }

    ~RuneBrowser()
    {
        m_closing = true;
        if (m_app.is_open()) {
            for (auto const& [token, req_id] : m_source_fetches) {
                (void)token;
                JsonObject cancel_payload;
                cancel_payload.set("requestId"sv, req_id);
                m_app.request(0, "request.cancel"_string, move(cancel_payload), {});
            }
        }
        m_source_fetches.clear();

        // Clear all callbacks before tearing down any subsystem so no
        // close/destroy path can re-enter RuneBrowser or touch m_ui.
        m_window.on_close = nullptr;
        m_window.on_display_lost = nullptr;
        m_window.on_focus = nullptr;
        m_window.on_suspended = nullptr;
        m_window.on_screens_changed = nullptr;
        m_window.on_configure = nullptr;
        m_input.on_key = nullptr;
        m_input.on_move = nullptr;
        m_input.on_button = nullptr;
        m_input.on_wheel = nullptr;
        m_input.on_leave = nullptr;
        m_input.on_focus = nullptr;
        m_input.on_drag_finished = nullptr;
        m_input.on_tab_drag = nullptr;
        m_input.drop_target = nullptr;
        m_input.on_drop = nullptr;
        m_ime.on_preedit = nullptr;
        m_ime.on_commit = nullptr;
        m_pointer_lock.on_lost = nullptr;
        m_pointer_lock.on_motion = nullptr;
        m_tools.on_request = nullptr;
        m_tools.on_layout_changed = nullptr;
        m_tools.on_focus_requested = nullptr;
        m_tools.on_page_focus_requested = nullptr;
        m_tools.on_closed = nullptr;
        m_tools.on_ime_change = nullptr;
        m_layer.on_frame = nullptr;
        m_timer->stop();
        m_timer->on_timeout = nullptr;
        m_hint_timer->stop();
        m_hint_timer->on_timeout = nullptr;
        m_capture.on_change = nullptr;
        m_capture.resolve_page = nullptr;
        m_preferences.on_change = nullptr;
        m_preferences.on_save_layout = nullptr;
        m_preferences.next_settings_change_id = nullptr;
        m_services.on_drag = nullptr;
        m_services.on_remove_thumbnail = nullptr;
        m_services.on_thumbnail = nullptr;
        m_services.on_change = nullptr;
        m_services.on_request = nullptr;
        m_services.on_push_json = nullptr;
        m_services.next_settings_change_id = nullptr;
        m_passkeys.answer_choice = nullptr;
        m_passkeys.cancel_touch = nullptr;
        m_passkeys.answer_pin = nullptr;
        m_passkeys.upload = nullptr;
        m_passkeys.remove_image = nullptr;
        m_passkeys.on_change = nullptr;
        m_proxy_editor.request = nullptr;
        m_proxy_editor.changed = nullptr;
        m_proxy_editor.applied = nullptr;
        m_passwords.on_accounts_changed = nullptr;
        m_passwords.on_sign_in = nullptr;
        m_passwords.on_push = nullptr;
        m_passwords.focused = nullptr;
        m_passwords.active_view = nullptr;
        m_passwords.clipboard_epoch = nullptr;
        m_passwords.copy = nullptr;
        m_passwords.request = nullptr;
        m_site_settings.next_settings_change_id = nullptr;
        m_site_settings.on_private_override_changed = nullptr;
        m_site_settings.on_change = nullptr;
        m_site_settings.on_open_url = nullptr;
        m_bookmarks.on_change = nullptr;
        m_extensions.on_change = nullptr;
        m_extensions.on_manage = nullptr;
        m_extensions.on_focus = nullptr;
        m_extensions.wire_page = nullptr;
        m_page_menus.on_change = nullptr;
        m_page_menus.on_copy = nullptr;
        m_page_menus.on_command = nullptr;
        m_crash_report.on_reload_tab = nullptr;
        m_crash_report.on_change = nullptr;
        m_website_report.capture = nullptr;
        m_website_report.on_change = nullptr;
        m_dialogs.on_change = nullptr;

        m_app.m_accessibility.remove_window(m_window_key);
        m_automation.remove_window(m_window_id);
        m_ime.close();
        m_input.close();
        m_tools.close();
        for (auto& tab : m_tabs)
            m_app.m_sharing.stop(tab->id);
        m_extensions.shutdown();
        m_tabs.clear();
        RunePage::forget_display(m_window.display());
        m_layer.detach();
        if (m_ui) {
            derpbird_ui_destroy(m_ui);
            m_ui = nullptr;
        }
        if (m_root_viewport) {
            wp_viewport_destroy(m_root_viewport);
            m_root_viewport = nullptr;
        }
        if (m_background) {
            wl_buffer_destroy(m_background);
            m_background = nullptr;
        }
    }

    ErrorOr<void> start(Hub::InitialState state, ByteString const& theme_path, Optional<RestoredSessionWindow> plan, bool receiving_tabs)
    {
        m_window.on_close = [this] { begin_close(); };
        // A compositor restart disconnects every window. Finish the session
        // cleanly so a new launch cannot be handed to an invisible browser
        // or trip crash-loop protection.
        m_window.on_display_lost = [this] { m_app.handle_display_lost(); };
        m_window.on_focus = [this](bool focused) {
            m_redraw_wait_start = 0;
            report_window();
            if (focused) {
                m_app.m_active = this;
                m_app.m_system.refresh();
                if (m_session_id.has_value())
                    m_session.window_activated(*m_session_id);
            }
            if (!focused) {
                m_passwords.dismiss_suggestions();
                m_extensions.dismiss();
                m_extensions.focus(0);
                clear_hints();
                release_pointer();
            }
            m_tools.set_window_focused(focused);
            if (m_view)
                async_view_set_has_system_focus(m_view, focused && m_page_focus);
            update_accessibility();
            update_ime();
        };
        m_window.on_suspended = [this](bool suspended) {
            // A tiled but unfocused window can still be visible. Only the
            // compositor knows when all its surfaces have stopped repainting.
            m_redraw_wait_start = 0;
            for (auto& tab : m_tabs) {
                if (tab->has_view() && tab->page->is_visible())
                    async_view_set_system_visibility_state(tab->id, suspended ? Web::HTML::VisibilityState::Hidden : Web::HTML::VisibilityState::Visible);
            }
            m_extensions.window_suspension_changed(suspended);
            if (suspended) {
                m_timer->stop();
                m_animating_on_frame = false;
                return;
            }
            if (m_refresh_pending_while_suspended) {
                flush_scheduled_refresh();
            } else {
                if (m_ui && m_info.next_timer_ms >= 0)
                    derpbird_ui_tick(m_ui);
                update();
            }
        };
        m_window.on_screens_changed = [this] {
            auto display_id = m_window.display_id();
            for (auto& tab : m_tabs)
                tab->page->set_display_id(display_id);
            if (auto* sidebar = m_extensions.sidebar())
                sidebar->page->set_display_id(display_id);
            if (auto* popup = m_extensions.popup())
                popup->page->set_display_id(display_id);
            auto screens = m_window.screens();
            if (screens.is_empty())
                return;
            auto rects = screen_rects(screens);
            for (auto& tab : m_tabs) {
                if (!tab->has_view())
                    continue;
                async_view_set_screen_rects(tab->id, rects);
                async_view_set_display_metadata(tab->id, display_id, screens.first().refresh_rate, {});
            }
        };
        m_window.on_configure = [this](int width, int height, float scale) {
            if (!m_ui)
                return;
            if (m_session_id.has_value())
                m_session.window_geometry_changed(*m_session_id, { 0, 0, width, height, m_window.is_maximized() }, m_window.is_fullscreen());
            report_window();
            wp_viewport_set_destination(m_root_viewport, width, height);
            m_layer.place(0, 0, width, height);
            derpbird_ui_resize(m_ui, width, height, scale);
            m_in_configure = true;
            m_configure_needs_parent_commit = false;
            ScopeGuard leave_configure = [this] { m_in_configure = false; };
            if (m_fullscreen != m_window.is_fullscreen()) {
                m_fullscreen = m_window.is_fullscreen();
                if (m_fullscreen_view) {
                    if (m_fullscreen)
                        async_view_set_is_fullscreen(m_fullscreen_view, Web::ViewportIsFullscreen::Yes);
                    else
                        leave_fullscreen();
                }
                refresh();
            } else {
                update();
            }
            wl_surface_commit(m_window.surface());
            if (exchange(m_configure_needs_parent_commit, false)) {
                for (auto& tab : m_tabs)
                    tab->page->parent_committed();
                if (auto* sidebar = m_extensions.sidebar())
                    sidebar->page->parent_committed();
                if (auto* popup = m_extensions.popup())
                    popup->page->parent_committed();
            }
            m_window.flush();
        };
        m_hint_timer->set_single_shot(true);
        m_hint_timer->on_timeout = [this] {
            if (m_validation)
                return clear_hints();
            if (m_hint_view != m_hovered_view || !m_hovered_view || m_tip.is_empty())
                return;
            m_tip_visible = true;
            m_hint_anchor = { (int)m_input.pointer_x(), (int)m_input.pointer_y() };
            schedule_refresh();
        };
        m_layer.on_frame = [this] {
            if (m_redraw_wait_start) {
                RuneLatency::record(m_window_key, m_view, "wayland_redraw_wait", m_redraw_wait_start, RuneLatency::now());
                m_redraw_wait_start = 0;
            }
            if (m_window.is_suspended()) {
                m_animating_on_frame = false;
                return;
            }
            if (exchange(m_animating_on_frame, false) && m_ui)
                derpbird_ui_tick(m_ui);
            update();
        };
        m_timer->set_single_shot(true);
        m_timer->on_timeout = [this] {
            if (m_window.is_suspended() || !m_ui)
                return;
            derpbird_ui_tick(m_ui);
            update();
        };

        // Let the compositor scale a single opaque pixel behind both GPU layers.
        auto registry = WaylandRegistry::create(m_window.display());
        if (!registry)
            return Error::from_string_literal("Cannot discover Wayland globals");
        // Named windows keep their routing app_id. Installed web apps use
        // their own desktop icons instead of the browser's.
        if (state.new_window != WebView::NewWindow::App)
            m_window.set_icon_name(*registry, "derpbird");
        auto* shm = registry->bind<wl_shm>(wl_shm_interface, 1);
        ScopeGuard destroy_shm = [&] {
            if (shm)
                wl_shm_destroy(shm);
        };
        auto* viewporter = registry->bind<wp_viewporter>(wp_viewporter_interface, 1);
        ScopeGuard destroy_viewporter = [&] {
            if (viewporter)
                wp_viewporter_destroy(viewporter);
        };
        if (!shm || !viewporter)
            return Error::from_string_literal("Wayland shm and viewporter required");
        auto pixel = TRY(Core::AnonymousBuffer::create_with_size(4));
        *pixel.data<u32>() = 0xff202124;
        auto* pool = wl_shm_create_pool(shm, pixel.fd(), 4);
        if (!pool)
            return Error::from_string_literal("Cannot create Wayland shm pool");
        m_background = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        if (!m_background)
            return Error::from_string_literal("Cannot create Wayland background buffer");
        WaylandRegistry::move_to_default_queue(m_background);
        m_root_viewport = wp_viewporter_get_viewport(viewporter, m_window.surface());
        if (!m_root_viewport)
            return Error::from_string_literal("Cannot create Wayland viewport");
        WaylandRegistry::move_to_default_queue(m_root_viewport);

        TRY(m_window.wait_for_configure());
        m_ui = derpbird_ui_create(0, m_window.width(), m_window.height(), m_window.scale());
        if (!m_ui || !m_layer.attach(m_ui, m_window.display(), m_window.compositor(), m_window.surface()))
            return Error::from_string_literal("Cannot create Rune surface");
        m_window.schedule_dispatch_pending();
        wl_surface_attach(m_window.surface(), m_background, 0, 0);
        wl_surface_damage(m_window.surface(), 0, 0, INT_MAX, INT_MAX);
        TRY(connect_input());
        m_window.on_configure(m_window.width(), m_window.height(), m_window.scale());

        m_theme = TRY(Gfx::load_system_theme(theme_path));
        m_private = state.new_window == WebView::NewWindow::Private;
        if (state.new_window == WebView::NewWindow::App) {
            if (state.urls.size() != 1)
                return Error::from_string_literal("Expected one application URL");
            m_app_scope = URL::Parser::basic_parse("."sv, state.urls.first());
            if (!m_app_scope.has_value())
                return Error::from_string_literal("Invalid application scope");
            // Keep the existing desktop grouping ID for installed web apps.
            auto url = state.urls.first().serialize();
            u8 digest[SHA256_DIGEST_LENGTH];
            SHA256(url.bytes().data(), url.bytes().size(), digest);
            m_window.set_app_id(TRY(String::formatted("org.derpbird.App.{}", encode_hex(ReadonlyBytes { digest, 16 }))));
        }
        m_profile = String::from_utf8_with_replacement_character(state.data_directory);
        m_preferences.next_settings_change_id = [this] { return ++m_settings_change_id; };
        m_services.next_settings_change_id = [this] { return ++m_settings_change_id; };
        m_preferences.start(state, m_private);
        m_preferences.on_change = [this] {
            m_tools.set_dark(m_preferences.is_dark());
            refresh();
        };
        m_preferences.on_save_layout = [this](Optional<String> json) {
            if (m_session_id.has_value())
                (void)m_session.set_window_layout_overrides(*m_session_id, move(json));
        };
        m_tools.set_dark(m_preferences.is_dark());
        add_workspace("Default"_string, "research"_string, "sage"_string);
        connect_tools();
        m_services.on_drag = [this](ByteString const& path) {
            if (m_ui_button && m_input.start_file_drag(path))
                m_dragging_download = true;
        };
        m_input.on_drag_finished = [this] {
            m_dragged_tab = 0;
            if (!m_dragging_download)
                return;
            m_dragging_download = false;
            // The compositor takes the pointer grab and may consume button-up.
            if (m_ui_button) {
                m_ui_button = false;
                derpbird_ui_pointer_button(m_ui, -1, -1, 0, false, 0);
                update();
            }
        };
        m_services.on_remove_thumbnail = [this](StringView key) { derpbird_ui_remove_image(m_ui, fnv1a_64(key)); };
        m_services.on_thumbnail = [this](StringView key, Gfx::Bitmap const& bitmap) { return upload_image(m_ui, key, bitmap); };
        m_passkeys.answer_choice = [this](u64 view, u64 id, Optional<u32> choice) { async_view_answer_passkey_choice(view, id, choice); };
        m_passkeys.cancel_touch = [this](u64 view, u64 id) { async_view_answer(view, id, false); };
        m_passkeys.answer_pin = [this](u64 view, u64 id, Optional<String> value) { async_view_answer_pin(view, id, move(value)); };
        m_passkeys.upload = [this](u64 key, u32 width, ReadonlyBytes rgba) {
            return derpbird_ui_set_image(m_ui, key, width, width, rgba.data(), rgba.size()) == 0;
        };
        m_passkeys.remove_image = [this](u64 key) { derpbird_ui_remove_image(m_ui, key); };
        m_passkeys.on_change = [this] { refresh(); };
        m_services.on_change = [this] { refresh(); };
        m_services.on_request = [this](u64 id, String method, JsonValue payload, Completion done) {
            request(id, move(method), move(payload), move(done));
        };
        m_services.on_push_json = [this](u32 channel, String const& data) {
            derpbird_ui_push_json(m_ui, channel, data.bytes().data(), data.bytes().size());
            update();
        };
        m_proxy_editor.request = [this](String method, JsonValue data, Completion done) {
            request(0, move(method), move(data), move(done));
        };
        m_proxy_editor.changed = [this] { refresh(); };
        m_proxy_editor.applied = [this] {
            for (auto& window : m_app.m_windows)
                window->m_services.proxy_settings_applied();
        };
        m_passwords.on_accounts_changed = [this] { refresh(); };
        m_passwords.on_sign_in = [this](String const& id, String const& value) {
            m_dialogs.sign_in(m_view, id, value);
        };
        m_passwords.on_push = [this](u32 channel, String const& data) { m_services.on_push_json(channel, data); };
        m_passwords.focused = [this] { return !m_closing && m_window.is_focused(); };
        m_passwords.active_view = [this] { return m_view; };
        m_passwords.clipboard_epoch = [this] { return m_input.clipboard_epoch(); };
        m_passwords.copy = [this](String const& text, u64 epoch) { return m_input.copy_password(text, epoch); };
        m_passwords.request = [this](String name, JsonValue payload, Completion done) {
            request(m_view, move(name), move(payload), move(done));
        };
        m_site_settings.set_is_private(m_private);
        m_site_settings.next_settings_change_id = [this] { return ++m_settings_change_id; };
        m_site_settings.on_private_override_changed = [this] { m_app.refresh_private_settings(this); };
        m_site_settings.on_change = [this] { refresh(); };
        m_site_settings.on_open_url = [this](String target) {
            if (auto url = URL::Parser::basic_parse(target); url.has_value())
                (void)new_tab(url.release_value(), true);
        };
        m_site_settings.settings_changed(state.settings_json);
        m_services.start(state, m_private);
        m_bookmarks.on_change = [this] { refresh(); };
        m_bookmarks.start(state, m_private);
        m_capture.on_change = [this] { refresh(); };
        m_capture.resolve_page = [this](u64 id) -> Optional<RunePageCapture::PageTarget> {
            auto* tab = find_tab(id);
            if (!tab || id != m_view || !tab->page->is_visible())
                return {};
            return RunePageCapture::PageTarget { tab->page->rect(), m_window.scale(), tab->page->is_opaque(), tab->page.ptr(), m_window.display() };
        };
        m_page_menus.set_is_private(m_private);
        m_page_menus.set_supports_private_windows(true);
        m_page_menus.set_search_engine(m_bookmarks.settings().search_engine_settings().engine);
        m_extensions.on_change = [this] { refresh(); };
        m_extensions.on_manage = [this] { (void)open_browser_page("extensions"sv); };
        m_extensions.on_focus = [this](bool focused) {
            if (focused)
                m_tools.set_focused(false);
            focus_page(!focused && !m_dialog_open);
            if (focused)
                derpbird_ui_focus_changed(m_ui, false);
        };
        m_extensions.wire_page = [this](auto const& page) {
            page->set_display_id(m_window.display_id());
            page->on_frame_presented = [this] { m_window.note_page_frame(); };
            page->on_needs_parent_commit = [this, ptr = page.ptr()] {
                ptr->place_below(m_layer.surface());
                if (m_in_configure) {
                    m_configure_needs_parent_commit = true;
                    return;
                }
                wl_surface_commit(m_window.surface());
                ptr->parent_committed();
                m_window.flush();
            };
        };
        m_page_menus.on_change = [this] { refresh(); };
        m_page_menus.on_copy = [this](String text) { m_input.copy(text); };
        m_page_menus.on_command = [this](JsonObject const& action) { (void)command(action); };
        m_crash_report.on_reload_tab = [this](u64 id) { async_view_reload(id, WebView::BypassCache::No); };
        m_crash_report.on_change = [this] { refresh(); };
        m_website_report.capture = [this](u64 view) { return m_capture.read_frame(view); };
        m_website_report.on_change = [this] { refresh(); };
        m_dialogs.on_change = [this] { refresh(); };
        TRY(restore_session(state, move(plan)));
        if (!m_view || !state.urls.is_empty()) {
            bool first = true;
            for (auto& url : state.urls) {
                TRY(new_tab(move(url), first));
                first = false;
            }
        }
        if (!m_view && !receiving_tabs)
            TRY(new_tab({}, true));
        m_reporting = true;
        if (!receiving_tabs)
            report_window();
        enable_automation();
        return {};
    }

private:
    struct Tab {
        AK_ALLOC_WITH_KMALLOC;
        u64 id;
        NonnullOwnPtr<RunePage> page;
        String workspace;
        JsonObject info;
        JsonObject find;
        u64 selection_request { 0 };
        u64 pending_find_escape { 0 };
        u64 parent { 0 };
        bool pinned { false };
        u32 cursor { 0 };
        URL::URL url {};
        WebView::ViewImplementation::InputMethodState ime {};
        JsonObject browser_state {};
        u64 opener { 0 };
        u64 script_parent { 0 };
        bool activated_on_open { false };
        Optional<WakeLock::DisplaySleepInhibitor> display_inhibitor {};
        u64 drop_target { 0 };
        HashMap<u64, Vector<URL::URL>> pending_drops {};
        Optional<u64> discarded_state {};
        bool pending_restore { false };
        bool toggle_mute_on_restore { false };
        bool restoring_document { false };
        bool close_requested { false };
        RefPtr<Gfx::Bitmap const> drag_icon {};

        bool has_view() const { return !pending_restore && !discarded_state.has_value(); }
    };

    Tab* find_tab(u64 id)
    {
        for (auto& tab : m_tabs) {
            if (tab->id == id)
                return tab.ptr();
        }
        return nullptr;
    }

    JsonObject* workspace_by_id(String const& id)
    {
        for (auto& item : m_workspaces.values()) {
            if (item.as_object().get_string("id"sv) == id)
                return &item.as_object();
        }
        return nullptr;
    }

    ErrorOr<void> workspace_command(JsonObject const& data, StringView type, Tab& tab)
    {
        auto id = data.get_string("id"sv).value_or(String {});
        auto* workspace = workspace_by_id(id);
        if (!workspace && type != "workspace.create"sv)
            return Error::from_string_literal("Unknown workspace");
        if (type == "workspace.switch"sv) {
            if (auto* recent = find_tab(m_recent.get(id).value_or(0)); recent && recent->workspace == id) {
                activate(*recent);
                return {};
            }
            for (auto& target : m_tabs) {
                if (target->workspace == id) {
                    activate(*target);
                    return {};
                }
            }
            m_workspace = id;
            (void)TRY(new_tab({}, true));
            return {};
        }
        if (type == "workspace.move-tab"sv) {
            if (tab.workspace == id)
                return {};
            if (tab.id == m_view) {
                auto other = m_tabs.find_first_index_if([&](auto& t) { return t->id != tab.id && t->workspace == m_workspace; });
                if (other.has_value())
                    activate(*m_tabs[*other]);
                else
                    (void)TRY(new_tab({}, true));
            }
            unsplit(tab.id);
            tab.parent = 0;
            TRY(m_session.set_tab_tree_parent_view(tab.id, {}));
            for (auto& child : m_tabs) {
                if (child->parent == tab.id) {
                    child->parent = 0;
                    TRY(m_session.set_tab_tree_parent_view(child->id, {}));
                }
            }
            tab.workspace = id;
            if (auto sid = m_session.session_tab_id_for_view(tab.id); sid.has_value())
                m_preferences.save_tab_workspace(*sid, id);
            refresh();
            return {};
        }
        auto name = data.get_string("name"sv).value_or(String {});
        auto icon = data.get_string("icon"sv).value_or(String {});
        auto color = data.get_string("color"sv).value_or(String {});
        auto title = TRY(String::from_utf8(name.bytes_as_string_view().trim_whitespace()));
        if (title.is_empty() || title.code_points().length() > 32 || !RunePreferences::is_valid_workspace_icon(icon) || !RunePreferences::is_valid_workspace_color(color))
            return Error::from_string_literal("Invalid workspace");
        if (type == "workspace.create"sv) {
            if (m_workspaces.size() >= 64)
                return Error::from_string_literal("Workspace limit reached");
            add_workspace(move(title), move(icon), move(color), AK::generate_random_uuid());
            (void)TRY(new_tab({}, true));
        } else if (type == "workspace.update"sv) {
            workspace->set("name"sv, move(title));
            workspace->set("icon"sv, move(icon));
            workspace->set("color"sv, move(color));
        } else {
            return Error::from_string_literal("Invalid workspace operation");
        }
        if (m_session_id.has_value())
            m_preferences.save_workspaces(*m_session_id, m_workspaces);
        refresh();
        return {};
    }

    void add_workspace(String name, String icon, String color, String id = "default"_string)
    {
        JsonObject item;
        m_workspace = move(id);
        item.set("id"sv, m_workspace);
        item.set("name"sv, move(name));
        item.set("color"sv, move(color));
        item.set("icon"sv, move(icon));
        m_workspaces.must_append(move(item));
    }

    WebView::IsPrivate privacy() const { return m_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No; }

    ErrorOr<void> restore_session(Hub::InitialState const& state, Optional<RestoredSessionWindow> plan)
    {
        bool app = state.new_window == WebView::NewWindow::App;
        RuneSession::WindowRegistration registration;
        registration.is_private = privacy();
        registration.is_app = app;
        registration.agent_id = m_agent_id;
        if (plan.has_value())
            registration.restored_window_id = plan->window_id;
        m_session_id = TRY(m_session.register_window(registration));
        if (!m_session_id.has_value())
            return {};
        update_app_id();
        m_preferences.schedule_session_cleanup(m_session);
        m_preferences.restore_layout(m_session.window_layout_overrides(*m_session_id));
        auto spaces = m_preferences.load_workspaces(*m_session_id);
        if (!spaces.is_empty()) {
            m_workspaces = {};
            for (auto& entry : spaces)
                add_workspace(move(entry.name), move(entry.icon), move(entry.color), move(entry.id));
            m_workspace = m_workspaces.at(0).as_object().get_string("id"sv).value();
        }
        if (plan.has_value()) {
            for (auto const& tab : plan->tabs)
                TRY(new_tab(tab.url, false, 0, &tab));
            for (auto& tab : m_tabs) {
                if (auto parent = TRY(m_session.tab_tree_parent_view(tab->id)); parent.has_value() && find_tab(*parent))
                    tab->parent = *parent;
            }
            restore_splits();
            if (!m_tabs.is_empty())
                activate(*m_tabs[clamp<i64>(plan->active_tab_index, 0, m_tabs.size() - 1)]);
        }
        m_session.window_activated(*m_session_id);
        return {};
    }

    void report_window(Optional<u64> moved = {})
    {
        if (!m_reporting)
            return;
        WebView::WindowReport report;
        report.window_key = m_window_key;
        report.is_private = m_private;
        report.is_popup = m_popup;
        report.is_closing = m_closing;
        report.is_focused = m_window.is_focused();
        report.bounds = { 0, 0, m_window.width(), m_window.height() };
        if (m_window.is_fullscreen())
            report.state = WebView::WindowState::Fullscreen;
        else if (m_window.is_maximized())
            report.state = WebView::WindowState::Maximized;
        if (moved.has_value()) {
            if (auto* tab = find_tab(*moved); tab && tab->has_view())
                report.moved_view_id = moved;
        }
        for (auto& tab : m_tabs) {
            if (report.view_ids.size() == WebView::WindowReport::max_view_count)
                break;
            if (tab->id == m_view)
                report.current_index = static_cast<u32>(report.view_ids.size());
            report.view_ids.append(tab->has_view() ? Optional<u64> { tab->id } : Optional<u64> {});
        }
        async_window_did_report(report);
        if (m_closing)
            m_reporting = false;
    }

    void save_order(Optional<u64> moved = {})
    {
        report_window(moved);
        if (!m_session_id.has_value())
            return;
        Vector<u64> ids;
        for (auto& tab : m_tabs)
            ids.append(tab->id);
        m_session.tab_order_changed(*m_session_id, ids);
    }

    ErrorOr<void> reopen()
    {
        auto unit = TRY(m_session.take_most_recently_closed(privacy()));
        if (!unit.has_value())
            return {};
        for (auto& tab : unit->tabs) {
            auto id = TRY(new_tab(tab.active_url, true, 0, nullptr, RuneSession::make_reopened_tab(*unit, tab), {}, move(tab.history)));
            if (tab.pinned) {
                if (auto* owner = m_app.owner(id)) {
                    if (auto* created = owner->find_tab(id))
                        owner->pin(*created, true);
                } else if (auto* created = find_tab(id)) {
                    pin(*created, true);
                }
            }
        }
        return {};
    }

    void app_quit_for_signal() { m_session.app_quit_for_signal(); }

    void view_session_history_changed(u64 id, WebView::SessionHistorySnapshot history, URL::URL url)
    {
        if (auto* tab = find_tab(id); tab && !tab->has_view())
            return;
        m_session.view_session_history_changed(id, move(history), move(url));
    }

    Hub::NewViewRequest tab_request() const
    {
        Hub::NewViewRequest request {};
        request.is_private = m_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No;
        request.device_pixel_ratio = m_window.scale();
        request.display_id = m_window.display_id();
        auto screens = m_window.screens();
        request.maximum_frames_per_second = screens.is_empty() ? 60 : screens.first().refresh_rate;
        if (!screens.is_empty())
            request.screen_rects = screen_rects(screens);
        request.system_theme = m_theme;
        request.websites_prefer_dark = m_preferences.is_dark();
        request.is_tab = true;
        request.app_scope = m_app_scope;
        return request;
    }

    ErrorOr<u64> new_tab(Optional<URL::URL> url, bool foreground, u64 parent = 0,
        RestoredSessionTab const* restored = nullptr, Optional<SessionStore::ReopenedTab> reopened = {},
        Optional<Web::HTML::PreparedNavigationDescriptor> navigation = {}, Optional<WebView::SessionHistorySnapshot> history = {})
    {
        if (m_app_scope.has_value() && !m_tabs.is_empty()) {
            auto* target = m_app.tab_destination(this, privacy());
            if (!target)
                return Error::from_string_literal("Cannot open a browser window");
            return target->new_tab(move(url), foreground, 0, restored, move(reopened), move(navigation), move(history));
        }
        if (restored) {
            VERIFY(m_session_id.has_value());
            auto id = m_app.m_next_deferred_tab_id++;
            auto page = make<RunePage>(m_window.display(), m_window.surface(), 0, m_app);
            m_tabs.append(adopt_own(*new Tab { id, move(page), m_workspace, {}, {} }));
            auto& tab = *m_tabs.last();
            tab.pending_restore = true;
            tab.pinned = restored->pinned;
            m_session.bind_restored_tab(*m_session_id, restored->tab_id, id, RuneSession::ViewState::Deferred);
            if (auto workspace = m_preferences.load_tab_workspace(restored->tab_id); workspace.has_value() && workspace_by_id(*workspace))
                tab.workspace = *workspace;
            tab.url = restored->url;
            tab.info.set("id"sv, String::number(id));
            tab.info.set("private"sv, m_private);
            tab.info.set("muted"sv, false);
            tab.info.set("zoom"sv, 1.0);
            tab.info.set("url"sv, tab.url.serialize());
            tab.info.set("title"sv, m_bookmarks.history_title(tab.url).value_or(tab.url.serialize()));
            tab.info.set("blankNewTab"sv, tab.url == WebView::Settings::default_new_tab_page_url());
            tab.info.set("loading"sv, false);
            if (restored->pinned || foreground)
                TRY(ensure_loaded(tab));
            if (foreground)
                activate(tab);
            return tab.id;
        }
        auto view = create_view(tab_request());
        auto id = view.view_id();
        if (!id)
            return Error::from_string_literal("Hub failed to create view");
        adopt_tab(id, view.take_state(), foreground, parent, move(reopened), url);
        if (navigation.has_value())
            async_view_load_navigation(id, navigation.release_value());
        else if (!history.has_value() || !view_restore_session_history_from_snapshot(id, history.release_value(), true))
            async_view_load(id, url, Web::Bindings::NavigationHistoryBehavior::Auto);
        return id;
    }

    void wire_page(NonnullOwnPtr<RunePage> const& page)
    {
        page->set_display_id(m_window.display_id());
        page->on_frame_presented = [this, ptr = page.ptr()] {
            RuneLatency::page_frame(ptr->view_id());
            m_window.note_page_frame();
        };
        page->on_needs_parent_commit = [this, ptr = page.ptr()] {
            if (m_in_configure) {
                m_configure_needs_parent_commit = true;
                return;
            }
            wl_surface_commit(m_window.surface());
            ptr->parent_committed();
            m_window.flush();
        };
        page->on_surface_failed = [] { warnln("Cannot import DMA-BUF page"); };
    }

    ErrorOr<void> transfer_tab(Tab& root, String const& target_id, bool include_children = true, u64 anchor = 0, StringView placement = {})
    {
        if (target_id == m_window_id) {
            if (auto* other = find_tab(anchor))
                return move_group(root, *other, placement);
            return {};
        }
        Vector<u64> ids { root.id };
        for (auto& child : m_tabs) {
            if (include_children && child->parent == root.id && child->workspace == root.workspace)
                ids.append(child->id);
        }
        if (m_closing || m_close_request || (target_id.is_empty() && m_tabs.size() == ids.size()))
            return Error::from_string_literal("Cannot detach these tabs");
        for (auto id : ids) {
            if (m_tab_closures.contains(id) || m_pending_pickers.contains(id) || !m_dialogs.state(id).is_null())
                return Error::from_string_literal("Finish the pending dialog before moving this tab");
        }
        RuneBrowser* target = nullptr;
        if (target_id.is_empty()) {
            TRY(m_app.open({}, m_private, m_agent_id, {}, {}, false, true));
            target = m_app.m_windows.last().ptr();
        } else {
            for (auto& window : m_app.m_windows) {
                if (window->m_window_id == target_id)
                    target = window.ptr();
            }
        }
        if (!target || target->m_closing || target->m_close_request || target->m_private != m_private || target->m_agent_id != m_agent_id || target->m_session_id.has_value() != m_session_id.has_value())
            return Error::from_string_literal("Cannot move tabs to this window");

        if (!include_children)
            detach_tree(root);
        auto next = ids.contains_slow(m_view) ? close_successor(m_view) : 0;
        if (ids.contains_slow(m_view)) {
            release_pointer();
            if (m_fullscreen_view)
                leave_fullscreen();
            async_view_set_has_system_focus(m_view, false);
            async_view_set_current_tab_of_window(m_view, false);
            m_site_settings.close();
            m_view = 0;
        }
        if (root.parent) {
            (void)m_session.set_tab_tree_parent_view(root.id, {});
            root.parent = 0;
        }
        for (auto id : ids) {
            unsplit(id);
            m_crash_report.remove_view(id);
            m_website_report.dismiss(id);
            m_capture.remove_view(id);
            m_page_menus.remove_view(id);
            m_bookmarks.handle_view_closed(id);
            m_passkeys.erase(id, true);
            m_dialogs.remove_view(id);
            m_tools.handle_view_closed(id);
            if (m_hint_view == id)
                clear_hints(false);
            if (m_hovered_view == id)
                m_hovered_view = 0;
            auto tab_idx = index_of(id);
            if (!tab_idx.has_value())
                continue;
            auto item = m_tabs.take(*tab_idx);
            if (item->has_view()) {
                item->page->move_to(target->m_window.display(), target->m_window.surface());
                target->wire_page(item->page);
            }
            item->workspace = target->m_workspace;
            item->opener = item->parent;
            size_t ordinal = target->m_tabs.size();
            if (item->pinned) {
                ordinal = 0;
                while (ordinal < target->m_tabs.size() && target->m_tabs[ordinal]->pinned)
                    ++ordinal;
            }
            target->m_tabs.insert(ordinal, move(item));
            if (target->m_session_id.has_value()) {
                m_session.tab_moved(id, *target->m_session_id, ordinal);
                if (auto key = m_session.session_tab_id_for_view(id); key.has_value())
                    m_preferences.save_tab_workspace(*key, target->m_workspace);
                if (auto* moved_tab = target->find_tab(id); moved_tab && moved_tab->parent)
                    (void)m_session.set_tab_tree_parent_view(id, moved_tab->parent);
            }
            if (auto* moved_tab = target->find_tab(id); moved_tab && moved_tab->has_view()) {
                auto screens = target->m_window.screens();
                if (!screens.is_empty()) {
                    target->async_view_set_screen_rects(id, screen_rects(screens));
                    target->async_view_set_display_metadata(id, target->m_window.display_id(), screens.first().refresh_rate, {});
                } else if (auto display_id = target->m_window.display_id(); display_id.has_value()) {
                    target->async_view_set_display_metadata(id, display_id, 60.0, {});
                }
                target->view_state_changed(id, view_description(id));
            }
        }
        save_order();
        if (auto* other = target->find_tab(anchor))
            (void)target->move_group(root, *other, placement);
        target->save_order();
        if (m_tabs.is_empty())
            m_window.on_close();
        else if (!m_view)
            activate(find_tab(next) ? *find_tab(next) : *m_tabs.first());
        else
            refresh();
        target->activate(root);
        m_window.activate_window(target->m_window, m_input.seat(), m_input.serial());
        return {};
    }

    void adopt_tab(u64 id, Hub::ViewState state, bool foreground, u64 parent,
        Optional<SessionStore::ReopenedTab> reopened = {}, Optional<URL::URL> url = {})
    {
        auto page = make<RunePage>(m_window.display(), m_window.surface(), id, m_app);
        wire_page(page);
        async_view_set_presents_from_cpu_memory(id, false);
        m_tabs.append(adopt_own(*new Tab { id, move(page), m_workspace, {}, {} }));
        auto& created = *m_tabs.last();
        created.parent = parent;
        created.opener = parent;
        created.activated_on_open = foreground && parent != 0;
        if (auto* opener = find_tab(parent); opener && !opener->pinned && opener->workspace == created.workspace)
            insert_after_parent(created, *opener);
        else
            created.parent = 0;
        if (m_session_id.has_value()) {
            auto tab_idx = index_of(id).value_or(m_tabs.size() - 1);
            auto result = m_session.tab_opened(*m_session_id, id, url.value_or(state.displayed_url), tab_idx,
                foreground ? SessionStore::IsActive::Yes : SessionStore::IsActive::No, move(reopened));
            if (result.is_error())
                warnln("Could not save tab: {}", result.error());
            else {
                if (created.parent)
                    (void)m_session.set_tab_tree_parent_view(id, created.parent);
                m_preferences.save_tab_workspace(result.value(), created.workspace);
            }
        }
        if (foreground)
            activate(created);
        else {
            async_view_set_system_visibility_state(id, Web::HTML::VisibilityState::Hidden);
            report_window();
        }
        view_state_changed(id, move(state));
    }

    static WebView::ViewImplementation::ScreenRects screen_rects(Vector<RuneWindow::Screen> const& screens)
    {
        WebView::ViewImplementation::ScreenRects result;
        for (auto const& screen : screens) {
            auto const& rect = screen.pixels;
            Web::DevicePixelRect bounds(rect.x(), rect.y(), rect.width(), rect.height());
            result.rects.append(bounds);
            // wl_output does not publish reserved panel/workspace insets.
            result.available_rects.append(bounds);
        }
        return result;
    }

    Gfx::IntSize output_size() const
    {
        auto screens = m_window.screens();
        if (screens.is_empty())
            return { m_window.width(), m_window.height() };
        auto& screen = screens.first();
        return { screen.pixels.width() / screen.scale, screen.pixels.height() / screen.scale };
    }

    bool can_discard(Tab const& tab)
    {
        if (tab.info.get_bool("usingMicrophone"sv).value_or(false) || tab.info.get_bool("usingCamera"sv).value_or(false) || m_app.m_sharing.active(tab.id))
            return false;
        for (auto const& entry : m_script_tabs) {
            if (entry.value.source == tab.id || entry.value.target == tab.id)
                return false;
        }
        return tab.has_view() && tab.id != m_view && !tab.pinned && !tab.page->is_visible()
            && !m_closing && !m_close_request && !m_tab_closures.contains(tab.id)
            && !m_pending_pickers.contains(tab.id) && m_dialogs.state(tab.id).is_null()
            && m_session_id.has_value() && m_session.session_tab_id_for_view(tab.id).has_value()
            && !split_for(tab.id);
    }

    ErrorOr<void> unload(Tab& tab)
    {
        if (!can_discard(tab))
            return Error::from_string_literal("This tab must stay loaded");
        auto peers = view_unload_by_user_check(tab.id);
        if (!peers.has_value())
            return Error::from_string_literal("Tab is busy");
        // Hub unloads all top-level documents sharing a renderer together.
        for (auto id : *peers) {
            auto* window = m_app.owner(id);
            if (!window || !window->can_discard(*window->find_tab(id)))
                return Error::from_string_literal("Another tab still needs this process");
        }
        async_view_unload_by_user(tab.id);
        return {};
    }

    void discard(Tab& tab)
    {
        auto id = tab.id;
        // The tab may have become visible since Hub saved the page history.
        if (!can_discard(tab)) {
            async_view_decline_discard(id);
            return;
        }
        auto state = view_keep_state_for_discarding(id);
        if (!state.has_value())
            return;
        tab.discarded_state = state;
        tab.info.remove("context"sv);
        clear_indicators(tab.info);
        tab.ime = {};
        tab.display_inhibitor.clear();
        tab.pending_drops.clear();
        tab.page->view_clear_backup_backing_store();
        tab.page->view_clear_backing_stores();
        m_app.m_sharing.stop(id);
        m_page_menus.remove_view(id);
        m_bookmarks.handle_view_closed(id);
        m_passkeys.erase(id, true);
        m_dialogs.remove_view(id);
        m_tools.handle_view_closed(id);
        m_session.view_discarded(id);
        report_window();
        async_destroy_view(id);
        refresh();
    }

    Optional<WebView::SessionHistorySnapshot> tab_history(Tab const& tab)
    {
        if (tab.has_view())
            return m_session.capture_view_history_snapshot(tab.id);
        auto key = m_session.session_tab_id_for_view(tab.id);
        if (!key.has_value())
            return {};
        return m_session.load_tab_history(*key, privacy());
    }

    enum class RestoreAction { Current, Back, Forward, Navigate };

    ErrorOr<void> ensure_loaded(Tab& tab, RestoreAction action = RestoreAction::Current, Optional<URL::URL> destination = {})
    {
        if (tab.has_view())
            return {};
        auto old = tab.id;
        auto key = m_session.session_tab_id_for_view(old);
        if (!key.has_value() || !m_session_id.has_value())
            return Error::from_string_literal("Missing discarded tab history");
        auto history = tab_history(tab);
        if (history.has_value()) {
            auto& index = history->current_used_step_index;
            if (action == RestoreAction::Back && index > 0)
                --index;
            else if (action == RestoreAction::Forward && index + 1 < history->used_steps.size())
                ++index;
        }
        auto view = create_view(tab_request());
        auto id = view.view_id();
        if (!id)
            return Error::from_string_literal("Hub failed to restore tab");
        tab.id = id;
        tab.pending_restore = false;
        tab.page = make<RunePage>(m_window.display(), m_window.surface(), id, m_app);
        wire_page(tab.page);
        tab.info.set("id"sv, String::number(id));
        if (!tab.find.is_empty())
            tab.find.set("tabId"sv, String::number(id));
        for (auto& other : m_tabs) {
            if (other->parent == old)
                other->parent = id;
            if (other->opener == old)
                other->opener = id;
            if (other->script_parent == old)
                other->script_parent = id;
        }
        for (auto& recent : m_recent) {
            if (recent.value == old)
                recent.value = id;
        }
        for (auto& split : m_splits) {
            if (split.first == old)
                split.first = id;
            if (split.second == old)
                split.second = id;
        }
        async_view_set_presents_from_cpu_memory(id, false);
        async_view_set_system_visibility_state(id, Web::HTML::VisibilityState::Hidden);
        if (tab.pinned)
            async_view_set_pinned(id, true);
        if (tab.discarded_state.has_value())
            async_view_restore_state_of_discarded_tab(id, tab.discarded_state.release_value());
        if (exchange(tab.toggle_mute_on_restore, false))
            async_view_toggle_page_mute_state(id);
        m_session.unbind_view(old);
        m_session.bind_restored_tab(*m_session_id, *key, id);
        report_window();
        tab.restoring_document = true;
        tab.info.set("loading"sv, !tab.info.get_bool("blankNewTab"sv).value_or(false));
        if (action == RestoreAction::Navigate) {
            if (history.has_value())
                (void)view_restore_session_history_from_snapshot(id, history.release_value(), false);
            async_view_load(id, destination, Web::Bindings::NavigationHistoryBehavior::Auto);
            schedule_refresh();
            return {};
        }
        if (!history.has_value() || !view_restore_session_history_from_snapshot(id, history.release_value(), true))
            async_view_load(id, tab.url, Web::Bindings::NavigationHistoryBehavior::Auto);
        schedule_refresh();
        return {};
    }

    void request_tab_close(u64 id)
    {
        auto* tab = find_tab(id);
        // Keep the last page alive to host the download confirmation.
        if (tab && m_tabs.size() == 1 && closing_exits_application() && m_services.has_unresumable_downloads()) {
            m_app.request_quit();
            if (auto callback = m_tab_closures.take(id); callback.has_value())
                (*callback)(JsonValue {});
            return;
        }
        if (!tab)
            return;
        if (!tab->has_view())
            return view_close(id);
        // The hub tracks beforeunload for every frame. A busy renderer
        // must not hold the tab strip hostage while it finishes unloading.
        if (!view_needs_beforeunload_check(id)) {
            async_view_prepare_for_immediate_close(id);
            return view_close(id);
        }
        if (tab->close_requested)
            return view_close(id);
        tab->close_requested = true;
        async_view_request_close(id);
    }

    void activate(Tab& tab)
    {
        if (auto result = ensure_loaded(tab); result.is_error()) {
            warnln("Cannot restore tab: {}", result.error());
            return;
        }
        if (auto* split = split_for(tab.id); split && !m_fullscreen_view) {
            auto* other = find_tab(split->first == tab.id ? split->second : split->first);
            if (other && !other->has_view()) {
                if (auto result = ensure_loaded(*other); result.is_error())
                    warnln("Cannot restore split tab: {}", result.error());
            }
        }
        if (m_view == tab.id)
            return;
        m_extensions.dismiss(false);
        m_extensions.focus(0);
        clear_hints(false);
        release_pointer();
        if (m_fullscreen_view && m_fullscreen_view != tab.id)
            leave_fullscreen();
        if (auto* previous = find_tab(m_view)) {
            previous->selection_request = 0;
            previous->pending_find_escape = 0;
            previous->drop_target = 0;
            previous->pending_drops.clear();
            if (tab.opener != previous->id)
                previous->activated_on_open = false;
            async_view_set_has_system_focus(m_view, false);
            async_view_set_current_tab_of_window(m_view, false);
        }
        m_site_settings.close();
        m_passwords.dismiss_suggestions();
        m_passwords.reset_offer();
        m_website_report.dismiss(m_view);
        m_view = tab.id;
        tab.info.remove("attention"sv);
        m_capture.set_active_view(m_view);
        m_extensions.update_icons(m_ui, m_view, m_private);
        m_page_menus.set_active_view(m_view);
        m_session.active_tab_changed(m_view);
        m_workspace = tab.workspace;
        m_recent.set(m_workspace, m_view);
        async_view_set_current_tab_of_window(m_view, true);
        report_window();
        focus_page(true);
        async_view_set_has_system_focus(m_view, m_window.is_focused());
        if (m_tools.is_open())
            m_tools.open(m_view);
        refresh();
    }

    bool closing_exits_application() const
    {
        if (m_app.m_windows.size() == 1)
            return true;
        // Agent windows do not own a session. Closing the final user
        // window must preserve it for the next launch.
        if (!m_agent_id.is_empty())
            return false;
        for (auto const& window : m_app.m_windows) {
            if (window.ptr() != this && window->m_agent_id.is_empty())
                return false;
        }
        return true;
    }

    void begin_close()
    {
        if (!m_extension_close.has_value() && !m_tabs.is_empty() && closing_exits_application())
            return m_app.request_quit();
        if (m_app.m_quitting && !m_tabs.is_empty())
            return;
        if (m_close_request)
            return;
        for (auto& tab : m_tabs)
            m_closing_views.append(tab->id);
        check_next_tab();
    }

    void check_next_tab()
    {
        while (!m_closing_views.is_empty()) {
            auto id = m_closing_views.take_last();
            auto* tab = find_tab(id);
            if (!tab || !tab->has_view())
                continue;
            m_close_request = ++m_request_id;
            m_closing_view = id;
            async_view_request_close_preflight(id, m_close_request);
            return;
        }
        m_close_request = 0;
        m_closing_view = 0;
        if (!m_closing) {
            m_closing = true;
            report_window();
            if (auto request = exchange(m_extension_close, {}); request.has_value())
                async_window_request_done(*request, {}, {});
            m_app.schedule_close(*this);
        }
    }

    void view_close_preflight_finished(u64 id, u64 request_id, bool may_close)
    {
        if (request_id != m_close_request || id != m_closing_view)
            return;
        if (may_close)
            return check_next_tab();
        m_close_request = 0;
        m_closing_view = 0;
        m_closing_views.clear();
        if (auto request = exchange(m_extension_close, {}); request.has_value())
            async_window_request_done(*request, "Window close cancelled"_string, {});
    }

    void view_activate_tab(u64 id)
    {
        if (auto* tab = find_tab(id))
            activate(*tab);
    }

    void view_activate_tab_and_window(u64 id) { view_activate_tab(id); }

    void app_open_navigation_in_new_tab(Web::HTML::PreparedNavigationDescriptor navigation, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate is_private)
    {
        if (is_private != privacy())
            return;
        auto url = navigation.url;
        (void)new_tab(move(url), active == Web::HTML::ActivateTab::Yes, source.value_or(0), nullptr, {}, move(navigation));
    }

    void app_focus_view_from_notification(u64 id) { view_activate_tab(id); }

    void app_open_url_in_new_tab_from_notification(URL::URL url, Optional<u64> source, WebView::IsPrivate is_private)
    {
        app_open_url_in_new_tab(move(url), Web::HTML::ActivateTab::Yes, source, is_private);
    }

    void app_open_view_in_new_tab(u64 id, Optional<u64> source, WebView::IsPrivate is_private, Web::HTML::ActivateTab active)
    {
        if (is_private != privacy() || find_tab(id))
            return;
        adopt_tab(id, view_description(id), active == Web::HTML::ActivateTab::Yes, source.value_or(0));
    }

    void leave_fullscreen(bool from_ui = true)
    {
        if (auto id = exchange(m_fullscreen_view, 0)) {
            if (from_ui)
                async_view_exit_fullscreen(id);
            async_view_set_is_fullscreen(id, Web::ViewportIsFullscreen::No);
        }
        m_window.set_fullscreen(false);
    }

    void view_maximize_window(u64 id)
    {
        if (m_view == id)
            m_window.set_maximized(true);
    }

    void view_restore_window(u64 id)
    {
        if (m_view == id)
            m_window.set_maximized(false);
    }

    void view_minimize_window(u64 id)
    {
        if (m_view == id)
            m_window.minimize();
    }

    void view_cursor_change(u64 id, Gfx::Cursor cursor)
    {
        auto* tab = find_tab(id);
        if (!tab)
            return;
        using enum Gfx::StandardCursor;
        auto shape = cursor.has<Gfx::StandardCursor>() ? cursor.get<Gfx::StandardCursor>() : Arrow;
        switch (shape) {
        case Hand:
            tab->cursor = 1;
            break;
        case IBeam:
            tab->cursor = 2;
            break;
        case OpenHand:
            tab->cursor = 3;
            break;
        case ResizeRow:
        case ResizeVertical:
            tab->cursor = 4;
            break;
        case ResizeColumn:
        case ResizeHorizontal:
            tab->cursor = 5;
            break;
        case ZoomIn:
            tab->cursor = 6;
            break;
        case Drag:
            tab->cursor = 7;
            break;
        default:
            tab->cursor = 0;
            break;
        }
        if (m_hovered_view == id)
            m_input.set_cursor(tab->cursor);
    }

    u64 close_successor(u64 id)
    {
        Vector<Tab*> tabs;
        HashMap<u64, int> local_ids;
        for (auto& tab : m_tabs) {
            if (tab->workspace == m_workspace) {
                tabs.append(tab.ptr());
                local_ids.set(tab->id, static_cast<int>(tabs.size()));
            }
        }
        auto local = [&](u64 view) { return local_ids.get(view).value_or(0); };
        Vector<TabPolicy::TabNode> nodes;
        Vector<int> batch;
        for (auto* tab : tabs) {
            auto* split = split_for(tab->id);
            if (tab->opener == id && !tab->activated_on_open)
                batch.append(local(tab->id));
            nodes.append({ .id = local(tab->id), .tree_parent = local(tab->parent), .split_partner = split ? local(split->first == tab->id ? split->second : split->first) : 0, .script_parent = local(tab->script_parent), .return_opener = local(tab->opener), .activated_on_open = tab->activated_on_open, .pinned = tab->pinned });
        }
        auto next = TabPolicy::successor_index_for_close({ nodes.data(), nodes.size() }, local(id) - 1, { batch.data(), batch.size() });
        return next < 0 ? 0 : tabs[next]->id;
    }

    void view_close(u64 id)
    {
        if (id == m_view) {
            m_extensions.dismiss(false);
            m_extensions.focus(0);
        }
        if (id == m_locked_view)
            release_pointer();
        if (id == m_fullscreen_view)
            leave_fullscreen(false);
        auto index = m_tabs.find_first_index_if([&](auto const& tab) { return tab->id == id; });
        if (!index.has_value())
            return;
        m_app.m_sharing.stop(id);
        m_script_tabs.remove_all_matching([&](auto const& handle, auto const& entry) {
            if (entry.target != id)
                return false;
            JsonObject data;
            data.set("handle"sv, handle);
            request(entry.source, "tab.closed"_string, move(data), {});
            return true;
        });
        auto successor = m_view == id ? close_successor(id) : 0;
        unsplit(id);
        if (auto result = m_session.tab_closed(id); result.is_error())
            warnln("Could not close session tab: {}", result.error());
        m_crash_report.remove_view(id);
        m_website_report.dismiss(id);
        m_capture.remove_view(id);
        m_page_menus.remove_view(id);
        m_pending_pickers.remove(id);
        m_picker.cancel_view(id);
        m_bookmarks.handle_view_closed(id);
        m_passkeys.erase(id, true);
        m_dialogs.remove_view(id);
        m_tools.handle_view_closed(id);
        if (m_view == id) {
            m_site_settings.close();
            m_view = 0;
        }
        for (auto& tab : m_tabs) {
            if (tab->parent == id)
                tab->parent = 0;
        }
        // Remove the tab from the model now, but keep its Wayland surface
        // mapped through activate(). Otherwise the compositor can display
        // the bare window background while Rune updates the tab strip.
        OwnPtr<Tab> closing_tab = m_tabs.take(*index);
        auto discarded = closing_tab->discarded_state;
        if (m_view)
            report_window();
        if (m_hint_view == id)
            clear_hints(false);
        if (m_hovered_view == id)
            m_hovered_view = 0;
        if (m_closing_view == id)
            check_next_tab();
        if (m_app.m_quit_view == id)
            m_app.quit_reply(true);
        if (discarded.has_value())
            async_forget_state_of_discarded_tab(*discarded);
        else if (closing_tab->has_view())
            async_destroy_view(id);
        if (!m_view && !m_tabs.is_empty()) {
            if (auto* next = find_tab(successor))
                activate(*next);
            else if (auto result = new_tab({}, true); result.is_error())
                activate(*m_tabs.first());
        } else if (m_view)
            refresh();
        closing_tab.clear();
        if (auto callback = m_tab_closures.take(id); callback.has_value())
            (*callback)(JsonValue {});
        if (m_tabs.is_empty())
            m_window.on_close();
    }

    void view_open_new_view(u64 source, u64 id, Hub::ViewState state, Web::HTML::ActivateTab active, Web::HTML::WebViewHints)
    {
        adopt_tab(id, move(state), active == Web::HTML::ActivateTab::Yes, source);
    }

    void app_open_new_tab(Vector<URL::URL> urls, ByteString)
    {
        if (urls.is_empty())
            (void)new_tab({}, true);
        for (auto& url : urls)
            (void)new_tab(move(url), true);
    }

    void app_open_urls_in_new_tabs(Vector<URL::URL> urls)
    {
        app_open_new_tab(move(urls), {});
    }

    void app_open_url_in_new_tab(URL::URL url, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate privacy)
    {
        if ((privacy == WebView::IsPrivate::Yes) == m_private)
            (void)new_tab(move(url), active == Web::HTML::ActivateTab::Yes, source.value_or(0));
    }

    void view_url_change(u64 view_id, URL::URL url)
    {
        if (auto* tab = find_tab(view_id))
            tab->close_requested = false;
        if (m_hint_view == view_id)
            clear_hints();
        m_website_report.url_changed(view_id, url);
        m_page_menus.view_url_change(view_id, url);
        m_dialogs.view_url_change(view_id, move(url));
    }

    void view_load_finish(u64 view_id, URL::URL url)
    {
        if (auto* tab = find_tab(view_id); tab && tab->url == url)
            tab->restoring_document = false;
        m_bookmarks.view_load_finish(view_id, url);
        m_dialogs.view_load_finish(view_id, move(url));
    }

    void view_top_level_navigation_commit(u64 view_id, bool commits_load)
    {
        if (commits_load) {
            m_website_report.dismiss(view_id);
            m_app.m_approved_views.remove(view_id);
            m_pending_pickers.remove(view_id);
            if (auto* tab = find_tab(view_id)) {
                tab->restoring_document = false;
                tab->selection_request = 0;
                tab->pending_find_escape = 0;
                tab->drop_target = 0;
                tab->pending_drops.clear();
            }
        }
        if (view_id == m_view && commits_load) {
            m_passwords.dismiss_suggestions();
            m_site_settings.close();
        }
        if (commits_load)
            m_passkeys.dismiss(view_id, true);
        m_dialogs.view_top_level_navigation_commit(view_id, commits_load);
    }

    void view_browser_history_traversal_complete(u64 view_id)
    {
        m_dialogs.view_browser_history_traversal_complete(view_id);
    }

    void view_before_browser_initiated_navigation(u64 view_id)
    {
        m_dialogs.view_before_browser_initiated_navigation(view_id);
    }

    void view_page_cover_change(u64 view_id, bool is_covered)
    {
        m_dialogs.view_page_cover_change(view_id, is_covered);
    }

    void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason)
    {
        m_website_report.dismiss(view_id);
        if (view_id == m_locked_view)
            release_pointer();
        if (auto* tab = find_tab(view_id))
            tab->display_inhibitor.clear();
        if (view_id == m_view)
            m_site_settings.close();
        if (m_hint_view == view_id)
            clear_hints();
        if (view_id == m_view) {
            m_passwords.dismiss_suggestions();
            m_passwords.reset_offer();
        }
        m_crash_report.view_web_content_crashed(view_id, reason);
        m_capture.view_web_content_crashed(view_id, reason);
        m_page_menus.view_web_content_crashed(view_id, reason);
        if (auto* tab = find_tab(view_id)) {
            tab->drop_target = 0;
            tab->pending_drops.clear();
            clear_indicators(tab->info);
            refresh();
        }
        m_passkeys.erase(view_id);
        m_dialogs.view_web_content_crashed(view_id, reason);
    }

    void view_request_alert(u64 view_id, Utf16String message)
    {
        m_dialogs.view_request_alert(view_id, move(message));
    }

    void view_request_confirm(u64 view_id, Utf16String message)
    {
        m_dialogs.view_request_confirm(view_id, move(message));
    }

    void view_request_prompt(u64 view_id, Utf16String message, Utf16String default_value)
    {
        m_dialogs.view_request_prompt(view_id, move(message), move(default_value));
    }

    void view_request_set_prompt_text(u64 view_id, Utf16String message)
    {
        m_dialogs.view_request_set_prompt_text(view_id, move(message));
    }

    void view_request_accept_dialog(u64 view_id)
    {
        m_dialogs.view_request_accept_dialog(view_id);
    }

    void view_request_dismiss_dialog(u64 view_id)
    {
        m_dialogs.view_request_dismiss_dialog(view_id);
    }

    void view_request_before_unload(u64 view_id, u64 answer_id, String source)
    {
        // A cancelled prompt must not turn the next close into a forced one.
        if (auto* tab = find_tab(view_id))
            tab->close_requested = false;
        view_activate_tab(view_id);
        bool quitting = m_app.m_quit_view == view_id;
        if (quitting) {
            if (auto* front = m_app.active(); front && front != this)
                front->m_window.activate_window(m_window, front->m_input.seat(), front->m_input.serial());
        }
        m_dialogs.view_request_before_unload(view_id, answer_id, move(source), quitting || (m_close_request && m_closing_view == view_id), quitting);
        if (auto callback = m_tab_closures.take(view_id); callback.has_value())
            (*callback)(JsonValue {});
    }

    void view_request_external_url_confirmation(u64 view_id, u64 answer_id, URL::URL url, URL::Origin initiator_origin, String application_name)
    {
        m_dialogs.view_request_external_url_confirmation(view_id, answer_id, move(url), move(initiator_origin), move(application_name));
    }

    void view_http_authentication(u64 view_id, u64 challenge_id, String origin, bool retry)
    {
        m_dialogs.view_http_authentication(view_id, challenge_id, move(origin), retry);
    }

    void view_request_authentication(u64 view_id, u64 request_id, URL::URL url, bool navigates_top_level_traversable)
    {
        m_dialogs.view_request_authentication(view_id, request_id, move(url), navigates_top_level_traversable);
    }

    void view_cancel_authentication_request(u64 view_id, u64 request_id)
    {
        m_dialogs.view_cancel_authentication_request(view_id, request_id);
    }

    void view_request_permission(u64 view_id, u64 answer_id, WebView::PermissionPromptRequest request)
    {
        m_dialogs.view_request_permission(view_id, answer_id, move(request));
    }

    void view_cancel_permission_prompt(u64 view_id, WebView::PermissionPromptRequest request)
    {
        m_dialogs.view_cancel_permission_prompt(view_id, move(request));
    }

    void view_request_color_picker(u64 view_id, Color current_color)
    {
        m_dialogs.view_request_color_picker(view_id, move(current_color));
    }

    void view_request_date_picker(u64 view_id, Utf16String input_type, Utf16String value, Utf16String minimum, Utf16String maximum)
    {
        m_dialogs.view_request_date_picker(view_id, move(input_type), move(value), move(minimum), move(maximum));
    }

    void view_request_paste_confirmation(u64 view_id, u64 answer_id)
    {
        m_dialogs.view_request_paste_confirmation(view_id, answer_id);
    }

    void view_cancel_paste_confirmation(u64 view_id)
    {
        m_dialogs.view_cancel_paste_confirmation(view_id);
    }

    void app_display_download_confirmation_dialog(String download_name, ByteString path)
    {
        auto directory = LexicalPath::dirname(path);
        m_dialogs.show_saved_file(move(download_name), move(path), [this, directory = move(directory)] {
            m_services.open_path(directory);
        });
    }

    void video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms)
    {
        m_services.video_super_resolution_status_changed(available, active, effective_quality, input_width, input_height, output_width, output_height, cost_ms);
    }

    void settings_changed(ByteString settings_json, u64 last_applied_change_id)
    {
        m_settings_change_id = max(m_settings_change_id, last_applied_change_id);
        m_preferences.settings_changed(settings_json, last_applied_change_id);
        m_session.settings_changed(settings_json, last_applied_change_id);
        m_bookmarks.settings_changed(settings_json);
        m_site_settings.settings_changed(settings_json);
        m_services.settings_changed(move(settings_json), last_applied_change_id);
    }

    void request_finished(u64 request_id, bool had_network_error, Optional<u32> response_code, Vector<HTTP::Header> response_headers, ByteString body)
    {
        m_bookmarks.request_finished(request_id, had_network_error, move(response_code), move(response_headers), move(body));
    }

    void view_visited_page(u64 view_id, URL::URL url, Optional<String> title, WebView::HistoryVisitTransition transition)
    {
        m_bookmarks.view_visited_page(view_id, move(url), move(title), transition);
    }

    void view_visited_page_title_change(u64 view_id, URL::URL url, String title)
    {
        m_bookmarks.view_visited_page_title_change(view_id, move(url), move(title));
    }

    void app_did_clear_history_since(UnixDateTime since)
    {
        m_bookmarks.app_did_clear_history_since(move(since));
    }

    void extension_bookmarks_read(u64 request_id)
    {
        m_bookmarks.extension_bookmarks_read(request_id);
    }

    void extension_history_search(WebView::ExtensionHistorySearch search)
    {
        m_bookmarks.extension_history_search(move(search));
    }

    void web_ui_opened(u64 web_ui_id, String host, WebView::IsPrivate is_private)
    {
        m_bookmarks.web_ui_opened(web_ui_id, move(host), is_private);
    }

    void web_ui_message(u64 web_ui_id, String name, JsonValue data)
    {
        m_bookmarks.web_ui_message(web_ui_id, move(name), move(data));
    }

    void web_ui_closed(u64 web_ui_id)
    {
        m_bookmarks.web_ui_closed(web_ui_id);
    }

    void app_ask_user_for_download_path(u64 id, ByteString file, Optional<ByteString> directory)
    {
        m_picker.app_ask_user_for_download_path(id, move(file), move(directory));
    }

    void view_request_file_picker(u64 id, Web::HTML::FileFilter filter, Web::HTML::AllowMultipleFiles multiple)
    {
        if (!m_agent_id.is_empty()) {
            m_pending_pickers.set(id, multiple == Web::HTML::AllowMultipleFiles::Yes);
            refresh();
            return;
        }
        m_picker.view_request_file_picker(id, move(filter), multiple);
    }

    void view_request_context_menu(u64 view_id, WebView::ContextMenuRequest request)
    {
        m_page_menus.view_request_context_menu(view_id, move(request));
    }

    void view_did_make_link_to_highlight(u64 view_id, Optional<URL::URL> url)
    {
        m_page_menus.view_did_make_link_to_highlight(view_id, move(url));
    }

    void view_request_select_dropdown(u64 view_id, u64 id, Gfx::IntRect rect, float font_size, Vector<Web::HTML::SelectItem> items)
    {
        m_page_menus.view_request_select_dropdown(view_id, id, rect, font_size, move(items));
    }

    void view_close_select_dropdown(u64 view_id)
    {
        m_page_menus.view_close_select_dropdown(view_id);
    }

    void view_favicon_change(u64 id, Optional<Gfx::ShareableBitmap> icon, Optional<URL::URL> icon_url, Vector<URL::URL> redirects)
    {
        auto* tab = find_tab(id);
        if (!tab)
            return;
        m_bookmarks.view_favicon_change(id, icon, icon_url, redirects, WebView::sanitize_url(tab->info.get_string("url"sv).value_or(String {})));
        auto key = String::number(id);
        tab->drag_icon = icon.has_value() ? icon->bitmap() : nullptr;
        if (icon.has_value() && icon->bitmap() && !upload_image(m_ui, key, *icon->bitmap()).is_error())
            tab->info.set("faviconKey"sv, key);
        else
            tab->info.remove("faviconKey"sv);
        schedule_refresh(id);
    }

    static void clear_indicators(JsonObject& info)
    {
        for (auto key : { "audible"sv, "usingLocation"sv, "usingMicrophone"sv, "usingCamera"sv })
            info.set(key, false);
    }

    void view_state_changed(u64 id, Hub::ViewState state)
    {
        auto* current = find_tab(id);
        if (!current || !current->has_view())
            return;
        m_crash_report.view_state_changed(id, state, m_private);
        current->ime = move(state.input_method_state);
        current->url = state.url;
        current->browser_state = state.derpbird_state.is_object() ? state.derpbird_state.as_object() : JsonObject {};
        m_page_menus.view_state_changed(id, state);
        m_dialogs.view_state_changed(id, state);
        if (m_site_settings.is_open())
            m_site_settings.update(id, state);
        auto& tab = current->info;
        tab.set("id"sv, String::number(id));
        // A newly created renderer can still describe its initial blank
        // document while fetching a restored history entry. Keep only the
        // visible label and address, never override the actual document URL.
        auto displayed = state.displayed_url.serialize();
        bool blank = state.displayed_url == WebView::Settings::default_new_tab_page_url();
        if (state.crash_overlay_active)
            current->restoring_document = false;
        bool placeholder = current->restoring_document && state.url == URL::about_blank()
            && (state.displayed_url == URL::about_blank() || blank || displayed.is_empty());
        if (!placeholder) {
            auto title = state.title.to_utf8_but_should_be_ported_to_utf16();
            if (blank)
                title = "New tab"_string;
            else if (current->restoring_document && tab.get_string("url"sv) == displayed
                && (title.is_empty() || title == "about:blank"sv || title == displayed))
                title = tab.get_string("title"sv).value_or(displayed);
            tab.set("url"sv, displayed);
            tab.set("title"sv, title.is_empty() ? displayed : title);
            tab.set("blankNewTab"sv, blank);
            tab.set("loading"sv, !blank && state.is_loading);
        }
        tab.set("crashed"sv, state.crash_overlay_active);
        tab.set("memoryLimit"sv, state.crash_overlay_is_for_memory_limit);
        tab.set("zoom"sv, state.zoom_level);
        tab.set("canGoBack"sv, state.can_navigate_back);
        tab.set("canGoForward"sv, state.can_navigate_forward);
        tab.set("audible"sv, state.plays_audio_indicator_visible);
        tab.set("usingLocation"sv, state.uses_location_indicator_visible);
        tab.set("usingMicrophone"sv, state.uses_microphone_indicator_visible);
        tab.set("usingCamera"sv, state.uses_camera_indicator_visible);
        if (state.crash_overlay_active)
            clear_indicators(tab);
        tab.set("muted"sv, state.page_mute_state == Web::HTML::MuteState::Muted);
        tab.set("context"sv, state.handle);
        tab.set("private"sv, m_private);
        // restore_session adopts background tabs before selecting the active
        // one. activate() publishes the complete tree and split layout once.
        if (m_view || m_reporting)
            schedule_refresh(id);
    }

    bool can_name() const { return !m_private && m_session_id.has_value(); }

    void update_app_id()
    {
        if (!can_name())
            return;
        auto name = m_session.window_name(*m_session_id);
        m_window.set_app_id(name.has_value() ? RuneSession::wayland_app_id_for_window_name(*name) : "derpbird"_string);
    }

    JsonObject window_info()
    {
        JsonObject info;
        info.set("id"sv, m_window_id);
        info.set("cpuNotice"sv, !m_app.m_state.gpu_painting_enabled && !m_app.m_cpu_notice_dismissed);
        if (m_app.m_state.devtools_enabled && m_app.m_state.devtools_port.has_value()) {
            info.set("remotePort"sv, *m_app.m_state.devtools_port);
            info.set("canLaunchClient"sv, m_app.m_can_launch_client);
        }
        info.set("canName"sv, can_name());
        // Include hidden workspaces in the window-wide capture status.
        for (auto key : { "usingCamera"sv, "usingMicrophone"sv, "usingLocation"sv })
            info.set(key, m_tabs.contains([&](auto const& tab) { return tab->info.get_bool(key).value_or(false); }));
        info.set("sharingDisplay"sv, m_tabs.contains([&](auto const& tab) { return m_app.m_sharing.active(tab->id); }));
        info.set("clientFrame"sv, m_client_frame);
        info.set("hasLayoutOverrides"sv, m_preferences.has_layout_overrides());
        JsonArray windows;
        for (auto& window : m_app.m_windows) {
            if (window->m_private != m_private || !window->m_session_id.has_value())
                continue;
            JsonObject row;
            row.set("id"sv, window->m_window_id);
            row.set("current"sv, window.ptr() == this);
            row.set("tabCount"sv, window->m_tabs.size());
            if (auto* tab = window->find_tab(window->m_view))
                row.set("title"sv, tab->info.get_string("title"sv).value_or("New tab"_string));
            if (window->can_name()) {
                auto id = *window->m_session_id;
                bool primary = m_session.is_primary_window(id);
                row.set("isPrimary"sv, primary);
                if (window.ptr() == this)
                    info.set("isPrimary"sv, primary);
                if (auto name = m_session.window_name(id); name.has_value()) {
                    row.set("name"sv, *name);
                    if (window.ptr() == this)
                        info.set("name"sv, *name);
                }
            }
            windows.must_append(move(row));
        }
        info.set("open"sv, move(windows));
        JsonArray named;
        JsonArray recent;
        if (can_name()) {
            for (auto const& saved : m_session.closed_windows()) {
                JsonObject row;
                row.set("id"sv, String::number(saved.window_id));
                row.set("isPrimary"sv, saved.is_primary);
                row.set("hasLayoutOverrides"sv, saved.has_layout_overrides);
                row.set("tabCount"sv, saved.tab_count);
                row.set("title"sv, saved.active_url.has_value() && saved.active_url->host().has_value() ? saved.active_url->serialized_host() : "New tab"_string);
                if (saved.name.has_value()) {
                    row.set("name"sv, *saved.name);
                    named.must_append(move(row));
                } else if (recent.size() < 10)
                    recent.must_append(move(row));
            }
        }
        info.set("closedNamed"sv, move(named));
        info.set("recentlyClosed"sv, move(recent));
        return info;
    }

    JsonObject snapshot(bool all = false, Optional<size_t> patch_index = {}, bool incremental = false)
    {
        JsonArray tabs;
        size_t index = 0;
        for (auto& tab : m_tabs) {
            if (!all && tab->workspace != m_workspace)
                continue;
            if (patch_index.has_value() && index++ != *patch_index)
                continue;
            auto info = tab->info;
            info.set("sharingDisplay"sv, m_app.m_sharing.active(tab->id));
            info.set("id"sv, String::number(tab->id));
            if (info.get_bool("crashed"sv).value_or(false)) {
                auto bounds = tab->page->rect();
                info.set("hasCrashReport"sv, m_crash_report.has_report(tab->id));
                info.set("crashX"sv, bounds.x());
                info.set("crashY"sv, bounds.y());
                info.set("crashW"sv, bounds.width());
                info.set("crashH"sv, bounds.height());
            }
            info.set("discarded"sv, !tab->has_view());
            info.set("fileChooser"sv, m_pending_pickers.contains(tab->id));
            info.set("active"sv, tab->id == m_view);
            info.set("pinned"sv, tab->pinned);
            info.set("workspace"sv, tab->workspace);
            if (tab->parent)
                info.set("parentId"sv, String::number(tab->parent));
            tabs.must_append(move(info));
        }
        // Preview entries are local to the chrome, never session or automation tabs.
        if (incremental && !patch_index.has_value()) {
            for (auto const& preview : m_preview_tabs)
                tabs.must_append(preview);
        }
        JsonObject state;
        state.set("windowInfo"sv, window_info());
        JsonObject automation;
        automation.set("enabled"sv, m_automation.enabled());
        state.set("automation"sv, move(automation));
        JsonObject workspaces;
        workspaces.set("items"sv, m_workspaces);
        workspaces.set("active"sv, m_workspace);
        state.set("workspaces"sv, move(workspaces));
        state.set("fullscreen"sv, m_fullscreen);
        state.set("pointerLocked"sv, m_locked_view != 0);
        if (auto* tab = find_tab(m_fullscreen_view); tab && tab->url.host().has_value())
            state.set("fullscreenHost"sv, tab->url.serialized_host());
        JsonArray splits;
        for (auto& split : m_splits) {
            JsonObject item;
            item.set("id"sv, String::number(split.first));
            item.set("firstTabId"sv, String::number(split.first));
            item.set("secondTabId"sv, String::number(split.second));
            item.set("axis"sv, split.vertical ? "vertical"sv : "horizontal"sv);
            item.set("ratio"sv, split.ratio);
            splits.must_append(move(item));
        }
        state.set("splits"sv, move(splits));
        state.set("preferences"sv, m_preferences.snapshot());
        m_capture.append_snapshot(state);
        append_hint(state);
        m_extensions.append_snapshot(state, m_view, m_private);
        m_page_menus.append_snapshot(state);
        m_services.append_snapshot(state, incremental);
        if (m_app_scope.has_value()) {
            state.set("appWindow"sv, true);
            m_services.append_download_toasts(state, m_app_downloads);
        }
        if (m_site_settings.is_open())
            state.set("dialog"sv, m_site_settings.state());
        if (auto report = m_website_report.state(); report.is_object())
            state.set("dialog"sv, move(report));
        if (auto dialog = m_dialogs.state(m_view); dialog.is_object())
            state.set("dialog"sv, move(dialog));
        if (auto* active = find_tab(m_view))
            m_bookmarks.append_snapshot(state, m_view, active->info);
        state.set("version"sv, 1);
        state.set("revision"sv, m_revision);
        if (patch_index.has_value())
            state.set("tabPatchIndex"sv, *patch_index);
        state.set("tabs"sv, move(tabs));
        state.set("activeTabId"sv, String::number(m_view));
        if (auto* active = find_tab(m_view))
            state.set("scriptCommands"sv, active->browser_state.get("scriptCommands"sv).value_or(JsonArray {}));
        if (auto* active = find_tab(m_view); active && active->find.get_bool("open"sv).value_or(false))
            state.set("findInPage"sv, active->find);
        return state;
    }

    // A view notification can also be the first publication after adoption.
    // Only patch when the workspace membership and order still match Rune.
    Optional<size_t> published_index(u64 changed) const
    {
        size_t index = 0;
        Optional<size_t> result;
        for (auto const& tab : m_tabs) {
            if (tab->workspace != m_workspace)
                continue;
            if (index >= m_published_tabs.size() || m_published_tabs[index] != tab->id)
                return {};
            if (tab->id == changed)
                result = index;
            ++index;
        }
        if (index != m_published_tabs.size())
            return {};
        return result;
    }

    void schedule_refresh(u64 changed = 0)
    {
        if (m_closing)
            return;
        if (changed == 0 || m_refresh_all || (m_refresh_tab_id != 0 && m_refresh_tab_id != changed)) {
            m_refresh_all = true;
            m_refresh_tab_id = 0;
        } else {
            m_refresh_tab_id = changed;
        }
        if (m_window.is_suspended()) {
            m_refresh_pending_while_suspended = true;
            return;
        }
        if (m_refresh_scheduled)
            return;
        m_refresh_scheduled = true;
        Core::deferred_invoke([weak = make_weak_ptr()] {
            if (weak)
                weak->flush_scheduled_refresh();
        });
    }

    void flush_scheduled_refresh()
    {
        if (!m_refresh_scheduled && !m_refresh_pending_while_suspended)
            return;
        m_refresh_scheduled = false;
        if (m_closing) {
            m_refresh_all = false;
            m_refresh_tab_id = 0;
            m_refresh_pending_while_suspended = false;
            return;
        }
        if (m_window.is_suspended()) {
            m_refresh_pending_while_suspended = true;
            return;
        }
        m_refresh_pending_while_suspended = false;
        u64 changed = m_refresh_all ? 0 : m_refresh_tab_id;
        m_refresh_all = false;
        m_refresh_tab_id = 0;
        refresh(changed);
    }

    void refresh(u64 changed = 0)
    {
        if (m_closing || !m_ui)
            return;
        if (m_window.is_suspended()) {
            if (auto* active = find_tab(m_view))
                m_window.set_title(active->info.get_string("title"sv).value_or("DerpBird"_string));
            if (changed == 0 || m_refresh_all || (m_refresh_tab_id != 0 && m_refresh_tab_id != changed)) {
                m_refresh_all = true;
                m_refresh_tab_id = 0;
            } else {
                m_refresh_tab_id = changed;
            }
            m_refresh_pending_while_suspended = true;
            return;
        }
        if (m_refresh_scheduled || m_refresh_pending_while_suspended) {
            if (m_refresh_all || (m_refresh_tab_id != 0 && m_refresh_tab_id != changed))
                changed = 0;
            m_refresh_scheduled = false;
            m_refresh_all = false;
            m_refresh_tab_id = 0;
            m_refresh_pending_while_suspended = false;
        }
        auto start = RuneLatency::now();
        auto patch = changed ? published_index(changed) : Optional<size_t> {};
        ++m_revision;
        if (auto* active = find_tab(m_view))
            m_window.set_title(active->info.get_string("title"sv).value_or("DerpBird"_string));
        bool dialog = m_crash_report.is_open(m_view)
            || m_proxy_editor.is_open()
            || m_site_settings.is_open()
            || m_website_report.is_open()
            || m_dialogs.state(m_view).is_object()
            || (m_passkeys.active(m_view) && !m_passkeys.conditional(m_view))
            || m_page_menus.has_open_menu()
            || m_capture.is_active();
        if (dialog && m_extensions.floating())
            m_extensions.dismiss(false);
        auto state = snapshot(false, patch, true);
        if (!dialog && state.has("dialog"sv)) {
            dialog = true;
            if (m_extensions.floating()) {
                m_extensions.dismiss(false);
                state = snapshot(false, patch, true);
            }
        }
        if (dialog != m_dialog_open && m_view) {
            if (dialog)
                m_extensions.focus(0);
            m_dialog_open = dialog;
            focus_page(!dialog);
        }
        if (m_website_report.is_open()) {
            auto current = state.get_object("dialog"sv);
            if (current.has_value() && current->get_string("kind"sv).value_or(String {}).is_one_of("website-report"sv, "website-report-review"sv))
                state.set("dialog"sv, m_website_report.state(true));
        }
        m_passkeys.append_local(state, m_view);
        if (m_proxy_editor.is_open())
            state.set("dialog"sv, m_proxy_editor.state());
        if (m_crash_report.is_open(m_view) && !state.has("dialog"sv))
            state.set("dialog"sv, m_crash_report.state(m_view));
        if (auto* tab = find_tab(m_view); tab && m_page_focus && !dialog)
            m_passwords.append_suggestions(state, tab->page->rect(), m_window.scale());
        m_passwords.append_offer(state);
        m_passwords.append_accounts(state, m_profile, m_app.m_state.profile_identity,
            m_private || m_closing || !m_agent_id.is_empty() || m_app.m_state.profile_is_temporary);
        auto data = state.serialized();
        if (derpbird_ui_push_json(m_ui, 0, data.bytes().data(), data.bytes().size()) == 0)
            m_services.did_publish_downloads();
        RuneLatency::record(m_window_key, m_view, "snapshot", start, RuneLatency::now());
        if (!patch.has_value()) {
            m_published_tabs.clear_with_capacity();
            for (auto const& tab : m_tabs) {
                if (tab->workspace == m_workspace)
                    m_published_tabs.append(tab->id);
            }
        }
        update();
    }

    using Completion = Function<void(ErrorOr<JsonValue>)>;

    void request(u64 id, String method, JsonValue data, Completion done)
    {
        (void)m_app.request(id, move(method), move(data), move(done), this);
    }

    void derpbird_shell_request(u64 id, u64 request_id, JsonValue data)
    {
        auto* tab = find_tab(id);
        if (!tab || tab->url.serialize(URL::ExcludeFragment::Yes) != "about:settings"sv || !data.is_object())
            return async_derpbird_shell_response(request_id, {}, "Settings page is no longer open"_string);
        auto settings = data.as_object().get_object("settings"sv);
        if (!settings.has_value())
            return async_derpbird_shell_response(request_id, {}, "Missing settings request"_string);
        auto type = settings->get_string("type"sv).value_or(String {});
        if (type != "read"sv) {
            if (!type.is_one_of("shell.set-always-close"sv, "shell.set-wrap-tabs"sv, "shell.set-sidebar-width"sv,
                    "shell.set-video-super-resolution"sv, "workspace.switch"sv, "workspace.update"sv))
                return async_derpbird_shell_response(request_id, {}, "Unknown settings operation"_string);
            auto forwarded = *settings;
            if (type == "shell.set-sidebar-width"sv && !forwarded.has("scope"sv))
                forwarded.set("scope"sv, "global"sv);
            if (auto result = command(forwarded); result.is_error())
                return async_derpbird_shell_response(request_id, {}, MUST(String::formatted("{}", result.error())));
        }
        auto state = snapshot();
        JsonObject response;
        response.set("preferences"sv, state.get("preferences"sv).value());
        response.set("workspaces"sv, state.get("workspaces"sv).value());
        async_derpbird_shell_response(request_id, move(response), {});
    }

    ErrorOr<JsonValue> script_operation(u64 id, StringView operation, JsonValue const& payload)
    {
        if (!payload.is_object())
            return Error::from_string_literal("Invalid browser operation payload");
        auto const& options = payload.as_object();
        if (operation == "tab.close"sv) {
            auto handle = options.get_string("handle"sv).value_or(String {});
            auto opened = m_script_tabs.get(handle);
            if (!opened.has_value() || (id && opened->source != id))
                return Error::from_string_literal("Unknown userscript tab handle");
            async_view_request_close(opened->target);
            return JsonValue {};
        }
        auto* tab = find_tab(id);
        auto document = options.get_string("sourceDocument"sv);
        if (!tab || !document.has_value() || document->is_empty() || !tab->browser_state.get_bool("open"sv).value_or(false)
            || tab->browser_state.get_string("document"sv) != *document)
            return Error::from_string_literal("Userscript source document is no longer current");
        if (operation == "clipboard.write"sv) {
            auto type = options.get_string("type"sv);
            auto text = options.get_string("text"sv);
            if (!type.has_value() || !text.has_value() || !type->is_one_of("text/plain"sv, "text/html"sv))
                return Error::from_string_literal("Invalid clipboard content");
            Web::Clipboard::SystemClipboardItem item;
            item.system_clipboard_representations.empend(*type, text->to_byte_string());
            m_input.copy_item(item);
            return JsonValue {};
        }
        if (operation == "window.focus"sv) {
            activate(*tab);
            return JsonValue {};
        }
        if (operation == "window.close"sv) {
            if (m_tabs.size() <= 1)
                return Error::from_string_literal("Userscripts cannot close the last tab of a window");
            async_view_request_close(id);
            return JsonValue {};
        }
        if (operation != "tab.open"sv)
            return Error::from_string_literal("Unknown browser operation");
        if (options.get_bool("incognito"sv).value_or(false) && !m_private)
            return Error::from_string_literal("Private window required");
        size_t count = 0;
        for (auto const& entry : m_script_tabs) {
            if (entry.value.source == id)
                ++count;
        }
        if (m_script_tabs.size() >= 256 || count >= 32)
            return Error::from_string_literal("Userscript tab limit reached");
        auto address = options.get_string("url"sv).value_or(String {});
        auto url = URL::Parser::basic_parse(address);
        if (!url.has_value() || !url->scheme().is_one_of("http"sv, "https"sv) || url->includes_credentials())
            return Error::from_string_literal("Invalid userscript tab URL");
        auto target = TRY(new_tab(move(url), options.get_bool("active"sv).value_or(false)));
        auto* target_owner = m_app.owner(target);
        auto* created = target_owner ? target_owner->find_tab(target) : find_tab(target);
        if (options.get_bool("insert"sv).value_or(false)) {
            if (auto* source_tab = find_tab(id); created && target_owner == this && source_tab)
                TRY(move_group(*created, *source_tab, "after"sv));
        }
        auto handle = AK::generate_random_uuid();
        if (options.get_bool("setParent"sv).value_or(false) && created)
            created->script_parent = id;
        m_script_tabs.set(handle, { id, target });
        JsonObject response;
        response.set("handle"sv, move(handle));
        return JsonValue { move(response) };
    }

    void derpbird_ui_request(u64 request_id, u64 id, String operation, JsonValue payload)
    {
        auto result = script_operation(id, operation, payload);
        if (result.is_error())
            async_derpbird_ui_response(request_id, {}, MUST(String::formatted("{}", result.error())));
        else
            async_derpbird_ui_response(request_id, result.release_value(), {});
    }

    void offer_login(u64 id, String origin, String username, String password)
    {
        if (m_view != id || m_private || m_closing || !m_agent_id.is_empty() || m_app.m_state.profile_is_temporary)
            return;
        m_passwords.offer(move(origin), move(username), move(password), m_profile, m_app.m_state.profile_identity);
    }

    void derpbird_ui_event(u64 id, String name, JsonValue data)
    {
        if (name == "credential.focus"sv && data.is_object()) {
            if (id == m_view && m_page_focus && !m_private && !m_closing && m_agent_id.is_empty() && !m_app.m_state.profile_is_temporary)
                m_passwords.field_focused(data.as_object(), m_profile, m_app.m_state.profile_identity);
            return;
        }
        if (name == "credential.submission"sv && data.is_object()) {
            if (id == m_view)
                m_passwords.dismiss_suggestions();
            auto const& event = data.as_object();
            return offer_login(id, event.get_string("origin"sv).value_or({}), event.get_string("username"sv).value_or({}), event.get_string("password"sv).value_or({}));
        }
        if (name == "tab.highlight"sv) {
            if (auto* tab = find_tab(id); tab && id != m_view) {
                tab->info.set("attention"sv, true);
                schedule_refresh(id);
            }
        } else
            m_tools.handle_ui_event(id, name, data);
    }

    void connect_tools()
    {
        m_tools.set_chrome_surface(&m_layer);
        m_tools.on_request = [this](u64 id, String method, JsonValue data, Completion done) {
            request(id, move(method), move(data), move(done));
        };
        m_tools.on_layout_changed = [this] { layout(); };
        m_tools.on_focus_requested = [this] { focus_page(false); };
        m_tools.on_page_focus_requested = [this] { focus_page(true); };
        m_tools.on_closed = [this] { focus_page(true); };
    }

    ErrorOr<JsonValue> select_files(u64 id, JsonObject const& payload)
    {
        auto multiple = m_pending_pickers.get(id);
        if (!multiple.has_value())
            return Error::from_string_literal("No file chooser is open for this tab");
        auto paths = payload.get_array("paths"sv);
        if (!paths.has_value() || paths->size() > (*multiple ? 100u : 1u))
            return Error::from_string_literal("File chooser does not accept this number of files");
        Vector<Web::HTML::SelectedFile> files;
        for (auto const& path : paths->values()) {
            if (!path.is_string() || path.as_string().bytes_as_string_view().contains('\0') || !LexicalPath::is_absolute_path(path.as_string()) || !FileSystem::is_regular_file(path.as_string()))
                return Error::from_string_literal("Upload requires absolute paths to regular files");
            files.append(TRY(WebView::create_selected_file(path.as_string().to_byte_string())));
        }
        m_pending_pickers.remove(id);
        async_view_file_picker_closed(id, move(files));
        refresh();
        return JsonValue {};
    }

    void enable_automation()
    {
        m_automation.add_window(m_window_id, {
                                                 .alive = {},
                                                 .state = [this] {
                auto state = snapshot(true);
                state.set("agentId"sv, m_agent_id);
                state.set("activityFeedback"sv, true);
                state.set("profile"sv, m_profile);
                state.set("private"sv, m_private);
                return JsonValue { move(state) }; },
                                                 .request = [this](JsonValue const& data, Completion done) {
                if (!data.is_object())
                    return done(Error::from_string_literal("Invalid window request"));
                auto const& payload = data.as_object();
                auto type = payload.get_string("type"sv);
                if (type.has_value() && type->is_one_of("styles.list"sv, "styles.replace"sv, "scripts.list"sv, "scripts.replace"sv, "scripts.file-access"sv))
                    return m_sources.dispatch(*type, payload, m_private, move(done));
                if (type == "styles.fetch"sv) {
                    if (m_private)
                        return done(Error::from_string_literal("Edit sources in a regular window after installation finishes"));
                    auto address = payload.get_string("url"sv);
                    auto parsed = address.has_value() && address->bytes().size() <= 8192 ? URL::Parser::basic_parse(*address) : Optional<URL::URL> {};
                    if (!parsed.has_value() || !parsed->scheme().is_one_of("http"sv, "https"sv) || parsed->includes_credentials())
                        return done(Error::from_string_literal("Invalid source download request"));
                    auto token = payload.get_string("downloadToken"sv).value_or(String {});
                    if (token.bytes().size() > 256)
                        return done(Error::from_string_literal("Invalid download token"));
                    if (!token.is_empty() && m_source_fetches.contains(token))
                        return done(Error::from_string_literal("Download token already in use"));
                    JsonObject fetch_payload;
                    fetch_payload.set("url"sv, parsed->serialize());
                    fetch_payload.set("limit"sv, static_cast<u64>(2 * MiB));
                    auto req_id = m_app.request(0, "source.fetch"_string, move(fetch_payload), [weak = make_weak_ptr(), token, done = move(done)](ErrorOr<JsonValue> result) mutable {
                        if (weak && !token.is_empty())
                            weak->m_source_fetches.remove(token);
                        done(move(result));
                    }, this);
                    if (!token.is_empty())
                        m_source_fetches.set(token, req_id);
                    return;
                }
                if (type == "sources.cancel"sv) {
                    auto token = payload.get_string("downloadToken"sv).value_or(String {});
                    if (!token.is_empty()) {
                        if (auto req_id = m_source_fetches.take(token); req_id.has_value()) {
                            if (auto pending = m_app.m_pending.take(*req_id); pending.has_value())
                                pending->done(Error::from_string_literal("Source download cancelled"));
                            JsonObject cancel_payload;
                            cancel_payload.set("requestId"sv, *req_id);
                            request(0, "request.cancel"_string, move(cancel_payload), {});
                        }
                    }
                    return done(JsonValue {});
                }
                if (type == "sources.page"sv || type == "sources.toggle"sv) {
                    auto* tab = find_tab(m_view);
                    if (!tab)
                        return done(Error::from_string_literal("No active page"));
                    auto result = m_sources.page(tab->url, String::number(m_view), m_private, payload);
                    if (result.is_error())
                        return done(result.release_error());
                    return done(JsonValue { result.release_value() });
                }
                if (type == "proxy.get"sv || type == "proxy.site"sv || type == "proxy.replace"sv) {
                    if (m_private || m_app.m_state.profile_is_temporary)
                        return done(Error::from_string_literal("Edit proxy settings in a regular persistent window"));
                    if (type == "proxy.replace"sv) {
                        if (auto expected = payload.get_string("currentURL"sv); expected.has_value()) {
                            auto* tab = find_tab(m_view);
                            auto parsed = URL::Parser::basic_parse(*expected);
                            if (!tab || (tab->url.serialize() != *expected && !(parsed.has_value() && parsed->scheme().is_one_of("http"sv, "https"sv) && tab->url.scheme().is_one_of("http"sv, "https"sv) && parsed->serialized_host() == tab->url.serialized_host())))
                                return done(Error::from_string_literal("The active page changed; reopen the proxy switcher"));
                        }
                        return request(m_view, *type, data, [this, done = move(done)](auto result) mutable {
                            if (!result.is_error()) {
                                for (auto& window : m_app.m_windows)
                                    window->m_services.refresh_proxy_profile();
                            }
                            done(move(result));
                        });
                    }
                    return request(m_view, type == "proxy.get"sv ? "proxy.state"_string : *type, data, move(done));
                }
                if (type == "snapshot"sv)
                    return done(JsonValue { snapshot() });
                auto id = payload.get_string("tabId"sv).value_or(String {}).to_number<u64>().value_or(0);
                if (type == "automation.activity"sv) {
                    auto* tab = find_tab(id);
                    if (!tab || !tab->page->is_visible())
                        return done(JsonValue {});
                    auto rect = tab->page->rect();
                    JsonObject viewport;
                    viewport.set("x"sv, rect.x());
                    viewport.set("y"sv, rect.y());
                    viewport.set("width"sv, rect.width());
                    viewport.set("height"sv, rect.height());
                    auto activity = payload;
                    activity.set("viewport"sv, move(viewport));
                    activity.set("zoom"sv, tab->info.get("zoom"sv).value_or(1));
                    auto json = activity.serialized();
                    derpbird_ui_push_json(m_ui, 19, json.bytes().data(), json.bytes().size());
                    update();
                    return done(JsonValue {});
                }
                if (type == "automation.files"sv)
                    return done(select_files(id, payload));
                if (type == "automation.resize"sv) {
                    auto width = payload.get_integer<int>("width"sv).value_or(0);
                    auto height = payload.get_integer<int>("height"sv).value_or(0);
                    if (width < 1 || height < 1 || width > 8192 || height > 8192)
                        return done(Error::from_string_literal("Invalid window size"));
                    m_window.resize(width, height);
                    return done(JsonValue {});
                }
                if (type == "automation.devtools"sv) {
                    auto cmd = payload.get_object("request"sv);
                    if (!find_tab(id) || !cmd.has_value())
                        return done(Error::from_string_literal("Invalid automation developer tools request"));
                    auto action = cmd->get_string("type"sv).value_or(String {});
                    if (action == "devtools.controls"sv) {
                        // Only the visible frontend has controls. Reading them must
                        // not open a dock, switch tabs or refresh the inspected DOM.
                        if (!m_tools.is_open() || m_tools.view_id() != id)
                            return done(JsonValue {});
                        size_t size = 0;
                        auto* data = derpbird_ui_accessibility(m_tools.host(), &size);
                        if (!data || !size)
                            return done(JsonValue {});
                        return done(JsonValue::from_string(StringView { data, size }));
                    }
                    if (!action.is_one_of("devtools.snapshot"sv, "devtools.response"sv, "devtools.source"sv, "devtools.refresh"sv, "devtools.clear"sv))
                        return done(Error::from_string_literal("Invalid automation developer tools request"));
                    m_tools.open(id);
                    return request(id, "devtools"_string, JsonValue { *cmd }, move(done));
                }
                if (type == "automation.screenshot"sv) {
                    if (m_website_report.is_open() || m_proxy_editor.is_open() || m_crash_report.is_open(m_view) || m_passwords.suggesting() || m_passwords.has_challenge() || m_passwords.has_offer() || m_passwords.is_open() || m_passkeys.active(m_view))
                        return done(Error::from_string_literal("Close the private dialog before capturing the window"));
                    flush_scheduled_refresh();
                    Vector<RunePage*> pages;
                    for (auto& tab : m_tabs) {
                        if (tab->page->is_visible())
                            pages.append(tab->page.ptr());
                    }
                    for (auto* panel : { m_extensions.sidebar(), m_extensions.popup() }) {
                        if (panel && panel->page->is_visible())
                            pages.append(panel->page.ptr());
                    }
                    m_layer.prepare_frame_callback();
                    auto result = capture_window(m_window, pages.span(), m_ui, payload, m_tools.host(), m_tools.devtools_rect());
                    m_layer.note_external_present();
                    if (!m_closing && m_ui)
                        update();
                    return done(move(result));
                }
                if (type == "command"sv) {
                    if (auto cmd = payload.get_object("command"sv); cmd.has_value()) {
                        // Keep the command pending until Hub closes the tab or
                        // prompts the user. A following snapshot sees that result.
                        if (cmd->get_string("type"sv) == "tab.close"sv) {
                            auto target = cmd->get_string("tabId"sv).value_or(String::number(m_view)).to_number<u64>().value_or(0);
                            if (!find_tab(target) || m_tab_closures.contains(target))
                                return done(Error::from_string_literal("Unknown or closing tab"));
                            m_tab_closures.set(target, move(done));
                            return request_tab_close(target);
                        }
                        auto result = command(*cmd);
                        if (result.is_error())
                            return done(result.release_error());
                        if (cmd->get_string("type"sv) == "tab.activate"sv) {
                            // Restoring a discarded or deferred tab assigns a new Hub view.
                            JsonObject selected;
                            selected.set("tabId"sv, String::number(m_view));
                            return done(JsonValue { move(selected) });
                        }
                        return done(JsonValue {});
                    }
                }
                done(Error::from_string_literal("Unsupported window request")); },
                                                 .changed = {},
                                             });
    }

    void set_find_query(Tab& tab, String query)
    {
        // Preserve the original 4096 UTF-16 unit limit without splitting a surrogate pair.
        if (query.bytes().size() > 4096) {
            Utf8View text { query };
            size_t units = 0;
            for (auto it = text.begin(); it != text.end(); ++it) {
                units += *it > 0xffff ? 2 : 1;
                if (units > 4096) {
                    query = MUST(String::from_utf8(query.bytes().slice(0, text.byte_offset_of(it))));
                    break;
                }
            }
        }
        tab.find.set("query"sv, query);
        tab.find.set("currentMatchIndex"sv, 0);
        tab.find.remove("totalMatchCount"sv);
        auto sensitive = tab.find.get_bool("caseSensitive"sv).value_or(false);
        async_view_find_in_page(tab.id, Utf16String::from_utf8(query), sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive);
        if (query.is_empty())
            async_view_find_in_page_end(tab.id);
    }

    void view_selected_text(u64 id, u64 request, Optional<ByteString> selection)
    {
        auto* tab = find_tab(id);
        if (!tab || tab->selection_request != request)
            return;
        tab->selection_request = 0;
        if (id != m_view || m_page_focus || !selection.has_value() || selection->is_empty() || m_dialog_open)
            return;
        set_find_query(*tab, String::from_utf8_with_replacement_character(selection->view()));
        derpbird_ui_push_json(m_ui, 13, nullptr, 0);
        refresh();
    }

    void view_find_in_page(u64 id, size_t index, Optional<size_t> count)
    {
        if (auto* tab = find_tab(id); tab && tab->find.get_bool("open"sv).value_or(false) && !tab->find.get_string("query"sv).value_or(String {}).is_empty()) {
            tab->find.set("currentMatchIndex"sv, index);
            if (count.has_value())
                tab->find.set("totalMatchCount"sv, *count);
            schedule_refresh();
        }
    }

    struct ClipboardItemGuard final : RefCounted<ClipboardItemGuard> {
        WeakPtr<RuneApplication> app;
        u64 id { 0 };
        bool answered { false };

        ClipboardItemGuard(RuneApplication& app, u64 id)
            : app(app.make_weak_ptr<RuneApplication>())
            , id(id)
        {
        }

        void answer(Web::Clipboard::SystemClipboardItem item)
        {
            if (answered)
                return;
            answered = true;
            if (app && app->is_open())
                app->async_answer_clipboard_item(id, move(item));
        }

        ~ClipboardItemGuard()
        {
            if (!answered)
                answer({});
        }
    };

    struct ClipboardTextGuard final : RefCounted<ClipboardTextGuard> {
        WeakPtr<RuneApplication> app;
        u64 id { 0 };
        bool answered { false };

        ClipboardTextGuard(RuneApplication& app, u64 id)
            : app(app.make_weak_ptr<RuneApplication>())
            , id(id)
        {
        }

        void answer(Utf16String text)
        {
            if (answered)
                return;
            answered = true;
            if (app && app->is_open())
                app->async_answer_clipboard_text(id, move(text));
        }

        ~ClipboardTextGuard()
        {
            if (!answered)
                answer(Utf16String {});
        }
    };

    void app_read_clipboard_item(u64 id)
    {
        auto guard = make_ref_counted<ClipboardItemGuard>(m_app, id);
        m_input.paste_item([guard = move(guard)](Web::Clipboard::SystemClipboardItem item) {
            guard->answer(move(item));
        });
    }

    void app_set_clipboard_text(String text, WebView::Application::ClipboardType type)
    {
        if (type == WebView::Application::ClipboardType::Text)
            m_input.copy(text);
    }

    void app_insert_clipboard_item(Web::Clipboard::SystemClipboardItem item)
    {
        m_input.copy_item(item);
    }

    void app_read_clipboard_text(u64 id, WebView::Application::ClipboardType type)
    {
        if (type != WebView::Application::ClipboardType::Text)
            return async_answer_clipboard_text(id, Utf16String {});
        auto guard = make_ref_counted<ClipboardTextGuard>(m_app, id);
        m_input.paste([guard = move(guard)](String text) {
            guard->answer(Utf16String::from_utf8(text));
        });
    }

    u64 ime_target() const
    {
        if (!m_window.is_focused() || m_closing)
            return 0;
        if (m_tools.is_focused() && !m_dialog_open)
            return m_tools.input_info().ime_enabled ? 2 : 0;
        if (!m_page_focus)
            return m_info.ime_enabled ? 1 : 0;
        return m_view ? m_view + 3 : 0;
    }

    void update_ime()
    {
        auto target = ime_target();
        if (target == 1 || target == 2) {
            auto const& info = target == 1 ? m_info : m_tools.input_info();
            auto offset = target == 1 ? Gfx::IntPoint {} : m_tools.devtools_rect().top_left();
            Gfx::IntRect caret { offset.x() + static_cast<int>(info.ime_x), offset.y() + static_cast<int>(info.ime_y),
                max(1, static_cast<int>(info.ime_w)), max(1, static_cast<int>(info.ime_h)) };
            m_ime.set_state(target, m_passwords.is_open() || m_dialog_open, caret);
            return;
        }
        auto* tab = target ? find_tab(m_view) : nullptr;
        if (!tab || !tab->ime.is_enabled || tab->info.get_bool("crashed"sv).value_or(false)) {
            m_ime.set_state(0, false, {});
            return;
        }
        auto const& state = tab->ime;
        auto origin = tab->page->rect().top_left();
        Gfx::IntRect caret { origin, { 1, 1 } };
        if (auto const& rect = state.caret_rect; rect.has_value()) {
            auto scale = tab->page->device_pixel_ratio();
            caret = { origin.x() + static_cast<int>(rect->x().value() / scale), origin.y() + static_cast<int>(rect->y().value() / scale),
                max(1, static_cast<int>(rect->width().value() / scale)), max(1, static_cast<int>(rect->height().value() / scale)) };
        }
        if (state.is_sensitive || state.cursor_position != state.anchor_position)
            m_ime.set_state(target, state.is_sensitive, caret);
        else
            m_ime.set_state(target, false, caret, state.text_before_cursor.to_utf8_but_should_be_ported_to_utf16(), state.text_after_cursor.to_utf8_but_should_be_ported_to_utf16());
    }

    void receive_ime(u64 target, String text, i32 start, i32 end_or_length, bool preedit)
    {
        if (!target || target != ime_target())
            return;
        if (target > 2) {
            auto* tab = find_tab(m_view);
            if (!tab || !tab->ime.is_enabled)
                return;
            if (preedit)
                async_view_set_marked_text_from_input_method(m_view, Utf16String::from_utf8(text));
            else
                async_view_commit_text_from_input_method(m_view, Utf16String::from_utf8(text), start, end_or_length);
            return;
        }
        auto* host = target == 1 ? m_ui : m_tools.host();
        if (preedit)
            derpbird_ui_ime_preedit(host, text.bytes().data(), text.bytes().size(), start, end_or_length);
        else
            derpbird_ui_ime_commit(host, text.bytes().data(), text.bytes().size());
        if (target == 1)
            update();
        else
            m_tools.ime_changed();
    }

    void focus_page(bool page)
    {
        if (m_page_focus == page)
            return;
        if (!page)
            release_pointer();
        m_page_focus = page;
        if (auto* tab = find_tab(m_view)) {
            tab->pending_find_escape = 0;
            if (page)
                tab->selection_request = 0;
        }
        if (!page)
            m_passwords.dismiss_suggestions();
        async_view_set_has_system_focus(m_view, page && m_window.is_focused());
        derpbird_ui_focus_changed(m_ui, !page);
        update_accessibility();
    }

    bool over_page(float x, float y) const
    {
        if (m_extensions.floating())
            return false;
        if (m_info.capture_input)
            return false;
        for (u32 i = 0; i < m_info.overlay_count; ++i) {
            auto* r = &m_info.overlay_rects.data[4 * i];
            if (Gfx::FloatRect(r[0], r[1], r[2], r[3]).contains(x, y))
                return false;
        }
        return page_at(x, y) != nullptr;
    }

    Tab* page_at(float x, float y) const
    {
        for (auto const& tab : m_tabs) {
            if (tab->page->is_visible() && tab->page->rect().contains((int)x, (int)y))
                return tab.ptr();
        }
        return nullptr;
    }

    void clear_hints(bool repaint = true)
    {
        bool visible = m_tip_visible || !m_link.is_empty();
        m_hint_timer->stop();
        m_hint_view = 0;
        m_link = {};
        m_tip = {};
        m_tip_visible = m_validation = m_link_right = false;
        if (visible && repaint)
            schedule_refresh();
    }

    bool link_on_right()
    {
        auto* tab = find_tab(m_hint_view);
        if (!tab)
            return false;
        auto rect = tab->page->rect();
        return m_input.pointer_x() < rect.x() + rect.width() / 2
            && m_input.pointer_y() >= rect.y() + rect.height() - (m_link_right ? 48 : 24);
    }

    void set_link(u64 id, String link)
    {
        if (id != m_hint_view)
            clear_hints(false);
        m_hint_view = id;
        m_link = move(link);
        m_link_right = !m_link.is_empty() && link_on_right();
        schedule_refresh();
    }

    void set_tooltip(u64 id, String tip)
    {
        bool redraw = m_tip_visible || (m_hint_view != id && !m_link.is_empty());
        if (id != m_hint_view)
            clear_hints(false);
        m_hint_view = id;
        m_hint_timer->stop();
        m_tip_visible = m_validation = false;
        m_tip = move(tip);
        if (!m_tip.is_empty())
            m_hint_timer->restart(AK::Duration::from_milliseconds(600));
        if (redraw)
            schedule_refresh();
    }

    void show_validation(u64 id, Gfx::IntPoint pos, String message)
    {
        auto* tab = find_tab(id);
        if (!tab || !tab->page->is_visible() || message.is_empty())
            return;
        clear_hints(false);
        m_hint_view = id;
        m_tip = move(message);
        m_tip_visible = m_validation = true;
        m_hint_anchor = tab->page->rect().top_left() + Gfx::IntPoint {
            static_cast<int>(pos.x() / m_window.scale()), static_cast<int>(pos.y() / m_window.scale()) };
        m_hint_timer->start(AK::Duration::from_seconds(10));
        refresh();
    }

    void append_hint(JsonObject& state)
    {
        if ((!m_tip_visible && m_link.is_empty()) || m_locked_view || m_capture.is_active() || m_page_menus.has_open_menu())
            return;
        auto* tab = find_tab(m_hint_view);
        if (!tab || !tab->page->is_visible())
            return;
        auto rect = tab->page->rect();
        JsonObject hint;
        hint.set("x"sv, rect.x());
        hint.set("y"sv, rect.y());
        hint.set("width"sv, rect.width());
        hint.set("height"sv, rect.height());
        hint.set("right"sv, m_link_right);
        hint.set("link"sv, m_link);
        if (m_tip_visible) {
            hint.set("text"sv, m_tip);
            hint.set("anchorX"sv, m_hint_anchor.x());
            hint.set("anchorY"sv, m_hint_anchor.y());
        }
        state.set("pageHint"sv, move(hint));
    }

    void send_web_key(u64 id, u32 code, u32 sym, bool down, bool repeat, u32 mods, StringView text)
    {
        if (mods == RuneInput::MOD_CTRL && down) {
            if (sym == 'a')
                return async_view_select_all(id);
            if (sym == 'c')
                return async_view_copy_selection(id);
            if (sym == 'x')
                return async_view_cut_selection(id);
            if (sym == 'v')
                return async_view_paste(id, Web::Clipboard::PasteMode::AllMimeTypes);
        }
        if (down && mods == (RuneInput::MOD_CTRL | RuneInput::MOD_SHIFT) && (sym == 'v' || sym == 'V'))
            return async_view_paste(id, Web::Clipboard::PasteMode::PlainTextOnly);

        auto input_id = ++m_input_id;
        if (down && !mods && sym == XKB_KEY_Escape && id == m_view) {
            if (auto* tab = find_tab(id)) {
                if (tab->find.get_bool("open"sv).value_or(false))
                    tab->pending_find_escape = input_id;
                else if (tab->info.get_bool("loading"sv).value_or(false))
                    return async_view_stop_loading(id);
            }
        }
        auto event = rune_web_key(code, sym, down, repeat, mods, text);
        RuneLatency::sent(input_id, m_window_key, id);
        async_view_enqueue_key_event(id, input_id, event);
    }

    bool panel_mouse(Web::MouseEvent::Type type, float x, float y, u32 mods, u32 button = 0, RuneInput::WheelEvent wheel = {})
    {
        using enum Web::MouseEvent::Type;
        using enum Web::UIEvents::MouseButton;
        if (type == MouseUp && m_swallow_button == button) {
            m_swallow_button.clear();
            return true;
        }
        if (m_dialog_open || m_locked_view || m_buttons || m_ui_button || (m_info.capture_input && !m_extensions.floating()))
            return false;
        if (m_panel_grab && !m_extensions.panel(m_panel_grab)) {
            m_panel_grab = 0;
            m_panel_buttons = None;
            if (type == MouseUp)
                return true;
        }
        if (!m_panel_grab && type == MouseDown && m_extensions.floating() && !m_extensions.inside(x, y)) {
            m_swallow_button = button;
            m_extensions.dismiss();
            return true;
        }
        auto* panel = m_panel_grab ? m_extensions.panel(m_panel_grab) : m_extensions.hit(x, y);
        if (!panel) {
            if (type == MouseDown)
                m_extensions.focus(0);
            return false;
        }
        if (!panel->accepts_input) {
            if (type == MouseDown)
                m_swallow_button = button;
            return true;
        }
        auto id = panel->id();
        if (m_hovered_view != id) {
            leave_page();
            m_hovered_view = id;
            m_input.set_cursor(0);
        }
        auto b = button == 0 ? Primary : button == 1 ? Middle : Secondary;
        if (type == MouseDown) {
            m_extensions.focus(id);
            m_panel_grab = id;
            m_panel_buttons |= b;
        } else if (type == MouseUp) {
            m_panel_buttons &= ~b;
            if (!m_panel_buttons)
                m_panel_grab = 0;
        }
        auto scale = m_window.scale();
        auto rect = panel->page->rect();
        bool click = type == MouseDown || type == MouseUp;
        Web::MouseEvent event { .type = type,
            .position = { (int)((x - rect.x()) * scale), (int)((y - rect.y()) * scale) },
            .screen_position = { (int)(x * scale), (int)(y * scale) },
            .button = click ? b : None,
            .buttons = m_panel_buttons,
            .modifiers = web_mods(mods),
            .click_count = click ? 1 : 0 };
        if (type == Web::MouseEvent::Type::MouseWheel)
            wheel.apply_to(event);
        async_view_enqueue_mouse_event(id, ++m_input_id, event);
        return true;
    }

    // Chrome and page content share a Wayland input surface. Switching
    // targets inside it does not produce a wl_pointer.leave event.
    void leave_chrome()
    {
        if (!m_over_chrome)
            return;
        m_over_chrome = false;
        derpbird_ui_pointer_leave(m_ui);
        update();
    }

    void leave_page()
    {
        if (!m_hovered_view)
            return;
        if (m_hint_view == m_hovered_view && !m_validation)
            clear_hints();
        Web::MouseEvent leave {};
        leave.type = Web::MouseEvent::Type::MouseLeave;
        async_view_enqueue_mouse_event(m_hovered_view, ++m_input_id, leave);
        m_hovered_view = 0;
    }

    static Web::UIEvents::KeyModifier web_mods(u32 mods)
    {
        return static_cast<Web::UIEvents::KeyModifier>((mods & 10u) | ((mods & 1u) << 2) | ((mods & 4u) >> 2));
    }

    // A transfer can finish after a tab switch or a navigation. Bind the drop
    // to the document under the pointer and re-check it after reading the pipe.
    u64 drop_target(float x, float y)
    {
        if (m_closing || m_locked_view || m_dialog_open || m_tools.is_picking() || !over_page(x, y))
            return 0;
        auto& tab = *page_at(x, y);
        if (!tab.drop_target)
            tab.drop_target = ++s_drop_generation;
        return tab.drop_target;
    }

    void deliver_drop(u64 token, float x, float y, String const& uri_list)
    {
        if (!token || token != drop_target(x, y))
            return;
        auto& tab = *page_at(x, y);
        Vector<URL::URL> urls;
        Vector<Web::HTML::SelectedFile> files;
        for (auto line : uri_list.bytes_as_string_view().split_view('\n')) {
            line = line.trim("\r"sv);
            if (line.is_empty() || line.starts_with('#'))
                continue;
            if (urls.size() >= 100 || line.contains('\0'))
                return;
            auto url = URL::Parser::basic_parse(line);
            if (!url.has_value())
                continue;
            if (url->scheme() == "file"sv) {
                if (!url->serialized_host().is_empty())
                    continue;
                auto path = url->file_path();
                if (path.view().contains('\0') || !LexicalPath::is_absolute_path(path) || !FileSystem::is_regular_file(path))
                    continue;
                auto file = WebView::create_selected_file(path);
                if (file.is_error())
                    continue;
                files.append(file.release_value());
            } else if (!url->scheme().is_one_of("http"sv, "https"sv)) {
                continue;
            }
            urls.append(url.release_value());
        }
        if (urls.is_empty() || tab.pending_drops.size() >= 16)
            return;
        if (tab.id != m_view)
            activate(tab);
        focus_page(true);
        auto rect = tab.page->rect();
        auto scale = m_window.scale();
        // Wayland delivers the file list only after the user commits the drop.
        // Queue the complete gesture in order so the page can handle it first.
        for (auto type : { Web::DragEvent::Type::DragStart, Web::DragEvent::Type::DragMove, Web::DragEvent::Type::Drop }) {
            Web::DragEvent event {};
            event.type = type;
            event.position = { (int)((x - rect.x()) * scale), (int)((y - rect.y()) * scale) };
            event.screen_position = { (int)(x * scale), (int)(y * scale) };
            event.button = Web::UIEvents::MouseButton::Primary;
            event.buttons = type == Web::DragEvent::Type::Drop ? Web::UIEvents::None : event.button;
            event.modifiers = web_mods(m_input.modifiers());
            if (type == Web::DragEvent::Type::DragStart)
                event.files = move(files);
            auto input_id = ++m_input_id;
            if (type == Web::DragEvent::Type::Drop)
                tab.pending_drops.set(input_id, move(urls));
            async_view_enqueue_drag_event(tab.id, input_id, move(event));
        }
    }

    void web_mouse(Web::MouseEvent::Type type, float x, float y, u32 mods, Web::UIEvents::MouseButton button = Web::UIEvents::None, RuneInput::WheelEvent wheel = {})
    {
        auto scale = m_window.scale();
        auto* tab = m_buttons || type == Web::MouseEvent::Type::MouseUp ? find_tab(m_view) : page_at(x, y);
        if (!tab)
            return;
        auto rect = tab->page->rect();
        if (m_hovered_view != tab->id) {
            leave_page();
            m_hovered_view = tab->id;
            m_input.set_cursor(tab->cursor);
        }
        if (type == Web::MouseEvent::Type::MouseMove && tab->id == m_hint_view) {
            if (!m_tip.is_empty() && !m_validation && !m_tip_visible)
                m_hint_timer->restart(AK::Duration::from_milliseconds(600));
            if (!m_link.is_empty() && m_link_right != link_on_right()) {
                m_link_right = !m_link_right;
                schedule_refresh();
            }
        }
        if (type == Web::MouseEvent::Type::MouseDown) {
            bool consecutive = m_last_click.is_valid() && m_last_click.elapsed_milliseconds() < 400
                && m_click_view == tab->id && button == m_click_button && fabsf(x - m_click_x) + fabsf(y - m_click_y) < 10;
            m_click_count = consecutive ? m_click_count + 1 : 1;
            m_click_view = tab->id;
            m_click_button = button;
            m_click_x = x;
            m_click_y = y;
            m_last_click.start();
        }
        Web::MouseEvent event { .type = type,
            .position = { (int)((x - rect.x()) * scale), (int)((y - rect.y()) * scale) },
            .screen_position = { (int)(x * scale), (int)(y * scale) },
            .button = button,
            .buttons = m_buttons,
            .modifiers = web_mods(mods),
            .click_count = button == Web::UIEvents::None ? 0 : m_click_count };
        if (type == Web::MouseEvent::Type::MouseWheel)
            wheel.apply_to(event);
        auto input_id = ++m_input_id;
        RuneLatency::sent(input_id, m_window_key, tab->id);
        async_view_enqueue_mouse_event(tab->id, input_id, event);
    }

    bool set_pointer_lock(u64 id, bool enabled, bool raw)
    {
        if (!enabled && id != m_locked_view)
            return true;
        if (enabled && (m_locked_view || id != m_view || !m_page_focus || !m_window.is_focused() || !over_page(m_input.pointer_x(), m_input.pointer_y())))
            return false;
        if (!m_pointer_lock.set_locked(enabled, raw, m_window.display(), m_window.surface(), m_input.pointer()))
            return false;
        m_locked_view = enabled ? id : 0;
        m_anchor_x = m_input.pointer_x();
        m_anchor_y = m_input.pointer_y();
        m_input.hide_pointer(enabled);
        refresh();
        return true;
    }

    void release_pointer()
    {
        if (auto id = m_locked_view) {
            set_pointer_lock(id, false, false);
            if (m_lock_managed_by_hub)
                async_view_exit_pointer_lock(id);
            else
                async_view_pointer_lock_lost(id);
        }
    }

    RuneWindow::ResizeEdge resize_edge(float x, float y) const
    {
        if (m_locked_view || m_dialog_open || m_info.capture_input || m_buttons || m_ui_button || m_panel_grab)
            return RuneWindow::ResizeEdge::None;
        return m_window.resize_edges_for(x, y, 4);
    }

    ErrorOr<void> connect_input()
    {
        m_pointer_lock.on_lost = [this] { release_pointer(); };
        m_pointer_lock.on_motion = [this](float dx, float dy) {
            auto* tab = find_tab(m_locked_view);
            if (!tab)
                return;
            auto rect = tab->page->rect();
            auto scale = m_window.scale();
            Web::MouseEvent event {};
            event.type = Web::MouseEvent::Type::MouseMove;
            event.position = { (int)((m_anchor_x - rect.x()) * scale), (int)((m_anchor_y - rect.y()) * scale) };
            event.screen_position = { (int)(m_anchor_x * scale), (int)(m_anchor_y * scale) };
            event.locked_pointer_movement = Gfx::FloatPoint { dx * scale, dy * scale };
            event.buttons = m_buttons;
            event.modifiers = web_mods(m_input.modifiers());
            async_view_enqueue_mouse_event(m_locked_view, ++m_input_id, event);
        };
        m_input.on_key = [this](u32 code, u32 sym, bool down, bool repeat, u32 mods, String text) {
            RuneLatency::InputScope trace { m_window_key, m_view, "key" };
            if (down && m_hint_view)
                clear_hints();
            // The compositor may leave focus on the window that initiated
            // Quit. Allow cancellation there, never acceptance on its behalf.
            if (down && sym == XKB_KEY_Escape && !m_dialog_open && m_app.m_quit_view) {
                if (auto* target = m_app.owner(m_app.m_quit_view); target && target != this && target->m_dialogs.cancel_quit_prompt(m_app.m_quit_view))
                    return;
            }
            if (down && sym == XKB_KEY_Escape && m_passwords.suggesting())
                return m_passwords.dismiss_suggestions();
            if (!m_dialog_open && down && sym == XKB_KEY_Escape && m_passkeys.conditional(m_view))
                return m_passkeys.dismiss(m_view, true);
            if (!m_dialog_open && down && sym == XKB_KEY_Escape && m_extensions.floating())
                return m_extensions.dismiss();
            if (m_capture.is_active() && down && sym == XKB_KEY_Escape)
                return m_capture.cancel();
            if (down && sym == XKB_KEY_Escape && m_locked_view)
                return release_pointer();
            if (down && !repeat && mods == RuneInput::MOD_CTRL && (sym == 'q' || sym == 'Q'))
                return m_app.request_quit();
            if (down && !repeat && sym == XKB_KEY_F11) {
                m_extensions.dismiss();
                m_extensions.focus(0);
                if (m_fullscreen)
                    leave_fullscreen();
                else {
                    m_tools.close();
                    focus_page(true);
                    m_window.set_fullscreen(true);
                }
                return;
            }
            if (down && m_fullscreen && sym == XKB_KEY_Escape && !m_dialog_open)
                return leave_fullscreen();
            if (down && m_app_scope.has_value() && mods == RuneInput::MOD_CTRL && (sym == 'l' || sym == 't')) {
                if (!repeat)
                    m_app.app_open_new_tab({}, {});
                return;
            }
            if (down && mods == RuneInput::MOD_CTRL && sym >= '1' && sym <= '9') {
                Vector<Tab*> local;
                for (auto& candidate : m_tabs) {
                    if (candidate->workspace == m_workspace)
                        local.append(candidate.ptr());
                }
                auto target = TabPolicy::shortcut_target_index(local.size(), sym == '9' ? -1 : static_cast<int>(sym - '1'));
                if (target >= 0)
                    activate(*local[target]);
                return;
            }
            if (down && (mods & ~RuneInput::MOD_SHIFT) == RuneInput::MOD_CTRL && (sym == '=' || sym == '+' || sym == '-' || sym == '0' || sym == XKB_KEY_KP_Add || sym == XKB_KEY_KP_Subtract)) {
                JsonObject action;
                action.set("type"sv, sym == '0' ? "tab.zoom-reset"sv : (sym == '-' || sym == XKB_KEY_KP_Subtract) ? "tab.zoom-out"sv
                                                                                                                  : "tab.zoom-in"sv);
                (void)command(action);
                return;
            }
            bool cycle_tab = (mods & RuneInput::MOD_CTRL) && (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab);
            bool previous_tab = mods == RuneInput::MOD_CTRL && (sym == XKB_KEY_Page_Up || sym == XKB_KEY_KP_Page_Up);
            bool next_tab = mods == RuneInput::MOD_CTRL && (sym == XKB_KEY_Page_Down || sym == XKB_KEY_KP_Page_Down);
            if (down && (cycle_tab || previous_tab || next_tab)) {
                auto index = index_of(m_view);
                if (!index.has_value() || m_tabs.is_empty())
                    return;
                bool backwards = previous_tab || (mods & RuneInput::MOD_SHIFT);
                for (size_t i = 1; i < m_tabs.size(); ++i) {
                    auto& target = *m_tabs[(*index + (backwards ? m_tabs.size() - i : i)) % m_tabs.size()];
                    if (target.workspace == m_workspace)
                        return activate(target);
                }
                return;
            }
            if (down && mods == (RuneInput::MOD_CTRL | RuneInput::MOD_SHIFT) && (sym == 't' || sym == 'T')) {
                (void)reopen();
                return;
            }
            if (down && !m_page_focus && mods == RuneInput::MOD_ALT && (sym == XKB_KEY_Left || sym == XKB_KEY_Right))
                return async_view_traverse_the_history_by_delta(m_view, sym == XKB_KEY_Left ? -1 : 1);
            if (down && !repeat && (mods & RuneInput::MOD_CTRL) && !(mods & (RuneInput::MOD_META | RuneInput::MOD_ALT)) && (sym == 'n' || sym == 'N')) {
                if (auto result = m_app.open({}, m_private || (mods & RuneInput::MOD_SHIFT)); result.is_error())
                    warnln("Cannot open window: {}", result.error());
                return;
            }
            if (down && (sym == XKB_KEY_F5 || ((mods & RuneInput::MOD_CTRL) && (sym == 'r' || sym == 'R'))))
                return async_view_reload(m_view, mods & RuneInput::MOD_SHIFT ? WebView::BypassCache::Yes : WebView::BypassCache::No);
            if (sym == XKB_KEY_F12 && down) {
                m_tools.toggle(m_view);
                return;
            }
            if (mods == RuneInput::MOD_CTRL && down && !repeat && !m_dialog_open && (sym == 'h' || sym == 'j')) {
                (void)open_browser_page(sym == 'h' ? "history"sv : "downloads"sv);
                return;
            }
            if (down && !m_dialog_open && ((sym == XKB_KEY_F3 && !(mods & ~RuneInput::MOD_SHIFT))
                    || ((sym == 'g' || sym == 'G') && (mods & ~RuneInput::MOD_SHIFT) == RuneInput::MOD_CTRL))) {
                JsonObject action;
                action.set("type"sv, mods & RuneInput::MOD_SHIFT ? "tab.find-previous"sv : "tab.find-next"sv);
                (void)command(action);
                return;
            }
            if (mods == RuneInput::MOD_CTRL && down && (sym == 't' || sym == 'w' || sym == 'f' || sym == 'd')) {
                JsonObject action;
                action.set("type"sv, sym == 't' ? "tab.create"sv : sym == 'w' ? "tab.close"sv
                        : sym == 'd'                                          ? "tab.bookmark"sv
                                                                              : "tab.find"sv);
                (void)command(action);
                return;
            }
            if (mods == RuneInput::MOD_CTRL && sym == 'l') {
                m_extensions.dismiss();
                m_extensions.focus(0);
                m_tools.set_focused(false);
                if (down) {
                    focus_page(false);
                    derpbird_ui_push_json(m_ui, 12, nullptr, 0);
                    update();
                }
                return;
            }
            if (m_page_menus.has_open_menu() || m_dialog_open) {
                derpbird_ui_key(m_ui, code, sym, down, repeat, mods, text.bytes().data(), text.bytes().size());
                update();
                return;
            }
            if (m_extensions.menu_open())
                return;
            if (down && !repeat && m_view && !m_locked_view) {
                auto const& catalog = m_app.m_extensions;
                auto shortcut = match_extension_shortcut(m_private ? catalog.private_shortcuts.span() : catalog.shortcuts.span(), code, sym, mods);
                if (shortcut.has_value()) {
                    m_extensions.dismiss();
                    return async_extension_command_activated(m_view, *shortcut);
                }
            }
            if (!m_dialog_open && m_extensions.popup() && !m_extensions.popup()->accepts_input)
                return;
            if (!m_dialog_open && m_extensions.focused())
                return send_web_key(m_extensions.focused(), code, sym, down, repeat, mods, text);
            if (m_tools.handle_key(code, sym, down, repeat, mods, text))
                return;
            if (!m_page_focus) {
                derpbird_ui_key(m_ui, code, sym, down, repeat, mods, text.bytes().data(), text.bytes().size());
                update();
                return;
            }
            send_web_key(m_view, code, sym, down, repeat, mods, text);
        };
        m_input.on_button = [this](float x, float y, u32 button, bool down, u32 mods) {
            RuneLatency::InputScope trace { m_window_key, m_view, "button" };
            if (down && m_hint_view)
                clear_hints();
            if (button == RuneInput::BUTTON_LEFT) {
                bool was_grabbed = exchange(m_window_grab, false);
                if (!down && was_grabbed)
                    return;
                if (down && m_input.seat()) {
                    auto edge = resize_edge(x, y);
                    if (edge != RuneWindow::ResizeEdge::None) {
                        m_window_grab = true;
                        m_window.start_resize(m_input.seat(), m_input.serial(), edge);
                        return;
                    }
                }
            }
            if (panel_mouse(down ? Web::MouseEvent::Type::MouseDown : Web::MouseEvent::Type::MouseUp, x, y, mods, button))
                return;
            if (!m_buttons && !m_ui_button && !m_info.capture_input && m_tools.handle_pointer_button(x, y, button, down, mods))
                return;
            if (down)
                m_tools.set_focused(false);
            bool ui_touched = false;
            if (down && !m_buttons && !m_ui_button) {
                if (!m_info.capture_input && split_for(m_view)) {
                    for (auto& tab : m_tabs) {
                        if (tab->page->is_visible() && tab->page->rect().contains((int)x, (int)y)) {
                            activate(*tab);
                            break;
                        }
                    }
                }
                bool page = over_page(x, y);
                // The suggestion belongs to the focused field. Route its click
                // to Rune without blurring the document that owns the field.
                auto* active = find_tab(m_view);
                if (!page && m_passwords.suggesting() && active && active->page->rect().contains((int)x, (int)y)) {
                    m_ui_button = true;
                } else {
                    m_passwords.dismiss_suggestions();
                    if (m_page_focus != page) {
                        focus_page(page);
                        ui_touched = true;
                    }
                }
            }
            // A context menu can take keyboard focus between a page press
            // and its release. Finish the gesture at its original target.
            if (m_buttons || (!m_ui_button && m_page_focus)) {
                using enum Web::UIEvents::MouseButton;
                auto b = button == 0 ? Primary : button == 1 ? Middle
                    : button == 2                            ? Secondary
                    : button == 8                            ? Backward
                                                             : Forward;
                if (down)
                    m_buttons |= b;
                else
                    m_buttons &= ~b;
                web_mouse(down ? Web::MouseEvent::Type::MouseDown : Web::MouseEvent::Type::MouseUp, x, y, mods, b);
                if (ui_touched)
                    update();
            } else {
                m_ui_button = down;
                derpbird_ui_pointer_button(m_ui, x, y, button, down, mods);
                update();
            }
        };
        m_input.on_move = [this](float x, float y, u32 mods) {
            RuneLatency::InputScope trace { m_window_key, m_view, "motion" };
            if (m_locked_view)
                return;
            m_resize_cursor = RuneWindow::cursor_for_resize_edges(resize_edge(x, y));
            if (m_resize_cursor.has_value()) {
                leave_page();
                leave_chrome();
                m_input.set_cursor(*m_resize_cursor);
                return;
            }
            if (panel_mouse(Web::MouseEvent::Type::MouseMove, x, y, mods))
                return leave_chrome();
            if (!m_buttons && !m_ui_button && !m_info.capture_input) {
                if (m_tools.hit_test(x, y))
                    leave_chrome();
                if (m_tools.handle_pointer_move(x, y, mods))
                    return leave_page();
            }
            if (m_buttons || (!m_ui_button && over_page(x, y))) {
                web_mouse(Web::MouseEvent::Type::MouseMove, x, y, mods);
                return leave_chrome();
            }
            leave_page();
            m_over_chrome = true;
            derpbird_ui_pointer_move(m_ui, x, y, mods);
            bool outside = x < 0 || y < 0 || x >= m_window.width() || y >= m_window.height();
            // Coalesce motion until the next frame, but start Wayland DnD
            // before a subsequent button-up can invalidate the press serial.
            if ((m_ui_button && outside) || !m_layer.defer_hover())
                update();
            else
                track_redraw_wait();
        };
        m_input.on_wheel = [this](float x, float y, RuneInput::WheelEvent wheel, u32 mods) {
            RuneLatency::InputScope trace { m_window_key, m_view, "wheel" };
            if (m_hint_view)
                clear_hints();
            if (panel_mouse(Web::MouseEvent::Type::MouseWheel, x, y, mods, 0, wheel))
                return;
            if (!m_info.capture_input && m_tools.handle_pointer_wheel(x, y, wheel.dx, wheel.dy, mods))
                return;
            if (over_page(x, y)) {
                m_passwords.dismiss_suggestions();
                return web_mouse(Web::MouseEvent::Type::MouseWheel, x, y, mods, Web::UIEvents::None, wheel);
            }
            if (wheel.phase == Web::ScrollGesturePhase::Ended)
                return;
            derpbird_ui_pointer_wheel(m_ui, x, y, wheel.dx, wheel.dy, mods);
            update();
        };
        m_input.on_leave = [this] {
            m_resize_cursor.clear();
            leave_page();
            m_tools.handle_pointer_leave();
            m_over_chrome = false;
            derpbird_ui_pointer_leave(m_ui);
            update();
        };
        m_input.on_tab_drag = [this](RuneInput::TabDrag event, float x, float y) {
            return handle_tab_drag(event, x, y);
        };
        m_input.drop_target = [this](float x, float y) { return drop_target(x, y); };
        m_input.on_drop = [this](u64 target, float x, float y, String list) { deliver_drop(target, x, y, list); };
        TRY(m_input.open(m_window.display(), m_window.surface()));
        m_tools.on_ime_change = [this] { update_ime(); };
        m_ime.on_preedit = [this](u64 target, String text, i32 begin, i32 end) { receive_ime(target, move(text), begin, end, true); };
        m_ime.on_commit = [this](u64 target, String text, i32 start, i32 length) { receive_ime(target, move(text), start, length, false); };
        m_ime.open(m_window.display(), m_input.seat(), m_window.surface());
        return {};
    }

    ErrorOr<void> open_browser_page(StringView name)
    {
        if (name == "downloads"sv) {
            m_services.show_downloads();
            return {};
        }
        if (!name.is_one_of("history"sv, "bookmarks"sv, "settings"sv) && !(name == "extensions"sv && !m_private))
            return Error::from_string_literal("Unknown browser page");
        auto url = URL::Parser::basic_parse(TRY(String::formatted("about:{}", name))).release_value();
        for (auto& tab : m_tabs) {
            if (tab->workspace == m_workspace && tab->url == url) {
                activate(*tab);
                focus_page(true);
                return {};
            }
        }
        (void)TRY(new_tab(move(url), true));
        return {};
    }

    void set_drag_candidate(u64 id)
    {
        auto value = id ? String::number(id) : String {};
        derpbird_ui_push_json(m_ui, 20, value.bytes().data(), value.bytes().size());
    }

    bool handle_tab_drag(RuneInput::TabDrag event, float x, float y)
    {
        using enum RuneInput::TabDrag;
        if (event == Leave) {
            set_drag_candidate(0);
            m_preview_tabs.clear();
            m_preview_id = 0;
            refresh();
            return true;
        }
        if (m_closing || m_popup || m_app_scope.has_value() || m_dialog_open)
            return false;
        RuneBrowser* source = nullptr;
        for (auto& window : m_app.m_windows) {
            if (window->m_dragged_tab && window->m_private == m_private && window->m_agent_id == m_agent_id)
                source = window.ptr();
        }
        if (!source)
            return false;
        auto id = source->m_dragged_tab;
        auto* root = source->find_tab(id);
        if (!root)
            return false;
        if (event == Drop) {
            if (m_preview_id != id)
                return false;
            // The receiving surface never saw a pointer press. Commit its
            // projection before activation can change focus or tab geometry.
            update();
            u8 mode = 0;
            size_t length = 0;
            auto* bytes = derpbird_ui_drop_tab(m_ui, &mode, &length);
            auto anchor = bytes ? StringView { ReadonlyBytes { bytes, length } }.to_number<u64>().value_or(0) : 0;
            auto placement = mode == 1 ? "before"sv : mode == 2 ? "inside"sv : "after"sv;
            m_preview_tabs.clear();
            if (source->transfer_tab(*root, m_window_id, true, anchor, placement).is_error())
                return false;
            m_preview_id = 0;
            update();
            return true;
        }
        if (!m_preview_id) {
            m_preview_id = id;
            set_drag_candidate(id);
            if (source != this) {
                for (auto const& item : source->m_tabs) {
                    if (item->id != id && (item->parent != id || item->workspace != root->workspace))
                        continue;
                    auto info = item->info;
                    info.set("id"sv, String::number(item->id));
                    info.set("active"sv, false);
                    info.set("pinned"sv, item->pinned);
                    info.set("workspace"sv, m_workspace);
                    if (item->id != id)
                        info.set("parentId"sv, String::number(id));
                    if (item->drag_icon)
                        (void)upload_image(m_ui, String::number(item->id), *item->drag_icon);
                    m_preview_tabs.append(move(info));
                }
                // Project the dragged group on the first frame. Publishing a
                // separate frame first would flash it at the end of the list.
                derpbird_ui_pointer_move(m_ui, x, y, 0);
                refresh();
                return true;
            }
        }
        derpbird_ui_pointer_move(m_ui, x, y, 0);
        if (!m_layer.defer_hover())
            update();
        else
            track_redraw_wait();
        return true;
    }

    ErrorOr<void> command(JsonObject const& data)
    {
        auto type = data.get_string("type"sv).value_or(String {});
        auto id = data.get_string("tabId"sv).value_or(String::number(m_view)).to_number<u64>().value_or(0);
        auto* tab = find_tab(id);
        if (!tab)
            return Error::from_string_literal("Unknown tab");

        if (type == "downloads.dismiss"sv && m_app_scope.has_value()) {
            if (auto download = data.get_string("id"sv).value_or({}).to_number<u64>(); download.has_value() && m_app_downloads.remove(*download))
                refresh();
            return {};
        }
        if (type == "tab.unload"sv)
            return unload(*tab);
        if (!tab->has_view() && type.is_one_of("tab.reload"sv, "tab.back"sv, "tab.forward"sv)) {
            auto action = type == "tab.back"sv ? RestoreAction::Back : type == "tab.forward"sv ? RestoreAction::Forward : RestoreAction::Current;
            return ensure_loaded(*tab, action);
        }
        if (!tab->has_view() && type.is_one_of("tab.inspect"sv, "tab.pin"sv, "tab.zoom-in"sv, "tab.zoom-out"sv, "tab.zoom-reset"sv)) {
            TRY(ensure_loaded(*tab));
            id = tab->id;
        }
        if (type == "tab.site-settings"sv && id == m_view) {
            m_site_settings.open(id, view_description(id));
            return {};
        }
        if (type == "browser.open-page"sv)
            return open_browser_page(data.get_string("page"sv).value_or(String {}));
        if (type == "sources.page"sv || type == "sources.toggle"sv) {
            auto cmd = data;
            if (type == "sources.toggle"sv) {
                cmd.set("tabId"sv, m_page_sources.get("tabId"sv).value_or(JsonValue {}));
                cmd.set("url"sv, m_page_sources.get("url"sv).value_or(JsonValue {}));
                cmd.set("revision"sv, m_page_sources.get(data.get_string("kind"sv) == "scripts"sv ? "scriptRevision"sv : "styleRevision"sv).value_or(JsonValue {}));
            }
            auto result = m_sources.page(tab->url, String::number(m_view), m_private, cmd);
            m_page_sources = {};
            if (result.is_error())
                m_page_sources.set("error"sv, MUST(String::formatted("{}", result.error())));
            else
                m_page_sources = result.release_value();
            auto json = m_page_sources.serialized();
            derpbird_ui_push_json(m_ui, 11, json.bytes().data(), json.bytes().size());
            update();
            return {};
        }
        if (m_capture.command(data, m_view))
            return {};
        if (type == "window.stop-sharing"sv) {
            for (auto& item : m_tabs)
                m_app.m_sharing.stop(item->id);
            return {};
        }
        if (type == "window.client-frame"sv) {
            m_client_frame = data.get_bool("value"sv).value_or(m_client_frame);
            refresh();
            return {};
        }
        if (type == "window.focus"sv) {
            for (auto& window : m_app.m_windows) {
                if (window->m_private == m_private && window->m_session_id.has_value() && window->m_window_id == data.get_string("windowId"sv).value_or(String {})) {
                    m_window.activate_window(window->m_window, m_input.seat(), m_input.serial());
                    return {};
                }
            }
            return Error::from_string_literal("Unknown window");
        }
        if (type == "window.rename"sv || type == "window.set-primary"sv || type == "window.reopen"sv || type == "window.forget"sv) {
            if (!can_name())
                return Error::from_string_literal("Unavailable for this window");
            if (type == "window.rename"sv) {
                auto name = data.get("name"sv);
                if (!name.has_value() || !(name->is_null() || name->is_string()))
                    return Error::from_string_literal("Invalid window name");
                TRY(m_session.set_window_name(*m_session_id, name->is_string() ? Optional<String> { name->as_string() } : Optional<String> {}));
                update_app_id();
            } else if (type == "window.set-primary"sv) {
                auto value = data.get_bool("value"sv);
                if (!value.has_value())
                    return Error::from_string_literal("Missing primary window state");
                TRY(m_session.set_primary_window(*value ? m_session_id : Optional<SessionWindowId> {}));
            } else {
                auto target = data.get_string("windowId"sv).value_or(String {}).to_number<SessionWindowId>();
                if (!target.has_value())
                    return Error::from_string_literal("Missing window ID");
                if (type == "window.forget"sv)
                    TRY(m_session.forget_closed_window(*target));
                else {
                    auto plan = TRY(m_session.reopen_closed_window(*target));
                    if (!plan.has_value())
                        return Error::from_string_literal("Window no longer available");
                    return m_app.open({}, false, {}, move(plan));
                }
            }
            for (auto& window : m_app.m_windows) {
                if (window.ptr() == this)
                    window->refresh();
                else
                    window->schedule_refresh();
            }
            return {};
        }
        if (type == "window.new"sv) {
            Vector<URL::URL> urls;
            if (auto value = data.get_string("url"sv); value.has_value() && !value->is_empty()) {
                auto url = WebView::sanitize_url(*value);
                if (!url.has_value())
                    return Error::from_string_literal("Invalid window URL");
                urls.append(url.release_value());
            }
            return m_app.open(move(urls), data.get_bool("private"sv).value_or(m_private), data.get_string("agentId"sv).value_or(String {}));
        }
        if (m_page_menus.command(data) || m_preferences.command(data) || m_bookmarks.command(data, id, tab->info) || m_services.command(data, id) || m_dialogs.command(data))
            return {};
        if (type == "script.command"sv) {
            auto command_id = data.get_string("id"sv);
            auto event = data.get_object("event"sv);
            if (id != m_view || !command_id.has_value() || !event.has_value())
                return Error::from_string_literal("Userscript command target changed");
            for (auto flag : { "keyboard"sv, "ctrlKey"sv, "altKey"sv, "shiftKey"sv, "metaKey"sv }) {
                if (!event->get_bool(flag).has_value())
                    return Error::from_string_literal("Invalid userscript command event");
            }
            auto key = event->get_string("key"sv);
            if (!key.has_value() || key->bytes().size() > 64)
                return Error::from_string_literal("Invalid command key");
            JsonObject payload;
            payload.set("id"sv, *command_id);
            payload.set("event"sv, *event);
            request(id, "scripts.invoke"_string, move(payload), {});
            return {};
        }
        if (type == "tab.reopen"sv)
            return reopen();
        if (type == "tab.tree-move"sv || type == "tab.ungroup"sv) {
            auto ungroup = type == "tab.ungroup"sv;
            auto target = ungroup ? tab->parent : data.get_string("targetId"sv).value_or(String {}).to_number<u64>().value_or(0);
            if (ungroup && !target)
                return {};
            auto* other = find_tab(target);
            if (!other)
                return Error::from_string_literal("Unknown drop target");
            return move_group(*tab, *other, ungroup ? "after"_string : data.get_string("placement"sv).value_or(String {}));
        }
        if (type == "tab.move"sv) {
            auto position = data.get_integer<size_t>("index"sv);
            auto source_idx = index_of(id);
            if (!source_idx.has_value())
                return Error::from_string_literal("Unknown tab");
            size_t index = 0;
            for (auto& other : m_tabs) {
                if (other->workspace == tab->workspace && position == index++) {
                    auto other_idx = index_of(other->id);
                    if (!other_idx.has_value())
                        return Error::from_string_literal("Invalid tab position");
                    return move_group(*tab, *other, *source_idx < *other_idx ? "after"sv : "before"sv);
                }
            }
            return Error::from_string_literal("Invalid tab position");
        }
        if (type.is_one_of("tab.close-others"sv, "tab.close-right"sv, "tab.close-group"sv)) {
            // Discarded tabs close synchronously, potentially removing the group
            // parent and changing the remaining tabs' parent or position.
            auto anchor_idx = index_of(id);
            if (!anchor_idx.has_value())
                return Error::from_string_literal("Unknown tab");
            Vector<u64> closing;
            for (size_t i = m_tabs.size(); i-- > 0;) {
                auto& other = *m_tabs[i];
                if (other.pinned || other.workspace != tab->workspace)
                    continue;
                if (type == "tab.close-group"sv ? other.parent == id || other.id == id
                                                : other.id != id && (type == "tab.close-others"sv || i > *anchor_idx))
                    closing.append(other.id);
            }
            for (auto target : closing) {
                if (find_tab(target))
                    request_tab_close(target);
            }
            return {};
        }
        if (type == "tab.start-drag"sv) {
            if (m_ui_button && !m_popup && !m_app_scope.has_value() && m_input.start_tab_drag()) {
                m_dragged_tab = id;
                m_ui_button = false;
                set_drag_candidate(0);
                derpbird_ui_pointer_button(m_ui, -1, -1, 0, false, 0);
                update();
            }
            return {};
        }
        if (type == "tab.move-to-window"sv)
            return transfer_tab(*tab, data.get_string("targetWindowId"sv).value_or(String {}));
        if (type == "tab.split"sv) {
            auto target = data.get_string("targetId"sv).value_or(String {}).to_number<u64>().value_or(0);
            auto* other = find_tab(target);
            auto edge = data.get_string("edge"sv).value_or(String {});
            if (!other || other == tab || other->workspace != tab->workspace || other->pinned || tab->pinned || !edge.is_one_of("top"sv, "bottom"sv, "left"sv, "right"sv))
                return Error::from_string_literal("Invalid split");
            TRY(ensure_loaded(*tab));
            id = tab->id;
            TRY(ensure_loaded(*other));
            target = other->id;
            unsplit(target);
            unsplit(id);
            detach_tree(*tab);
            detach_tree(*other);
            bool before = edge.is_one_of("left"sv, "top"sv);
            m_splits.append({ before ? id : target, before ? target : id, edge.is_one_of("top"sv, "bottom"sv) });
            auto& split = m_splits.last();
            auto first_idx = index_of(split.first);
            auto second_idx = index_of(split.second);
            if (!first_idx.has_value() || !second_idx.has_value()) {
                m_splits.take_last();
                return Error::from_string_literal("Invalid split");
            }
            auto position = min(*first_idx, *second_idx);
            auto first = m_tabs.take(*first_idx);
            auto adjusted_second_idx = index_of(split.second);
            if (!adjusted_second_idx.has_value()) {
                m_tabs.insert(position, move(first));
                m_splits.take_last();
                return Error::from_string_literal("Invalid split");
            }
            auto second = m_tabs.take(*adjusted_second_idx);
            m_tabs.insert(position, move(first));
            m_tabs.insert(position + 1, move(second));
            save_split(split);
            save_order();
            if (m_view == id)
                refresh();
            else
                activate(*tab);
            return {};
        }
        if (type == "split.switch"sv || type == "split.resize"sv) {
            auto* split = split_for(id);
            if (!split)
                return Error::from_string_literal("Tab is not split");
            if (type == "split.switch"sv)
                split->vertical = !split->vertical;
            else {
                auto value = data.get("ratio"sv).value_or(JsonValue {});
                auto ratio = value.get_double_with_precision_loss().value_or(0);
                if (!(ratio >= .2 && ratio <= .8))
                    return Error::from_string_literal("Invalid split ratio");
                split->ratio = ratio;
            }
            save_split(*split);
            refresh();
            return {};
        }
        if (type.is_one_of("tab.create"sv, "tab.create-input"sv, "tab.navigate"sv, "tab.navigate-input"sv, "tab.new-child"sv, "tab.duplicate"sv)) {
            if (data.get_bool("private"sv).value_or(m_private) != m_private)
                return Error::from_string_literal("Wrong privacy context");
            if (type == "tab.new-child"sv && tab->pinned)
                return Error::from_string_literal("Cannot group pinned tabs");
            auto text = type == "tab.duplicate"sv ? tab->info.get_string("url"sv) : data.get_string("url"sv);
            Optional<URL::URL> url;
            if (text.has_value()) {
                url = type.is_one_of("tab.navigate-input"sv, "tab.create-input"sv)
                    ? WebView::sanitize_url(*text, m_bookmarks.settings().search_engine_settings().engine)
                    : URL::Parser::basic_parse(*text);
                if (!url.has_value() || !is_public_navigation_url(*url))
                    return Error::from_string_literal("Unsupported navigation URL");
            }
            if (type.is_one_of("tab.navigate"sv, "tab.navigate-input"sv)) {
                if (!tab->has_view())
                    return ensure_loaded(*tab, RestoreAction::Navigate, move(url));
                if (id == m_view)
                    focus_page(true);
                async_view_load(id, url, Web::Bindings::NavigationHistoryBehavior::Auto);
            } else {
                Optional<WebView::SessionHistorySnapshot> history;
                if (type == "tab.duplicate"sv)
                    history = tab_history(*tab);
                (void)TRY(new_tab(move(url), true, type == "tab.new-child"sv ? id : 0, nullptr, {}, {}, move(history)));
                if (!text.has_value()) {
                    focus_page(false);
                    derpbird_ui_push_json(m_ui, 12, nullptr, 0);
                    update();
                }
            }
        } else if (type == "tab.activate"sv) {
            activate(*tab);
            if (m_view != tab->id)
                return Error::from_string_literal("Could not activate tab");
        } else if (type == "tab.close"sv)
            request_tab_close(id);
        else if (type == "tab.back"sv || type == "tab.forward"sv)
            async_view_traverse_the_history_by_delta(id, type == "tab.back"sv ? -1 : 1);
        else if (type == "tab.reload"sv)
            async_view_reload(id, WebView::BypassCache::No);
        else if (type == "tab.stop"sv) {
            if (tab->has_view())
                async_view_stop_loading(id);
        } else if (type == "tab.zoom-in"sv)
            async_view_zoom_in(id);
        else if (type == "tab.zoom-out"sv)
            async_view_zoom_out(id);
        else if (type == "tab.zoom-reset"sv)
            async_view_reset_zoom(id);
        else if (type == "tab.mute"sv) {
            bool muted = tab->info.get_bool("muted"sv).value_or(false);
            if (data.get_bool("value"sv).value_or(!muted) == muted)
                return {};
            if (tab->has_view())
                async_view_toggle_page_mute_state(id);
            else {
                tab->toggle_mute_on_restore = !tab->toggle_mute_on_restore;
                tab->info.set("muted"sv, !muted);
                refresh(id);
            }
        } else if (type == "tab.pin"sv) {
            pin(*tab, data.get_bool("value"sv).value_or(!tab->pinned));
        } else if (type == "tab.inspect"sv) {
            m_tools.open(id);
        } else if (type == "tab.find-end"sv) {
            tab->selection_request = 0;
            tab->pending_find_escape = 0;
            tab->find.set("open"sv, false);
            tab->find.set("currentMatchIndex"sv, 0);
            tab->find.remove("totalMatchCount"sv);
            if (tab->has_view())
                async_view_find_in_page_end(id);
            if (id == m_view)
                focus_page(true);
            refresh();
        } else if (type.bytes_as_string_view().is_one_of("tab.find"sv, "tab.find-query"sv, "tab.find-next"sv, "tab.find-previous"sv)) {
            if (!tab->has_view())
                return Error::from_string_literal("Cannot search an unloaded tab");
            bool was_open = tab->find.get_bool("open"sv).value_or(false);
            tab->selection_request = 0;
            tab->pending_find_escape = 0;
            tab->find.set("open"sv, true);
            tab->find.set("tabId"sv, String::number(id));
            if (type == "tab.find-query"sv) {
                tab->find.set("caseSensitive"sv, data.get_bool("caseSensitive"sv).value_or(false));
                set_find_query(*tab, data.get_string("query"sv).value_or(String {}));
            } else {
                if (id == m_view && (type == "tab.find"sv || !was_open)) {
                    if (type == "tab.find"sv) {
                        tab->selection_request = ++m_request_id;
                        async_view_request_selected_text(id, tab->selection_request);
                    }
                    focus_page(false);
                    derpbird_ui_push_json(m_ui, 13, nullptr, 0);
                }
                auto query = tab->find.get_string("query"sv).value_or(String {});
                if (!query.is_empty()) {
                    if (!was_open || type == "tab.find"sv)
                        set_find_query(*tab, query);
                    if (type == "tab.find-next"sv)
                        async_view_find_in_page_next_match(id);
                    else if (type == "tab.find-previous"sv)
                        async_view_find_in_page_previous_match(id);
                }
            }
            refresh();
        } else if (type.bytes_as_string_view().starts_with("workspace."sv))
            return workspace_command(data, type, *tab);
        else if (type == "window.minimize"sv)
            m_window.minimize();
        else if (type == "window.maximize"sv)
            m_window.set_maximized(!m_window.is_maximized());
        else if (type == "window.move"sv) {
            // A compositor grab can consume button-up. Don't leave the
            // next pointer event captured by the tab strip.
            m_window_grab = true;
            m_ui_button = false;
            m_window.start_move(m_input.seat(), m_input.serial());
        } else if (type == "app.quit"sv)
            m_app.request_quit();
        else if (type == "window.close"sv)
            m_window.on_close();
        else
            return Error::from_string_literal("Unsupported browser command");
        return {};
    }

    bool handle_notice(JsonObject const& data)
    {
        auto type = data.get_string("type"sv);
        if (type == "notice.dismiss-cpu"sv) {
            m_app.m_cpu_notice_dismissed = true;
            m_app.refresh_notices();
        } else if (type == "notice.report-cpu"sv) {
            (void)new_tab(WebView::new_bug_report_url({
                .disable_sandbox = m_app.m_state.sandbox_is_disabled ? WebView::DisableSandbox::Yes : WebView::DisableSandbox::No,
                .gpu_painting_enabled = m_app.m_state.gpu_painting_enabled,
            }), true);
        } else if (type == "notice.remote-help"sv) {
            (void)new_tab(URL::Parser::basic_parse("https://github.com/LadybirdBrowser/ladybird/blob/master/Documentation/DevTools.md"sv).release_value(), true);
        } else if (type == "notice.remote-client"sv) {
            if (m_app.m_state.devtools_enabled && m_app.m_can_launch_client)
                async_launch_devtools_client();
        } else if (type == "notice.remote-disable"sv) {
            // Hub exposes a toggle. Two clicks before acknowledgement must never re-enable it.
            if (m_app.m_state.devtools_enabled && !m_app.m_disabling_devtools) {
                m_app.m_disabling_devtools = true;
                async_toggle_devtools_enabled();
            }
        } else {
            return false;
        }
        return true;
    }

    bool handle_crash_review(JsonObject const& data)
    {
        if (data.get_string("type"sv) == "tab.review-crash"sv) {
            auto id = data.get_string("tabId"sv).value_or({}).to_number<u64>().value_or(0);
            auto* tab = find_tab(id);
            if (tab && tab->page->is_visible() && m_crash_report.has_report(id)) {
                activate(*tab);
                (void)m_crash_report.open_review(id);
            }
            return true;
        }
        return m_crash_report.answer(m_view, data);
    }

    void drain_requests()
    {
        auto info = m_info;
        if (m_resize_cursor.has_value())
            m_input.set_cursor(*m_resize_cursor);
        else if (auto* hovered = find_tab(m_hovered_view); hovered && !info.capture_input)
            m_input.set_cursor(hovered->cursor);
        else
            m_input.set_cursor(info.cursor);
        if (info.has_clipboard) {
            size_t len = 0;
            auto* ptr = derpbird_ui_clipboard_ptr(m_ui, &len);
            if (ptr && len)
                m_input.copy(String::from_utf8_with_replacement_character(StringView { ReadonlyBytes { ptr, len } }));
        }
        if (info.has_commands) {
            size_t len = 0;
            auto* ptr = derpbird_ui_commands_ptr(m_ui, &len);
            ByteString bytes { reinterpret_cast<char const*>(ptr), len };
            derpbird_ui_commands_clear(m_ui);
            for (auto line : bytes.view().split_view('\n')) {
                auto json = JsonValue::from_string(line);
                if (!json.is_error() && json.value().is_object()
                    && !m_proxy_editor.command(json.value().as_object(), m_private || m_closing || m_app.m_state.profile_is_temporary)
                    && !m_services.handle_local_drag(json.value().as_object())
                    && !m_extensions.command(json.value().as_object(), m_view, m_private)
                    && !handle_notice(json.value().as_object())
                    && !handle_crash_review(json.value().as_object())
                    && !m_website_report.answer(json.value().as_object())
                    && !m_passkeys.answer(m_view, json.value().as_object())
                    && !m_site_settings.command(json.value().as_object())
                    && !m_dialogs.handle_extension_answer(json.value().as_object())
                    && !m_passwords.sign_in(json.value().as_object())
                    && !m_passwords.handle(json.value().as_object(), m_profile, m_app.m_state.profile_identity,
                        m_private || m_closing || !m_agent_id.is_empty() || m_app.m_state.profile_is_temporary))
                    (void)command(json.value().as_object());
                if (m_closing || !m_ui)
                    return;
            }
        }
        if (info.paste_target) {
            m_input.paste([weak = make_weak_ptr(), target = info.paste_target](String text) {
                if (!weak || weak->m_closing || !weak->m_ui)
                    return;
                derpbird_ui_paste(weak->m_ui, target, text.bytes().data(), text.bytes().size());
                weak->update();
            });
        }
    }

    struct Split {
        u64 first;
        u64 second;
        bool vertical;
        double ratio { 0.5 };
        bool contains(u64 id) const { return first == id || second == id; }
    };

    Split* split_for(u64 id)
    {
        for (auto& split : m_splits) {
            if (split.contains(id))
                return &split;
        }
        return nullptr;
    }

    void save_split(Split const& split)
    {
        auto first = m_session.session_tab_id_for_view(split.first);
        auto second = m_session.session_tab_id_for_view(split.second);
        if (first.has_value() && second.has_value())
            m_preferences.save_split(*first, RunePreferences::SavedSplit { *second, split.vertical, split.ratio });
    }

    void restore_splits()
    {
        for (auto& first : m_tabs) {
            auto key = m_session.session_tab_id_for_view(first->id);
            if (!key.has_value() || first->pinned || split_for(first->id))
                continue;
            auto split = m_preferences.load_split(*key);
            if (!split.has_value())
                continue;
            auto* second = find_tab(m_session.view_id_for_session_tab(split->second).value_or(0));
            if (!second || second == first.ptr() || second->pinned || split_for(second->id) || second->workspace != first->workspace)
                continue;
            m_splits.append({ first->id, second->id, split->vertical, split->ratio });
        }
    }

    void unsplit(u64 id)
    {
        auto* split = split_for(id);
        if (!split)
            return;
        if (auto key = m_session.session_tab_id_for_view(split->first); key.has_value())
            m_preferences.save_split(*key, {});
        m_splits.remove_first_matching([&](auto& pair) { return pair.contains(id); });
    }

    Optional<size_t> index_of(u64 id) const
    {
        return m_tabs.find_first_index_if([id](auto const& tab) { return tab->id == id; });
    }

    void insert_after_parent(Tab& child, Tab& parent)
    {
        auto child_idx = index_of(child.id);
        if (!child_idx.has_value())
            return;
        auto item = m_tabs.take(*child_idx);
        auto root = parent.parent ? parent.parent : parent.id;
        auto* pair = split_for(root);
        child.parent = pair ? pair->first : root;
        auto anchor = index_of(pair ? pair->second : root);
        size_t position = anchor.has_value() ? *anchor + 1 : m_tabs.size();
        while (position < m_tabs.size() && m_tabs[position]->parent == child.parent)
            ++position;
        m_tabs.insert(position, move(item));
    }

    ErrorOr<void> move_group(Tab& source, Tab& target, StringView placement)
    {
        if (source.workspace != target.workspace || source.pinned != target.pinned || !placement.is_one_of("before"sv, "after"sv, "inside"sv))
            return Error::from_string_literal("Invalid tab drop");
        auto* from = split_for(source.id);
        auto* to = split_for(target.id);
        if (&source == &target || (from && from == to))
            return {};
        auto root = from ? from->first : source.id;
        auto destination = to ? to->first : target.id;
        auto parent = target.parent;
        if (placement == "inside"sv && !parent)
            parent = destination;
        if (target.parent == root || (parent && (source.pinned || from || m_tabs.find_first_index_if([&](auto& child) { return child->parent == root; }).has_value())))
            return Error::from_string_literal("Tab groups support two levels only");

        Vector<NonnullOwnPtr<Tab>> group;
        for (size_t i = 0; i < m_tabs.size();) {
            auto& tab = *m_tabs[i];
            if (tab.id == root || tab.parent == root || (from && from->contains(tab.id)))
                group.append(m_tabs.take(i));
            else
                ++i;
        }
        source.parent = parent;
        auto anchor = placement == "inside"sv ? index_of(parent) : index_of(destination);
        size_t position = anchor.value_or(m_tabs.size());
        if (anchor.has_value() && placement != "before"sv) {
            auto* split = split_for(m_tabs[position]->id);
            auto group_root = m_tabs[position]->id;
            position = min(position + (split ? 2 : 1), m_tabs.size());
            while (position < m_tabs.size() && m_tabs[position]->parent == group_root)
                ++position;
        }
        for (auto& item : group)
            m_tabs.insert(position++, move(item));
        save_order(source.id);
        (void)m_session.set_tab_tree_parent_view(source.id, parent ? Optional<u64> { parent } : Optional<u64> {});
        refresh();
        return {};
    }

    void detach_tree(Tab& tab)
    {
        for (auto& child : m_tabs) {
            if (child->parent == tab.id || (child.ptr() == &tab && tab.parent)) {
                child->parent = 0;
                (void)m_session.set_tab_tree_parent_view(child->id, {});
            }
        }
    }

    void place_tab(Tab& tab, size_t index)
    {
        auto old = index_of(tab.id);
        if (!old.has_value() || m_tabs.is_empty())
            return;
        size_t pinned = 0;
        while (pinned < m_tabs.size() && m_tabs[pinned]->pinned)
            ++pinned;
        auto position = tab.pinned
            ? (pinned > 0 ? min(index, pinned - 1) : 0uz)
            : (pinned < m_tabs.size() ? clamp(index, pinned, m_tabs.size() - 1) : m_tabs.size() - 1);
        if (*old == position)
            return;
        unsplit(tab.id);
        detach_tree(tab);
        auto item = m_tabs.take(*old);
        m_tabs.insert(position, move(item));
        save_order(tab.id);
        refresh();
    }

    void pin(Tab& tab, bool pinned)
    {
        if (tab.pinned == pinned)
            return;
        auto tab_idx = index_of(tab.id);
        if (!tab_idx.has_value())
            return;
        unsplit(tab.id);
        tab.pinned = pinned;
        detach_tree(tab);
        auto item = m_tabs.take(*tab_idx);
        size_t position = 0;
        while (position < m_tabs.size() && m_tabs[position]->pinned)
            ++position;
        m_tabs.insert(position, move(item));
        save_order();
        (void)m_session.tab_pinned_changed(tab.id, pinned);
        async_view_set_pinned(tab.id, pinned);
        refresh();
    }

    void place(Tab& tab, Gfx::IntRect rect)
    {
        if (!tab.has_view()) {
            if (auto result = ensure_loaded(tab); result.is_error()) {
                warnln("Cannot restore split tab: {}", result.error());
                return;
            }
        }
        auto& page = *tab.page;
        auto scale = m_window.scale();
        if (page.rect() != rect || page.device_pixel_ratio() != scale) {
            page.set_device_pixel_ratio(scale);
            if (m_hint_view == tab.id) {
                clear_hints(false);
                m_overlay_bounds_changed = true;
            }
            if (page.rect() != rect && tab.info.get_bool("crashed"sv).value_or(false))
                m_overlay_bounds_changed = true;
            page.set_rect(rect);
            async_view_set_viewport(tab.id, { (int)(rect.width() * scale), (int)(rect.height() * scale) }, scale);
            async_view_set_window_size(tab.id, { m_window.width(), m_window.height() });
        }
        if (!page.is_visible()) {
            page.set_visible(true);
            async_view_set_system_visibility_state(tab.id, m_window.is_suspended() ? Web::HTML::VisibilityState::Hidden : Web::HTML::VisibilityState::Visible);
            if (tab.id != m_view)
                async_view_set_has_system_focus(tab.id, false);
        }
        if (tab.id == m_view) {
            m_capture.set_viewport(rect, scale);
            m_page_menus.set_viewport(rect, scale);
        }
    }

    void update_accessibility()
    {
        if (!m_app.m_accessibility.enabled() || m_closing)
            return;
        Vector<RuneAccessibility::Pane, 2> panes;
        String title;
        for (auto& tab : m_tabs) {
            if (!tab->page->is_visible())
                continue;
            if (tab->id == m_view)
                title = tab->info.get_string("title"sv).value_or(String {});
            panes.append({ tab->id, tab->page->rect(), tab->info.get_double_with_precision_loss("zoom"sv).value_or(1.0), tab->id == m_view && m_page_focus });
        }
        m_app.m_accessibility.update(m_window_key, title.is_empty() ? "DerpBird"_string : title, m_window.is_focused(), panes.span(), m_ui);
    }

    void layout()
    {
        Gfx::IntRect rect { (int)m_info.viewport_x, (int)m_info.viewport_y, (int)m_info.viewport_w, (int)m_info.viewport_h };
        rect = m_extensions.layout(rect, m_overlay_bounds_changed, m_fullscreen);
        rect = m_tools.set_bounds(rect, m_window.scale());
        if (!m_view || rect.is_empty())
            return;
        auto* split = m_fullscreen_view ? nullptr : split_for(m_view);
        // Page subsurfaces are desynchronized. Commit the incoming buffers
        // before hiding the outgoing ones, including both panes of a split.
        place_visible_pages(rect, split);
        for (auto& tab : m_tabs) {
            if (tab->page->is_visible() && tab->id != m_view && !(split && split->contains(tab->id))) {
                tab->page->set_visible(false);
                async_view_set_system_visibility_state(tab->id, Web::HTML::VisibilityState::Hidden);
            }
        }
    }

    void place_visible_pages(Gfx::IntRect rect, Split const* split)
    {
        if (!split) {
            if (auto* active = find_tab(m_view))
                place(*active, rect);
            return;
        }
        auto first = rect;
        auto second = rect;
        auto size = max(0, (split->vertical ? rect.height() : rect.width()) - 6);
        auto extent = static_cast<int>(size * split->ratio);
        if (split->vertical) {
            first.set_height(extent);
            second.set_y(rect.y() + extent + 6);
            second.set_height(size - extent);
        } else {
            first.set_width(extent);
            second.set_x(rect.x() + extent + 6);
            second.set_width(size - extent);
        }
        if (auto* first_tab = find_tab(split->first))
            place(*first_tab, first);
        if (auto* second_tab = find_tab(split->second))
            place(*second_tab, second);
    }

    // Hidden surfaces may receive no callbacks. Only time actual work
    // deferred behind a frame while the window has focus.
    void track_redraw_wait()
    {
        if (!m_layer.waiting_for_redraw())
            m_redraw_wait_start = 0;
        else if (!m_redraw_wait_start && m_window.is_focused())
            m_redraw_wait_start = RuneLatency::now();
    }

    void update()
    {
        if (m_closing || !m_ui)
            return;
        if (m_in_update) {
            m_update_pending = true;
            return;
        }
        m_in_update = true;
        auto alive = make_weak_ptr();
        ScopeGuard leave_update = [alive] {
            if (alive)
                alive->m_in_update = false;
        };

        int overlay_passes = 0;
        for (int iteration = 0; iteration < 4; ++iteration) {
            m_update_pending = false;
            {
                RuneLatency::Scope trace { m_window_key, m_view, "update" };
                m_layer.update();
                m_window.schedule_dispatch_pending();
                track_redraw_wait();
                derpbird_ui_info(m_ui, &m_info);
                auto end = RuneLatency::now();
                RuneLatency::record(m_window_key, m_view, "rune", trace.start, m_info.present_start_ns ? m_info.present_start_ns : end);
                if (m_info.present_start_ns)
                    RuneLatency::record(m_window_key, m_view, "vulkan_present", m_info.present_start_ns, m_info.present_end_ns);
                drain_requests();
                RuneLatency::record(m_window_key, m_view, "commands", end, RuneLatency::now());
            }
            if (!alive || m_closing || !m_ui)
                return;
            if (!derpbird_ui_direct(m_ui)) {
                if (Core::EventLoop::current().was_exit_requested() || m_window.handle_display_disconnect())
                    return;
                warnln("Rune Vulkan presentation failed");
                Core::EventLoop::current().quit(1);
                return;
            }
            layout();
            update_accessibility();
            update_ime();
            if (m_overlay_bounds_changed) {
                m_overlay_bounds_changed = false;
                if (overlay_passes < 2) {
                    ++overlay_passes;
                    refresh();
                }
            }
            if (!m_update_pending)
                break;
        }
        if (m_update_pending) {
            m_update_pending = false;
            Core::deferred_invoke([alive] {
                if (alive)
                    alive->update();
            });
        }
        m_timer->stop();
        m_animating_on_frame = false;
        if (!m_window.is_suspended() && m_info.next_timer_ms >= 0) {
            if (m_info.next_timer_ms == 0 && m_layer.is_waiting_for_frame()) {
                m_animating_on_frame = true;
                m_layer.request_frame();
            } else {
                m_timer->start(AK::Duration::from_milliseconds(m_info.next_timer_ms == 0 ? 16 : m_info.next_timer_ms));
            }
        }
        m_window.flush();
    }

    RuneApplication& m_app;
    NonnullOwnPtr<RuneWindow> m_owned_window;
    RuneWindow& m_window;
    u64 const m_window_key { ++m_app.m_next_window_key };
    bool m_reporting { false };
    bool m_popup { false };
    Optional<URL::URL> m_app_scope;
    HashTable<u64> m_app_downloads;
    Optional<u64> m_extension_close;
    String m_window_id { AK::generate_random_uuid() };
    bool m_closing { false };
    Core::AnonymousBuffer m_theme;
    String m_profile;
    String m_agent_id;
    bool m_client_frame { false };
    bool m_private { false };
    RunePreferences m_preferences { *this };
    u64& m_settings_change_id { m_app.m_settings_change_id };
    String m_workspace;
    JsonArray m_workspaces;
    HashMap<String, u64> m_recent;
    Vector<NonnullOwnPtr<Tab>> m_tabs;
    Vector<Split> m_splits;
    u64& m_request_id { m_app.m_request_id };
    u64 m_close_request { 0 };
    u64 m_closing_view { 0 };
    Vector<u64> m_closing_views;
    NonnullRefPtr<Core::Timer> m_hint_timer { Core::Timer::create() };
    u64 m_dragged_tab { 0 };
    u64 m_preview_id { 0 };
    Vector<JsonObject> m_preview_tabs;
    u64 m_hint_view { 0 };
    String m_link;
    String m_tip;
    Gfx::IntPoint m_hint_anchor;
    bool m_link_right { false };
    bool m_tip_visible { false };
    bool m_validation { false };
    u64 m_hovered_view { 0 };
    bool m_over_chrome { false };

    HashMap<String, RuneApplication::ScriptTab>& m_script_tabs { m_app.m_script_tabs };
    RuneSession& m_session { m_app.m_session };
    Optional<SessionWindowId> m_session_id;
    HashMap<u64, Completion> m_tab_closures;
    HashMap<u64, bool> m_pending_pickers;
    RuneFilePicker m_picker { *this };
    RuneProxyEditor m_proxy_editor { m_picker };
    RuneBookmarks m_bookmarks { *this };
    RunePageCapture m_capture { *this };
    RuneExtensions m_extensions { *this, m_window, m_app.m_extensions };
    u64 m_panel_grab { 0 };
    Web::UIEvents::MouseButton m_panel_buttons { Web::UIEvents::None };
    Optional<u32> m_swallow_button;
    RunePageMenus m_page_menus { *this };
    RunePasskeys m_passkeys;
    RuneDialogs m_dialogs { *this };
    RuneWebsiteReport m_website_report;
    RuneCrashReport m_crash_report;
    RuneSiteSettings m_site_settings { *this, m_app.m_private_force_dark_per_host };
    RuneServices m_services { *this, m_app.m_downloads };
    RunePasswordDialog m_passwords { m_app.m_credentials };
    bool m_dialog_open { false };
    RuneInput m_input;
    RuneIME m_ime;
    RunePointerLock m_pointer_lock;
    u64 m_locked_view { 0 };
    bool m_lock_managed_by_hub { false };
    float m_anchor_x { 0 };
    float m_anchor_y { 0 };
    RuneDevTools m_tools { m_window, m_input };
    RuneAutomation& m_automation { m_app.m_automation };
    JsonObject m_page_sources;
    RuneSources& m_sources { m_app.m_sources };
    RuneWaylandSurface m_layer;
    u64 m_redraw_wait_start { 0 };
    wp_viewport* m_root_viewport { nullptr };
    wl_buffer* m_background { nullptr };
    uint8_t* m_ui { nullptr };
    UiFrameInfo m_info {};
    u64 m_view { 0 };
    u64 m_revision { 0 };
    Vector<u64> m_published_tabs;
    inline static u64 s_drop_generation { 0 };
    inline static u64 m_input_id { 0 };
    bool m_page_focus { true };
    bool m_fullscreen { false };
    u64 m_fullscreen_view { 0 };
    bool m_ui_button { false };
    bool m_window_grab { false };
    Optional<u32> m_resize_cursor;
    bool m_dragging_download { false };
    Core::ElapsedTimer m_last_click;
    u64 m_click_view { 0 };
    int m_click_count { 0 };
    float m_click_x { 0 };
    float m_click_y { 0 };
    Web::UIEvents::MouseButton m_click_button { Web::UIEvents::None };
    Web::UIEvents::MouseButton m_buttons { Web::UIEvents::None };
    HashMap<String, u64> m_source_fetches;
    bool m_overlay_bounds_changed { false };
    bool m_in_update { false };
    bool m_update_pending { false };
    bool m_in_configure { false };
    bool m_configure_needs_parent_commit { false };
    bool m_refresh_scheduled { false };
    bool m_refresh_all { false };
    u64 m_refresh_tab_id { 0 };
    bool m_refresh_pending_while_suspended { false };
    bool m_animating_on_frame { false };
    NonnullRefPtr<Core::Timer> m_timer { Core::Timer::create() };
};

RuneApplication::RuneApplication(NonnullOwnPtr<IPC::Transport> transport)
    : IPC::ConnectionToServer<HubClientEndpoint, HubServerEndpoint, RuneEndpoint>(*this, move(transport))
{
    WebView::ReportSubmission::set_post_function([this](auto const& url, auto headers, auto body, auto callback) -> Function<void()> {
        auto id = m_next_report_id++;
        m_report_requests.set(id, move(callback));
        async_post_report(id, url, move(headers), move(body));
        return [this, id] {
            if (m_report_requests.remove(id) && is_open())
                async_stop_request(id);
        };
    });
}

RuneApplication::~RuneApplication()
{
    if (m_shutdown_timer) {
        m_shutdown_timer->stop();
        m_shutdown_timer = nullptr;
    }
    m_automation.disable();
    m_pips.clear();
    m_windows.clear();
    WebView::ReportSubmission::set_post_function({});
}

ErrorOr<void> RuneApplication::start(Hub::InitialState state, ByteString theme, NonnullOwnPtr<RuneWindow> window)
{
    m_theme_path = move(theme);
    // All windows see the current list, including transfers completed since
    // startup. Do not copy the initial history with each new window's state.
    for (auto& download : state.downloads)
        m_downloads.set(download.id, move(download));
    state.downloads.clear();
    m_state = move(state);
    RuneCrashReport::configure_store(m_state.crash_report_directory);
    RuneCrashReport::start_removing_expired_reports();
    String agent_id;
    if (auto* agent = getenv("DERPBIRD_AGENT_WINDOW"))
        agent_id = String::from_utf8_with_replacement_character(StringView { agent, strlen(agent) });
    bool app = m_state.new_window == WebView::NewWindow::App;
    bool is_private = m_state.new_window == WebView::NewWindow::Private;
    auto startup = TRY(m_session.start(m_state, {
                                                    .supports_multiple_windows = true,
                                                    .is_agent_window = !agent_id.is_empty() || app,
                                                    .is_private = is_private,
                                                }));
    if (startup.preflight.is_unsupported())
        warnln("Session storage disabled: {}", startup.preflight.reason.value_or(String {}));
    m_session.on_closed_units_changed = [this] {
        for (auto& window : m_windows) {
            if (!window->m_private && window->m_session_id.has_value()) {
                window->m_preferences.schedule_session_cleanup(m_session);
                break;
            }
        }
    };
    auto m_profile = String::from_utf8_with_replacement_character(m_state.data_directory);
    m_sharing.on_change = [this](u64 id) {
        if (auto* window = owner(id))
            window->schedule_refresh();
    };
    m_sources.request = [this](String method, JsonValue data, Completion done) {
        request(0, move(method), move(data), move(done));
        return m_request_id;
    };
    m_sources.cancel = [this](u64 id) {
        m_pending.remove(id);
        JsonObject data;
        data.set("requestId"sv, id);
        request(0, "request.cancel"_string, move(data), {});
    };
    m_sources.start(m_profile);
    m_automation.set_backend({
        .enable = [this](Completion done) {
            request(0, "automation.enable"_string, {}, move(done));
        },
        .disable = [this] { request(0, "automation.disable"_string, {}, {}); },
        .command = [this](String const& method, JsonObject const& params, Completion done) {
                JsonObject packet;
                packet.set("method"sv, method);
                packet.set("params"sv, params);
                request(0, "automation.command"_string, move(packet), move(done)); },
    });
    if (m_state.window_name.has_value() && agent_id.is_empty() && !app && !is_private) {
        TRY(open_named_window(*m_state.window_name, m_state.raw_urls.is_empty() ? Vector<URL::URL> {} : m_state.urls, {}, move(window)));
    } else {
        auto plans = m_session.consume_launch_plan();
        Vector<URL::URL> urls;
        if (plans.is_empty() || !m_state.raw_urls.is_empty())
            urls = m_state.urls;
        Optional<RestoredSessionWindow> first;
        if (!plans.is_empty())
            first = plans.take_first();
        TRY(open(move(urls), is_private, move(agent_id), move(first), move(window), app));
        for (auto& plan : plans)
            TRY(open({}, false, {}, move(plan)));
    }
    // Hub defers publication of extension actions, shortcuts, VSR and
    // WebDriver windows until all initial windows have been registered.
    async_ui_did_start();
    m_system.start();
    m_accessibility.on_enabled = [this] {
        for (auto& window : m_windows)
            window->update_accessibility();
    };
    m_accessibility.on_control = [this](u64 key, u64 target, bool focus) {
        for (auto& window : m_windows) {
            if (window->m_window_key != key || window->m_closing)
                continue;
            window->focus_page(false);
            derpbird_ui_accessible_action(window->m_ui, target, focus);
            window->update();
            break;
        }
    };
    m_accessibility.start();
    if (auto result = m_automation.enable(); result.is_error())
        warnln("Automation: {}", result.error());
    return {};
}

void RuneApplication::finish()
{
    if (m_shutdown_timer) {
        m_shutdown_timer->stop();
        m_shutdown_timer = nullptr;
    }
    m_automation.disable();
    for (auto& window : m_windows)
        window->m_preferences.flush_local_preferences();
    m_session.application_quitting();
    m_session.finish_clean_shutdown();
}

void RuneApplication::handle_display_lost()
{
    // A compositor exit disconnects every Wayland window. Record a clean
    // shutdown immediately so a concurrent Hub disconnect cannot mark it
    // unclean and trigger crash-loop recovery on the next launch.
    for (auto& window : m_windows)
        window->m_preferences.flush_local_preferences();
    m_session.application_quitting();
    m_session.finish_clean_shutdown();
    m_session.quit_for_signal();
}

ErrorOr<void> RuneApplication::open(Vector<URL::URL> urls, bool is_private, String agent_id, Optional<RestoredSessionWindow> plan, OwnPtr<RuneWindow> window, bool app, bool receiving_tabs, bool popup)
{
    Vector<RestoredSessionWindow> remaining;
    if (!app && !is_private && agent_id.is_empty() && m_session.has_deferred_persistent_store()) {
        TRY(m_session.activate_deferred_persistent_store(true));
        if (!plan.has_value() && !popup && !receiving_tabs) {
            remaining = m_session.consume_launch_plan();
            if (!remaining.is_empty()) {
                plan = remaining.take_first();
                if (urls.size() == 1 && urls.first() == m_session.new_tab_page_url())
                    urls.clear();
            }
        }
    }
    if (!window) {
        window = make<RuneWindow>();
        window->set_app_id(agent_id.is_empty() ? "derpbird"_string : "org.derpbird.Agent"_string);
    }
    // The compositor routes named windows and chooses their first size on
    // the initial empty commit, before any tab or UI buffers are attached.
    SessionWindowGeometry geometry;
    if (plan.has_value()) {
        if (auto name = m_session.window_name(plan->window_id); name.has_value())
            window->set_app_id(RuneSession::wayland_app_id_for_window_name(*name));
        if (plan->geometry.has_value())
            geometry = *plan->geometry;
    }
    TRY(window->open(geometry.width, geometry.height, geometry.maximized));
    auto state = m_state;
    state.urls = move(urls);
    state.raw_urls.clear();
    state.new_window = is_private ? WebView::NewWindow::Private : app ? WebView::NewWindow::App
                                                                      : WebView::NewWindow::Yes;
    auto browser = make<RuneBrowser>(*this, window.release_nonnull(), move(agent_id));
    auto* target = browser.ptr();
    target->m_popup = popup;
    m_windows.append(move(browser));
    m_active = target;
    auto result = target->start(move(state), m_theme_path, move(plan), receiving_tabs);
    if (result.is_error()) {
        if (target->m_session_id.has_value()) {
            Vector<u64> ids;
            for (auto& tab : target->m_tabs)
                ids.append(tab->id);
            if (ids.is_empty())
                m_session.window_detached(*target->m_session_id);
            else
                (void)m_session.window_closing(*target->m_session_id, 0, ids);
        }
        for (auto& tab : target->m_tabs) {
            if (tab->discarded_state.has_value())
                async_forget_state_of_discarded_tab(*tab->discarded_state);
            else if (tab->has_view())
                async_destroy_view(tab->id);
        }
        m_pending.remove_all_matching([&](auto, auto const& pending) { return pending.owner == target; });
        m_active = nullptr;
        m_windows.remove_first_matching([&](auto& entry) { return entry.ptr() == target; });
        return result.release_error();
    }
    for (auto& entry : m_windows) {
        if (entry.ptr() == target)
            entry->refresh();
        else
            entry->schedule_refresh();
    }
    for (auto& restored : remaining)
        TRY(open({}, false, {}, move(restored)));
    return {};
}

void RuneApplication::app_open_url_in_new_window(URL::URL url, WebView::IsPrivate privacy)
{
    app_open_new_window({ move(url) }, privacy, false);
}

void RuneApplication::app_open_navigation_in_new_window(Web::HTML::PreparedNavigationDescriptor navigation, WebView::IsPrivate privacy)
{
    if (auto result = open({}, privacy == WebView::IsPrivate::Yes); result.is_error())
        return warnln("Cannot open window: {}", result.error());
    async_view_load_navigation(m_windows.last()->m_view, move(navigation));
}

void RuneApplication::app_open_new_window(Vector<URL::URL> urls, WebView::IsPrivate privacy, bool app)
{
    if (auto result = open(move(urls), privacy == WebView::IsPrivate::Yes, {}, {}, {}, app); result.is_error())
        warnln("Cannot open window: {}", result.error());
}

RuneExtensions* RuneApplication::extension_host(u64 id)
{
    for (auto& window : m_windows) {
        if (window->m_extensions.panel(id))
            return &window->m_extensions;
    }
    return nullptr;
}

void RuneApplication::extension_actions_changed(Vector<Hub::ExtensionAction> actions, bool loaded)
{
    m_extensions.actions = move(actions);
    m_extensions.loaded = loaded;
    for (auto& window : m_windows) {
        window->m_extensions.update_icons(window->m_ui, window->m_view, window->m_private);
        window->schedule_refresh();
    }
}

void RuneApplication::extension_shortcuts_changed(Vector<String> shortcuts, Vector<String> private_shortcuts)
{
    m_extensions.shortcuts = move(shortcuts);
    m_extensions.private_shortcuts = move(private_shortcuts);
}

void RuneApplication::extension_sidebar_open(u64 id, u64 window_key, String extension)
{
    for (auto& window : m_windows) {
        if (window->m_window_key == window_key)
            return window->m_extensions.open_sidebar(id, move(extension));
    }
    async_destroy_view(id);
}

void RuneApplication::extension_sidebar_visibility(u64 id, bool visible)
{
    if (auto* host = extension_host(id))
        host->show_sidebar(id, visible);
}

void RuneApplication::extension_sidebar_close(u64 id)
{
    if (auto* host = extension_host(id))
        host->close_sidebar(id);
}

void RuneApplication::extension_popup_open(u64 id, u64 parent, String extension, Gfx::IntSize size)
{
    auto* window = owner(parent);
    if (!window || window->m_view != parent || window->m_dialog_open || !window->m_window.is_focused())
        return async_extension_popup_dismissed(id);
    window->m_extensions.open_popup(id, move(extension), size);
}

void RuneApplication::extension_popup_resize(u64 id, Gfx::IntSize size)
{
    if (auto* host = extension_host(id))
        host->resize_popup(size);
}

void RuneApplication::extension_popup_show(u64 id)
{
    if (auto* host = extension_host(id))
        host->show_popup();
}

void RuneApplication::extension_popup_close(u64 id)
{
    if (auto* host = extension_host(id))
        host->dismiss();
}

void RuneApplication::extension_install_prompt(Hub::ExtensionInstallPrompt prompt)
{
    if (auto* window = active())
        window->m_dialogs.extension_install_prompt(move(prompt));
    else
        async_answer_extension_install(prompt.request_id, false);
}

void RuneApplication::extension_permission_prompt(Hub::ExtensionPermissionPrompt prompt)
{
    if (auto* window = active())
        window->m_dialogs.extension_permission_prompt(move(prompt));
    else
        async_answer_extension_permission_prompt(prompt.request_id, false);
}

void RuneApplication::extension_permission_prompt_close(u64 id)
{
    for (auto& window : m_windows)
        window->m_dialogs.extension_permission_prompt_close(id);
}

void RuneApplication::extension_notice(String title, String text)
{
    if (auto* window = active())
        window->m_dialogs.show_application_error(move(text), move(title));
}

void RuneApplication::choose_extension_to_install()
{
    if (auto* window = active())
        window->m_picker.choose_extension_to_install();
}

void RuneApplication::extension_sessions_request(u64 request_id, bool restore, Optional<u64> closed_id)
{
    JsonArray tabs;
    for (auto const& unit : m_session.recently_closed_units(NumericLimits<size_t>::max())) {
        if (unit.was_window || unit.tab_count != 1)
            continue;
        auto id = static_cast<u64>(unit.id);
        if (restore) {
            if (closed_id.has_value() && *closed_id != id)
                continue;
            auto result = restore_extension_tab(unit.id);
            if (result.is_error())
                async_extension_closed_tab_restored(request_id, "The tab could not be reopened"_string, 0);
            else
                async_extension_closed_tab_restored(request_id, {}, result.value());
            return;
        }
        JsonObject item;
        item.set("id"sv, id);
        item.set("url"sv, unit.active_url.serialize());
        item.set("closedAt"sv, unit.closed_at.milliseconds_since_epoch());
        if (unit.source_tab_index.value_or(-1) >= 0)
            item.set("index"sv, *unit.source_tab_index);
        item.set("pinned"sv, unit.pinned);
        tabs.must_append(move(item));
        if (tabs.size() == 25)
            break;
    }
    if (restore)
        async_extension_closed_tab_restored(request_id, "Could not restore object using sessionId."_string, 0);
    else
        async_extension_closed_tabs_read(request_id, tabs.serialized());
}

ErrorOr<u64> RuneApplication::restore_extension_tab(SessionWindowId id)
{
    auto* target = active();
    if (!target || target->m_closing || target->m_private || !target->m_session_id.has_value()) {
        target = nullptr;
        for (auto& window : m_windows) {
            if (!window->m_private && !window->m_closing && window->m_session_id.has_value()) {
                target = window.ptr();
                break;
            }
        }
    }
    if (!target) {
        TRY(open({}, false, {}, {}, {}, false, true));
        target = m_windows.last().ptr();
    }
    auto unit = TRY(m_session.take_closed_unit(id));
    if (!unit.has_value() || unit->tabs.size() != 1)
        return Error::from_string_literal("Closed tab no longer available");
    if (unit->source_window_id.has_value()) {
        for (auto& window : m_windows) {
            if (!window->m_private && !window->m_closing && window->m_session_id == unit->source_window_id)
                target = window.ptr();
        }
    }
    auto& tab = unit->tabs.first();
    auto view = TRY(target->new_tab(tab.active_url, true, 0, nullptr, RuneSession::make_reopened_tab(*unit, tab), {}, move(tab.history)));
    if (auto* created = target->find_tab(view)) {
        if (tab.pinned)
            target->pin(*created, true);
        if (unit->source_tab_index.value_or(-1) >= 0)
            target->place_tab(*created, static_cast<size_t>(*unit->source_tab_index));
    }
    return view;
}

void RuneApplication::window_request(WebView::WindowRequest request)
{
    using Kind = WebView::WindowRequest::Kind;
    auto fail = [&](String error) { async_window_request_done(request.id, move(error), {}); };
    auto by_key = [&](u64 key) -> RuneBrowser* {
        for (auto& window : m_windows) {
            if (window->m_window_key == key && !window->m_closing)
                return window.ptr();
        }
        return nullptr;
    };
    auto* source = request.view_id.has_value() ? owner(*request.view_id) : nullptr;
    auto* tab = source ? source->find_tab(*request.view_id) : nullptr;
    if (request.view_id.has_value() && (!tab || source->m_closing))
        return fail("The tab is gone"_string);
    if (request.kind == Kind::ActivateTab || request.kind == Kind::SetTabPinned) {
        if (!tab)
            return fail("Missing tab"_string);
        if (request.kind == Kind::ActivateTab)
            source->activate(*tab);
        else if (source->m_popup)
            return fail("The tab of a popup window cannot be pinned"_string);
        else
            source->pin(*tab, request.pinned);
        return async_window_request_done(request.id, {}, {});
    }
    if (request.kind == Kind::MoveTabs) {
        for (auto const& step : request.moves) {
            auto* from = owner(step.view_id);
            auto* to = by_key(step.window_key);
            if (!from || !to || from->m_closing || from->m_popup || to->m_popup || from->m_private != to->m_private || from->m_agent_id != to->m_agent_id)
                return fail("Tabs can only be moved between compatible normal windows"_string);
        }
        for (auto const& step : request.moves) {
            auto* from = owner(step.view_id);
            auto* to = by_key(step.window_key);
            if (!from || !to)
                return fail("The window is gone"_string);
            auto& moved = *from->find_tab(step.view_id);
            if (from != to && from->transfer_tab(moved, to->m_window_id, false).is_error())
                return fail("Cannot move the tab"_string);
            to->place_tab(moved, step.index);
        }
        return async_window_request_done(request.id, {}, {});
    }

    auto* previous = active();
    RuneBrowser* target = nullptr;
    if (request.kind == Kind::OpenWindow) {
        if (tab && (source->m_private != request.is_private || source->m_popup || !source->m_agent_id.is_empty()))
            return fail("Cannot move this tab into the requested window"_string);
        auto window = make<RuneWindow>();
        window->set_app_id("derpbird"_string);
        if (window->open(clamp(request.width.value_or(1280), 320, 8192), clamp(request.height.value_or(800), 200, 8192)).is_error())
            return fail("Cannot open a new window"_string);
        if (open(move(request.urls), request.is_private, {}, {}, move(window), false, tab != nullptr, request.is_popup).is_error())
            return fail("Cannot open a new window"_string);
        target = m_windows.last().ptr();
        if (tab && source->transfer_tab(*tab, target->m_window_id, false).is_error()) {
            target->begin_close();
            return fail("Cannot move the tab"_string);
        }
    } else {
        target = by_key(request.window_key);
        if (!target)
            return fail("The window is gone"_string);
    }
    if (request.kind == Kind::RemoveWindow) {
        if (m_quitting || target->m_close_request || target->m_extension_close.has_value())
            return fail("The window is already closing"_string);
        target->m_extension_close = request.id;
        return target->begin_close();
    }
    if (request.state.has_value()) {
        auto state = *request.state;
        if (state == WebView::WindowState::Fullscreen)
            target->m_window.set_fullscreen(true);
        else if (state == WebView::WindowState::Minimized)
            target->m_window.minimize();
        else {
            target->leave_fullscreen();
            target->m_window.set_maximized(state == WebView::WindowState::Maximized);
        }
    }
    if (previous && request.focused.value_or(request.kind == Kind::OpenWindow))
        previous->m_window.activate_window(target->m_window, previous->m_input.seat(), previous->m_input.serial());
    target->report_window();
    async_window_request_done(request.id, {}, request.kind == Kind::OpenWindow ? Optional<u64> { target->m_window_key } : Optional<u64> {});
}

void RuneApplication::request_quit()
{
    if (m_quitting)
        return;
    for (auto const& window : m_windows) {
        if (window->m_close_request || window->m_closing)
            return;
    }
    m_quitting = true;
    m_stop_downloads = false;
    m_approved_views.clear();
    Core::deferred_invoke([this] { continue_quit(); });
}

void RuneApplication::quit_reply(bool accepted)
{
    if (accepted && m_quit_view)
        m_approved_views.set(m_quit_view);
    m_quit_request = 0;
    m_quit_view = 0;
    if (!accepted) {
        m_approved_views.clear();
        m_quitting = false;
        return;
    }
    Core::deferred_invoke([this] { continue_quit(); });
}

void RuneApplication::continue_quit()
{
    // Re-scan on each reply. A prompt can outlive a tab or navigation,
    // and no window may close before the last page has agreed.
    auto ask = [this](RuneBrowser& window) {
        for (auto& tab : window.m_tabs) {
            if (!tab->has_view() || m_approved_views.contains(tab->id))
                continue;
            m_quit_view = tab->id;
            m_quit_request = ++m_request_id;
            async_view_request_close_preflight(m_quit_view, m_quit_request);
            return true;
        }
        return false;
    };
    auto* front = active();
    if (front && ask(*front))
        return;
    for (auto& window : m_windows) {
        if (window.ptr() != front && ask(*window))
            return;
    }
    if (front && !m_stop_downloads && front->m_services.has_unresumable_downloads()) {
        front->m_dialogs.confirm_stop_downloads([this](bool accepted) {
            m_stop_downloads = accepted;
            quit_reply(accepted);
        });
        return;
    }
    if (m_stop_downloads)
        async_cancel_unresumable_downloads();
    async_pause_active_downloads();
    if (!m_shutdown_timer) {
        m_shutdown_timer = Core::Timer::create_single_shot(AK::Duration::from_seconds(3), [] {
            warnln("Userscript shutdown timed out; exiting");
            Core::EventLoop::current().quit(0);
        });
    }
    m_shutdown_timer->start();
    request(0, "app.shutdown"_string, {}, [this](ErrorOr<JsonValue> result) {
        if (m_shutdown_timer)
            m_shutdown_timer->stop();
        if (result.is_error())
            warnln("Userscript shutdown: {}", result.error());
        Core::EventLoop::current().quit(0);
    });
}

void RuneApplication::schedule_close(RuneBrowser& window)
{
    Core::deferred_invoke([this, target = &window] {
        if (m_windows.size() == 1) {
            Core::EventLoop::current().quit(0);
            return;
        }
        Vector<u64> ids;
        for (auto& tab : target->m_tabs)
            ids.append(tab->id);
        if (target->m_session_id.has_value()) {
            auto index = target->m_view ? target->index_of(target->m_view).value_or(0) : 0uz;
            if (auto result = m_session.window_closing(*target->m_session_id, index, ids); result.is_error())
                warnln("Cannot save closed window: {}", result.error());
        }
        for (auto& tab : target->m_tabs) {
            if (tab->discarded_state.has_value())
                async_forget_state_of_discarded_tab(*tab->discarded_state);
            else if (tab->has_view())
                async_destroy_view(tab->id);
        }
        if (target == m_active)
            m_active = nullptr;
        m_pending.remove_all_matching([&](auto, auto const& pending) { return pending.owner == target; });
        m_windows.remove_first_matching([&](auto& entry) { return entry.ptr() == target; });
        for (auto& entry : m_windows)
            entry->schedule_refresh();
    });
}

RuneBrowser* RuneApplication::active()
{
    return m_active ? m_active : m_windows.is_empty() ? nullptr
                                                      : m_windows.last().ptr();
}

RuneBrowser* RuneApplication::owner(u64 id)
{
    for (auto& window : m_windows) {
        if (auto* tab = window->find_tab(id); tab && tab->has_view())
            return window.ptr();
    }
    return nullptr;
}

void RuneApplication::app_quit_for_signal()
{
    m_session.app_quit_for_signal();
}

void RuneApplication::view_session_history_changed(u64 id, WebView::SessionHistorySnapshot history, URL::URL url)
{
    if (auto* window = owner(id))
        window->view_session_history_changed(move(id), move(history), move(url));
}

void RuneApplication::view_close_preflight_finished(u64 id, u64 request_id, bool may_close)
{
    if (m_quit_view == id && m_quit_request == request_id)
        return quit_reply(may_close);
    if (auto* window = owner(id))
        window->view_close_preflight_finished(move(id), move(request_id), move(may_close));
}

void RuneApplication::view_activate_tab(u64 id)
{
    if (auto* window = owner(id))
        window->view_activate_tab(move(id));
}

void RuneApplication::view_activate_tab_and_window(u64 id)
{
    if (auto* window = owner(id))
        window->view_activate_tab_and_window(move(id));
}

// Standalone applications keep one scoped view. Route new traversables
// to a regular window, preserving Hub's navigation descriptor or view ID.
RuneBrowser* RuneApplication::tab_destination(RuneBrowser* source, WebView::IsPrivate privacy)
{
    if (source && !source->m_app_scope.has_value() && source->privacy() == privacy)
        return source;
    for (auto& window : m_windows) {
        if (!window->m_app_scope.has_value() && !window->m_closing && !window->m_popup
            && window->m_agent_id.is_empty() && window->privacy() == privacy) {
            if (source)
                source->m_window.activate_window(window->m_window, source->m_input.seat(), source->m_input.serial());
            return window.ptr();
        }
    }
    if (auto result = open({}, privacy == WebView::IsPrivate::Yes, {}, {}, {}, false, true); result.is_error()) {
        warnln("Cannot open a browser window: {}", result.error());
        return nullptr;
    }
    return m_windows.last().ptr();
}

void RuneApplication::app_open_navigation_in_new_tab(Web::HTML::PreparedNavigationDescriptor navigation, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate is_private)
{
    if (auto* window = tab_destination(source.has_value() ? owner(*source) : this->active(), is_private))
        window->app_open_navigation_in_new_tab(move(navigation), move(active), source.has_value() && window->find_tab(*source) ? source : Optional<u64> {}, move(is_private));
}

void RuneApplication::app_focus_view_from_notification(u64 id)
{
    if (auto* window = owner(id))
        window->app_focus_view_from_notification(move(id));
}

void RuneApplication::app_open_url_in_new_tab_from_notification(URL::URL url, Optional<u64> source, WebView::IsPrivate is_private)
{
    if (auto* window = tab_destination(source.has_value() ? owner(*source) : this->active(), is_private))
        window->app_open_url_in_new_tab_from_notification(move(url), source.has_value() && window->find_tab(*source) ? source : Optional<u64> {}, move(is_private));
}

void RuneApplication::app_open_view_in_new_tab(u64 id, Optional<u64> source, WebView::IsPrivate is_private, Web::HTML::ActivateTab active)
{
    if (auto* window = tab_destination(source.has_value() ? owner(*source) : this->active(), is_private))
        window->app_open_view_in_new_tab(move(id), source.has_value() && window->find_tab(*source) ? source : Optional<u64> {}, move(is_private), move(active));
}

Messages::HubClient::ViewSetPointerLockResponse RuneApplication::view_set_pointer_lock(u64 id, bool enabled, bool raw)
{
    auto* window = owner(id);
    if (!window || !window->set_pointer_lock(id, enabled, raw))
        return { false };
    if (enabled)
        window->m_lock_managed_by_hub = false;
    return { true };
}

void RuneApplication::view_pointer_lock_change(u64 id, bool enabled, String, bool raw)
{
    auto* window = owner(id);
    if (!enabled) {
        if (window)
            window->set_pointer_lock(id, false, false);
        return;
    }
    if (window && (window->m_locked_view == id || window->set_pointer_lock(id, true, raw))) {
        window->m_lock_managed_by_hub = true;
        async_view_did_capture_pointer(id);
    } else
        async_view_exit_pointer_lock(id);
}

void RuneApplication::view_fullscreen_window(u64 id)
{
    auto* window = owner(id);
    if (!window || window->m_view != id || !window->m_window.is_focused())
        return async_view_deny_fullscreen_window(id);
    window->m_fullscreen_view = id;
    window->m_tools.close();
    window->focus_page(true);
    if (window->m_window.is_fullscreen()) {
        async_view_set_is_fullscreen(id, Web::ViewportIsFullscreen::Yes);
        window->refresh();
    } else {
        window->m_window.set_fullscreen(true);
    }
}

void RuneApplication::view_exit_fullscreen_window(u64 id)
{
    if (auto* window = owner(id); window && window->m_fullscreen_view == id)
        window->leave_fullscreen(false);
}

void RuneApplication::view_resize_window(u64 id, Gfx::IntSize size)
{
    if (auto* window = owner(id); window && window->m_view == id && window->m_tabs.size() == 1 && !window->m_window.is_fullscreen())
        window->m_window.resize(clamp(size.width(), 200, 8192), clamp(size.height(), 120, 8192));
}

void RuneApplication::view_maximize_window(u64 id)
{
    if (auto* window = owner(id))
        window->view_maximize_window(move(id));
}

void RuneApplication::view_restore_window(u64 id)
{
    if (auto* window = owner(id))
        window->view_restore_window(move(id));
}

void RuneApplication::view_minimize_window(u64 id)
{
    if (auto* window = owner(id))
        window->view_minimize_window(move(id));
}

void RuneApplication::view_link_hover(u64 id, URL::URL url)
{
    if (auto* window = owner(id); window && window->m_hovered_view == id)
        window->set_link(id, url.serialize());
}

void RuneApplication::view_link_unhover(u64 id)
{
    if (auto* window = owner(id); window && window->m_hint_view == id)
        window->set_link(id, {});
}

void RuneApplication::view_enter_tooltip_area(u64 id, ByteString text)
{
    if (auto* window = owner(id); window && window->m_hovered_view == id)
        window->set_tooltip(id, String::from_utf8_with_replacement_character(text));
}

void RuneApplication::view_leave_tooltip_area(u64 id)
{
    if (auto* window = owner(id); window && window->m_hint_view == id && !window->m_validation)
        window->set_tooltip(id, {});
}

void RuneApplication::view_show_validation_message(u64 id, Gfx::IntPoint position, Utf16String text)
{
    if (auto* window = owner(id); window && window->m_view == id && window->m_window.is_focused())
        window->show_validation(id, position, text.to_utf8_but_should_be_ported_to_utf16());
}

void RuneApplication::view_cursor_change(u64 id, Gfx::Cursor cursor)
{
    if (auto* video = pip(id))
        return video->view_cursor_change(id, move(cursor));
    if (auto* window = owner(id))
        window->view_cursor_change(move(id), move(cursor));
}

void RuneApplication::view_display_capture(u64 id, IPC::File channel)
{
    auto* window = owner(id);
    if (!window || !window->m_window.is_focused() || !window->find_tab(id)->page->is_visible())
        return;
    if (auto result = m_sharing.start(id, move(channel)); result.is_error())
        warnln("Cannot start display capture: {}", result.error());
}

void RuneApplication::view_crash_report_saved(u64 id)
{
    if (auto* window = owner(id))
        window->m_crash_report.view_crash_report_saved(id);
}

void RuneApplication::view_crash_overlay_state_change(u64 id, bool active)
{
    if (auto* window = owner(id))
        window->m_crash_report.view_crash_overlay_state_change(id, active);
}

void RuneApplication::view_request_screenshot(u64 id)
{
    if (auto* window = owner(id); window && window->m_view == id)
        window->m_capture.view_request_screenshot(id);
}

void RuneApplication::view_did_take_frame_snapshot(u64 id, u64 request_id, Optional<Gfx::ShareableBitmap> frame)
{
    if (auto* window = owner(id))
        window->m_capture.view_did_take_frame_snapshot(id, request_id, move(frame));
}

void RuneApplication::view_discard(u64 id)
{
    if (auto* window = owner(id))
        window->discard(*window->find_tab(id));
}

void RuneApplication::view_close(u64 id)
{
    if (auto* window = owner(id))
        window->view_close(move(id));
}

void RuneApplication::view_open_new_view(u64 source, u64 id, Hub::ViewState state, Web::HTML::ActivateTab active, Web::HTML::WebViewHints hints)
{
    if (auto* opener = owner(source)) {
        if (auto* target = tab_destination(opener, opener->privacy()))
            target->view_open_new_view(target == opener ? source : 0, id, move(state), active, move(hints));
        else
            async_destroy_view(id);
    }
}

void RuneApplication::app_open_new_tab(Vector<URL::URL> urls, ByteString token)
{
    RuneBrowser* target = nullptr;
    for (auto& window : m_windows) {
        if (!window->can_name())
            continue;
        if (m_session.is_primary_window(*window->m_session_id)) {
            target = window.ptr();
            break;
        }
        if (!target || window.ptr() == active())
            target = window.ptr();
    }
    if (target)
        target->app_open_new_tab(move(urls), {});
    else {
        if (auto result = open(move(urls), false); result.is_error()) {
            warnln("Cannot open external link: {}", result.error());
            return;
        }
        target = m_windows.last().ptr();
    }
    target->m_window.activate_with_token(token.characters());
}

void RuneApplication::app_open_named_window(String name, Vector<URL::URL> urls, ByteString token)
{
    if (auto result = open_named_window(move(name), move(urls), move(token)); result.is_error())
        warnln("Cannot open named window: {}", result.error());
}

ErrorOr<void> RuneApplication::open_named_window(String name, Vector<URL::URL> urls, ByteString token, OwnPtr<RuneWindow> initial)
{
    auto normalized = RuneSession::normalize_window_name(name);
    if (!normalized.has_value())
        return Error::from_string_literal("Invalid window name");
    if (m_session.has_deferred_persistent_store())
        TRY(m_session.activate_deferred_persistent_store(true));
    for (auto& window : m_windows) {
        if (window->can_name() && m_session.window_name(*window->m_session_id) == normalized) {
            if (!urls.is_empty() && !(urls.size() == 1 && urls.first() == m_session.new_tab_page_url()))
                window->app_open_new_tab(move(urls), {});
            window->m_window.activate_with_token(token.characters());
            return {};
        }
    }
    auto plan = m_session.take_named_window_from_launch_plan(*normalized);
    if (!plan.has_value()) {
        for (auto const& saved : m_session.closed_windows()) {
            if (saved.name == normalized) {
                plan = TRY(m_session.reopen_closed_window(saved.window_id));
                break;
            }
        }
    }
    if (plan.has_value() && urls.size() == 1 && urls.first() == m_session.new_tab_page_url())
        urls.clear();
    TRY(open(move(urls), false, {}, move(plan), move(initial)));
    auto& target = *m_windows.last();
    if (target.can_name()) {
        TRY(m_session.set_window_name(*target.m_session_id, move(normalized)));
        target.update_app_id();
        for (auto& window : m_windows)
            window->schedule_refresh();
    }
    target.m_window.activate_with_token(token.characters());
    return {};
}

void RuneApplication::app_open_urls_in_new_tabs(Vector<URL::URL> urls)
{
    if (auto* window = active(); window && !window->m_app_scope.has_value())
        window->app_open_urls_in_new_tabs(move(urls));
    else
        app_open_new_tab(move(urls), {});
}

void RuneApplication::app_open_url_in_new_tab(URL::URL url, Web::HTML::ActivateTab active, Optional<u64> source, WebView::IsPrivate privacy)
{
    if (auto* window = tab_destination(source.has_value() ? owner(*source) : this->active(), privacy))
        window->app_open_url_in_new_tab(move(url), move(active), source.has_value() && window->find_tab(*source) ? source : Optional<u64> {}, move(privacy));
}

void RuneApplication::view_url_change(u64 view_id, URL::URL url)
{
    if (auto* window = owner(view_id))
        window->view_url_change(move(view_id), move(url));
}

void RuneApplication::view_load_finish(u64 view_id, URL::URL url)
{
    if (auto* window = owner(view_id))
        window->view_load_finish(move(view_id), move(url));
}

void RuneApplication::view_top_level_navigation_commit(u64 view_id, bool commits_load)
{
    if (auto* window = owner(view_id))
        window->view_top_level_navigation_commit(move(view_id), move(commits_load));
}

void RuneApplication::view_browser_history_traversal_complete(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_browser_history_traversal_complete(move(view_id));
}

void RuneApplication::view_before_browser_initiated_navigation(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_before_browser_initiated_navigation(move(view_id));
}

void RuneApplication::view_page_cover_change(u64 view_id, bool is_covered)
{
    if (auto* window = owner(view_id))
        window->view_page_cover_change(move(view_id), move(is_covered));
}

void RuneApplication::view_screen_wake_lock_state_changed(u64 id, Web::ScreenWakeLockState state)
{
    auto* window = owner(id);
    auto* tab = window ? window->find_tab(id) : nullptr;
    if (!tab)
        return;
    if (state == Web::ScreenWakeLockState::Released) {
        tab->display_inhibitor.clear();
    } else if (!tab->display_inhibitor.has_value()) {
        auto reason = WebView::sleep_inhibition_reason("Playing video"sv, tab->url, window->privacy());
        tab->display_inhibitor = WakeLock::DisplaySleepInhibitor::create(reason);
    }
}

void RuneApplication::view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason)
{
    if (auto* window = owner(view_id))
        window->view_web_content_crashed(move(view_id), move(reason));
}

void RuneApplication::view_request_alert(u64 view_id, Utf16String message)
{
    if (auto* window = owner(view_id))
        window->view_request_alert(move(view_id), move(message));
}

void RuneApplication::view_request_confirm(u64 view_id, Utf16String message)
{
    if (auto* window = owner(view_id))
        window->view_request_confirm(move(view_id), move(message));
}

void RuneApplication::view_request_prompt(u64 view_id, Utf16String message, Utf16String default_value)
{
    if (auto* window = owner(view_id))
        window->view_request_prompt(move(view_id), move(message), move(default_value));
}

void RuneApplication::view_request_set_prompt_text(u64 view_id, Utf16String message)
{
    if (auto* window = owner(view_id))
        window->view_request_set_prompt_text(move(view_id), move(message));
}

void RuneApplication::view_request_accept_dialog(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_request_accept_dialog(move(view_id));
}

void RuneApplication::view_request_dismiss_dialog(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_request_dismiss_dialog(move(view_id));
}

void RuneApplication::app_display_error_dialog(String message)
{
    if (auto* window = active())
        window->m_dialogs.show_application_error(move(message));
    else
        warnln("DerpBird: {}", message);
}

void RuneApplication::app_display_openssl_mismatch(String curl_version, String linked_version)
{
    app_display_error_dialog(MUST(String::formatted("OpenSSL version mismatch. curl uses {} and DerpBird uses {}.", curl_version, linked_version)));
}

void RuneApplication::view_request_before_unload(u64 view_id, u64 answer_id, String source)
{
    if (auto* window = owner(view_id))
        window->view_request_before_unload(move(view_id), move(answer_id), move(source));
}

void RuneApplication::view_request_external_url_confirmation(u64 view_id, u64 answer_id, URL::URL url, URL::Origin initiator_origin, String application_name)
{
    if (auto* window = owner(view_id))
        window->view_request_external_url_confirmation(move(view_id), move(answer_id), move(url), move(initiator_origin), move(application_name));
}

void RuneApplication::view_http_authentication_succeeded(u64 view_id, String origin, String authorization)
{
    auto* window = owner(view_id);
    auto value = authorization.bytes_as_string_view();
    if (!window || !value.starts_with("Basic "sv))
        return;
    auto decoded = decode_base64(value.substring_view(6));
    if (decoded.is_error())
        return;
    StringView fields { decoded.value().bytes() };
    auto split = fields.find(':');
    if (!split.has_value() || !Utf8View(fields).validate())
        return;
    window->offer_login(view_id, move(origin), MUST(String::from_utf8(fields.substring_view(0, *split))),
        MUST(String::from_utf8(fields.substring_view(*split + 1))));
}

void RuneApplication::view_http_authentication(u64 view_id, u64 challenge_id, String origin, bool retry)
{
    if (auto* window = owner(view_id))
        window->view_http_authentication(move(view_id), move(challenge_id), move(origin), move(retry));
}

void RuneApplication::view_request_authentication(u64 view_id, u64 request_id, URL::URL url, bool navigates_top_level_traversable)
{
    if (auto* window = owner(view_id))
        window->view_request_authentication(move(view_id), move(request_id), move(url), move(navigates_top_level_traversable));
}

void RuneApplication::view_cancel_authentication_request(u64 view_id, u64 request_id)
{
    if (auto* window = owner(view_id))
        window->view_cancel_authentication_request(move(view_id), move(request_id));
}

void RuneApplication::view_request_permission(u64 view_id, u64 answer_id, WebView::PermissionPromptRequest request)
{
    if (auto* window = owner(view_id))
        window->view_request_permission(move(view_id), move(answer_id), move(request));
}

void RuneApplication::view_cancel_permission_prompt(u64 view_id, WebView::PermissionPromptRequest request)
{
    if (auto* window = owner(view_id))
        window->view_cancel_permission_prompt(move(view_id), move(request));
}

void RuneApplication::view_request_color_picker(u64 view_id, Color current_color)
{
    if (auto* window = owner(view_id))
        window->view_request_color_picker(move(view_id), move(current_color));
}

void RuneApplication::view_request_date_picker(u64 view_id, Utf16String input_type, Utf16String value, Utf16String minimum, Utf16String maximum)
{
    if (auto* window = owner(view_id))
        window->view_request_date_picker(move(view_id), move(input_type), move(value), move(minimum), move(maximum));
}

void RuneApplication::view_request_paste_confirmation(u64 view_id, u64 answer_id)
{
    if (auto* window = owner(view_id))
        window->view_request_paste_confirmation(move(view_id), move(answer_id));
}

void RuneApplication::view_cancel_paste_confirmation(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_cancel_paste_confirmation(move(view_id));
}

void RuneApplication::view_request_pin(u64 view, u64 id, WebView::PinPromptReason reason, String site)
{
    if (auto* window = owner(view))
        window->m_passkeys.pin(view, id, reason, site);
    else
        async_view_answer_pin(view, id, {});
}

void RuneApplication::view_request_passkey_choice(u64 view, u64 id, WebView::PasskeyChoiceKind kind, String site, Vector<Utf16String> options)
{
    if (auto* window = owner(view))
        window->m_passkeys.choice(view, id, kind, site, options);
    else
        async_view_answer_passkey_choice(view, id, {});
}

void RuneApplication::view_request_security_key_prompt(u64 view, u64 id, WebView::SecurityKeyPromptKind kind, String site, ByteBuffer code)
{
    if (auto* window = owner(view))
        window->m_passkeys.touch(view, id, kind, site, move(code));
    else
        async_view_answer(view, id, false);
}

void RuneApplication::view_update_phone_prompt(u64 view, WebView::PhonePromptState state)
{
    if (auto* window = owner(view))
        window->m_passkeys.phone(view, state);
}

void RuneApplication::view_dismiss_passkey_prompt(u64 view)
{
    if (auto* window = owner(view))
        window->m_passkeys.dismiss(view);
}

void RuneApplication::view_show_passkey_message(u64 view, WebView::PasskeyMessage reason, String site)
{
    if (auto* window = owner(view))
        window->m_passkeys.message(view, reason, site);
}

void RuneApplication::download_added(Hub::DownloadState download)
{
    for (auto& window : m_windows) {
        if (window->m_app_scope.has_value() && download.source_view_id == window->m_view)
            window->m_app_downloads.set(download.id);
    }
    download_updated(move(download));
}

void RuneApplication::download_updated(Hub::DownloadState download)
{
    auto id = download.id;
    bool added = false;
    auto& current = m_downloads.ensure(id, [&] {
        added = true;
        return move(download);
    });
    if (!added)
        swap(current, download);
    for (auto& window : m_windows)
        window->m_services.download_updated(current, added ? nullptr : &download);
}

void RuneApplication::download_removed(u64 id, WebView::IsPrivate is_private)
{
    if (!m_downloads.remove(id))
        return;
    for (auto& window : m_windows) {
        window->m_app_downloads.remove(id);
        window->m_services.download_removed(id, is_private);
    }
}

void RuneApplication::app_display_download_confirmation_dialog(String download_name, ByteString path)
{
    if (auto* window = active())
        window->app_display_download_confirmation_dialog(move(download_name), move(path));
}

void RuneApplication::video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms)
{
    for (auto& window : m_windows)
        window->video_super_resolution_status_changed(available, active, effective_quality, input_width, input_height, output_width, output_height, cost_ms);
}

void RuneApplication::settings_changed(ByteString settings_json, u64 last_applied_change_id)
{
    m_state.settings_json = settings_json;
    for (auto& window : m_windows)
        window->settings_changed(settings_json, last_applied_change_id);
}

void RuneApplication::view_request_website_issue_report(u64 id)
{
    auto* window = owner(id);
    if (!window || window->m_view != id || window->m_closing)
        return;
    if (window->m_website_report.is_open())
        return;
    auto page = view_page_description(id);
    auto request = m_next_report_id++;
    window->m_website_report.open({ page.take_url(), page.take_user_agent(), page.viewport_size(), page.device_pixel_ratio(), page.zoom_level() }, id, request, window->m_ui);
    async_view_request_page_dumps(id, request);
    async_request_platform_features_description(request);
}

void RuneApplication::view_page_dumps(u64 view, u64 request, Optional<String> dumps)
{
    if (auto* window = owner(view))
        window->m_website_report.page_dumps(request, move(dumps));
}

void RuneApplication::platform_features_description(u64 request, ByteString description)
{
    for (auto& window : m_windows) {
        if (window->m_website_report.matches(request))
            return window->m_website_report.platform_features(request, move(description));
    }
}

void RuneApplication::request_finished(u64 request_id, bool had_network_error, Optional<u32> response_code, Vector<HTTP::Header> response_headers, ByteString body)
{
    if (auto callback = m_report_requests.take(request_id); callback.has_value()) {
        (*callback)({ had_network_error, response_code, move(response_headers), move(body) });
        return;
    }
    for (auto& window : m_windows)
        window->request_finished(request_id, had_network_error, response_code, response_headers, body);
}

void RuneApplication::view_visited_page(u64 view_id, URL::URL url, Optional<String> title, WebView::HistoryVisitTransition transition)
{
    if (auto* window = owner(view_id))
        window->view_visited_page(move(view_id), move(url), move(title), move(transition));
}

void RuneApplication::view_visited_page_title_change(u64 view_id, URL::URL url, String title)
{
    if (auto* window = owner(view_id))
        window->view_visited_page_title_change(move(view_id), move(url), move(title));
}

void RuneApplication::refresh_private_settings(RuneBrowser* source)
{
    for (auto& window : m_windows) {
        if (window.ptr() != source && window->m_private && window->m_site_settings.is_open())
            window->schedule_refresh();
    }
}

void RuneApplication::private_host_settings_forgotten()
{
    m_private_force_dark_per_host.clear();
    refresh_private_settings(nullptr);
}

void RuneApplication::refresh_notices()
{
    for (auto& window : m_windows)
        window->schedule_refresh();
}

void RuneApplication::app_did_enable_devtools(u16 port)
{
    m_state.devtools_enabled = true;
    m_state.devtools_port = port;
    refresh_notices();
}

void RuneApplication::app_did_disable_devtools()
{
    m_disabling_devtools = false;
    m_state.devtools_enabled = false;
    m_state.devtools_port.clear();
    refresh_notices();
}

void RuneApplication::app_gpu_painting_changed(bool enabled)
{
    m_state.gpu_painting_enabled = enabled;
    refresh_notices();
}

void RuneApplication::app_did_clear_history_since(UnixDateTime since)
{
    for (auto& window : m_windows)
        window->app_did_clear_history_since(since);
}

void RuneApplication::extension_bookmarks_read(u64 request_id)
{
    if (auto* window = active())
        window->extension_bookmarks_read(move(request_id));
}

void RuneApplication::extension_history_search(WebView::ExtensionHistorySearch search)
{
    if (auto* window = active())
        window->extension_history_search(move(search));
}

void RuneApplication::web_ui_opened(u64 web_ui_id, String host, WebView::IsPrivate is_private)
{
    if (auto* window = active())
        window->web_ui_opened(move(web_ui_id), move(host), move(is_private));
}

void RuneApplication::web_ui_message(u64 web_ui_id, String name, JsonValue data)
{
    if (auto* window = active())
        window->web_ui_message(move(web_ui_id), move(name), move(data));
}

void RuneApplication::web_ui_closed(u64 web_ui_id)
{
    if (auto* window = active())
        window->web_ui_closed(move(web_ui_id));
}

void RuneApplication::app_ask_user_for_download_path(u64 id, ByteString file, Optional<ByteString> directory)
{
    if (auto* window = active())
        window->app_ask_user_for_download_path(move(id), move(file), move(directory));
}

void RuneApplication::view_request_file_picker(u64 id, Web::HTML::FileFilter filter, Web::HTML::AllowMultipleFiles multiple)
{
    if (auto* window = owner(id))
        window->view_request_file_picker(move(id), move(filter), move(multiple));
}

void RuneApplication::view_request_context_menu(u64 view_id, WebView::ContextMenuRequest request)
{
    if (auto* window = owner(view_id))
        window->view_request_context_menu(move(view_id), move(request));
}

void RuneApplication::view_did_make_link_to_highlight(u64 view_id, Optional<URL::URL> url)
{
    if (auto* window = owner(view_id))
        window->view_did_make_link_to_highlight(move(view_id), move(url));
}

void RuneApplication::view_request_select_dropdown(u64 view_id, u64 id, Gfx::IntRect rect, float font_size, Vector<Web::HTML::SelectItem> items)
{
    if (auto* window = owner(view_id))
        window->view_request_select_dropdown(move(view_id), move(id), move(rect), move(font_size), move(items));
}

void RuneApplication::view_close_select_dropdown(u64 view_id)
{
    if (auto* window = owner(view_id))
        window->view_close_select_dropdown(move(view_id));
}

void RuneApplication::view_favicon_change(u64 id, Optional<Gfx::ShareableBitmap> icon, Optional<URL::URL> icon_url, Vector<URL::URL> redirects)
{
    if (auto* window = owner(id))
        window->view_favicon_change(move(id), move(icon), move(icon_url), move(redirects));
}

void RuneApplication::view_tab_indicator_change(u64 id, WebView::TabIndicator indicator, bool visible)
{
    auto* window = owner(id);
    if (!window)
        return;
    auto& tab = *window->find_tab(id);
    if (tab.discarded_state.has_value() || tab.info.get_bool("crashed"sv).value_or(false))
        return;

    StringView key;
    switch (indicator) {
    case WebView::TabIndicator::PlayingAudio:
        key = "audible"sv;
        break;
    case WebView::TabIndicator::UsingCamera:
        key = "usingCamera"sv;
        break;
    case WebView::TabIndicator::UsingMicrophone:
        key = "usingMicrophone"sv;
        break;
    case WebView::TabIndicator::UsingLocation:
        key = "usingLocation"sv;
        break;
    }
    if (tab.info.get_bool(key) != visible) {
        tab.info.set(key, visible);
        window->schedule_refresh(id);
    }
}

void RuneApplication::view_state_changed(u64 id, Hub::ViewState state)
{
    if (auto* window = owner(id))
        window->view_state_changed(move(id), move(state));
}

void RuneApplication::derpbird_shell_request(u64 id, u64 request_id, JsonValue data)
{
    if (auto* window = owner(id))
        window->derpbird_shell_request(move(id), move(request_id), move(data));
}

void RuneApplication::derpbird_ui_request(u64 request_id, u64 id, String operation, JsonValue payload)
{
    if (auto* window = owner(id))
        window->derpbird_ui_request(move(request_id), move(id), move(operation), move(payload));
}

void RuneApplication::derpbird_ui_event(u64 id, String name, JsonValue data)
{
    if (id == 0 && name == "automation"sv)
        return m_automation.publish_event(move(data));
    if (auto* window = owner(id))
        window->derpbird_ui_event(move(id), move(name), move(data));
}

void RuneApplication::view_selected_text(u64 id, u64 request, Optional<ByteString> selection)
{
    if (auto* window = owner(id))
        window->view_selected_text(id, request, move(selection));
}

void RuneApplication::view_find_in_page(u64 id, size_t index, Optional<size_t> count)
{
    if (auto* window = owner(id))
        window->view_find_in_page(move(id), move(index), move(count));
}

void RuneApplication::app_read_clipboard_item(u64 id)
{
    if (auto* window = active())
        window->app_read_clipboard_item(move(id));
    else
        async_answer_clipboard_item(id, {});
}

RunePip* RuneApplication::pip(u64 id)
{
    auto it = m_pips.find(id);
    return it == m_pips.end() ? nullptr : it->value.ptr();
}

RunePage* RuneApplication::page_for_view(u64 id)
{
    if (auto* host = extension_host(id))
        return host->panel(id)->page.ptr();
    if (auto* video = pip(id))
        return video->page();
    if (auto* window = owner(id))
        return window->find_tab(id)->page.ptr();
    return nullptr;
}

void RuneApplication::pip_open(u64 id, u64 owner_id, Gfx::IntSize size)
{
    auto* source = owner(owner_id);
    if (!source)
        return async_pip_did_close(id, false);

    auto video = make<RunePip>(*this, id, owner_id, source->output_size());
    video->on_back_to_tab = [this, owner_id, id] {
        auto* window = owner(owner_id);
        auto* video = pip(id);
        if (!window || !video)
            return;
        window->activate(*window->find_tab(owner_id));
        video->window().activate_window(window->m_window, video->input().seat(), video->input().serial());
    };
    if (auto result = video->open(size); result.is_error()) {
        warnln("Cannot open picture-in-picture: {}", result.error());
        video->close(false);
    }
    // Even on failure the Hub retains the view until pip_close arrives.
    m_pips.set(id, move(video));
}

void RuneApplication::pip_close(u64 id)
{
    if (!m_pips.remove(id))
        async_destroy_view(id);
}

void RuneApplication::pip_hide(u64 id)
{
    if (auto* video = pip(id); video && video->page())
        video->hide();
}

void RuneApplication::pip_set_video_size(u64 id, Gfx::IntSize size)
{
    if (auto* video = pip(id); video && video->page())
        video->set_video_size(size);
}

void RuneApplication::view_picture_in_picture_control_activated(u64 id, Compositing::PictureInPictureControl control)
{
    if (auto* video = pip(id))
        video->view_picture_in_picture_control_activated(id, control);
}

void RuneApplication::view_release_input(u64 view, u64 input_id)
{
    if (auto* window = owner(view))
        window->find_tab(view)->pending_drops.remove(input_id);
}

void RuneApplication::view_finish_handling_drag_event(u64 view, u64 input_id, Web::DragEvent event)
{
    auto* window = owner(view);
    if (!window || event.type != Web::DragEvent::Type::Drop)
        return;
    auto urls = window->find_tab(view)->pending_drops.take(input_id);
    if (!urls.has_value() || window->m_view != view)
        return;
    async_view_load(view, urls->first(), Web::Bindings::NavigationHistoryBehavior::Auto);
    for (size_t i = 1; i < urls->size(); ++i)
        (void)window->new_tab((*urls)[i], false);
}

// Hub only returns unhandled keys. A deferred Escape belongs to the find
// session and focused page which sent it, never a later search.
void RuneApplication::view_finish_handling_key_event(u64 id, u64 input_id, Web::KeyEvent)
{
    RuneLatency::reply(input_id, id, "engine_unhandled_key");
    auto* window = owner(id);
    if (!window || window->m_view != id || !window->m_page_focus || window->m_dialog_open || !window->m_window.is_focused())
        return;
    auto* tab = window->find_tab(id);
    if (!tab || !input_id || tab->pending_find_escape != input_id)
        return;
    JsonObject action;
    action.set("type"sv, "tab.find-end"sv);
    (void)window->command(action);
}

void RuneApplication::view_finish_handling_mouse_event(u64 id, u64 input_id, Web::MouseEvent event, Web::EventResult result, Web::MouseInputTiming timing)
{
    RuneLatency::reply(input_id, id, "engine_mouse", &timing);
    if (auto* video = pip(id))
        video->view_finish_handling_mouse_event(id, input_id, move(event), result);
}

void RuneApplication::view_install_backing_stores(u64 view_id, u64 page_id, Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores)
{
    if (auto* page = page_for_view(view_id))
        page->view_install_backing_stores(page_id, move(bitmap_ids), move(backing_stores));
}

void RuneApplication::view_add_backing_stores(u64 view_id, Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores)
{
    if (auto* page = page_for_view(view_id))
        page->view_add_backing_stores(move(bitmap_ids), move(backing_stores));
}

void RuneApplication::view_retire_backing_stores(u64 view_id, Vector<i32> bitmap_ids)
{
    if (auto* page = page_for_view(view_id))
        page->view_retire_backing_stores(move(bitmap_ids));
}

void RuneApplication::view_present_backing_store(u64 view_id, u64 page_id, i32 bitmap_id, Gfx::IntSize size, double device_pixel_ratio)
{
    if (auto* page = page_for_view(view_id))
        page->view_present_backing_store(page_id, bitmap_id, size, device_pixel_ratio);
}

void RuneApplication::view_accept_presented_backing_store(u64 view_id, i32 bitmap_id, Gfx::IntRect damage_rect)
{
    if (auto* page = page_for_view(view_id))
        page->view_accept_presented_backing_store(bitmap_id, damage_rect);
}

void RuneApplication::view_keep_front_backing_store_as_backup(u64 view_id)
{
    if (auto* page = page_for_view(view_id))
        page->view_keep_front_backing_store_as_backup();
}

void RuneApplication::view_clear_backup_backing_store(u64 view_id)
{
    if (auto* page = page_for_view(view_id))
        page->view_clear_backup_backing_store();
}

void RuneApplication::view_clear_backing_stores(u64 view_id)
{
    if (auto* page = page_for_view(view_id))
        page->view_clear_backing_stores();
}

void RuneApplication::view_did_present_frame_in_remote_layer(u64 view_id, Gfx::IntSize size, double device_pixel_ratio)
{
    if (auto* page = page_for_view(view_id))
        page->view_did_present_frame_in_remote_layer(size, device_pixel_ratio);
}

void RuneApplication::app_set_clipboard_text(String text, WebView::Application::ClipboardType type)
{
    if (auto* window = active())
        window->app_set_clipboard_text(move(text), move(type));
}

void RuneApplication::app_insert_clipboard_item(Web::Clipboard::SystemClipboardItem item)
{
    if (auto* window = active())
        window->app_insert_clipboard_item(move(item));
}

void RuneApplication::app_read_clipboard_text(u64 id, WebView::Application::ClipboardType type)
{
    if (auto* window = active())
        window->app_read_clipboard_text(move(id), move(type));
    else
        async_answer_clipboard_text(id, Utf16String {});
}

}

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    TRY(Core::System::signal(SIGPIPE, SIG_IGN));
    Core::EventLoop loop;
    ScopeGuard shutdown_latency = [] { Ladybird::RuneLatency::shutdown(); };
    auto paths = TRY(WebView::get_paths_for_helper_process("ladybird-hub"sv));
    auto path = paths.first();
    if (Hub::LaunchArguments::inspect(arguments.strings.slice(1)).headless) {
        execv(path.characters(), arguments.argv);
        return Error::from_syscall("execv"sv, errno);
    }
    auto window = make<Ladybird::RuneWindow>();
    auto* agent = getenv("DERPBIRD_AGENT");
    window->set_app_id(agent && !strcmp(agent, "1") ? "org.derpbird.Agent"_string : "derpbird"_string);
    // GPU selection only needs the connection. Wait for the session plan
    // before creating the first xdg_toplevel, just like subsequent windows.
    TRY(window->connect_display());

    auto sockets = TRY(Core::System::socketpair(AF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0));
    auto browser = adopt_ref(*new Ladybird::RuneApplication(TRY(IPC::Transport::adopt_socket(move(sockets[0])))));
    Hub::UIInfo info {};
    browser->populate_language_info(info);
    info.browser_shortcuts = {
        "Ctrl+Q"_string, "Ctrl+L"_string, "Ctrl+D"_string, "Ctrl+F"_string, "Ctrl+H"_string, "Ctrl+J"_string,
        "Ctrl+T"_string, "Ctrl+W"_string, "Ctrl+N"_string, "Ctrl+Shift+N"_string, "Ctrl+Shift+T"_string,
        "Ctrl+R"_string, "Ctrl+Shift+R"_string, "Alt+Left"_string, "Alt+Right"_string,
        "F5"_string, "F11"_string, "F12"_string,
    };
    for (int digit = 0; digit <= 9; ++digit)
        info.browser_shortcuts.append(TRY(String::formatted("Ctrl+{}", digit)));
    info.interface_color_scheme = Web::CSS::PreferredColorScheme::Dark;
    info.supports_vertical_tabs = true;
    info.supports_picture_in_picture = true;
    info.supports_private_browsing_windows = true;
    info.supports_client_side_window_decorations = true;
    info.has_location_source = true;
    info.preferred_languages.append("en-US"_string);
    {
        // Keep the Vulkan driver loaded until Rune has created its own instance.
        VkInstance probe {};
        ScopeGuard destroy_probe = [&] { vkDestroyInstance(probe, nullptr); };
        Ladybird::set_presentation_gpu(info, window->display(), probe);
        IPC::MessageBuffer buffer;
        IPC::Encoder encoder { buffer };
        TRY(encoder.encode(info));
        Vector<ByteString> args;
        args.append(ByteString::formatted("--ui-info={}", encode_hex(buffer.data().span())));
        args.append(ByteString::formatted("--ui-pid={}", Core::System::getpid()));
        for (auto arg : arguments.strings.slice(1))
            args.append(arg);

        Core::ProcessSpawnOptions options {
            .name = "ladybird-hub"sv,
            .executable = path,
            .arguments = args,
        };
        options.inherited_handles.append({ "ipc"sv, sockets[1] });
        auto hub = TRY(Core::Process::spawn(options));
        sockets[1].close();
        auto state = browser->try_initialize();
        if (state.is_error())
            return hub.wait_for_termination();
        auto theme = LexicalPath::join(LexicalPath(path).dirname(), "../share/Lagom/themes/Dark.ini"sv);
        TRY(browser->start(state.release_value(), theme.string(), move(window)));
    }
    int code = loop.exec();
    if (!code)
        browser->finish();
    return code;
}
