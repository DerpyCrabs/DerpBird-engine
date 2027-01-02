/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/HashTable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/OwnPtr.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <LibGfx/Forward.h>
#include <LibGfx/LinuxDmaBufHandle.h>

#include <LibGfx/Rect.h>
#include <sys/types.h>

struct wl_display;
struct wl_buffer;
struct wl_compositor;
struct wl_shm;
struct wl_subcompositor;
struct wl_subsurface;
struct wl_surface;
struct wp_presentation;
struct wp_presentation_feedback;
struct wp_viewport;
struct wp_viewporter;
struct zwp_linux_buffer_params_v1;
struct zwp_linux_dmabuf_v1;

namespace Ladybird {

// A Wayland subsurface of the browser window that shows the page's frames by attaching the dma-bufs the Compositor
// painted them into, so that the compositor of the desktop composites, or even scans out, the frames as they are.
class WaylandPageSurface {
public:
    AK_ALLOC_WITH_KMALLOC;
    ~WaylandPageSurface();

    struct Frame {
        Gfx::SharedImageBuffer const& shared_image_buffer;
        Gfx::LinuxDmaBufHandle const* dmabuf { nullptr };
        // The modifier to give the compositor the dma-buf with, which it has said it can import.
        u64 modifier { 0 };
        // The page whose backing store the frame is in. Each page numbers its backing stores from the same start.
        u64 page_id { 0 };
        i32 bitmap_id { -1 };
        // The part of the dma-buf to show, in its pixels.
        Gfx::DoubleRect source;
        // Where to show it, in Wayland surface coordinates.
        Gfx::IntPoint position;
        Gfx::IntSize destination;
        // Whether the backing store may hold different pixels than when it was last presented.
        bool has_new_content { true };
        Optional<Gfx::IntRect> damage_rect {};
        bool is_opaque { true };
        wl_surface* above { nullptr };
        u64 above_generation { 0 };
    };

    enum class PresentResult {
        Presented,
        // The buffer for the frame is still being created, or the window has no surface for the moment;
        // on_ready_to_present is called once the frame can be presented.
        Pending,
        // The compositor cannot show this dma-buf.
        Failed,
    };
    PresentResult present(wl_surface* parent, Frame const&);
    void prepare_buffer(Frame const&);
    bool is_buffer_ready(Gfx::SharedImageBuffer const&, Gfx::LinuxDmaBufHandle const&, bool is_opaque) const;
    wl_surface* surface() const { return m_surface; }
    void place_below(wl_surface* sibling);
    wl_surface* top_surface() const { return m_overlay_subsurface ? m_overlay_surface : m_surface; }
    u64 subsurface_generation() const { return m_subsurface_generation; }
    // Whether the frame would show a different part of its buffer, or show it somewhere else, than the surface does.
    bool would_change_placement(Frame const&) const;
    // Whether the last present takes effect only once the parent commits, because it moved the surface or because the
    // surface is synchronized.
    bool needs_parent_commit() const { return m_position_needs_parent_commit || m_is_synchronized; }
    void hide();
    // Whether the surface shows a frame, or will once the parent commits.
    bool is_showing() const { return m_is_attached; }

    // Lets go of the buffers of every backing store not listed, once the compositor no longer shows them.
    void forget_buffers_except(HashTable<Gfx::SharedImageBuffer const*> const& backing_stores);

    // A synchronized surface shows what it commits only when the parent commits next, so that both change on screen
    // together. Otherwise, it shows each commit at once.
    void set_synchronized(bool);
    bool is_synchronized() const { return m_is_synchronized; }
    // Counts what the page surface commits, so that a commit after the parent's last one can be told apart.
    u64 sync_required_commit_count() const { return m_sync_required_commit_count; }
    u64 commit_count() const { return m_commit_count; }

    // Whether the compositor may still read the buffer that shows this backing store.
    bool holds_backing_store(u64 page_id, i32 bitmap_id) const;

    // An image over the page, such as the address of a hovered link. It changes on screen with the parent's next commit.
    bool show_overlay(wl_surface* parent, ReadonlyBytes, Gfx::IntSize, int stride, Gfx::IntRect, Function<void()> retry);
    void hide_overlay();

    struct HeldBackingStore {
        u64 page_id;
        i32 bitmap_id;
        dev_t device;
        ino_t inode;
    };
    // Keeps the held wl_buffers alive independently of this surface, until their actual release events arrive.
    void retire_buffers(Function<Function<void()>(HeldBackingStore const&)> make_release_callback);
    // Destroys any retired or abandoned buffer records tied to a disconnected display.
    static void release_for_display_disconnect(wl_display*);

    Function<void(u64 page_id, i32 bitmap_id)> on_backing_store_released;
    Function<void()> on_ready_to_present;
    // The display started a refresh at this time, and starts one every interval from then on.
    Function<void(MonotonicTime refresh_time, AK::Duration refresh_interval)> on_display_refreshed;

protected:
    struct Globals {
        wl_compositor* compositor { nullptr };
        wl_subcompositor* subcompositor { nullptr };
        wp_viewporter* viewporter { nullptr };
        zwp_linux_dmabuf_v1* dmabuf { nullptr };
        wl_shm* shm { nullptr };
        // Null if the compositor does not tell when it shows a frame, or tells it in the time of another clock.
        wp_presentation* presentation { nullptr };
        wl_display* display { nullptr };
    };

    enum class BufferState {
        Creating,
        Ready,
        Failed,
    };

    struct Buffer {
        AK_ALLOC_WITH_KMALLOC;

        WaylandPageSurface* surface { nullptr };
        wl_display* display { nullptr };
        // Null once the backing store is gone, while the compositor still shows the buffer.
        Gfx::SharedImageBuffer const* shared_image_buffer { nullptr };
        dev_t device { 0 };
        ino_t inode { 0 };
        u64 page_id { 0 };
        i32 bitmap_id { -1 };
        u32 drm_format { 0 };
        u64 modifier { 0 };
        BufferState state { BufferState::Creating };
        zwp_linux_buffer_params_v1* params { nullptr };
        wl_buffer* buffer { nullptr };
        // Attached since the compositor last released it.
        bool is_held_by_compositor { false };
        Function<void()> on_retired_buffer_released;
    };

    explicit WaylandPageSurface(Globals);

    static Optional<Globals> bind_globals(wl_display*, wl_compositor*);
    bool is_attached_to(wl_surface*) const;
    void destroy_subsurface();

private:
    Buffer* buffer_for(Frame const&);
    void destroy_buffer(Buffer&);
    void retire_buffer(size_t index);
    static bool forget_buffer_nobody_waits_for(Buffer&);
    static void track_orphaned_buffer(Buffer&);
    static void untrack_orphaned_buffer(Buffer&);
    bool ensure_subsurface(wl_surface*);

    static void buffer_created(void*, zwp_linux_buffer_params_v1*, wl_buffer*);
    static void buffer_failed(void*, zwp_linux_buffer_params_v1*);
    static void buffer_released(void*, wl_buffer*);
    static void overlay_buffer_released(void*, wl_buffer*);

    void ask_when_next_commit_is_shown();
    void forget_presentation_feedback();

    Globals m_globals;
    wl_surface* m_surface { nullptr };
    wp_viewport* m_viewport { nullptr };
    wl_subsurface* m_subsurface { nullptr };

    wl_surface* m_parent_surface { nullptr };
    u32 m_parent_surface_id { 0 };

    Optional<Gfx::IntPoint> m_position;
    bool m_position_needs_parent_commit { false };
    Buffer const* m_presented_buffer { nullptr };
    Gfx::DoubleRect m_presented_source;
    wl_surface* m_above { nullptr };
    u64 m_above_generation { 0 };
    u64 m_subsurface_generation { 0 };
    bool m_presented_opaque { true };
    Gfx::IntSize m_presented_destination;
    bool m_is_synchronized { false };
    bool m_is_attached { false };
    Gfx::IntSize m_presented_buffer_size;
    u64 m_sync_required_commit_count { 0 };
    u64 m_commit_count { 0 };
    wp_presentation_feedback* m_presentation_feedback { nullptr };

    Vector<NonnullOwnPtr<Buffer>> m_buffers;

    wl_surface* m_overlay_surface { nullptr };
    wp_viewport* m_overlay_viewport { nullptr };
    wl_subsurface* m_overlay_subsurface { nullptr };
    bool m_overlay_is_attached { false };
    // The compositor may read these until it releases them.
    struct OverlaySlot {
        wl_buffer* buffer { nullptr };
        bool busy { false };
    };
    void reset_overlay_buffers();
    OverlaySlot m_overlay_slots[2];
    void* m_overlay_memory { nullptr };
    size_t m_overlay_slot_bytes { 0 };
    Gfx::IntSize m_overlay_size;
    Function<void()> m_pending_overlay;
};

}
