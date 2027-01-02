/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <LibCore/Timer.h>
#include <LibGfx/Rect.h>
#include "RuneInput.h"
#include "RuneWaylandSurface.h"
#include "RuneWindow.h"

namespace Ladybird {

class RuneDevTools final : public Weakable<RuneDevTools> {
    AK_MAKE_NONCOPYABLE(RuneDevTools);
    AK_MAKE_NONMOVABLE(RuneDevTools);

public:
    AK_ALLOC_WITH_KMALLOC;

    enum class Dock : u8 {
        Right,
        Bottom,
        Left,
    };

    static constexpr u32 KIND_DEVTOOLS = 2u;
    static constexpr int SPLITTER_SIZE = 5;
    static constexpr int MIN_TOOLS_WIDTH = 360;
    static constexpr int MIN_TOOLS_HEIGHT = 180;
    static constexpr int MIN_PAGE_WIDTH = 120;
    static constexpr int MIN_PAGE_HEIGHT = 100;

    using RequestCallback = Function<void(u64 view_id, String command, JsonValue payload, Function<void(ErrorOr<JsonValue>)> completion)>;

    RuneDevTools(RuneWindow& window, RuneInput& input, RequestCallback request = {});
    ~RuneDevTools();

    // Optional Chrome surface so the docked DevTools subsurface stays below Chrome popovers.
    void set_chrome_surface(RuneWaylandSurface const* chrome_surface);

    // Lifecycle & inspection
    void open(u64 view_id, Optional<i64> node_id = {});
    void inspect(u64 view_id, Optional<i64> node_id = {});
    void close();
    void toggle(u64 view_id);
    void handle_view_closed(u64 view_id);

    Function<void()> on_ime_change;
    UiFrameInfo const& input_info() const { return m_info; }
    void ime_changed() { flush(); }
    uint8_t* host() const { return m_ui; }
    bool is_open() const { return m_open; }
    u64 view_id() const { return m_view_id; }
    bool is_picking() const { return m_picking; }
    bool is_focused() const { return m_open && m_focused; }
    bool is_dragging_splitter() const { return m_dragging_splitter; }

    // Appearance & dock layout
    void set_dark(bool dark);
    bool is_dark() const { return m_dark; }

    void set_dock(Dock dock);
    Dock dock() const { return m_dock; }
    void set_split_fraction(double fraction);
    double split_fraction() const;

    // Updates available content bounds and scale, repositions the DevTools surface,
    // and returns the remaining main page rectangle.
    Gfx::IntRect set_bounds(Gfx::IntRect available_rect, float scale);

    // Returns the main page rectangle for the last bounds passed to set_bounds(),
    // or for a caller-supplied available rectangle without mutating surface state.
    Gfx::IntRect main_page_rect() const { return m_page_rect; }
    Gfx::IntRect main_page_rect(Gfx::IntRect available_rect) const;
    Gfx::IntRect devtools_rect() const { return m_devtools_rect; }
    Gfx::IntRect splitter_rect() const { return m_splitter_rect; }

    // Hub UI event routing (returns true if consumed by DevTools)
    bool handle_ui_event(u64 view_id, StringView event, JsonValue const& data);

    // Hit testing & input routing (return true if consumed by DevTools)
    bool hit_test(float x, float y) const;
    bool contains(float x, float y) const;
    bool over_splitter(float x, float y) const;

    void set_focused(bool focused);
    void set_window_focused(bool focused);

    bool handle_pointer_move(float x, float y, u32 mods);
    bool handle_pointer_button(float x, float y, u32 button, bool down, u32 mods);
    bool handle_pointer_wheel(float x, float y, float dx, float dy, u32 mods);
    void handle_pointer_leave();
    bool handle_key(u32 evdev, u32 sym, bool down, bool repeat, u32 mods, StringView text);

    // Integration callbacks
    RequestCallback on_request;
    Function<void()> on_layout_changed;
    Function<void()> on_focus_requested;
    Function<void()> on_page_focus_requested;
    Function<void()> on_closed;

private:
    static constexpr u32 PUSH_DT_PACKET = 0u;
    static constexpr u32 PUSH_DT_THEME = 1u;
    static constexpr u32 PUSH_DT_SOURCE = 2u;
    static constexpr u32 PUSH_DT_RESPONSE = 3u;
    static constexpr u32 PUSH_DT_EVAL = 4u;
    static constexpr u32 PUSH_DT_COMPLETIONS = 6u;

    static constexpr u32 CURSOR_DEFAULT = 0u;
    static constexpr u32 CURSOR_RESIZE_VER = 4u;
    static constexpr u32 CURSOR_RESIZE_HOR = 5u;

    struct LayoutRects {
        Gfx::IntRect page;
        Gfx::IntRect splitter;
        Gfx::IntRect devtools;
    };

    LayoutRects compute_layout(Gfx::IntRect available_rect) const;
    static StringView dock_name(Dock dock);
    double& fraction_for(Dock dock);
    double fraction_for(Dock dock) const;
    u32 splitter_cursor() const { return m_dock == Dock::Bottom ? CURSOR_RESIZE_VER : CURSOR_RESIZE_HOR; }

    bool ensure_surface();
    void sync_surface_geometry();
    void apply_pending_split_layout();
    void commit_parent_surface();
    void notify_layout_changed();

    void bootstrap(Optional<i64> initial_node_id);
    void select_node(i64 node_id);
    void send_request(u64 view_id, String command, JsonValue payload, Function<void(ErrorOr<JsonValue>)> completion = {});
    void handle_command(JsonObject const& cmd);
    void fetch_response_chunk(u64 view_id, String id, size_t offset, ByteBuffer accum);
    void handle_picker_event(JsonObject const& data);
    void stop_picker();

    void push_json(u32 kind, StringView json, int coalesce_ms = 0);
    void publish_theme();
    void publish_controls();

    void schedule_flush(int delay_ms = 0);
    void flush();

    RuneWindow& m_window;
    RuneInput& m_input;
    RuneWaylandSurface const* m_chrome_surface { nullptr };
    RuneWaylandSurface m_layer;
    uint8_t* m_ui { nullptr };
    UiFrameInfo m_info {};

    NonnullRefPtr<Core::Timer> m_tick_timer { Core::Timer::create() };
    NonnullRefPtr<Core::Timer> m_flush_timer { Core::Timer::create() };
    bool m_flush_queued { false };
    bool m_in_flush { false };

    bool m_open { false };
    u64 m_view_id { 0 };
    bool m_dark { true };
    bool m_picking { false };
    bool m_focused { false };
    bool m_window_focused { true };

    Dock m_dock { Dock::Right };
    double m_fraction_right { 0.4 };
    double m_fraction_bottom { 0.4 };
    double m_fraction_left { 0.4 };

    Gfx::IntRect m_available_rect;
    Gfx::IntRect m_page_rect;
    Gfx::IntRect m_splitter_rect;
    Gfx::IntRect m_devtools_rect;
    Gfx::IntRect m_placed_rect;
    float m_scale { 1.0f };
    float m_last_ui_w { 0.0f };
    float m_last_ui_h { 0.0f };
    float m_last_ui_scale { 0.0f };

    bool m_pointer_inside { false };
    bool m_hovering_splitter { false };
    bool m_dragging_splitter { false };
    bool m_split_layout_dirty { false };
    u32 m_pressed_buttons { 0u };
    u32 m_last_cursor { 0u };
};

}
