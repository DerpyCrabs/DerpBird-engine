/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Format.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/Math.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/Span.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGfx/Rect.h>
#include <LibGfx/SharedImage.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibGfx/Size.h>
#include <LibWebView/PageBackingStores.h>
#include <UI/Qt/BackingStoreRelease.h>
#include <UI/Qt/WaylandGpu.h>
#include <UI/Qt/WaylandPageSurface.h>
#include <UI/Qt/WaylandRegistry.h>
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <linux-dmabuf-v1-client-protocol.h>
#include <presentation-time-client-protocol.h>
#include <viewporter-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

// Manages a Hub view's backing store lifecycle and presents its frames onto a
// neutral WaylandPageSurface subsurface with no Qt dependency.
class RunePage {
    AK_MAKE_NONCOPYABLE(RunePage);
    AK_MAKE_NONMOVABLE(RunePage);

public:
    static void forget_display(wl_display* display) { Surface::forget_display(display); }
    AK_ALLOC_WITH_KMALLOC;

    RunePage(wl_display* display, wl_surface* parent, u64 view_id, HubServerEndpoint::Proxy& hub)
        : m_display(display)
        , m_parent(parent)
        , m_view_id(view_id)
        , m_hub(hub)
    {
        // A session placeholder has neither a Hub view nor a Wayland surface.
        if (!view_id)
            return;
        if (auto created = Surface::create(m_display); created.has_value()) {
            m_surface = move(created->surface);
            m_importable_modifiers = move(created->importable_modifiers);
            wire_surface_callbacks();
        } else {
            m_surface_failed = true;
        }
    }

    ~RunePage()
    {
        on_frame_presented = nullptr;
        on_needs_parent_commit = nullptr;
        on_display_refreshed = nullptr;
        on_surface_failed = nullptr;
        m_pending_frame_callbacks.clear();
        retire_surface();
        for (auto& lease : m_retired)
            lease.release->view_finished_reading();
    }

    // Only the Wayland objects belong to a window. Keep the WebContent view,
    // the front frame and session history alive when moving a tab.
    void move_to(wl_display* display, wl_surface* parent)
    {
        set_visible(false);
        retire_surface();
        m_display = display;
        m_parent = parent;
        m_above = nullptr;
        m_above_generation = 0;
        m_rect = {};
        m_display_id.clear();
        m_has_pending_content = true;
        auto created = Surface::create(display);
        m_surface_failed = !created.has_value();
        if (created.has_value()) {
            m_surface = move(created->surface);
            m_importable_modifiers = move(created->importable_modifiers);
            wire_surface_callbacks();
        }
    }

private:
    struct RetiredKey {
        u64 page_id;
        i32 bitmap_id;
        NonnullRefPtr<BackingStoreRelease> release;
    };
    Vector<RetiredKey> m_retired;

    struct RetiredBufferLease final : RefCounted<RetiredBufferLease> {
        NonnullRefPtr<BackingStoreRelease> release;
        bool released { false };

        explicit RetiredBufferLease(NonnullRefPtr<BackingStoreRelease> r)
            : release(move(r))
        {
        }

        void compositor_released()
        {
            if (released)
                return;
            released = true;
            release->compositor_released_buffer();
        }
    };

    void finish_reading(u64 page_id, i32 bitmap_id)
    {
        auto index = m_retired.find_first_index_if([&](auto const& entry) {
            return entry.page_id == page_id && entry.bitmap_id == bitmap_id;
        });
        if (index.has_value())
            m_retired.take(*index).release->view_finished_reading();
        else
            m_hub.async_release_backing_store(page_id, bitmap_id);
    }

    void retire_surface()
    {
        if (m_surface) {
            m_surface->on_backing_store_released = nullptr;
            m_surface->on_ready_to_present = nullptr;
            m_surface->on_display_refreshed = nullptr;

            // Leases can span multiple displays. Signal the end of view
            // access only after a frame is displaced or the view closes.
            // Also register each retired lease with its wl_display so that
            // if the old display disconnects before wl_buffer.release arrives,
            // BackingStoreRelease is still notified.
            m_surface->retire_buffers([&](WaylandPageSurface::HeldBackingStore const& held) -> Function<void()> {
                if (held.bitmap_id < 0)
                    return {};

                auto index = m_retired.find_first_index_if([&](auto const& entry) {
                    return entry.page_id == held.page_id && entry.bitmap_id == held.bitmap_id;
                });
                if (!index.has_value()) {
                    auto release = make_ref_counted<BackingStoreRelease>([hub = &m_hub, page_id = held.page_id, bitmap_id = held.bitmap_id] {
                        hub->async_release_backing_store(page_id, bitmap_id);
                    });
                    m_retired.append({ held.page_id, held.bitmap_id, move(release) });
                    index = m_retired.size() - 1;
                }

                auto release = m_retired[*index].release;
                release->compositor_holds_buffer();
                auto lease = make_ref_counted<RetiredBufferLease>(move(release));
                Surface::track_retired_lease(m_display, lease);
                return [lease = move(lease)] { lease->compositor_released(); };
            });

            m_surface = nullptr;
            flush_display();
            for (size_t i = m_retired.size(); i-- > 0;) {
                auto& lease = m_retired[i];
                if (m_waiting_for_release.contains([&](auto const& waiting) { return waiting.page_id == lease.page_id && waiting.bitmap_id == lease.bitmap_id; }))
                    continue;
                if (lease.page_id != m_backing_stores_page_id || lease.bitmap_id != m_backing_stores.front_bitmap_id())
                    m_retired.take(i).release->view_finished_reading();
            }
        }

        // Release any queued backing stores that were not held by the compositor.
        auto remaining = move(m_waiting_for_release);
        for (auto const& waiting : remaining)
            finish_reading(waiting.page_id, waiting.bitmap_id);
    }

public:
    u64 view_id() const { return m_view_id; }
    u64 backing_stores_page_id() const { return m_backing_stores_page_id; }
    WebView::PageBackingStores const& backing_stores() const { return m_backing_stores; }

    void set_rect(Gfx::IntRect rect)
    {
        if (m_rect == rect)
            return;
        m_rect = rect;
        if (m_visible)
            present_current_frame(false);
    }

    Gfx::IntRect rect() const { return m_rect; }

    void set_visible(bool visible)
    {
        if (m_visible == visible)
            return;
        m_visible = visible;
        if (!m_surface || m_surface_failed)
            return;
        if (m_visible) {
            present_current_frame(false);
        } else if (m_surface->is_showing()) {
            m_surface->hide();
            flush_display();
        }
    }

    void set_scales_frames_to_fit(bool enabled) { m_scales_frames_to_fit = enabled; }
    bool is_visible() const { return m_visible; }

    void set_parent(wl_surface* parent)
    {
        if (m_parent == parent)
            return;
        m_parent = parent;
        if (m_surface && !m_parent)
            m_surface->destroy_subsurface();
        if (m_visible)
            present_current_frame(false);
    }

    wl_surface* parent() const { return m_parent; }

    void set_device_pixel_ratio(double device_pixel_ratio)
    {
        if (device_pixel_ratio <= 0 || m_device_pixel_ratio == device_pixel_ratio)
            return;
        m_device_pixel_ratio = device_pixel_ratio;
        if (m_visible && is_showing())
            present_current_frame(false);
    }

    double device_pixel_ratio() const { return m_device_pixel_ratio; }

    void set_display_id(Optional<u64> display_id) { m_display_id = display_id; }
    Optional<u64> display_id() const { return m_display_id; }

    void set_opaque(bool is_opaque)
    {
        if (m_is_opaque == is_opaque)
            return;
        m_is_opaque = is_opaque;
        if (m_visible && is_showing())
            present_current_frame(false);
    }

    bool is_opaque() const { return m_is_opaque; }

    void set_above(wl_surface* above, u64 above_generation = 0)
    {
        if (m_above == above && m_above_generation == above_generation)
            return;
        m_above = above;
        m_above_generation = above_generation;
        if (m_visible && is_showing())
            present_current_frame(false);
    }

    bool is_surface_usable() const { return m_surface && !m_surface_failed; }
    bool is_showing() const { return m_surface && m_surface->is_showing(); }
    bool needs_parent_commit() const { return m_surface && m_surface->needs_parent_commit(); }
    wl_surface* surface() const { return m_surface ? m_surface->surface() : nullptr; }
    void place_below(wl_surface* sibling) { if (m_surface) m_surface->place_below(sibling); }
    wl_surface* top_surface() const { return m_surface ? m_surface->top_surface() : nullptr; }
    u64 subsurface_generation() const { return m_surface ? m_surface->subsurface_generation() : 0; }

    void set_synchronized(bool synchronized)
    {
        if (m_surface)
            m_surface->set_synchronized(synchronized);
    }

    void parent_committed()
    {
        if (m_surface && m_surface->is_synchronized() && m_surface->commit_count() >= m_surface->sync_required_commit_count())
            m_surface->set_synchronized(false);
    }

    // HubClientEndpoint view_* backing store handlers (without view_id).

    void view_install_backing_stores(u64 page_id, Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores)
    {
        if (bitmap_ids.is_empty())
            return;
        auto front_bitmap_id = bitmap_ids.first();
        if (auto result = m_backing_stores.install(move(bitmap_ids), move(backing_stores)); result.is_error()) {
            warnln("RunePage: Could not install backing stores for page {}: {}", page_id, result.error());
            release_backing_store(page_id, front_bitmap_id);
            return;
        }
        m_backing_stores_page_id = page_id;
        forget_unused_buffers();
    }

    void view_add_backing_stores(Vector<i32> bitmap_ids, Vector<Gfx::SharedImage> backing_stores)
    {
        if (auto result = m_backing_stores.add(move(bitmap_ids), move(backing_stores)); result.is_error())
            warnln("RunePage: Could not add backing stores: {}", result.error());
    }

    void view_retire_backing_stores(ReadonlySpan<i32> bitmap_ids)
    {
        m_backing_stores.retire(bitmap_ids);
        forget_unused_buffers();
    }

    void view_present_backing_store(u64 page_id, i32 bitmap_id, Gfx::IntSize size, double device_pixel_ratio)
    {
        auto result = m_backing_stores.present(bitmap_id, size, device_pixel_ratio);
        release_backing_store(page_id, result.bitmap_id_to_release);
    }

    void view_accept_presented_backing_store(i32, Gfx::IntRect damage_rect)
    {
        if (!damage_rect.is_empty())
            m_pending_damage = m_pending_damage.has_value() ? m_pending_damage->united(damage_rect) : damage_rect;
        m_has_pending_content = true;
        present_current_frame(true);
    }

    void view_keep_front_backing_store_as_backup()
    {
        m_backing_stores.keep_front_as_backup();
        forget_unused_buffers();
    }

    void view_clear_backup_backing_store()
    {
        m_backing_stores.clear_backup();
        forget_unused_buffers();
    }

    void view_clear_backing_stores()
    {
        m_backing_stores.clear();
        forget_unused_buffers();
        if (m_surface && !m_backing_stores.displayed_frame().has_value() && m_surface->is_showing()) {
            m_surface->hide();
            flush_display();
        }
    }

    void view_did_present_frame_in_remote_layer(Gfx::IntSize size, double device_pixel_ratio)
    {
        m_backing_stores.clear();
        m_backing_stores.clear_backup();
        m_backing_stores.present_frame_shown_in_remote_layer(size, device_pixel_ratio);
        forget_unused_buffers();
        if (m_surface && m_surface->is_showing()) {
            m_surface->hide();
            flush_display();
        }
        m_has_presented_frame_for_callbacks = true;
        dispatch_frame_callbacks();
    }

    // Queues a one-shot callback invoked when a frame is presented.
    void on_next_frame(Function<void()> callback)
    {
        if (!callback)
            return;
        m_pending_frame_callbacks.append(move(callback));
    }

    Function<void()> on_frame_presented;
    Function<void()> on_needs_parent_commit;
    Function<void(MonotonicTime refresh_time, AK::Duration refresh_interval)> on_display_refreshed;
    Function<void()> on_surface_failed;

private:
    class Surface final : public WaylandPageSurface {
    public:
        struct Created {
            NonnullOwnPtr<Surface> surface;
            Vector<u64> importable_modifiers;
        };

        static Optional<Created> create(wl_display* display)
        {
            if (!display)
                return {};
            auto const* state = display_state_for(display);
            if (!state)
                return {};
            return Created {
                .surface = adopt_own(*new Surface(state->globals)),
                .importable_modifiers = state->importable_modifiers,
            };
        }

        using WaylandPageSurface::destroy_subsurface;
        using WaylandPageSurface::is_attached_to;

    private:
        struct DisplayState {
            Globals globals;
            Vector<u64> importable_modifiers;
            Vector<NonnullRefPtr<RetiredBufferLease>> retired_leases;
        };

        static inline HashMap<wl_display*, DisplayState> s_states;

    public:
        static void track_retired_lease(wl_display* display, NonnullRefPtr<RetiredBufferLease> lease)
        {
            if (!display)
                return;
            auto it = s_states.find(display);
            if (it == s_states.end())
                return;
            it->value.retired_leases.remove_all_matching([](auto const& entry) { return entry->released; });
            it->value.retired_leases.append(move(lease));
        }

        static void forget_display(wl_display* display)
        {
            if (!display)
                return;
            if (auto state = s_states.take(display); state.has_value()) {
                for (auto& lease : state->retired_leases)
                    lease->compositor_released();
                WaylandPageSurface::release_for_display_disconnect(display);
                auto& globals = state->globals;
                if (globals.presentation)
                    wp_presentation_destroy(globals.presentation);
                if (globals.dmabuf)
                    zwp_linux_dmabuf_v1_destroy(globals.dmabuf);
                if (globals.viewporter)
                    wp_viewporter_destroy(globals.viewporter);
                if (globals.shm)
                    wl_shm_destroy(globals.shm);
                if (globals.subcompositor)
                    wl_subcompositor_destroy(globals.subcompositor);
                if (globals.compositor)
                    wl_compositor_destroy(globals.compositor);
            }
        }

    private:
        static DisplayState const* display_state_for(wl_display* display)
        {

            if (auto existing = s_states.find(display); existing != s_states.end())
                return &existing->value;

            auto registry = WaylandRegistry::create(display);
            if (!registry)
                return nullptr;

            auto* compositor = registry->bind<wl_compositor>(wl_compositor_interface, 4);
            if (!compositor)
                compositor = registry->bind<wl_compositor>(wl_compositor_interface, 1);
            if (!compositor)
                return nullptr;
            WaylandRegistry::move_to_default_queue(compositor);

            auto globals = bind_globals(display, compositor);
            if (!globals.has_value()) {
                wl_compositor_destroy(compositor);
                return nullptr;
            }

            Vector<u64> modifiers;
            if (auto device = wayland_compositor_main_device(display); device.has_value())
                modifiers = move(device->xrgb8888_modifiers);

            s_states.set(display, DisplayState { .globals = *globals, .importable_modifiers = move(modifiers), .retired_leases = {} });
            return &s_states.find(display)->value;
        }

        explicit Surface(Globals globals)
            : WaylandPageSurface(globals)
        {
        }
    };

    struct WaitingRelease {
        u64 page_id { 0 };
        i32 bitmap_id { -1 };
    };

    void wire_surface_callbacks()
    {
        if (!m_surface)
            return;

        m_surface->on_backing_store_released = [this](u64, i32) {
            flush_released_backing_stores();
        };

        m_surface->on_ready_to_present = [this] {
            if (m_visible && is_surface_usable())
                present_current_frame(false);
        };

        m_surface->on_display_refreshed = [this](MonotonicTime refresh_time, AK::Duration refresh_interval) {
            if (m_display_id.has_value())
                m_hub.async_did_refresh_display(*m_display_id, refresh_time, refresh_interval);
            if (on_display_refreshed)
                on_display_refreshed(refresh_time, refresh_interval);
        };
    }

    void release_backing_store(u64 page_id, i32 bitmap_id)
    {
        if (m_surface && m_surface->holds_backing_store(page_id, bitmap_id)) {
            if (!m_waiting_for_release.contains([&](auto const& waiting) {
                    return waiting.page_id == page_id && waiting.bitmap_id == bitmap_id;
                })) {
                m_waiting_for_release.append({ page_id, bitmap_id });
            }
            return;
        }
        finish_reading(page_id, bitmap_id);
    }

    void flush_released_backing_stores()
    {
        for (size_t i = m_waiting_for_release.size(); i-- > 0;) {
            if (m_surface && m_surface->holds_backing_store(m_waiting_for_release[i].page_id, m_waiting_for_release[i].bitmap_id))
                continue;
            auto waiting = m_waiting_for_release.take(i);
            finish_reading(waiting.page_id, waiting.bitmap_id);
        }
    }

    void forget_unused_buffers()
    {
        if (!m_surface)
            return;
        HashTable<Gfx::SharedImageBuffer const*> active_buffers;
        for (auto const* buffer : m_backing_stores.shared_image_buffers())
            active_buffers.set(buffer);
        m_surface->forget_buffers_except(active_buffers);
    }

    void handle_surface_failure()
    {
        if (m_surface_failed)
            return;
        m_surface_failed = true;
        if (m_surface && m_surface->is_showing()) {
            m_surface->hide();
            flush_display();
        }
        m_hub.async_view_set_presents_from_cpu_memory(m_view_id, true);
        if (on_surface_failed)
            on_surface_failed();
    }

    void present_current_frame(bool content_changed)
    {
        if (!m_surface)
            return;

        auto displayed = m_backing_stores.displayed_frame();
        if (!displayed.has_value() || !displayed->shared_image_buffer || displayed->size.is_empty()) {
            if (m_surface->is_showing()) {
                m_surface->hide();
                flush_display();
            }
            return;
        }

        auto const* dmabuf = displayed->shared_image_buffer->linux_dmabuf_handle();
        if (m_surface_failed && dmabuf)
            return;
        if (!dmabuf)
            m_surface_failed = false;
        auto const& image = *displayed->shared_image_buffer;
        if (!dmabuf && !image.bitmap_if_present())
            return;
        auto size = dmabuf ? dmabuf->size : image.bitmap()->size();
        Optional<u64> modifier = 0;
        if (dmabuf)
            modifier = wayland_modifier_for_layout(dmabuf->modifier, m_importable_modifiers.span());
        if (!modifier.has_value()) {
            dbgln("RunePage: The compositor cannot import a page frame with modifier {:#x}", dmabuf->modifier);
            handle_surface_failure();
            return;
        }

        u64 page_id = displayed->bitmap_id.has_value() ? m_backing_stores_page_id : 0;
        i32 bitmap_id = displayed->bitmap_id.value_or(-1);

        if (!m_visible || !m_parent || m_rect.is_empty()) {
            if (m_surface->is_showing()) {
                m_surface->hide();
                flush_display();
            }
            forget_unused_buffers();
            WaylandPageSurface::Frame prep_frame {
                .shared_image_buffer = *displayed->shared_image_buffer,
                .dmabuf = dmabuf,
                .modifier = *modifier,
                .page_id = page_id,
                .bitmap_id = bitmap_id,
                .source = {},
                .position = {},
                .destination = {},
                .is_opaque = m_is_opaque,
            };
            m_surface->prepare_buffer(prep_frame);
            flush_display();
            return;
        }

        double dpr = displayed->device_pixel_ratio > 0 ? displayed->device_pixel_ratio : m_device_pixel_ratio;
        if (dpr <= 0)
            dpr = 1.0;

        double src_w = min(displayed->size.width(), size.width());
        double src_h = min(displayed->size.height(), size.height());
        int dst_w = m_rect.width();
        int dst_h = m_rect.height();
        if (!m_scales_frames_to_fit) {
            src_w = min(src_w, dst_w * dpr);
            src_h = min(src_h, dst_h * dpr);
            dst_w = min(dst_w, static_cast<int>(AK::round(src_w / dpr)));
            dst_h = min(dst_h, static_cast<int>(AK::round(src_h / dpr)));
        }
        if (src_w > 0 && dst_w <= 0)
            dst_w = 1;
        if (src_h > 0 && dst_h <= 0)
            dst_h = 1;

        WaylandPageSurface::Frame frame {
            .shared_image_buffer = *displayed->shared_image_buffer,
            .dmabuf = dmabuf,
            .modifier = *modifier,
            .page_id = page_id,
            .bitmap_id = bitmap_id,
            .source = { 0.0, 0.0, src_w, src_h },
            .position = m_rect.location(),
            .destination = { dst_w, dst_h },
            .has_new_content = content_changed || m_has_pending_content || m_pending_damage.has_value(),
            .damage_rect = m_pending_damage,
            .is_opaque = m_is_opaque,
            .above = m_above,
            .above_generation = m_above_generation,
        };

        auto result = m_surface->present(m_parent, frame);
        flush_display();

        switch (result) {
        case WaylandPageSurface::PresentResult::Presented:
            m_has_pending_content = false;
            m_pending_damage.clear();
            m_has_presented_frame_for_callbacks = true;
            if (m_surface->needs_parent_commit() && on_needs_parent_commit)
                on_needs_parent_commit();
            dispatch_frame_callbacks();
            break;
        case WaylandPageSurface::PresentResult::Pending:
            m_has_pending_content = m_has_pending_content || content_changed;
            break;
        case WaylandPageSurface::PresentResult::Failed:
            handle_surface_failure();
            break;
        }
    }

    void dispatch_frame_callbacks()
    {
        m_has_presented_frame_for_callbacks = false;
        auto callbacks = move(m_pending_frame_callbacks);
        for (auto& callback : callbacks) {
            if (callback)
                callback();
        }
        if (on_frame_presented)
            on_frame_presented();
    }

    void flush_display() const
    {
        if (m_display)
            wl_display_flush(m_display);
    }

    wl_display* m_display { nullptr };
    wl_surface* m_parent { nullptr };
    u64 m_view_id { 0 };
    HubServerEndpoint::Proxy& m_hub;

    OwnPtr<Surface> m_surface;
    Vector<u64> m_importable_modifiers;
    bool m_surface_failed { false };

    WebView::PageBackingStores m_backing_stores;
    u64 m_backing_stores_page_id { 0 };
    Vector<WaitingRelease> m_waiting_for_release;

    Gfx::IntRect m_rect;
    bool m_scales_frames_to_fit { false };
    bool m_visible { false };
    double m_device_pixel_ratio { 1.0 };
    Optional<u64> m_display_id;
    bool m_is_opaque { true };
    wl_surface* m_above { nullptr };
    u64 m_above_generation { 0 };

    Optional<Gfx::IntRect> m_pending_damage;
    bool m_has_pending_content { false };
    bool m_has_presented_frame_for_callbacks { false };
    Vector<Function<void()>> m_pending_frame_callbacks;
};

}
