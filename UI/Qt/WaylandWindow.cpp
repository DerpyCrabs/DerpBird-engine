/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <UI/Qt/WaylandWindow.h>

#include <QGuiApplication>
#include <QLibraryInfo>
#include <QPointer>
#include <QWidget>
#include <QWindow>
#ifdef DERPBIRD_HAS_WAYLAND_APP_ID
#    include <qpa/qplatformwindow_p.h>
// Generated listeners cast away const, as in WaylandPageSurface.cpp.
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wcast-qual"
#    include <xdg-shell-client-protocol.h>
#    pragma GCC diagnostic pop
#endif

#include <string.h>
#include <wayland-client.h>

namespace Ladybird {

#if QT_VERSION < QT_VERSION_CHECK(6, 11, 0)
struct WaylandApplicationRevision2 : QNativeInterface::Private::TypeInfo<QNativeInterface::QWaylandApplication> {
    static constexpr int revision() { return 2; }
};
#endif

QNativeInterface::QWaylandApplication* wayland_application()
{
#if QT_VERSION < QT_VERSION_CHECK(6, 11, 0)
    // Qt 6.11 appended xkbContext() to the interface and bumped the revision. The virtual methods used here retain
    // their layout, so a build against Qt 6.10 can request revision 2 when it runs with the newer library.
    static bool const use_revision_2 = QLibraryInfo::version() >= QVersionNumber(6, 11);
    if (use_revision_2)
        return qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication, WaylandApplicationRevision2>();
#endif
    return qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
}

void set_wayland_window_identity(QWidget& widget, QByteArray app_id)
{
#ifdef DERPBIRD_HAS_WAYLAND_APP_ID
    if (!wayland_application())
        return;
    widget.setProperty("_derpbirdWaylandAppId", app_id);
    widget.winId(); // Create the platform window before show(), without mapping it.
    auto* window = widget.windowHandle();
    auto* native = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
    if (!native)
        return;
    auto apply = [widget_ptr = QPointer<QWidget>(&widget), native] {
        if (!widget_ptr)
            return;
        auto current = widget_ptr->property("_derpbirdWaylandAppId").toByteArray();
        if (current.isEmpty())
            return;
        if (auto* toplevel = native->surfaceRole<xdg_toplevel>())
            xdg_toplevel_set_app_id(toplevel, current.constData());
    };
    // Qt emits this after its default app_id, before the initial surface commit.
    // Keep a single connection for hide/show surface recreation and live renames.
    if (!widget.property("_derpbirdWaylandAppIdConnected").toBool()) {
        widget.setProperty("_derpbirdWaylandAppIdConnected", true);
        QObject::connect(native, &QNativeInterface::Private::QWaylandWindow::surfaceRoleCreated, &widget, apply);
    }
    apply();
#else
    Q_UNUSED(widget);
    Q_UNUSED(app_id);
#endif
}


wl_surface* wayland_surface_for_window(QWindow const& window)
{
    if (!window.handle() || !wayland_application())
        return nullptr;

    // Since Qt 6.10, the Wayland backend returns its wl_surface as the window ID.
    return reinterpret_cast<wl_surface*>(window.winId());
}

bool wayland_compositor_moves_dragged_windows()
{
    static bool const moves_dragged_windows = [] {
        auto* application = wayland_application();
        auto* display = application ? application->display() : nullptr;
        if (!display)
            return false;

        // NB: The globals are listed on a queue of our own, so that Qt's queue never sees our registry's events.
        auto* queue = wl_display_create_queue(display);
        auto* display_on_queue = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(display_on_queue), queue);
        auto* registry = wl_display_get_registry(display_on_queue);

        bool has_toplevel_drag_manager = false;
        static wl_registry_listener const listener {
            .global = [](void* data, wl_registry*, uint32_t, char const* interface, uint32_t) {
                if (strcmp(interface, "xdg_toplevel_drag_manager_v1") == 0)
                    *static_cast<bool*>(data) = true; },
            .global_remove = [](void*, wl_registry*, uint32_t) { },
        };
        wl_registry_add_listener(registry, &listener, &has_toplevel_drag_manager);
        wl_display_roundtrip_queue(display, queue);

        wl_registry_destroy(registry);
        wl_proxy_wrapper_destroy(display_on_queue);
        wl_event_queue_destroy(queue);
        return has_toplevel_drag_manager;
    }();
    return moves_dragged_windows;
}

}
