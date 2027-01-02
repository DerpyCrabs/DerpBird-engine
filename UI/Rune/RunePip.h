/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Types.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubServerEndpoint.h>
#include <LibCompositing/PictureInPictureControls.h>
#include <LibCore/ElapsedTimer.h>
#include <LibGfx/Cursor.h>
#include <LibGfx/Size.h>
#include <LibWebCommon/Page/EventResult.h>
#include <LibWebCommon/Page/InputEvent.h>

#include "RuneInput.h"
#include "RunePage.h"
#include "RuneWindow.h"

struct wl_buffer;
struct wp_viewport;

namespace Ladybird {

class RunePip final : public Weakable<RunePip> {
    AK_MAKE_NONCOPYABLE(RunePip);
    AK_MAKE_NONMOVABLE(RunePip);

public:
    AK_ALLOC_WITH_KMALLOC;

    RunePip(HubServerEndpoint::Proxy& hub, u64 id, u64 owner_id, Gfx::IntSize screen_size);
    ~RunePip();

    ErrorOr<void> open(Gfx::IntSize video_size);
    void hide();
    void set_video_size(Gfx::IntSize video_size);
    void close(bool keep_playing);

    RunePage* page() { return m_page.ptr(); }
    RuneWindow& window() { return m_window; }
    RuneInput& input() { return m_input; }
    u64 owner_id() const { return m_owner_id; }

    Function<void()> on_back_to_tab;

    void view_picture_in_picture_control_activated(u64 view_id, Compositing::PictureInPictureControl control);
    void view_cursor_change(u64 view_id, Gfx::Cursor cursor);
    void view_finish_handling_mouse_event(u64 view_id, u64 input_id, Web::MouseEvent event, Web::EventResult result);

private:
    enum class PressClaim : u8 {
        Unknown,
        Page,
        Window,
    };

    struct Press {
        u64 input_id { 0 };
        u32 serial { 0 };
        float x { 0.0f };
        float y { 0.0f };
        float last_x { 0.0f };
        float last_y { 0.0f };
        PressClaim claim { PressClaim::Unknown };
        bool is_moving_window { false };
    };

    static constexpr int RESIZE_MARGIN = 6;
    static constexpr float DRAG_THRESHOLD = 10.0f;

    void cleanup_wayland();
    ErrorOr<void> connect_input();
    void handle_configure(int width, int height, float scale);
    void set_size_limits(Gfx::IntSize video_size);
    void update_cursor(Optional<RuneWindow::ResizeEdge> hovered_edges = {});
    void begin_window_move();
    void cancel_mouse_press();
    u64 send_mouse_event(Web::MouseEvent::Type type, float x, float y, u32 mods, Web::UIEvents::MouseButton button = Web::UIEvents::None, RuneInput::WheelEvent wheel = {});

    HubServerEndpoint::Proxy& m_hub;
    u64 m_id { 0 };
    u64 m_owner_id { 0 };

    RuneWindow m_window;
    RuneInput m_input;
    OwnPtr<RunePage> m_page;

    wl_buffer* m_background { nullptr };
    wp_viewport* m_root_viewport { nullptr };

    Gfx::IntSize m_screen_size;
    Gfx::IntSize m_aspect_ratio { 16, 9 };
    Gfx::IntSize m_size;

    bool m_hidden { false };
    bool m_closing { false };

    u64 m_input_id { 0 };
    Web::UIEvents::MouseButton m_buttons { Web::UIEvents::None };
    u32 m_page_cursor { 0 };
    RuneWindow::ResizeEdge m_hovered_edges { RuneWindow::ResizeEdge::None };
    Optional<Press> m_press;

    Core::ElapsedTimer m_last_click;
    Web::UIEvents::MouseButton m_click_button { Web::UIEvents::None };
    float m_click_x { 0.0f };
    float m_click_y { 0.0f };
    int m_click_count { 0 };
};

}
