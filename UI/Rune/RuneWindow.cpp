/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneWindow.h"

#include <AK/ByteString.h>
#include <AK/StdLibExtras.h>
#include <AK/WeakPtr.h>
#include <LibCore/EventLoop.h>
#include <UI/Qt/WaylandRegistry.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <xdg-activation-v1-client-protocol.h>
#include <xdg-shell-client-protocol.h>
#include <xdg-toplevel-icon-v1-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

namespace {

constexpr u32 MAX_COMPOSITOR_VERSION = 6;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
constexpr u32 MAX_XDG_WM_BASE_VERSION = XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION;
#else
constexpr u32 MAX_XDG_WM_BASE_VERSION = 5;
#endif
constexpr u32 MAX_XDG_ACTIVATION_VERSION = 1;
constexpr u32 MAX_OUTPUT_VERSION = 4;

void destroy_output(wl_output* output, u32 version)
{
    if (!output)
        return;
#ifdef WL_OUTPUT_RELEASE_SINCE_VERSION
    if (version >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
        wl_output_release(output);
        return;
    }
#else
    (void)version;
#endif
    wl_output_destroy(output);
}

}

struct RuneWindow::PendingActivation {
    AK_ALLOC_WITH_KMALLOC;

    RuneWindow* source { nullptr };
    WeakPtr<RuneWindow> target;
    xdg_activation_token_v1* token { nullptr };

    ~PendingActivation()
    {
        if (token) {
            xdg_activation_token_v1_destroy(token);
            token = nullptr;
        }
    }
};

RuneWindow::RuneWindow() = default;

RuneWindow::~RuneWindow()
{
    close();
}

ErrorOr<void> RuneWindow::connect_display()
{
    if (m_display)
        return {};

    m_display = wl_display_connect(nullptr);
    if (!m_display)
        return Error::from_string_literal("Failed to connect to Wayland display");

    m_registry = wl_display_get_registry(m_display);
    if (!m_registry) {
        close();
        return Error::from_string_literal("Failed to obtain Wayland registry");
    }

    static wl_registry_listener const registry_listener {
        .global = [](void* data, wl_registry* registry, uint32_t name, char const* interface, uint32_t version) { static_cast<RuneWindow*>(data)->handle_registry_global(registry, name, interface, version); },
        .global_remove = [](void* data, wl_registry*, uint32_t name) { static_cast<RuneWindow*>(data)->handle_registry_global_remove(name); },
    };
    wl_registry_add_listener(m_registry, &registry_listener, this);

    if (wl_display_roundtrip(m_display) < 0) {
        close();
        return Error::from_string_literal("Wayland registry roundtrip failed");
    }

    if (!m_compositor) {
        close();
        return Error::from_string_literal("Wayland compositor missing wl_compositor");
    }
    if (!m_xdg_wm_base) {
        close();
        return Error::from_string_literal("Wayland compositor missing xdg_wm_base");
    }

    static xdg_wm_base_listener const wm_base_listener {
        .ping = [](void*, xdg_wm_base* wm_base, uint32_t serial) {
            xdg_wm_base_pong(wm_base, serial);
        },
    };
    xdg_wm_base_add_listener(m_xdg_wm_base, &wm_base_listener, this);
    return {};
}

ErrorOr<void> RuneWindow::open(int initial_width, int initial_height, bool initially_maximized)
{
    if (m_surface)
        return {};
    TRY(connect_display());
    if (initial_width > 0)
        m_default_width = initial_width;
    if (initial_height > 0)
        m_default_height = initial_height;

    m_surface = wl_compositor_create_surface(m_compositor);
    if (!m_surface) {
        close();
        return Error::from_string_literal("Failed to create wl_surface");
    }

    static wl_surface_listener const surface_listener {
        .enter = [](void* data, wl_surface*, wl_output* output) { static_cast<RuneWindow*>(data)->handle_surface_enter(output); },
        .leave = [](void* data, wl_surface*, wl_output* output) { static_cast<RuneWindow*>(data)->handle_surface_leave(output); },
        .preferred_buffer_scale = [](void* data, wl_surface*, int32_t factor) { static_cast<RuneWindow*>(data)->handle_surface_preferred_scale(factor); },
        .preferred_buffer_transform = [](void*, wl_surface*, uint32_t) { },
    };
    wl_surface_add_listener(m_surface, &surface_listener, this);

    m_xdg_surface = xdg_wm_base_get_xdg_surface(m_xdg_wm_base, m_surface);
    if (!m_xdg_surface) {
        close();
        return Error::from_string_literal("Failed to create xdg_surface");
    }

    static xdg_surface_listener const xdg_surface_listener_impl {
        .configure = [](void* data, xdg_surface*, uint32_t serial) {
            static_cast<RuneWindow*>(data)->handle_xdg_surface_configure(serial);
        },
    };
    xdg_surface_add_listener(m_xdg_surface, &xdg_surface_listener_impl, this);

    m_xdg_toplevel = xdg_surface_get_toplevel(m_xdg_surface);
    if (!m_xdg_toplevel) {
        close();
        return Error::from_string_literal("Failed to create xdg_toplevel");
    }

    static xdg_toplevel_listener const toplevel_listener {
        .configure = [](void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array* states) {
            bool maximized = false;
            bool fullscreen = false;
            bool resizing = false;
            bool activated = false;
            bool suspended = false;
            u32 tiled_edges = 0;
            if (states && states->data) {
                auto const* begin = static_cast<u32 const*>(states->data);
                auto count = states->size / sizeof(u32);
                for (size_t i = 0; i < count; ++i) {
                    switch (begin[i]) {
                    case XDG_TOPLEVEL_STATE_MAXIMIZED:
                        maximized = true;
                        break;
                    case XDG_TOPLEVEL_STATE_FULLSCREEN:
                        fullscreen = true;
                        break;
                    case XDG_TOPLEVEL_STATE_RESIZING:
                        resizing = true;
                        break;
                    case XDG_TOPLEVEL_STATE_TILED_TOP:
                        tiled_edges |= to_underlying(ResizeEdge::Top);
                        break;
                    case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
                        tiled_edges |= to_underlying(ResizeEdge::Bottom);
                        break;
                    case XDG_TOPLEVEL_STATE_TILED_LEFT:
                        tiled_edges |= to_underlying(ResizeEdge::Left);
                        break;
                    case XDG_TOPLEVEL_STATE_TILED_RIGHT:
                        tiled_edges |= to_underlying(ResizeEdge::Right);
                        break;
                    case XDG_TOPLEVEL_STATE_ACTIVATED:
                        activated = true;
                        break;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
                    case XDG_TOPLEVEL_STATE_SUSPENDED:
                        suspended = true;
                        break;
#endif
                    default:
                        break;
                    }
                }
            }
            auto& window = *static_cast<RuneWindow*>(data);
            window.handle_xdg_toplevel_configure(width, height, maximized, fullscreen, resizing, activated);
            window.m_pending.tiled_edges = tiled_edges;
            window.m_pending.suspended = suspended;
        },
        .close = [](void* data, xdg_toplevel*) { static_cast<RuneWindow*>(data)->handle_xdg_toplevel_close(); },
        .configure_bounds = [](void* data, xdg_toplevel*, int32_t width, int32_t height) { static_cast<RuneWindow*>(data)->handle_xdg_toplevel_configure_bounds(width, height); },
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
    };
    xdg_toplevel_add_listener(m_xdg_toplevel, &toplevel_listener, this);

    if (!m_title.is_empty()) {
        auto title = m_title.to_byte_string();
        xdg_toplevel_set_title(m_xdg_toplevel, title.characters());
    }
    if (!m_app_id.is_empty()) {
        auto app_id = m_app_id.to_byte_string();
        xdg_toplevel_set_app_id(m_xdg_toplevel, app_id.characters());
    }
    if (m_min_width > 0 || m_min_height > 0)
        xdg_toplevel_set_min_size(m_xdg_toplevel, m_min_width, m_min_height);
    if (m_max_width > 0 || m_max_height > 0)
        xdg_toplevel_set_max_size(m_xdg_toplevel, m_max_width, m_max_height);
    if (initially_maximized)
        xdg_toplevel_set_maximized(m_xdg_toplevel);

    wl_surface_commit(m_surface);
    flush();

    int fd = wl_display_get_fd(m_display);
    m_notifier = Core::Notifier::construct(fd, Core::NotificationType::Read);
    m_notifier->on_activation = [this] { dispatch_events(); };

    return {};
}

void RuneWindow::close()
{
    stop_watching_frame_delivery();
    if (m_notifier) {
        m_notifier->set_enabled(false);
        m_notifier = nullptr;
    }
    m_pending_activations.clear();
    if (m_xdg_toplevel) {
        xdg_toplevel_destroy(m_xdg_toplevel);
        m_xdg_toplevel = nullptr;
    }
    if (m_xdg_surface) {
        xdg_surface_destroy(m_xdg_surface);
        m_xdg_surface = nullptr;
    }
    if (m_surface) {
        wl_surface_destroy(m_surface);
        m_surface = nullptr;
    }
    for (auto const& entry : m_outputs)
        destroy_output(entry.proxy, entry.version);
    m_outputs.clear();
    m_entered_outputs.clear();

    if (m_xdg_activation) {
        xdg_activation_v1_destroy(m_xdg_activation);
        m_xdg_activation = nullptr;
    }
    m_xdg_activation_name = 0;
    if (m_xdg_wm_base) {
        xdg_wm_base_destroy(m_xdg_wm_base);
        m_xdg_wm_base = nullptr;
    }
    if (m_compositor) {
        wl_compositor_destroy(m_compositor);
        m_compositor = nullptr;
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
    if (m_display) {
        wl_display_disconnect(m_display);
        m_display = nullptr;
    }

    m_width = 0;
    m_height = 0;
    m_bounds_width = 0;
    m_bounds_height = 0;
    m_scale = 1.0f;
    m_has_preferred_scale = false;
    m_preferred_scale = 1;
    m_configured = false;
    m_focused = false;
    m_suspended = false;
    m_has_suspend_state = false;
    m_fullscreen = false;
    m_maximized = false;
    m_resizing = false;
    m_dispatch_pending_scheduled = false;
    m_tiled_edges = 0;
    m_pending = {};
}

void RuneWindow::set_title(String const& title)
{
    if (m_title == title)
        return;
    m_title = title;
    if (!m_xdg_toplevel)
        return;
    auto c_title = title.to_byte_string();
    xdg_toplevel_set_title(m_xdg_toplevel, c_title.characters());
    flush();
}

void RuneWindow::set_app_id(String const& app_id)
{
    if (m_app_id == app_id)
        return;
    m_app_id = app_id;
    if (!m_xdg_toplevel)
        return;
    auto c_app_id = app_id.to_byte_string();
    xdg_toplevel_set_app_id(m_xdg_toplevel, c_app_id.characters());
    flush();
}

void RuneWindow::set_icon_name(WaylandRegistry& registry, char const* name)
{
    if (!m_xdg_toplevel)
        return;
    auto* manager = registry.bind<xdg_toplevel_icon_manager_v1>(xdg_toplevel_icon_manager_v1_interface, 1);
    if (!manager)
        return;
    // The toplevel retains the icon through the next surface commit.
    // A theme name needs neither a pixel buffer nor a size roundtrip.
    if (auto* icon = xdg_toplevel_icon_manager_v1_create_icon(manager)) {
        xdg_toplevel_icon_v1_set_name(icon, name);
        xdg_toplevel_icon_manager_v1_set_icon(manager, m_xdg_toplevel, icon);
        xdg_toplevel_icon_v1_destroy(icon);
    }
    xdg_toplevel_icon_manager_v1_destroy(manager);
}

void RuneWindow::resize(int width, int height)
{
    if (!m_xdg_surface)
        return;
    m_width = width;
    m_height = height;
    xdg_surface_set_window_geometry(m_xdg_surface, 0, 0, width, height);
    if (on_configure)
        on_configure(width, height, m_scale);
    flush();
}

void RuneWindow::set_min_size(int width, int height)
{
    m_min_width = max(width, 0);
    m_min_height = max(height, 0);
    if (!m_xdg_toplevel)
        return;
    xdg_toplevel_set_min_size(m_xdg_toplevel, m_min_width, m_min_height);
    flush();
}

void RuneWindow::set_max_size(int width, int height)
{
    m_max_width = max(width, 0);
    m_max_height = max(height, 0);
    if (!m_xdg_toplevel)
        return;
    xdg_toplevel_set_max_size(m_xdg_toplevel, m_max_width, m_max_height);
    flush();
}

void RuneWindow::set_fullscreen(bool fullscreen)
{
    if (!m_xdg_toplevel)
        return;
    if (fullscreen)
        xdg_toplevel_set_fullscreen(m_xdg_toplevel, nullptr);
    else
        xdg_toplevel_unset_fullscreen(m_xdg_toplevel);
    flush();
}

void RuneWindow::set_maximized(bool maximized)
{
    if (!m_xdg_toplevel)
        return;
    if (maximized)
        xdg_toplevel_set_maximized(m_xdg_toplevel);
    else
        xdg_toplevel_unset_maximized(m_xdg_toplevel);
    flush();
}

void RuneWindow::minimize()
{
    if (!m_xdg_toplevel)
        return;
    xdg_toplevel_set_minimized(m_xdg_toplevel);
    flush();
}

RuneWindow::ResizeEdge RuneWindow::resize_edges_for(float x, float y, int margin) const
{
    if (m_maximized || m_fullscreen || x < 0 || y < 0 || x >= m_width || y >= m_height)
        return ResizeEdge::None;
    u32 edges = 0;
    if (x < static_cast<float>(margin))
        edges |= to_underlying(ResizeEdge::Left);
    else if (x >= static_cast<float>(m_width - margin))
        edges |= to_underlying(ResizeEdge::Right);
    if (y < static_cast<float>(margin))
        edges |= to_underlying(ResizeEdge::Top);
    else if (y >= static_cast<float>(m_height - margin))
        edges |= to_underlying(ResizeEdge::Bottom);
    return static_cast<ResizeEdge>(edges & ~m_tiled_edges);
}

Optional<u32> RuneWindow::cursor_for_resize_edges(ResizeEdge edges)
{
    using enum ResizeEdge;
    switch (edges) {
    case None:
        return {};
    case Top:
    case Bottom:
        return 4u;
    case Left:
    case Right:
        return 5u;
    case TopLeft:
    case BottomRight:
        return 8u;
    case TopRight:
    case BottomLeft:
        return 9u;
    }
    return {};
}

void RuneWindow::start_move(wl_seat* seat, u32 serial)
{
    if (!m_xdg_toplevel || !seat)
        return;
    xdg_toplevel_move(m_xdg_toplevel, seat, serial);
    flush();
}

void RuneWindow::start_resize(wl_seat* seat, u32 serial, ResizeEdge edge)
{
    if (!m_xdg_toplevel || !seat)
        return;
    xdg_toplevel_resize(m_xdg_toplevel, seat, serial, to_underlying(edge));
    flush();
}

void RuneWindow::activate_window(RuneWindow& target, wl_seat* seat, u32 serial)
{
    if (!m_display || !m_xdg_activation || !target.m_display || !target.m_xdg_activation || !target.m_surface)
        return;

    auto* xdg_token = xdg_activation_v1_get_activation_token(m_xdg_activation);
    if (!xdg_token)
        return;

    auto pending = make<PendingActivation>();
    pending->source = this;
    pending->target = target.make_weak_ptr();
    pending->token = xdg_token;

    static xdg_activation_token_v1_listener const activation_token_listener {
        .done = [](void* data, xdg_activation_token_v1*, char const* token) {
            auto* pending_activation = static_cast<PendingActivation*>(data);
            if (!pending_activation || !pending_activation->source)
                return;
            pending_activation->source->handle_activation_token_done(pending_activation, token);
        },
    };
    xdg_activation_token_v1_add_listener(xdg_token, &activation_token_listener, pending.ptr());

    if (seat)
        xdg_activation_token_v1_set_serial(xdg_token, serial, seat);
    if (m_surface)
        xdg_activation_token_v1_set_surface(xdg_token, m_surface);
    if (!target.m_app_id.is_empty()) {
        auto app_id = target.m_app_id.to_byte_string();
        xdg_activation_token_v1_set_app_id(xdg_token, app_id.characters());
    }

    m_pending_activations.append(move(pending));
    xdg_activation_token_v1_commit(xdg_token);
    flush();
}

void RuneWindow::flush()
{
    if (!m_display)
        return;
    while (wl_display_flush(m_display) < 0) {
        if (errno == EINTR)
            continue;
        break;
    }
}

bool RuneWindow::handle_display_disconnect()
{
    if (!m_display)
        return false;
    // Vulkan's Wayland queue may see the compositor go away before the
    // main queue gets a read notification. Only probe on a failed present.
    auto error = wl_display_get_error(m_display);
    if (error != EPIPE && error != ECONNRESET) {
        pollfd socket { wl_display_get_fd(m_display), 0, 0 };
        if (error || poll(&socket, 1, 0) <= 0 || !(socket.revents & POLLHUP))
            return false;
    }
    display_lost();
    return true;
}

void RuneWindow::display_lost()
{
    if (!m_notifier)
        return;
    m_notifier->set_enabled(false);
    m_notifier = nullptr;
    if (on_display_lost)
        on_display_lost();
}

void RuneWindow::dispatch_pending_events()
{
    m_dispatch_pending_scheduled = false;
    if (!m_display)
        return;

    auto alive = make_weak_ptr();
    if (wl_display_dispatch_pending(m_display) < 0) {
        if (alive)
            display_lost();
        return;
    }
    if (alive && m_display)
        flush();
}

void RuneWindow::schedule_dispatch_pending()
{
    if (!m_display || m_dispatch_pending_scheduled)
        return;
    m_dispatch_pending_scheduled = true;
    Core::deferred_invoke([weak = make_weak_ptr()] {
        if (weak)
            weak->dispatch_pending_events();
    });
}

ErrorOr<void> RuneWindow::wait_for_configure(AK::Duration timeout)
{
    if (m_configured)
        return {};
    if (!m_display)
        return Error::from_string_literal("Wayland display not connected");

    auto deadline = MonotonicTime::now() + timeout;
    if (wl_display_roundtrip(m_display) < 0)
        return Error::from_string_literal("Missing xdg configure");

    while (!m_configured) {
        auto now = MonotonicTime::now();
        if (now >= deadline)
            return Error::from_string_literal("Timed out waiting for xdg configure");

        while (wl_display_prepare_read(m_display) != 0) {
            if (wl_display_dispatch_pending(m_display) < 0)
                return Error::from_string_literal("Missing xdg configure");
            if (m_configured)
                return {};
        }

        flush();
        auto remaining_ms = static_cast<int>(min<i64>((deadline - now).to_milliseconds(), 100));
        if (remaining_ms <= 0)
            remaining_ms = 1;
        struct pollfd pfd {
            .fd = wl_display_get_fd(m_display),
            .events = POLLIN,
            .revents = 0,
        };
        int ready = ::poll(&pfd, 1, remaining_ms);
        if (ready < 0) {
            wl_display_cancel_read(m_display);
            if (errno == EINTR)
                continue;
            return Error::from_string_literal("Missing xdg configure");
        }
        if (ready == 0) {
            wl_display_cancel_read(m_display);
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            wl_display_cancel_read(m_display);
            return Error::from_string_literal("Missing xdg configure");
        }
        if (wl_display_read_events(m_display) < 0 || wl_display_dispatch_pending(m_display) < 0)
            return Error::from_string_literal("Missing xdg configure");
    }
    return {};
}

void RuneWindow::dispatch_events()
{
    if (!m_display)
        return;

    auto alive = make_weak_ptr();

    constexpr int max_iterations = 8;
    for (int iteration = 0; iteration < max_iterations; ++iteration) {
        while (wl_display_prepare_read(m_display) != 0) {
            if (wl_display_dispatch_pending(m_display) < 0) {
                if (alive)
                    display_lost();
                return;
            }
            if (!alive || !m_display)
                return;
        }

        // Vulkan WSI shares this wl_display and may have already drained the
        // socket into its own queue. Never block in wl_display_read_events().
        struct pollfd pfd {
            .fd = wl_display_get_fd(m_display),
            .events = POLLIN,
            .revents = 0,
        };
        int ready = 0;
        do {
            ready = ::poll(&pfd, 1, 0);
        } while (ready < 0 && errno == EINTR);

        if (ready < 0) {
            wl_display_cancel_read(m_display);
            if (alive)
                display_lost();
            return;
        }
        if (ready == 0) {
            wl_display_cancel_read(m_display);
            break;
        }
        if (!(pfd.revents & POLLIN)) {
            wl_display_cancel_read(m_display);
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                if (alive)
                    display_lost();
                return;
            }
            break;
        }

        if (wl_display_read_events(m_display) < 0 || wl_display_dispatch_pending(m_display) < 0) {
            if (alive)
                display_lost();
            return;
        }
        if (!alive || !m_display)
            return;
    }

    if (alive && m_display)
        flush();
}

void RuneWindow::handle_registry_global(wl_registry* registry, u32 name, char const* interface, u32 version)
{
    if (strcmp(interface, wl_compositor_interface.name) == 0 && !m_compositor) {
        m_compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, min(version, MAX_COMPOSITOR_VERSION)));
        return;
    }

    if (strcmp(interface, xdg_wm_base_interface.name) == 0 && !m_xdg_wm_base) {
        m_xdg_wm_base = static_cast<xdg_wm_base*>(
            wl_registry_bind(registry, name, &xdg_wm_base_interface, min(version, MAX_XDG_WM_BASE_VERSION)));
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
        m_has_suspend_state = version >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION;
#endif
        return;
    }

    if (strcmp(interface, xdg_activation_v1_interface.name) == 0 && !m_xdg_activation) {
        m_xdg_activation = static_cast<xdg_activation_v1*>(
            wl_registry_bind(registry, name, &xdg_activation_v1_interface, min(version, MAX_XDG_ACTIVATION_VERSION)));
        if (m_xdg_activation)
            m_xdg_activation_name = name;
        return;
    }

    if (strcmp(interface, wl_output_interface.name) == 0) {
        u32 bound_version = min(version, MAX_OUTPUT_VERSION);
        auto* output = static_cast<wl_output*>(
            wl_registry_bind(registry, name, &wl_output_interface, bound_version));
        if (!output)
            return;

        static wl_output_listener const output_listener {
            .geometry = [](void* data, wl_output* output, i32 x, i32 y, i32, i32, i32, char const*, char const*, i32 transform) {
                for (auto& entry : static_cast<RuneWindow*>(data)->m_outputs) {
                    if (entry.proxy != output)
                        continue;
                    entry.mode.set_location({ x, y });
                    entry.rotated = transform == WL_OUTPUT_TRANSFORM_90 || transform == WL_OUTPUT_TRANSFORM_270
                        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
                }
            },
            .mode = [](void* data, wl_output* output, u32 flags, i32 w, i32 h, i32 refresh) {
                if (!(flags & WL_OUTPUT_MODE_CURRENT))
                    return;
                for (auto& entry : static_cast<RuneWindow*>(data)->m_outputs) {
                    if (entry.proxy != output)
                        continue;
                    entry.mode.set_size({ w, h });
                    entry.refresh_rate = refresh > 0 ? refresh / 1000.0 : 60.0;
                }
            },
            .done = [](void* data, wl_output*) {
                auto& window = *static_cast<RuneWindow*>(data);
                if (window.on_screens_changed)
                    window.on_screens_changed();
            },
            .scale = [](void* data, wl_output* out, int32_t factor) { static_cast<RuneWindow*>(data)->handle_output_scale(out, factor); },
            .name = [](void*, wl_output*, char const*) { },
            .description = [](void*, wl_output*, char const*) { },
        };
        wl_output_add_listener(output, &output_listener, this);
        m_outputs.append(OutputEntry { .name = name, .version = bound_version, .proxy = output, .scale = 1 });
    }
}

Vector<RuneWindow::Screen> RuneWindow::screens() const
{
    Vector<Screen> result;
    for (auto const& entry : m_outputs) {
        if (entry.mode.is_empty())
            continue;
        auto rect = entry.mode;
        if (entry.rotated)
            rect.set_size({ entry.mode.height(), entry.mode.width() });
        Screen screen { rect, entry.scale, entry.refresh_rate, entry.name };
        // WebView uses the first screen as the main one.
        if (m_entered_outputs.contains_slow(entry.proxy))
            result.prepend(screen);
        else
            result.append(screen);
    }
    return result;
}

Optional<u64> RuneWindow::display_id() const
{
    for (auto* entered : m_entered_outputs) {
        for (auto const& entry : m_outputs) {
            if (entry.proxy == entered && entry.name != 0)
                return static_cast<u64>(entry.name);
        }
    }
    for (auto const& entry : m_outputs) {
        if (entry.name != 0)
            return static_cast<u64>(entry.name);
    }
    return {};
}

void RuneWindow::handle_registry_global_remove(u32 name)
{
    if (m_xdg_activation && name == m_xdg_activation_name) {
        xdg_activation_v1_destroy(m_xdg_activation);
        m_xdg_activation = nullptr;
        m_xdg_activation_name = 0;
        return;
    }

    for (size_t i = 0; i < m_outputs.size(); ++i) {
        if (m_outputs[i].name != name)
            continue;
        auto entry = m_outputs[i];
        m_outputs.remove(i);
        m_entered_outputs.remove_all_matching([&](wl_output* output) { return output == entry.proxy; });
        destroy_output(entry.proxy, entry.version);
        update_scale();
        if (on_screens_changed)
            on_screens_changed();
        return;
    }
}

void RuneWindow::handle_surface_enter(wl_output* output)
{
    if (!output || m_entered_outputs.contains_slow(output))
        return;
    m_entered_outputs.append(output);
    update_scale();
    if (on_screens_changed)
        on_screens_changed();
}

void RuneWindow::handle_surface_leave(wl_output* output)
{
    if (!output)
        return;
    if (m_entered_outputs.remove_all_matching([&](wl_output* entry) { return entry == output; })) {
        update_scale();
        if (on_screens_changed)
            on_screens_changed();
    }
}

void RuneWindow::handle_surface_preferred_scale(i32 factor)
{
    if (factor <= 0)
        return;
    m_has_preferred_scale = true;
    m_preferred_scale = factor;
    update_scale();
}

void RuneWindow::handle_output_scale(wl_output* output, i32 factor)
{
    if (factor <= 0)
        return;
    for (auto& entry : m_outputs) {
        if (entry.proxy == output) {
            entry.scale = factor;
            if (m_entered_outputs.contains_slow(output))
                update_scale();
            return;
        }
    }
}

void RuneWindow::update_scale()
{
    float new_scale = 1.0f;
    if (m_has_preferred_scale) {
        new_scale = static_cast<float>(m_preferred_scale);
    } else {
        i32 max_scale = 1;
        for (auto* entered : m_entered_outputs) {
            for (auto const& entry : m_outputs) {
                if (entry.proxy == entered && entry.scale > max_scale)
                    max_scale = entry.scale;
            }
        }
        new_scale = static_cast<float>(max_scale);
    }

    if (new_scale == m_scale)
        return;

    m_scale = new_scale;
    if (m_configured && on_configure)
        on_configure(m_width, m_height, m_scale);
}

void RuneWindow::handle_xdg_toplevel_configure(int width, int height, bool maximized, bool fullscreen, bool resizing, bool activated)
{
    m_pending.width = width;
    m_pending.height = height;
    m_pending.maximized = maximized;
    m_pending.fullscreen = fullscreen;
    m_pending.resizing = resizing;
    m_pending.activated = activated;
}

void RuneWindow::handle_xdg_toplevel_configure_bounds(int width, int height)
{
    m_bounds_width = width;
    m_bounds_height = height;
}

void RuneWindow::handle_xdg_surface_configure(u32 serial)
{
    xdg_surface_ack_configure(m_xdg_surface, serial);

    int new_width = m_pending.width > 0 ? m_pending.width : (m_width > 0 ? m_width : m_default_width);
    int new_height = m_pending.height > 0 ? m_pending.height : (m_height > 0 ? m_height : m_default_height);

    if (!m_configured && m_pending.width <= 0 && m_bounds_width > 0 && new_width > m_bounds_width)
        new_width = m_bounds_width;
    if (!m_configured && m_pending.height <= 0 && m_bounds_height > 0 && new_height > m_bounds_height)
        new_height = m_bounds_height;

    bool first_configure = !m_configured;
    bool size_changed = new_width != m_width || new_height != m_height;
    bool focus_changed = m_pending.activated != m_focused;
    bool mode_changed = m_pending.fullscreen != m_fullscreen || m_pending.maximized != m_maximized;

    m_width = new_width;
    m_height = new_height;
    m_maximized = m_pending.maximized;
    m_fullscreen = m_pending.fullscreen;
    m_resizing = m_pending.resizing;
    m_tiled_edges = m_pending.tiled_edges;
    m_focused = m_pending.activated;
    m_configured = true;

    xdg_surface_set_window_geometry(m_xdg_surface, 0, 0, m_width, m_height);

    auto alive = make_weak_ptr();

    if ((first_configure || size_changed || mode_changed) && on_configure)
        on_configure(m_width, m_height, m_scale);

    if (alive && m_has_suspend_state) {
        set_suspended(m_pending.suspended);
    } else if (alive && focus_changed) {
        if (m_focused) {
            stop_watching_frame_delivery();
            set_suspended(false);
        } else {
            watch_frame_delivery();
        }
    }
    if (alive && (focus_changed || (first_configure && m_focused)) && on_focus)
        on_focus(m_focused);
}

void RuneWindow::set_suspended(bool suspended)
{
    if (exchange(m_suspended, suspended) != suspended && on_suspended)
        on_suspended(suspended);
}

void RuneWindow::note_page_frame()
{
    // On xdg-shell < 6 a tiled window may disappear without another focus
    // change. Sample only while an unfocused page is already painting.
    if (!m_has_suspend_state && !m_focused && !m_visibility_frame && on_suspended
        && MonotonicTime::now() - m_last_visibility_check >= AK::Duration::from_seconds(1))
        watch_frame_delivery();
}

void RuneWindow::watch_frame_delivery()
{
    if (!on_suspended || !m_surface || m_visibility_frame)
        return;
    // Older compositors can keep a hidden workspace on the same output.
    // A visible, unfocused surface still receives a frame callback. Leave
    // a single callback armed while hidden so uncovering it resumes paint.
    static constexpr wl_callback_listener listener {
        [](void* data, wl_callback*, u32) {
            auto& window = *static_cast<RuneWindow*>(data);
            window.stop_watching_frame_delivery();
            window.set_suspended(false);
        }
    };
    m_last_visibility_check = MonotonicTime::now();
    m_visibility_frame = wl_surface_frame(m_surface);
    wl_callback_add_listener(m_visibility_frame, &listener, this);
    wl_surface_commit(m_surface);
    flush();
    if (!m_visibility_timeout) {
        m_visibility_timeout = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(250), [this] {
            if (!m_focused && m_visibility_frame)
                set_suspended(true);
        });
    }
    m_visibility_timeout->start();
}

void RuneWindow::stop_watching_frame_delivery()
{
    if (m_visibility_timeout)
        m_visibility_timeout->stop();
    if (auto* callback = exchange(m_visibility_frame, nullptr))
        wl_callback_destroy(callback);
}

void RuneWindow::handle_xdg_toplevel_close()
{
    if (on_close)
        on_close();
}

void RuneWindow::handle_activation_token_done(PendingActivation* pending, char const* token_str)
{
    if (!pending)
        return;

    auto target = pending->target;
    m_pending_activations.remove_first_matching([&](OwnPtr<PendingActivation> const& entry) {
        return entry.ptr() == pending;
    });

    if (!token_str || token_str[0] == '\0')
        return;

    auto* target_window = target.ptr();
    if (target_window)
        target_window->activate_with_token(token_str);
}

void RuneWindow::activate_with_token(char const* token)
{
    if (!token || !*token || !m_xdg_activation || !m_surface || !m_display)
        return;
    xdg_activation_v1_activate(m_xdg_activation, token, m_surface);
    flush();
}

}
