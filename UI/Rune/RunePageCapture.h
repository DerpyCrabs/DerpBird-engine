/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/JsonObject.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Rect.h>
#include <LibGfx/ShareableBitmap.h>
#include <LibGfx/Size.h>
#include <LibWebView/ViewImplementation.h>

struct wl_display;

namespace Ladybird {

class RunePage;

// Qt-free interactive page screenshot capture controller for Rune chrome.
// Mirrors WebContentView::start_screenshot() / ScreenshotSelectionOverlay
// using HubServer IPC (view_take_frame_snapshot, view_save_screenshot,
// view_take_and_save_screenshot) and local RunePage frame readback when available.
class RunePageCapture final : public Weakable<RunePageCapture> {
    AK_MAKE_NONCOPYABLE(RunePageCapture);
    AK_MAKE_NONMOVABLE(RunePageCapture);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr int minimum_selection_size = 8;

    struct PageTarget {
        Gfx::IntRect viewport_rect;
        double device_pixel_ratio { 1.0 };
        bool is_opaque { true };
        RunePage const* page { nullptr };
        wl_display* display { nullptr };
    };

    explicit RunePageCapture(HubServerEndpoint::Proxy& hub);
    ~RunePageCapture();

    // Wiring callbacks (set by RuneBrowser)
    Function<void()> on_change;
    Function<Optional<PageTarget>(u64 view_id)> resolve_page;

    // Host context & view lifecycle
    void set_viewport(Gfx::IntRect viewport_rect, float scale);
    void set_active_view(u64 view_id);
    void remove_view(u64 view_id);
    void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason);

    // State queries
    bool is_active() const { return m_active.has_value(); }
    bool is_pending() const { return m_pending_snapshot.has_value(); }
    Optional<u64> active_view_id() const;

    // Interactive & direct capture actions
    void start(u64 view_id);
    void take_visible_screenshot(u64 view_id);
    void take_full_page_screenshot(u64 view_id);
    bool select_area(Gfx::IntRect logical_area);
    RefPtr<Gfx::Bitmap> read_frame(u64 view_id) const;
    void capture_visible_frame();
    void capture_full_page();
    void cancel();

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void view_request_screenshot(u64 view_id);
    void view_did_take_frame_snapshot(u64 view_id, u64 request_id, Optional<Gfx::ShareableBitmap> snapshot);

    // Chrome snapshot & command interface
    bool command(JsonObject const& data, u64 fallback_view_id = 0);
    void append_snapshot(JsonObject& state) const;

    // Maps a logical viewport selection rect to frame bitmap pixel coordinates.
    static Optional<Gfx::IntRect> map_selection_to_frame(
        Gfx::IntRect logical_area,
        Gfx::IntSize viewport_size,
        Gfx::IntSize frame_size);

private:
    struct PendingSnapshot {
        u64 request_id { 0 };
        u64 view_id { 0 };
        Gfx::IntRect viewport_rect;
        bool is_opaque { true };
    };

    struct ActiveCapture {
        String id;
        u64 view_id { 0 };
        Gfx::IntRect viewport_rect;
        NonnullRefPtr<Gfx::Bitmap> frame;
    };

    void begin_selection(u64 view_id, Gfx::IntRect viewport_rect, NonnullRefPtr<Gfx::Bitmap> frame);
    void save_bitmap(u64 view_id, Gfx::Bitmap const& bitmap);
    void notify_change();
    bool matches_active_id(JsonObject const& data) const;
    Optional<u64> resolve_command_view_id(JsonObject const& data, u64 fallback_view_id) const;

    HubServerEndpoint::Proxy& m_hub;
    Gfx::IntRect m_viewport_rect;
    float m_scale { 1.0f };
    u64 m_active_view { 0 };
    u64 m_next_capture_id { 1 };
    u64 m_next_snapshot_request_id { 1 };

    Optional<PendingSnapshot> m_pending_snapshot;
    Optional<ActiveCapture> m_active;
};

} // namespace Ladybird
