/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneDesktop.h"
#include "RuneGlibBridge.h"

#include <AK/Array.h>
#include <AK/Atomic.h>
#include <AK/ByteString.h>
#include <AK/Debug.h>
#include <AK/Format.h>
#include <AK/LexicalPath.h>
#include <AK/ScopeGuard.h>
#include <AK/Time.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/System.h>
#include <LibWebView/DesktopPortal.h>
#include <LibWebView/NoOpNotificationBackend.h>
#if defined(AK_OS_LINUX) || defined(AK_OS_FREEBSD)
#    include <LibWebView/GeolocationProviderPortal.h>
#    include <LibWebView/NotificationBackendFreedesktop.h>
#endif
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib.h>

namespace Ladybird {

namespace {

struct AliveFlag {
    Atomic<bool> alive { true };
    RuneDesktop* desktop { nullptr };
};

static constexpr auto default_ladybird_desktop_id = "derpbird.desktop"sv;

struct RuneDesktopAppLaunchContext {
    GAppLaunchContext parent_instance;
    Optional<String> activation_token;
};

struct RuneDesktopAppLaunchContextClass {
    GAppLaunchContextClass parent_class;
};

static GType rune_desktop_app_launch_context_get_type();

G_DEFINE_TYPE(RuneDesktopAppLaunchContext, rune_desktop_app_launch_context, G_TYPE_APP_LAUNCH_CONTEXT)

static char* copy_activation_token(String const& activation_token)
{
    auto bytes = activation_token.bytes_as_string_view();
    return g_strndup(bytes.characters_without_null_termination(), bytes.length());
}

static char* rune_desktop_app_launch_context_get_startup_notify_id(GAppLaunchContext* context, GAppInfo*, GList*)
{
    auto* self = reinterpret_cast<RuneDesktopAppLaunchContext*>(context);
    if (!self->activation_token.has_value())
        return nullptr;
    return copy_activation_token(*self->activation_token);
}

static void rune_desktop_app_launch_context_finalize(GObject* object)
{
    auto* self = reinterpret_cast<RuneDesktopAppLaunchContext*>(object);
    self->activation_token.~Optional<String>();
    G_OBJECT_CLASS(rune_desktop_app_launch_context_parent_class)->finalize(object);
}

static void rune_desktop_app_launch_context_class_init(RuneDesktopAppLaunchContextClass* klass)
{
    auto* launch_context_class = G_APP_LAUNCH_CONTEXT_CLASS(klass);
    auto* object_class = G_OBJECT_CLASS(klass);
    launch_context_class->get_startup_notify_id = rune_desktop_app_launch_context_get_startup_notify_id;
    object_class->finalize = rune_desktop_app_launch_context_finalize;
}

static void rune_desktop_app_launch_context_init(RuneDesktopAppLaunchContext* self)
{
    new (&self->activation_token) Optional<String> {};
}

static GAppLaunchContext* create_launch_context(Optional<String> const& activation_token)
{
    if (!activation_token.has_value() || activation_token->is_empty())
        return nullptr;

    auto* context = reinterpret_cast<RuneDesktopAppLaunchContext*>(g_object_new(rune_desktop_app_launch_context_get_type(), nullptr));
    context->activation_token = *activation_token;

    // GLib versions before 2.76 do not propagate the startup notification ID as an XDG activation token.
    if (glib_check_version(2, 76, 0)) {
        auto* token = copy_activation_token(*context->activation_token);
        g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "XDG_ACTIVATION_TOKEN", token);
        g_free(token);
    }

    return G_APP_LAUNCH_CONTEXT(context);
}

static Optional<ByteString> current_process_desktop_file()
{
    auto desktop_file = Core::Environment::get("GIO_LAUNCHED_DESKTOP_FILE"sv);
    auto desktop_file_pid = Core::Environment::get("GIO_LAUNCHED_DESKTOP_FILE_PID"sv);
    if (!desktop_file.has_value() || !desktop_file_pid.has_value())
        return {};

    auto pid = desktop_file_pid->to_number<pid_t>();
    if (!pid.has_value() || *pid != Core::System::getpid())
        return {};
    return ByteString { desktop_file.value() };
}

static bool is_ladybird_app(GAppInfo* app_info, StringView ladybird_desktop_id, Optional<ByteString> const& ladybird_desktop_file)
{
    auto* application_id = g_app_info_get_id(app_info);
    if (application_id && application_id == ladybird_desktop_id)
        return true;

    if (!ladybird_desktop_file.has_value())
        return false;

    auto* launched_app_info = g_desktop_app_info_new_from_filename(ladybird_desktop_file->characters());
    if (!launched_app_info)
        return false;
    ScopeGuard release_app_info = [&] {
        g_object_unref(launched_app_info);
    };
    return g_app_info_equal(app_info, G_APP_INFO(launched_app_info)) != FALSE;
}

static bool is_dispatcher_app(GAppInfo* app_info)
{
    static constexpr Array dispatchers {
        "exo-open"sv,
        "gio"sv,
        "gnome-open"sv,
        "gvfs-open"sv,
        "kde-open"sv,
        "kde-open5"sv,
        "kde-open6"sv,
        "kioclient"sv,
        "kioclient5"sv,
        "kioclient6"sv,
        "xdg-open"sv,
    };

    auto* executable = g_app_info_get_executable(app_info);
    if (!executable)
        return false;
    return dispatchers.contains_slow(LexicalPath::basename(executable));
}

static Core::GeolocationError geolocation_provider_unavailable_error()
{
    return { Core::GeolocationError::Type::PositionUnavailable, "The location provider is not available"_string };
}

struct LaunchTaskData {
    AK_ALLOC_WITH_KMALLOC;

    String application_name;
    WebView::ExternalURLHandler::LaunchCallback callback;
};

struct LaunchTaskTag {
    AK_ALLOC_WITH_KMALLOC;

    AliveFlag* alive_flag { nullptr };
    u64 token { 0 };

    ~LaunchTaskTag()
    {
        if (alive_flag)
            g_atomic_rc_box_release(alive_flag);
    }
};

struct PendingTaskEntry {
    GCancellable* cancellable { nullptr };
    OwnPtr<LaunchTaskData> launch_data;
};

struct ResolveTaskData {
    AK_ALLOC_WITH_KMALLOC;

    AliveFlag* alive_flag { nullptr };
    u64 token { 0 };
    u64 request_id { 0 };
    ByteString scheme;
    String ladybird_desktop_id;
    Optional<ByteString> ladybird_desktop_file;

    ~ResolveTaskData()
    {
        if (alive_flag)
            g_atomic_rc_box_release(alive_flag);
    }
};

struct ResolveTaskResult {
    AK_ALLOC_WITH_KMALLOC;

    GAppInfo* app_info { nullptr };
    String application_name;
    bool is_ladybird { false };

    ~ResolveTaskResult()
    {
        if (app_info)
            g_object_unref(app_info);
    }
};

} // namespace

struct RuneDesktop::GlibState {
    AK_ALLOC_WITH_KMALLOC;

    GlibState()
        : bridge(RuneGlibBridge::Mode::Private, [this] { return !pending_tasks.is_empty(); })
    {
    }

    AliveFlag* alive_flag { nullptr };
    RuneGlibBridge bridge;
    HashMap<u64, PendingTaskEntry> pending_tasks;
};

class RuneGIOExternalURLHandler final : public WebView::ExternalURLHandler {
public:
    RuneGIOExternalURLHandler(WeakPtr<RuneDesktop> desktop, GAppInfo* app_info, String application_name, bool is_ladybird)
        : WebView::ExternalURLHandler(move(application_name), is_ladybird)
        , m_desktop(move(desktop))
        , m_app_info(app_info)
    {
    }

    virtual ~RuneGIOExternalURLHandler() override
    {
        if (m_app_info)
            g_object_unref(m_app_info);
    }

    virtual void launch(URL::URL const& url, LaunchCallback callback) const override
    {
        auto* desktop = m_desktop.ptr();
        if (!desktop || !m_app_info) {
            callback(false);
            return;
        }

        NonnullRefPtr protected_this { *this };
        auto const* desktop_id_ptr = g_app_info_get_id(m_app_info);
        auto desktop_id = desktop_id_ptr ? StringView { desktop_id_ptr, strlen(desktop_id_ptr) } : StringView {};

        desktop->request_activation_token(desktop_id, [protected_this = move(protected_this), url, callback = move(callback)](Optional<String> activation_token) mutable {
            protected_this->launch_with_token(url, activation_token, move(callback));
        });
    }

private:
    void launch_with_token(URL::URL const& url, Optional<String> const& activation_token, LaunchCallback callback) const
    {
        auto* desktop = m_desktop.ptr();
        if (!desktop || !m_app_info || !desktop->ensure_glib_context()) {
            callback(false);
            return;
        }

        auto serialized_url = url.serialize().to_byte_string();
        GList uris {
            .data = const_cast<char*>(serialized_url.characters()),
            .next = nullptr,
            .prev = nullptr,
        };

        auto* launch_context = create_launch_context(activation_token);
        ScopeGuard release_launch_context = [&] {
            if (launch_context)
                g_object_unref(launch_context);
        };

        desktop->disarm_glib_sources();

        u64 token = desktop->m_next_task_token++;
        GCancellable* cancellable = g_cancellable_new();
        auto launch_data = make<LaunchTaskData>(LaunchTaskData {
            .application_name = application_name(),
            .callback = move(callback),
        });
        desktop->m_glib->pending_tasks.set(token, PendingTaskEntry {
            .cancellable = cancellable,
            .launch_data = move(launch_data),
        });

        auto* tag = new LaunchTaskTag {
            .alive_flag = static_cast<AliveFlag*>(g_atomic_rc_box_acquire(desktop->m_glib->alive_flag)),
            .token = token,
        };
        g_object_set_data_full(G_OBJECT(cancellable), "rune-launch-tag", tag, [](gpointer ptr) {
            delete static_cast<LaunchTaskTag*>(ptr);
        });

        RuneGlibBridge::ThreadDefaultGuard context_guard { desktop->m_glib->bridge.context() };

        g_app_info_launch_uris_async(
            m_app_info,
            &uris,
            launch_context,
            cancellable,
            [](GObject* source_object, GAsyncResult* async_result, gpointer user_data) {
                auto* tag = static_cast<LaunchTaskTag*>(user_data);

                GError* error = nullptr;
                gboolean ok = g_app_info_launch_uris_finish(G_APP_INFO(source_object), async_result, &error);
                ScopeGuard free_error = [&] {
                    if (error)
                        g_error_free(error);
                };

                if (!tag || !tag->alive_flag || !tag->alive_flag->alive.load(AK::MemoryOrder::memory_order_acquire))
                    return;

                auto* self = tag->alive_flag->desktop;
                if (!self || !self->m_glib)
                    return;

                auto entry = self->m_glib->pending_tasks.take(tag->token);
                if (!entry.has_value())
                    return;

                auto data = move(entry->launch_data);
                if (entry->cancellable)
                    g_object_unref(entry->cancellable);

                if (!data)
                    return;

                if (ok) {
                    data->callback(true);
                    return;
                }

                if (error)
                    warnln("Unable to launch external URL with {}: {}", data->application_name, error->message);
                else
                    warnln("Unable to launch external URL with {}", data->application_name);
                data->callback(false);
            },
            tag);

        desktop->schedule_glib_pump();
    }

    WeakPtr<RuneDesktop> m_desktop;
    GAppInfo* m_app_info { nullptr };
};

// A sandbox hides the desktop's applications from GIO, so a sandboxed browser leaves the choice of application to the
// desktop's OpenURI portal.
class RunePortalExternalURLHandler final : public WebView::ExternalURLHandler {
public:
    explicit RunePortalExternalURLHandler(WeakPtr<RuneDesktop> desktop)
        : WebView::ExternalURLHandler({}, false)
        , m_desktop(move(desktop))
    {
    }

    virtual void launch(URL::URL const& url, LaunchCallback callback) const override
    {
        auto* desktop = m_desktop.ptr();
        if (!desktop) {
            callback(false);
            return;
        }
        desktop->request_activation_token({}, [url, callback = move(callback)](Optional<String> activation_token) mutable {
            WebView::open_uri_through_portal(url, activation_token, move(callback));
        });
    }

private:
    WeakPtr<RuneDesktop> m_desktop;
};

RuneDesktop::RuneDesktop(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
    , m_glib(make<GlibState>())
{
    m_glib->alive_flag = g_atomic_rc_box_new0(AliveFlag);
    m_glib->alive_flag->alive.store(true, AK::MemoryOrder::memory_order_relaxed);
    m_glib->alive_flag->desktop = this;
}

RuneDesktop::~RuneDesktop()
{
    if (m_glib && m_glib->alive_flag) {
        m_glib->alive_flag->alive.store(false, AK::MemoryOrder::memory_order_release);
        m_glib->alive_flag->desktop = nullptr;
        g_atomic_rc_box_release(m_glib->alive_flag);
        m_glib->alive_flag = nullptr;
    }

    if (m_notification_backend) {
        m_notification_backend->on_shown = nullptr;
        m_notification_backend->on_failed = nullptr;
        m_notification_backend->on_clicked = nullptr;
        m_notification_backend->on_closed = nullptr;
        m_notification_backend.clear();
    }

    m_geolocation_requests.clear();
    m_geolocation_watches.clear();
    if (m_geolocation_provider) {
        m_geolocation_provider->on_authorization_change = nullptr;
        m_geolocation_provider.clear();
    }

    m_external_url_handlers.clear();

    if (m_glib) {
        for (auto& [token, entry] : m_glib->pending_tasks) {
            (void)token;
            entry.launch_data.clear();
            if (entry.cancellable) {
                g_cancellable_cancel(entry.cancellable);
                g_object_unref(entry.cancellable);
            }
        }
        m_glib->pending_tasks.clear();
    }

    disarm_glib_sources();
    m_glib.clear();
}

WebView::NotificationBackend& RuneDesktop::ensure_notification_backend()
{
    if (m_notification_backend)
        return *m_notification_backend;

#if defined(AK_OS_LINUX) || defined(AK_OS_FREEBSD)
    m_notification_backend = make<WebView::NotificationBackendFreedesktop>();
#else
    m_notification_backend = make<WebView::NoOpNotificationBackend>();
#endif

    m_notification_backend->on_shown = [weak = make_weak_ptr()](u64 id) {
        if (auto* self = weak.ptr())
            self->m_hub.async_notification_shown(id);
    };
    m_notification_backend->on_failed = [weak = make_weak_ptr()](u64 id) {
        if (auto* self = weak.ptr())
            self->m_hub.async_notification_failed(id);
    };
    m_notification_backend->on_clicked = [weak = make_weak_ptr()](u64 id) {
        if (auto* self = weak.ptr())
            self->m_hub.async_notification_clicked(id);
    };
    m_notification_backend->on_closed = [weak = make_weak_ptr()](u64 id, WebView::NotificationBackend::ByUser by_user) {
        if (auto* self = weak.ptr())
            self->m_hub.async_notification_closed(id, by_user == WebView::NotificationBackend::ByUser::Yes);
    };

    return *m_notification_backend;
}

void RuneDesktop::notification_show(u64 id, u64 page_id, Optional<u64> replaces, Web::NotificationsAPI::NotificationData data, String attribution, Optional<Gfx::ShareableBitmap> icon)
{
    RefPtr<Gfx::Bitmap const> icon_bitmap;
    if (icon.has_value() && icon->is_valid())
        icon_bitmap = icon->bitmap();

    ensure_notification_backend().show({
        .id = id,
        .page_id = Web::PageId { page_id },
        .replaces = replaces,
        .data = move(data),
        .attribution = move(attribution),
        .icon = move(icon_bitmap),
    });
}

void RuneDesktop::notification_close(u64 id)
{
    if (m_notification_backend)
        m_notification_backend->close(id);
}

Core::GeolocationProvider* RuneDesktop::ensure_geolocation_provider()
{
    if (m_geolocation_provider)
        return m_geolocation_provider.ptr();

    if (Core::GeolocationProvider::is_available()) {
        auto provider = Core::GeolocationProvider::create();
        if (provider.is_error()) {
            dbgln("Unable to create the geolocation provider: {}", provider.error());
            return nullptr;
        }
        m_geolocation_provider = provider.release_value();
    } else {
#if defined(AK_OS_LINUX) || defined(AK_OS_FREEBSD)
        auto provider = WebView::GeolocationProviderPortal::create();
        if (provider.is_error()) {
            dbgln("Unable to create the portal geolocation provider: {}", provider.error());
            return nullptr;
        }
        m_geolocation_provider = provider.release_value();
#else
        return nullptr;
#endif
    }

    m_geolocation_provider->on_authorization_change = [weak = make_weak_ptr()] {
        if (auto* self = weak.ptr(); self && self->m_geolocation_provider)
            self->m_hub.async_geolocation_authorization_changed(self->m_geolocation_provider->authorization());
    };
    m_hub.async_geolocation_authorization_changed(m_geolocation_provider->authorization());
    return m_geolocation_provider.ptr();
}

void RuneDesktop::geolocation_start()
{
    (void)ensure_geolocation_provider();
}

void RuneDesktop::geolocation_request_position(u64 id)
{
    auto* provider = ensure_geolocation_provider();
    if (!provider) {
        m_hub.async_geolocation_error(id, geolocation_provider_unavailable_error());
        return;
    }

    auto request = provider->request_current_position(
        [weak = make_weak_ptr(), id](Core::GeolocationCoordinates coordinates) {
            if (auto* self = weak.ptr()) {
                self->m_geolocation_requests.remove(id);
                self->m_hub.async_geolocation_position(id, coordinates);
            }
        },
        [weak = make_weak_ptr(), id](Core::GeolocationError error) {
            if (auto* self = weak.ptr()) {
                self->m_geolocation_requests.remove(id);
                self->m_hub.async_geolocation_error(id, error);
            }
        });
    if (request.is_error()) {
        m_hub.async_geolocation_error(id, request.release_error());
        return;
    }
    m_geolocation_requests.set(id, request.value());
}

void RuneDesktop::geolocation_cancel_position_request(u64 id)
{
    if (auto request = m_geolocation_requests.take(id); request.has_value() && m_geolocation_provider)
        m_geolocation_provider->cancel_current_position_request(*request);
}

void RuneDesktop::geolocation_start_watching(u64 id)
{
    auto* provider = ensure_geolocation_provider();
    if (!provider) {
        m_hub.async_geolocation_error(id, geolocation_provider_unavailable_error());
        return;
    }

    auto watch = provider->start_watching_position(
        [weak = make_weak_ptr(), id](Core::GeolocationCoordinates coordinates) {
            if (auto* self = weak.ptr())
                self->m_hub.async_geolocation_position(id, coordinates);
        },
        [weak = make_weak_ptr(), id](Core::GeolocationError error) {
            if (auto* self = weak.ptr()) {
                if (error.type == Core::GeolocationError::Type::PermissionDenied)
                    self->m_geolocation_watches.remove(id);
                self->m_hub.async_geolocation_error(id, error);
            }
        });
    if (watch.is_error()) {
        m_hub.async_geolocation_error(id, watch.release_error());
        return;
    }
    m_geolocation_watches.set(id, watch.value());
}

void RuneDesktop::geolocation_stop_watching(u64 id)
{
    if (auto watch = m_geolocation_watches.take(id); watch.has_value() && m_geolocation_provider)
        m_geolocation_provider->stop_watching_position(*watch);
}

String RuneDesktop::normalized_desktop_id() const
{
    if (m_desktop_id.is_empty())
        return MUST(String::from_utf8(default_ladybird_desktop_id));
    if (!m_desktop_id.bytes_as_string_view().ends_with(".desktop"sv))
        return MUST(String::formatted("{}.desktop", m_desktop_id));
    return m_desktop_id;
}

void RuneDesktop::request_activation_token(StringView desktop_id, Function<void(Optional<String>)> callback) const
{
    if (on_request_activation_token) {
        on_request_activation_token(desktop_id, move(callback));
        return;
    }
    callback({});
}

void RuneDesktop::finish_external_url_handler_resolution(u64 request_id, RefPtr<WebView::ExternalURLHandler> handler)
{
    if (!handler) {
        m_hub.async_external_url_handler_resolved(request_id, Optional<u64> {}, String {}, false);
        return;
    }

    auto handler_id = m_next_external_url_handler_id++;
    auto application_name = handler->application_name();
    auto is_ladybird = handler->is_ladybird();
    m_external_url_handlers.set(handler_id, handler.release_nonnull());
    m_hub.async_external_url_handler_resolved(request_id, handler_id, move(application_name), is_ladybird);
}

void RuneDesktop::external_url_resolve_handler(u64 request_id, URL::URL url)
{
    if (url.scheme().is_empty() || WebView::ExternalURLRequestPolicy::is_denied_scheme(url.scheme())) {
        finish_external_url_handler_resolution(request_id, nullptr);
        return;
    }

    if (WebView::is_in_an_app_sandbox()) {
        Core::EventLoop::current().deferred_invoke([weak = make_weak_ptr(), request_id] {
            if (auto* self = weak.ptr())
                self->finish_external_url_handler_resolution(request_id, adopt_ref(*new RunePortalExternalURLHandler(weak)));
        });
        return;
    }

    if (!ensure_glib_context()) {
        finish_external_url_handler_resolution(request_id, nullptr);
        return;
    }

    disarm_glib_sources();

    u64 token = m_next_task_token++;
    GCancellable* cancellable = g_cancellable_new();
    m_glib->pending_tasks.set(token, PendingTaskEntry { .cancellable = cancellable, .launch_data = {} });

    auto* task_data = new ResolveTaskData {
        .alive_flag = static_cast<AliveFlag*>(g_atomic_rc_box_acquire(m_glib->alive_flag)),
        .token = token,
        .request_id = request_id,
        .scheme = url.scheme().to_byte_string(),
        .ladybird_desktop_id = normalized_desktop_id(),
        .ladybird_desktop_file = current_process_desktop_file(),
    };

    RuneGlibBridge::ThreadDefaultGuard context_guard { m_glib->bridge.context() };

    GTask* task = g_task_new(
        nullptr,
        cancellable,
        [](GObject*, GAsyncResult* async_result, gpointer) {
            auto* gtask = G_TASK(async_result);
            auto* data = static_cast<ResolveTaskData*>(g_task_get_task_data(gtask));

            GError* error = nullptr;
            auto* raw_result = static_cast<ResolveTaskResult*>(g_task_propagate_pointer(gtask, &error));
            OwnPtr<ResolveTaskResult> result;
            if (raw_result)
                result = adopt_own(*raw_result);
            ScopeGuard free_error = [&] {
                if (error)
                    g_error_free(error);
            };

            if (!data || !data->alive_flag || !data->alive_flag->alive.load(AK::MemoryOrder::memory_order_acquire))
                return;

            auto* self = data->alive_flag->desktop;
            if (!self || !self->m_glib)
                return;

            bool was_tracked = false;
            if (auto it = self->m_glib->pending_tasks.find(data->token); it != self->m_glib->pending_tasks.end()) {
                was_tracked = true;
                if (it->value.cancellable)
                    g_object_unref(it->value.cancellable);
                self->m_glib->pending_tasks.remove(it);
            }

            if (!was_tracked)
                return;

            RefPtr<WebView::ExternalURLHandler> handler;
            if (result && result->app_info) {
                handler = adopt_ref(*new RuneGIOExternalURLHandler(
                    self->make_weak_ptr(),
                    exchange(result->app_info, nullptr),
                    move(result->application_name),
                    result->is_ladybird));
            }
            self->finish_external_url_handler_resolution(data->request_id, move(handler));
        },
        nullptr);

    g_task_set_task_data(task, task_data, [](gpointer ptr) {
        delete static_cast<ResolveTaskData*>(ptr);
    });

    g_task_run_in_thread(task, [](GTask* running_task, gpointer, gpointer ptr, GCancellable* running_cancellable) {
        if (g_cancellable_is_cancelled(running_cancellable)) {
            g_task_return_pointer(running_task, nullptr, nullptr);
            return;
        }

        auto const* data = static_cast<ResolveTaskData const*>(ptr);
        ResolveTaskResult* result = nullptr;
        if (auto* app_info = g_app_info_get_default_for_uri_scheme(data->scheme.characters())) {
            if (is_dispatcher_app(app_info)) {
                g_object_unref(app_info);
            } else {
                auto app_is_ladybird = is_ladybird_app(app_info, data->ladybird_desktop_id, data->ladybird_desktop_file);
                auto* application_name = g_app_info_get_display_name(app_info);
                auto name = application_name
                    ? String::from_utf8_with_replacement_character({ application_name, strlen(application_name) })
                    : "another application"_string;

                result = new ResolveTaskResult {
                    .app_info = app_info,
                    .application_name = move(name),
                    .is_ladybird = app_is_ladybird,
                };
            }
        }

        g_task_return_pointer(running_task, result, [](gpointer res_ptr) {
            delete static_cast<ResolveTaskResult*>(res_ptr);
        });
    });

    g_object_unref(task);
    schedule_glib_pump();
}

void RuneDesktop::external_url_launch(u64 handler_id, u64 request_id, URL::URL url)
{
    if (url.scheme().is_empty() || WebView::ExternalURLRequestPolicy::is_denied_scheme(url.scheme())) {
        m_hub.async_external_url_launched(request_id, false);
        return;
    }

    auto handler = m_external_url_handlers.get(handler_id);
    if (!handler.has_value()) {
        m_hub.async_external_url_launched(request_id, false);
        return;
    }

    (*handler)->launch(url, [weak = make_weak_ptr(), request_id](bool launched) {
        if (auto* self = weak.ptr())
            self->m_hub.async_external_url_launched(request_id, launched);
    });
}

void RuneDesktop::external_url_release_handler(u64 handler_id)
{
    m_external_url_handlers.remove(handler_id);
}

bool RuneDesktop::ensure_glib_context()
{
    return m_glib && m_glib->bridge.ensure_context();
}

void RuneDesktop::schedule_glib_pump()
{
    if (m_glib)
        m_glib->bridge.schedule_pump();
}

void RuneDesktop::disarm_glib_sources()
{
    if (m_glib)
        m_glib->bridge.disarm();
}

} // namespace Ladybird
