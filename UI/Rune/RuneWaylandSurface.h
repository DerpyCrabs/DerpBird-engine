#pragma once

#include <UI/Qt/WaylandRegistry.h>
extern "C" {
#include <UI/Rune/derpbird_ui.h>
}
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <viewporter-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

// A transparent, input-free layer. The page subsurfaces are placed immediately
// above their parent, below this layer. Rune owns the Vulkan swapchain.
class RuneWaylandSurface {
    AK_MAKE_NONCOPYABLE(RuneWaylandSurface);
    AK_MAKE_NONMOVABLE(RuneWaylandSurface);

public:
    RuneWaylandSurface() = default;
    ~RuneWaylandSurface() { detach(); }

    void detach()
    {
        if (!m_surface)
            return;
        if (m_callback)
            wl_callback_destroy(m_callback);
        m_callback = nullptr;
        m_waiting = m_dirty = m_frame_requested = false;
        derpbird_ui_wayland(m_host, 0, 0);
        wp_viewport_destroy(m_viewport);
        wl_subsurface_destroy(m_role);
        wl_surface_destroy(m_surface);
        m_surface = nullptr;
        m_parent = nullptr;
        m_host = nullptr;
    }

    bool active() const { return m_surface; }
    bool waiting_for_redraw() const { return m_waiting && m_dirty; }
    bool is_waiting_for_frame() const { return m_waiting && m_callback != nullptr; }

    void request_frame()
    {
        if (m_surface)
            m_frame_requested = true;
    }

    void prepare_frame_callback()
    {
        if (!m_surface || m_callback)
            return;
        static constexpr wl_callback_listener listener {
            [](void* data, wl_callback* callback, u32) {
                auto& layer = *static_cast<RuneWaylandSurface*>(data);
                wl_callback_destroy(callback);
                layer.m_callback = nullptr;
                layer.m_waiting = false;
                bool should_fire = layer.m_dirty || layer.m_frame_requested;
                layer.m_frame_requested = false;
                if (should_fire && layer.on_frame)
                    layer.on_frame();
            }
        };
        m_callback = wl_surface_frame(m_surface);
        wl_callback_add_listener(m_callback, &listener, this);
    }

    void note_external_present()
    {
        if (m_callback)
            m_waiting = true;
        m_dirty = false;
    }

    wl_surface* surface() const { return m_surface; }

    Function<void()> on_frame;

    bool defer_hover()
    {
        if (!m_waiting)
            return false;
        m_dirty = true;
        return true;
    }

    void update()
    {
        if (!m_surface || !m_host)
            return;
        // Request before Vulkan commits. An idle update leaves the request
        // armed for the next commit, without blocking that submission.
        prepare_frame_callback();
        auto result = derpbird_ui_update_paced(m_host, m_waiting);
        if (result == 2) {
            m_dirty = true;
        } else if (result == 1) {
            m_waiting = true;
            m_dirty = false;
        }
    }

    void place_below(RuneWaylandSurface const& other)
    {
        if (m_role && other.m_surface && m_parent == other.m_parent)
            wl_subsurface_place_below(m_role, other.m_surface);
    }

    bool attach(uint8_t* host, wl_display* display, wl_compositor* compositor, wl_surface* parent)
    {
        if (m_surface && parent == m_parent)
            return true;
        detach();
        if (!parent || !compositor || !display)
            return false;
        auto registry = WaylandRegistry::create(display);
        if (!registry)
            return false;
        auto* subs = registry->bind<wl_subcompositor>(wl_subcompositor_interface, 1);
        auto* viewporter = registry->bind<wp_viewporter>(wp_viewporter_interface, 1);
        if (subs && viewporter) {
            m_surface = wl_compositor_create_surface(compositor);
            auto* empty = wl_compositor_create_region(compositor);
            wl_surface_set_input_region(m_surface, empty);
            wl_region_destroy(empty);
            m_role = wl_subcompositor_get_subsurface(subs, m_surface, parent);
            m_viewport = wp_viewporter_get_viewport(viewporter, m_surface);
            WaylandRegistry::move_to_default_queue(m_role);
            WaylandRegistry::move_to_default_queue(m_viewport);
            wl_subsurface_set_desync(m_role);
            m_host = host;
            m_parent = parent;
            derpbird_ui_wayland(host, reinterpret_cast<uintptr_t>(display), reinterpret_cast<uintptr_t>(m_surface));
        }
        if (subs)
            wl_subcompositor_destroy(subs);
        if (viewporter)
            wp_viewporter_destroy(viewporter);
        return active();
    }

    void place(int x, int y, int width, int height)
    {
        wl_subsurface_set_position(m_role, x, y);
        wp_viewport_set_destination(m_viewport, width, height);
    }

private:
    wl_callback* m_callback { nullptr };
    bool m_waiting { false };
    bool m_dirty { false };
    bool m_frame_requested { false };
    uint8_t* m_host { nullptr };
    wl_surface* m_parent { nullptr };
    wl_surface* m_surface { nullptr };
    wl_subsurface* m_role { nullptr };
    wp_viewport* m_viewport { nullptr };
};

}
