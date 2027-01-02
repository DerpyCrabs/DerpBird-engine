/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Debug.h>
#include <AK/Format.h>
#include <AK/HashMap.h>
#include <AK/NeverDestroyed.h>
#include <LibGfx/SharedImageBuffer.h>
#include <UI/Qt/WaylandPageSurface.h>
#include <UI/Qt/WaylandRegistry.h>
#include <libdrm/drm_fourcc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

// NB: The generated listener functions cast the const away from the listeners they pass to libwayland.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <linux-dmabuf-v1-client-protocol.h>
#include <presentation-time-client-protocol.h>
#include <viewporter-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

// NB: The page is opaque. Telling the compositor so lets it skip what is behind the page, or scan the frame out.
static u32 opaque_drm_format(u32 drm_format)
{
    if (drm_format == DRM_FORMAT_ARGB8888)
        return DRM_FORMAT_XRGB8888;
    if (drm_format == DRM_FORMAT_ABGR8888)
        return DRM_FORMAT_XBGR8888;
    return drm_format;
}

static wp_presentation* bind_presentation_with_monotonic_clock(WaylandRegistry& registry)
{
    // NB: Version 1 reports no refresh interval for a display whose refresh rate varies, and later versions report one.
    auto* presentation = registry.bind<wp_presentation>(wp_presentation_interface, 1);
    if (!presentation)
        return nullptr;

    static Optional<u32> clock_id;
    static wp_presentation_listener const listener {
        .clock_id = [](void*, wp_presentation*, u32 id) { clock_id = id; },
    };
    wp_presentation_add_listener(presentation, &listener, nullptr);
    registry.roundtrip();
    if (clock_id == static_cast<u32>(CLOCK_MONOTONIC))
        return presentation;

    wp_presentation_destroy(presentation);
    return nullptr;
}

static HashMap<wl_display*, HashTable<void*>>& retired_buffers_by_display()
{
    static NeverDestroyed<HashMap<wl_display*, HashTable<void*>>> buffers;
    return *buffers;
}

void WaylandPageSurface::track_orphaned_buffer(Buffer& buffer)
{
    if (!buffer.display)
        return;
    retired_buffers_by_display().ensure(buffer.display).set(&buffer);
}

void WaylandPageSurface::untrack_orphaned_buffer(Buffer& buffer)
{
    if (!buffer.display)
        return;
    auto& map = retired_buffers_by_display();
    auto it = map.find(buffer.display);
    if (it == map.end())
        return;
    it->value.remove(&buffer);
    if (it->value.is_empty())
        map.remove(it);
}

Optional<WaylandPageSurface::Globals> WaylandPageSurface::bind_globals(wl_display* display, wl_compositor* compositor)
{
    if (!compositor)
        return {};

    auto registry = WaylandRegistry::create(display);
    if (!registry)
        return {};

    Globals globals {
        .compositor = compositor,
        .subcompositor = registry->bind<wl_subcompositor>(wl_subcompositor_interface, 1),
        .viewporter = registry->bind<wp_viewporter>(wp_viewporter_interface, 1),
        .dmabuf = registry->bind<zwp_linux_dmabuf_v1>(zwp_linux_dmabuf_v1_interface, 3),
        .shm = registry->bind<wl_shm>(wl_shm_interface, 1),
        .presentation = bind_presentation_with_monotonic_clock(*registry),
        .display = display,
    };
    if (!globals.subcompositor || !globals.viewporter || !globals.dmabuf || !globals.shm) {
        if (globals.presentation)
            wp_presentation_destroy(globals.presentation);
        if (globals.shm)
            wl_shm_destroy(globals.shm);
        if (globals.dmabuf)
            zwp_linux_dmabuf_v1_destroy(globals.dmabuf);
        if (globals.viewporter)
            wp_viewporter_destroy(globals.viewporter);
        if (globals.subcompositor)
            wl_subcompositor_destroy(globals.subcompositor);
        return {};
    }
    for (void* proxy : { static_cast<void*>(globals.subcompositor), static_cast<void*>(globals.viewporter), static_cast<void*>(globals.dmabuf), static_cast<void*>(globals.shm), static_cast<void*>(globals.presentation) }) {
        if (proxy)
            WaylandRegistry::move_to_default_queue(proxy);
    }
    return globals;
}

WaylandPageSurface::WaylandPageSurface(Globals globals)
    : m_globals(globals)
{
    m_surface = wl_compositor_create_surface(m_globals.compositor);
    m_viewport = wp_viewporter_get_viewport(m_globals.viewporter, m_surface);
    m_overlay_surface = wl_compositor_create_surface(m_globals.compositor);
    m_overlay_viewport = wp_viewporter_get_viewport(m_globals.viewporter, m_overlay_surface);

    // NB: Input goes to the browser window underneath, which dispatches it to the view.
    auto* empty_region = wl_compositor_create_region(m_globals.compositor);
    wl_surface_set_input_region(m_surface, empty_region);
    wl_surface_set_input_region(m_overlay_surface, empty_region);
    wl_region_destroy(empty_region);
}

WaylandPageSurface::~WaylandPageSurface()
{
    on_backing_store_released = nullptr;
    on_ready_to_present = nullptr;
    forget_presentation_feedback();
    destroy_subsurface();

    for (auto& buffer : m_buffers) {
        if (buffer->state != BufferState::Creating) {
            destroy_buffer(*buffer);
            continue;
        }
        // NB: The listener of the request to create the buffer now owns this record, and destroys it with the answer.
        buffer->surface = nullptr;
        buffer->shared_image_buffer = nullptr;
        track_orphaned_buffer(*buffer);
        (void)buffer.leak_ptr();
    }

    reset_overlay_buffers();
    wp_viewport_destroy(m_overlay_viewport);
    wl_surface_destroy(m_overlay_surface);
    wp_viewport_destroy(m_viewport);
    wl_surface_destroy(m_surface);
}

bool WaylandPageSurface::ensure_subsurface(wl_surface* parent_surface)
{
    if (is_attached_to(parent_surface))
        return true;
    destroy_subsurface();
    if (!parent_surface)
        return false;

    m_subsurface = wl_subcompositor_get_subsurface(m_globals.subcompositor, m_surface, parent_surface);
    // NB: A desynchronized subsurface shows each frame as soon as it is committed, without waiting for the browser
    //     window to commit too.
    if (m_is_synchronized)
        wl_subsurface_set_sync(m_subsurface);
    else
        wl_subsurface_set_desync(m_subsurface);
    // NB: A new subsurface goes on top of its siblings, so the overlay is above the page. It stays synchronized, so
    //     that what it shows and where it shows it change together.
    m_overlay_subsurface = wl_subcompositor_get_subsurface(m_globals.subcompositor, m_overlay_surface, parent_surface);
    m_parent_surface = parent_surface;
    m_parent_surface_id = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(parent_surface));
    ++m_subsurface_generation;
    return true;
}

bool WaylandPageSurface::is_attached_to(wl_surface* parent_surface) const
{
    // A replacement proxy can reuse the address of the old one.
    return parent_surface && parent_surface == m_parent_surface
        && wl_proxy_get_id(reinterpret_cast<wl_proxy*>(parent_surface)) == m_parent_surface_id;
}

void WaylandPageSurface::place_below(wl_surface* sibling)
{
    if (!m_subsurface || !sibling)
        return;
    wl_subsurface_place_below(m_subsurface, sibling);
    if (m_overlay_subsurface)
        wl_subsurface_place_above(m_overlay_subsurface, m_surface);
}

void WaylandPageSurface::destroy_subsurface()
{
    if (m_subsurface) {
        wl_subsurface_destroy(m_subsurface);
        m_subsurface = nullptr;
    }
    if (m_overlay_subsurface) {
        wl_subsurface_destroy(m_overlay_subsurface);
        m_overlay_subsurface = nullptr;
    }
    m_parent_surface = nullptr;
    m_parent_surface_id = 0;
    m_position.clear();
    m_above = nullptr;
    m_above_generation = 0;
    hide();
    hide_overlay();
}

WaylandPageSurface::Buffer* WaylandPageSurface::buffer_for(Frame const& frame)
{
    int fd;
    u32 drm_format;
    if (frame.dmabuf) {
        if (frame.dmabuf->objects.is_empty() || frame.dmabuf->planes.is_empty())
            return nullptr;
        for (auto const& plane : frame.dmabuf->planes) {
            if (plane.object_index >= frame.dmabuf->objects.size())
                return nullptr;
        }
        fd = frame.dmabuf->objects[0].fd();
        drm_format = frame.is_opaque ? opaque_drm_format(frame.dmabuf->drm_format) : frame.dmabuf->drm_format;
    } else {
        auto bitmap = frame.shared_image_buffer.bitmap_if_present();
        if (!bitmap || bitmap->format() != Gfx::BitmapFormat::BGRA8888)
            return nullptr;
        auto& memory = bitmap->anonymous_buffer();
        if (!memory.is_valid() || memory.size() > INT32_MAX || bitmap->pitch() > memory.size() / bitmap->height())
            return nullptr;
        fd = memory.fd();
        drm_format = frame.is_opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;
    }

    // Backing store addresses can be reused. Identify the underlying file too.
    struct stat object_stat {};
    if (fstat(fd, &object_stat) < 0)
        return nullptr;

    for (size_t i = 0; i < m_buffers.size(); ++i) {
        auto& buffer = *m_buffers[i];
        if (buffer.shared_image_buffer != &frame.shared_image_buffer)
            continue;
        if (buffer.device == object_stat.st_dev && buffer.inode == object_stat.st_ino && buffer.drm_format == drm_format) {
            // NB: A view keeps showing a frame after its backing stores are gone, and it no longer has an ID for it
            //     then. The compositor's release of the buffer is still the release of the backing store it held.
            if (frame.bitmap_id >= 0 || !buffer.is_held_by_compositor) {
                buffer.page_id = frame.page_id;
                buffer.bitmap_id = frame.bitmap_id;
            }
            return &buffer;
        }
        retire_buffer(i);
        break;
    }

    auto buffer = make<Buffer>();
    buffer->surface = this;
    buffer->display = m_globals.display;
    buffer->shared_image_buffer = &frame.shared_image_buffer;
    buffer->device = object_stat.st_dev;
    buffer->inode = object_stat.st_ino;
    buffer->page_id = frame.page_id;
    buffer->bitmap_id = frame.bitmap_id;
    buffer->drm_format = drm_format;
    buffer->modifier = frame.modifier;

    // The engine can already have painted into shared memory after a GPU
    // failure. Attach that same storage and keep the normal release protocol.
    if (!frame.dmabuf) {
        auto bitmap = frame.shared_image_buffer.bitmap();
        auto* pool = wl_shm_create_pool(m_globals.shm, fd, bitmap->anonymous_buffer().size());
        if (!pool)
            return nullptr;
        buffer->buffer = wl_shm_pool_create_buffer(pool, 0, bitmap->width(), bitmap->height(), bitmap->pitch(), drm_format);
        wl_shm_pool_destroy(pool);
        if (!buffer->buffer)
            return nullptr;
        buffer->state = BufferState::Ready;
        static wl_buffer_listener const listener { .release = buffer_released };
        wl_buffer_add_listener(buffer->buffer, &listener, buffer.ptr());
        m_buffers.append(move(buffer));
        return m_buffers.last().ptr();
    }

    buffer->params = zwp_linux_dmabuf_v1_create_params(m_globals.dmabuf);
    for (size_t plane_index = 0; plane_index < frame.dmabuf->planes.size(); ++plane_index) {
        auto const& plane = frame.dmabuf->planes[plane_index];
        zwp_linux_buffer_params_v1_add(buffer->params, frame.dmabuf->objects[plane.object_index].fd(), plane_index, plane.offset, plane.pitch,
            static_cast<u32>(frame.modifier >> 32), static_cast<u32>(frame.modifier & 0xffffffff));
    }
    static zwp_linux_buffer_params_v1_listener const params_listener {
        .created = buffer_created,
        .failed = buffer_failed,
    };
    zwp_linux_buffer_params_v1_add_listener(buffer->params, &params_listener, buffer.ptr());
    zwp_linux_buffer_params_v1_create(buffer->params, frame.dmabuf->size.width(), frame.dmabuf->size.height(), buffer->drm_format, 0);

    m_buffers.append(move(buffer));
    return m_buffers.last().ptr();
}

void WaylandPageSurface::retire_buffer(size_t index)
{
    // NB: The surface shows nothing at all while its buffer is destroyed, so one on screen lives until it is released.
    auto& buffer = *m_buffers[index];
    // NB: The compositor answers the request to create a buffer with a new object, and libwayland drops the answer to a
    //     request that was destroyed. The connection breaks at the next new object then, so a buffer that is still being
    //     created lives until the answer too.
    if (buffer.is_held_by_compositor || buffer.state == BufferState::Creating) {
        buffer.shared_image_buffer = nullptr;
        return;
    }
    destroy_buffer(buffer);
    m_buffers.remove(index);
}

void WaylandPageSurface::forget_buffers_except(HashTable<Gfx::SharedImageBuffer const*> const& backing_stores)
{
    for (size_t i = m_buffers.size(); i-- > 0;) {
        auto const* backing_store = m_buffers[i]->shared_image_buffer;
        if (!backing_store || !backing_stores.contains(backing_store))
            retire_buffer(i);
    }
}

void WaylandPageSurface::destroy_buffer(Buffer& buffer)
{
    VERIFY(!buffer.is_held_by_compositor);
    VERIFY(buffer.state != BufferState::Creating);
    if (buffer.buffer) {
        wl_buffer_destroy(buffer.buffer);
        buffer.buffer = nullptr;
    }
}

void WaylandPageSurface::retire_buffers(Function<Function<void()>(HeldBackingStore const&)> make_release_callback)
{
    on_ready_to_present = nullptr;
    hide();
    for (size_t i = m_buffers.size(); i-- > 0;) {
        if (!m_buffers[i]->is_held_by_compositor)
            continue;
        auto buffer = m_buffers.take(i);
        VERIFY(buffer->buffer && !buffer->params);
        buffer->on_retired_buffer_released = make_release_callback({ buffer->page_id, buffer->bitmap_id, buffer->device, buffer->inode });
        buffer->surface = nullptr;
        buffer->shared_image_buffer = nullptr;
        track_orphaned_buffer(*buffer);
        // NB: The wl_buffer's listener now owns this record. Destroying the surface or the view does not make the
        //     backing store reusable: only wl_buffer.release does. The listener destroys the record after that event.
        (void)buffer.leak_ptr();
    }
}

void WaylandPageSurface::release_for_display_disconnect(wl_display* display)
{
    if (!display)
        return;
    auto buffers = retired_buffers_by_display().take(display);
    if (!buffers.has_value())
        return;
    for (auto* raw_buffer : *buffers) {
        auto* buffer = static_cast<Buffer*>(raw_buffer);
        auto owned = adopt_own(*buffer);
        owned->is_held_by_compositor = false;
        if (owned->params) {
            zwp_linux_buffer_params_v1_destroy(owned->params);
            owned->params = nullptr;
        }
        if (owned->buffer) {
            wl_buffer_destroy(owned->buffer);
            owned->buffer = nullptr;
        }
        if (owned->on_retired_buffer_released)
            owned->on_retired_buffer_released();
    }
}

// A buffer whose surface or backing store went away while it was being created.
bool WaylandPageSurface::forget_buffer_nobody_waits_for(Buffer& buffer)
{
    if (!buffer.surface) {
        untrack_orphaned_buffer(buffer);
        auto abandoned_buffer = adopt_own(buffer);
        if (abandoned_buffer->buffer)
            wl_buffer_destroy(abandoned_buffer->buffer);
        return true;
    }
    if (buffer.shared_image_buffer)
        return false;
    auto& surface = *buffer.surface;
    surface.retire_buffer(*surface.m_buffers.find_first_index_if([&](auto const& candidate) { return candidate.ptr() == &buffer; }));
    return true;
}

void WaylandPageSurface::buffer_created(void* data, zwp_linux_buffer_params_v1*, wl_buffer* wayland_buffer)
{
    auto& buffer = *static_cast<Buffer*>(data);
    zwp_linux_buffer_params_v1_destroy(buffer.params);
    buffer.params = nullptr;
    buffer.buffer = wayland_buffer;
    buffer.state = BufferState::Ready;
    if (forget_buffer_nobody_waits_for(buffer))
        return;

    static wl_buffer_listener const buffer_listener {
        .release = buffer_released,
    };
    wl_buffer_add_listener(wayland_buffer, &buffer_listener, &buffer);

    if (auto& callback = buffer.surface->on_ready_to_present)
        callback();
}

void WaylandPageSurface::buffer_failed(void* data, zwp_linux_buffer_params_v1*)
{
    auto& buffer = *static_cast<Buffer*>(data);
    zwp_linux_buffer_params_v1_destroy(buffer.params);
    buffer.params = nullptr;
    buffer.state = BufferState::Failed;
    dbgln("WaylandPageSurface: The compositor cannot show a page frame in a dma-buf of format {:#x} with modifier {:#x}", buffer.drm_format, buffer.modifier);
    if (forget_buffer_nobody_waits_for(buffer))
        return;

    if (auto& callback = buffer.surface->on_ready_to_present)
        callback();
}

void WaylandPageSurface::buffer_released(void* data, wl_buffer*)
{
    auto& buffer = *static_cast<Buffer*>(data);
    if (!buffer.surface) {
        untrack_orphaned_buffer(buffer);
        auto retired_buffer = adopt_own(buffer);
        retired_buffer->is_held_by_compositor = false;
        wl_buffer_destroy(retired_buffer->buffer);
        retired_buffer->buffer = nullptr;
        if (retired_buffer->on_retired_buffer_released)
            retired_buffer->on_retired_buffer_released();
        return;
    }
    auto& surface = *buffer.surface;
    buffer.is_held_by_compositor = false;
    auto page_id = buffer.page_id;
    auto bitmap_id = buffer.bitmap_id;

    // NB: A buffer whose backing store is gone was only kept for as long as it was on screen.
    if (!buffer.shared_image_buffer)
        surface.retire_buffer(*surface.m_buffers.find_first_index_if([&](auto const& candidate) { return candidate.ptr() == &buffer; }));

    // NB: A new Compositor process reuses the IDs of backing stores, so another buffer on screen can carry the same
    //     ones. Its own release reports the backing store once it is the last.
    if (surface.holds_backing_store(page_id, bitmap_id))
        return;

    if (auto& callback = surface.on_backing_store_released)
        callback(page_id, bitmap_id);
}

bool WaylandPageSurface::would_change_placement(Frame const& frame) const
{
    return m_position != frame.position || m_presented_source != frame.source || m_presented_destination != frame.destination || m_above != frame.above || m_above_generation != frame.above_generation || m_presented_opaque != frame.is_opaque;
}

void WaylandPageSurface::prepare_buffer(Frame const& frame)
{
    (void)buffer_for(frame);
}

bool WaylandPageSurface::is_buffer_ready(Gfx::SharedImageBuffer const& shared_image_buffer, Gfx::LinuxDmaBufHandle const& dmabuf, bool is_opaque) const
{
    if (dmabuf.objects.is_empty() || dmabuf.planes.is_empty())
        return false;
    struct stat object_stat {};
    if (fstat(dmabuf.objects[0].fd(), &object_stat) < 0)
        return false;
    auto drm_format = is_opaque ? opaque_drm_format(dmabuf.drm_format) : dmabuf.drm_format;
    for (auto const& buffer : m_buffers) {
        if (buffer->shared_image_buffer == &shared_image_buffer
            && buffer->device == object_stat.st_dev
            && buffer->inode == object_stat.st_ino
            && buffer->drm_format == drm_format) {
            return buffer->state == BufferState::Ready;
        }
    }
    return false;
}

WaylandPageSurface::PresentResult WaylandPageSurface::present(wl_surface* parent, Frame const& frame)
{
    // NB: The source has to lie within the buffer, or the compositor disconnects us.
    auto buffer_size = frame.dmabuf ? frame.dmabuf->size : frame.shared_image_buffer.bitmap()->size();
    auto source = frame.source.intersected(Gfx::DoubleRect { 0, 0, static_cast<double>(buffer_size.width()), static_cast<double>(buffer_size.height()) });
    if (source.is_empty() || frame.destination.is_empty()) {
        hide();
        return PresentResult::Presented;
    }

    auto* buffer = buffer_for(frame);
    if (!buffer)
        return PresentResult::Failed;
    if (buffer->state == BufferState::Creating)
        return PresentResult::Pending;
    if (buffer->state == BufferState::Failed)
        return PresentResult::Failed;

    if (!ensure_subsurface(parent))
        return PresentResult::Pending;

    // NB: The browser window's layout places the view several times for one resize, mostly at the same place.
    if (!frame.has_new_content && m_is_attached && m_presented_buffer == buffer && !would_change_placement(frame)) {
        m_position_needs_parent_commit = false;
        return PresentResult::Presented;
    }

    // NB: The position belongs to the browser window's state, and takes effect when it commits next.
    bool damage_entire_buffer = !m_is_attached || buffer_size != m_presented_buffer_size || m_position != frame.position
        || source != m_presented_source || frame.destination != m_presented_destination
        || (!frame.damage_rect.has_value() && (frame.has_new_content || buffer != m_presented_buffer));
    // A new subsurface starts on top of all siblings, including the browser
    // chrome. Explicitly stack the first page just above its parent too.
    bool above_changed = !m_position.has_value() || m_above != frame.above || m_above_generation != frame.above_generation;
    m_position_needs_parent_commit = m_position != frame.position || above_changed;
    if (above_changed) {
        wl_subsurface_place_above(m_subsurface, frame.above ? frame.above : m_parent_surface);
        if (m_overlay_subsurface)
            wl_subsurface_place_above(m_overlay_subsurface, m_surface);
        m_above = frame.above;
        m_above_generation = frame.above_generation;
    }
    if (m_position_needs_parent_commit) {
        wl_subsurface_set_position(m_subsurface, frame.position.x(), frame.position.y());
        m_position = frame.position;
    }

    if (!m_is_attached || source != m_presented_source)
        wp_viewport_set_source(m_viewport, wl_fixed_from_double(source.x()), wl_fixed_from_double(source.y()), wl_fixed_from_double(source.width()), wl_fixed_from_double(source.height()));
    if (!m_is_attached || frame.destination != m_presented_destination)
        wp_viewport_set_destination(m_viewport, frame.destination.width(), frame.destination.height());
    if (!m_is_attached || frame.is_opaque != m_presented_opaque || frame.destination != m_presented_destination) {
        auto* opaque_region = wl_compositor_create_region(m_globals.compositor);
        if (frame.is_opaque)
            wl_region_add(opaque_region, 0, 0, frame.destination.width(), frame.destination.height());
        wl_surface_set_opaque_region(m_surface, opaque_region);
        wl_region_destroy(opaque_region);
    }

    wl_surface_attach(m_surface, buffer->buffer, 0, 0);
    if (damage_entire_buffer)
        wl_surface_damage_buffer(m_surface, 0, 0, buffer_size.width(), buffer_size.height());
    else if (frame.damage_rect.has_value()) {
        auto damage = frame.damage_rect->intersected(Gfx::IntRect(Gfx::IntPoint(), buffer_size));
        if (!damage.is_empty())
            wl_surface_damage_buffer(m_surface, damage.x(), damage.y(), damage.width(), damage.height());
    }
    m_presented_buffer_size = buffer_size;
    ask_when_next_commit_is_shown();
    wl_surface_commit(m_surface);
    ++m_commit_count;
    buffer->is_held_by_compositor = true;
    m_is_attached = true;
    m_presented_buffer = buffer;
    m_presented_source = source;
    m_presented_destination = frame.destination;
    m_presented_opaque = frame.is_opaque;
    return PresentResult::Presented;
}

void WaylandPageSurface::ask_when_next_commit_is_shown()
{
    // NB: The refreshes of a display are so regular that the answer for one frame at a time is enough.
    if (!m_globals.presentation || m_presentation_feedback)
        return;

    static wp_presentation_feedback_listener const listener {
        .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
        .presented = [](void* data, struct wp_presentation_feedback*, u32 seconds_high, u32 seconds_low, u32 nanoseconds, u32 refresh_interval, u32, u32, u32 flags) {
            auto& surface = *static_cast<WaylandPageSurface*>(data);
            surface.forget_presentation_feedback();
            // NB: A frame that is shown as soon as it is there says nothing about when the display refreshes.
            if (refresh_interval == 0 || !(flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC))
                return;
            auto seconds = static_cast<i64>((static_cast<u64>(seconds_high) << 32) | seconds_low);
            if (auto& callback = surface.on_display_refreshed)
                callback(MonotonicTime {} + AK::Duration::from_seconds(seconds) + AK::Duration::from_nanoseconds(nanoseconds), AK::Duration::from_nanoseconds(refresh_interval)); },
        .discarded = [](void* data, struct wp_presentation_feedback*) { static_cast<WaylandPageSurface*>(data)->forget_presentation_feedback(); },
    };
    m_presentation_feedback = wp_presentation_feedback(m_globals.presentation, m_surface);
    wp_presentation_feedback_add_listener(m_presentation_feedback, &listener, this);
}

void WaylandPageSurface::forget_presentation_feedback()
{
    if (!m_presentation_feedback)
        return;
    wp_presentation_feedback_destroy(m_presentation_feedback);
    m_presentation_feedback = nullptr;
}

void WaylandPageSurface::hide()
{
    if (!m_is_attached)
        return;
    wl_surface_attach(m_surface, nullptr, 0, 0);
    wl_surface_commit(m_surface);
    ++m_commit_count;
    m_is_attached = false;
}

void WaylandPageSurface::set_synchronized(bool synchronized)
{
    if (synchronized)
        m_sync_required_commit_count = m_commit_count + 1;
    if (m_is_synchronized == synchronized)
        return;
    m_is_synchronized = synchronized;
    if (!m_subsurface)
        return;
    // NB: The compositor applies what the surface committed while synchronized as soon as it is desynchronized, so
    //     that has to wait until the parent has committed.
    if (synchronized)
        wl_subsurface_set_sync(m_subsurface);
    else
        wl_subsurface_set_desync(m_subsurface);
}

bool WaylandPageSurface::show_overlay(wl_surface* parent, ReadonlyBytes pixels, Gfx::IntSize dimensions, int stride, Gfx::IntRect rect, Function<void()> retry)
{
    if (dimensions.is_empty() || stride <= 0 || dimensions.width() > stride / 4
        || pixels.size() != static_cast<size_t>(stride) * dimensions.height() || rect.is_empty() || !ensure_subsurface(parent))
        return false;
    auto size = pixels.size();
    if (!size || size > INT32_MAX / 2)
        return false;
    if (dimensions != m_overlay_size || size != m_overlay_slot_bytes) {
        reset_overlay_buffers();
        auto fd = memfd_create("ladybird-overlay", MFD_CLOEXEC);
        if (fd < 0)
            return false;
        auto pool_bytes = size * 2;
        auto* memory = ftruncate(fd, static_cast<off_t>(pool_bytes)) == 0 ? mmap(nullptr, pool_bytes, PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        if (memory == MAP_FAILED) {
            ::close(fd);
            return false;
        }
        m_overlay_memory = memory;
        m_overlay_size = dimensions;
        m_overlay_slot_bytes = size;
        auto* pool = wl_shm_create_pool(m_globals.shm, fd, static_cast<i32>(pool_bytes));
        ::close(fd);
        if (!pool) {
            reset_overlay_buffers();
            return false;
        }
        static wl_buffer_listener const listener { .release = overlay_buffer_released };
        for (size_t i = 0; i < 2; ++i) {
            auto* buffer = wl_shm_pool_create_buffer(pool, static_cast<i32>(i * size), dimensions.width(), dimensions.height(), stride, WL_SHM_FORMAT_ARGB8888);
            if (!buffer) {
                wl_shm_pool_destroy(pool);
                reset_overlay_buffers();
                return false;
            }
            wl_buffer_add_listener(buffer, &listener, this);
            m_overlay_slots[i].buffer = buffer;
        }
        wl_shm_pool_destroy(pool);
    }
    auto slot_index = m_overlay_slots[0].busy ? 1 : 0;
    auto& slot = m_overlay_slots[slot_index];
    if (slot.busy) {
        m_pending_overlay = move(retry);
        return true;
    }
    m_pending_overlay = {};
    memcpy(static_cast<char*>(m_overlay_memory) + size * slot_index, pixels.data(), size);
    slot.busy = true;
    auto* buffer = slot.buffer;

    wl_subsurface_set_position(m_overlay_subsurface, rect.x(), rect.y());
    wp_viewport_set_destination(m_overlay_viewport, rect.width(), rect.height());
    wl_surface_attach(m_overlay_surface, buffer, 0, 0);
    wl_surface_damage_buffer(m_overlay_surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(m_overlay_surface);
    m_overlay_is_attached = true;
    return true;
}

void WaylandPageSurface::hide_overlay()
{
    m_pending_overlay = {};
    if (!m_overlay_is_attached)
        return;
    wl_surface_attach(m_overlay_surface, nullptr, 0, 0);
    wl_surface_commit(m_overlay_surface);
    m_overlay_is_attached = false;
}

void WaylandPageSurface::overlay_buffer_released(void* data, wl_buffer* buffer)
{
    auto& surface = *static_cast<WaylandPageSurface*>(data);
    for (auto& slot : surface.m_overlay_slots) {
        if (slot.buffer == buffer)
            slot.busy = false;
    }
    if (auto retry = move(surface.m_pending_overlay))
        retry();
}

void WaylandPageSurface::reset_overlay_buffers()
{
    for (auto& slot : m_overlay_slots) {
        if (slot.buffer)
            wl_buffer_destroy(slot.buffer);
        slot = {};
    }
    if (m_overlay_memory)
        munmap(m_overlay_memory, m_overlay_slot_bytes * 2);
    m_overlay_memory = nullptr;
    m_overlay_slot_bytes = 0;
    m_overlay_size = {};
    m_pending_overlay = {};
}

bool WaylandPageSurface::holds_backing_store(u64 page_id, i32 bitmap_id) const
{
    for (auto const& buffer : m_buffers) {
        if (buffer->page_id == page_id && buffer->bitmap_id == bitmap_id && buffer->is_held_by_compositor)
            return true;
    }
    return false;
}

}
