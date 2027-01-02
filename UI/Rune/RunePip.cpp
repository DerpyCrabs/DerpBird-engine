/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RunePip.h"
#include "RuneWebKey.h"

#include <AK/Format.h>
#include <AK/Math.h>
#include <AK/ScopeGuard.h>
#include <AK/StdLibExtras.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibWebCommon/HTML/VisibilityState.h>
#include <LibWebView/PictureInPictureWindow.h>
#include <UI/Qt/WaylandRegistry.h>
#include <climits>
#include <cmath>
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <viewporter-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

namespace {

Web::UIEvents::KeyModifier web_modifiers(u32 mods)
{
    return static_cast<Web::UIEvents::KeyModifier>((mods & 10u) | ((mods & 1u) << 2) | ((mods & 4u) >> 2));
}

Web::UIEvents::MouseButton web_mouse_button(u32 button)
{
    using enum Web::UIEvents::MouseButton;
    switch (button) {
    case RuneInput::BUTTON_LEFT:
        return Primary;
    case RuneInput::BUTTON_MIDDLE:
        return Middle;
    case RuneInput::BUTTON_RIGHT:
        return Secondary;
    case RuneInput::BUTTON_BACK:
        return Backward;
    case RuneInput::BUTTON_FORWARD:
        return Forward;
    default:
        return None;
    }
}

u32 map_cursor_shape(Gfx::Cursor const& cursor)
{
    using enum Gfx::StandardCursor;
    auto shape = cursor.has<Gfx::StandardCursor>() ? cursor.get<Gfx::StandardCursor>() : Arrow;
    switch (shape) {
    case Hand:
        return 1u;
    case IBeam:
        return 2u;
    case OpenHand:
        return 3u;
    case ResizeRow:
    case ResizeVertical:
        return 4u;
    case ResizeColumn:
    case ResizeHorizontal:
        return 5u;
    case ZoomIn:
        return 6u;
    case Drag:
        return 7u;
    default:
        return 0u;
    }
}

}

RunePip::RunePip(HubServerEndpoint::Proxy& hub, u64 id, u64 owner_id, Gfx::IntSize screen_size)
    : m_hub(hub)
    , m_id(id)
    , m_owner_id(owner_id)
    , m_screen_size(screen_size)
{
}

RunePip::~RunePip()
{
    cleanup_wayland();
    m_hub.async_destroy_view(m_id);
}

void RunePip::cleanup_wayland()
{
    m_window.on_close = nullptr;
    m_window.on_display_lost = nullptr;
    m_window.on_focus = nullptr;
    m_window.on_suspended = nullptr;
    m_window.on_screens_changed = nullptr;
    m_window.on_configure = nullptr;
    m_input.on_key = nullptr;
    m_input.on_move = nullptr;
    m_input.on_button = nullptr;
    m_input.on_wheel = nullptr;
    m_input.on_leave = nullptr;
    m_input.on_focus = nullptr;

    m_page.clear();
    if (auto* display = m_window.display())
        RunePage::forget_display(display);
    m_input.close();
    if (m_root_viewport) {
        wp_viewport_destroy(m_root_viewport);
        m_root_viewport = nullptr;
    }
    if (m_background) {
        wl_buffer_destroy(m_background);
        m_background = nullptr;
    }
    m_window.close();
}

ErrorOr<void> RunePip::open(Gfx::IntSize video_size)
{
    m_hidden = false;
    m_closing = false;

    m_window.set_title("Picture-in-Picture"_string);
    m_window.set_app_id("derpbird-pip"_string);
    set_size_limits(video_size);

    m_window.on_close = [this] { close(false); };
    m_window.on_display_lost = [this] { close(false); };
    m_window.on_suspended = [this](bool suspended) {
        if (m_page && !m_hidden)
            m_hub.async_view_set_system_visibility_state(m_id, suspended ? Web::HTML::VisibilityState::Hidden : Web::HTML::VisibilityState::Visible);
    };
    m_window.on_screens_changed = [this] {
        auto display_id = m_window.display_id();
        if (m_page)
            m_page->set_display_id(display_id);
        auto screens = m_window.screens();
        if (display_id.has_value() || !screens.is_empty())
            m_hub.async_view_set_display_metadata(m_id, display_id, screens.is_empty() ? 60.0 : screens.first().refresh_rate, {});
    };
    m_window.on_focus = [this](bool focused) {
        if (!focused && m_press.has_value() && !m_press->is_moving_window)
            m_press.clear();
        m_hub.async_view_set_has_system_focus(m_id, focused);
    };
    m_window.on_configure = [this](int width, int height, float scale) {
        handle_configure(width, height, scale);
    };

    ArmedScopeGuard cleanup_on_error = [this] { cleanup_wayland(); };

    auto initial = WebView::PictureInPictureWindow::initial_size(video_size, m_screen_size);
    TRY(m_window.open(initial.width(), initial.height()));

    // Scale a 1x1 opaque black shm pixel behind the DMA-BUF page subsurface.
    auto registry = WaylandRegistry::create(m_window.display());
    if (!registry)
        return Error::from_string_literal("Cannot discover Wayland globals");
    m_window.set_icon_name(*registry, "derpbird");
    auto* shm = registry->bind<wl_shm>(wl_shm_interface, 1);
    ScopeGuard destroy_shm = [&] {
        if (shm)
            wl_shm_destroy(shm);
    };
    auto* viewporter = registry->bind<wp_viewporter>(wp_viewporter_interface, 1);
    ScopeGuard destroy_viewporter = [&] {
        if (viewporter)
            wp_viewporter_destroy(viewporter);
    };
    if (!shm || !viewporter)
        return Error::from_string_literal("Wayland shm and viewporter required");

    auto pixel = TRY(Core::AnonymousBuffer::create_with_size(4));
    *pixel.data<u32>() = 0xff000000u;
    auto* pool = wl_shm_create_pool(shm, pixel.fd(), 4);
    if (!pool)
        return Error::from_string_literal("Cannot create Wayland shm pool");
    m_background = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!m_background)
        return Error::from_string_literal("Cannot create Wayland background buffer");
    WaylandRegistry::move_to_default_queue(m_background);

    m_root_viewport = wp_viewporter_get_viewport(viewporter, m_window.surface());
    if (!m_root_viewport)
        return Error::from_string_literal("Cannot create Wayland viewport");
    WaylandRegistry::move_to_default_queue(m_root_viewport);

    TRY(m_window.wait_for_configure());

    m_page = make<RunePage>(m_window.display(), m_window.surface(), m_id, m_hub);
    m_page->set_display_id(m_window.display_id());
    m_page->set_scales_frames_to_fit(true);
    m_page->on_frame_presented = [this] { m_window.note_page_frame(); };
    m_page->on_needs_parent_commit = [this] {
        if (!m_window.surface() || m_hidden)
            return;
        wl_surface_commit(m_window.surface());
        m_page->parent_committed();
        m_window.flush();
    };
    m_page->on_surface_failed = [] { warnln("RunePip: Cannot import DMA-BUF page"); };

    auto screens = m_window.screens();
    if (auto display_id = m_window.display_id(); display_id.has_value() || !screens.is_empty())
        m_hub.async_view_set_display_metadata(m_id, display_id, screens.is_empty() ? 60.0 : screens.first().refresh_rate, {});

    m_hub.async_view_set_presents_from_cpu_memory(m_id, false);
    m_hub.async_view_set_scales_frames_to_fit(m_id, true);
    m_hub.async_view_enable_picture_in_picture_controls(m_id);
    m_hub.async_view_set_system_visibility_state(m_id, m_window.is_suspended() ? Web::HTML::VisibilityState::Hidden : Web::HTML::VisibilityState::Visible);
    m_hub.async_view_set_has_system_focus(m_id, m_window.is_focused());

    wl_surface_attach(m_window.surface(), m_background, 0, 0);
    wl_surface_damage(m_window.surface(), 0, 0, INT_MAX, INT_MAX);

    TRY(connect_input());

    cleanup_on_error.disarm();
    handle_configure(m_window.width(), m_window.height(), m_window.scale());
    m_window.schedule_dispatch_pending();
    return {};
}

void RunePip::hide()
{
    if (m_hidden)
        return;
    m_hidden = true;
    m_press.clear();
    m_buttons = Web::UIEvents::None;
    m_hovered_edges = RuneWindow::ResizeEdge::None;

    if (m_page)
        m_page->set_visible(false);
    m_hub.async_view_set_system_visibility_state(m_id, Web::HTML::VisibilityState::Hidden);

    if (auto* surface = m_window.surface()) {
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
        m_window.flush();
    }
}

void RunePip::set_video_size(Gfx::IntSize video_size)
{
    set_size_limits(video_size);

    auto current_size = !m_size.is_empty() ? m_size : Gfx::IntSize { m_window.width(), m_window.height() };
    auto target_size = WebView::PictureInPictureWindow::size_for_video_size(current_size, video_size, m_screen_size);
    if (target_size != current_size && m_window.is_configured() && !m_hidden)
        m_window.resize(target_size.width(), target_size.height());
}

void RunePip::close(bool keep_playing)
{
    if (m_closing)
        return;
    m_closing = true;
    m_hub.async_pip_did_close(m_id, keep_playing);
}

void RunePip::view_picture_in_picture_control_activated(u64 view_id, Compositing::PictureInPictureControl control)
{
    if (view_id != m_id)
        return;
    switch (control) {
    case Compositing::PictureInPictureControl::BackToTab: {
        auto alive = make_weak_ptr();
        if (on_back_to_tab)
            on_back_to_tab();
        if (alive)
            close(true);
        break;
    }
    case Compositing::PictureInPictureControl::Close:
        close(false);
        break;
    }
}

void RunePip::view_cursor_change(u64 view_id, Gfx::Cursor cursor)
{
    if (view_id != m_id)
        return;
    m_page_cursor = map_cursor_shape(cursor);
    update_cursor();
}

void RunePip::view_finish_handling_mouse_event(u64 view_id, u64 input_id, Web::MouseEvent event, Web::EventResult result)
{
    if (view_id != m_id)
        return;
    if (event.type != Web::MouseEvent::Type::MouseDown)
        return;
    if (!m_press.has_value() || m_press->claim != PressClaim::Unknown || m_press->input_id != input_id)
        return;

    // A press that runs its default actions is handled too, so only one the page cancelled is claimed.
    m_press->claim = result == Web::EventResult::Cancelled ? PressClaim::Page : PressClaim::Window;
    if (m_press->claim == PressClaim::Window && fabsf(m_press->last_x - m_press->x) + fabsf(m_press->last_y - m_press->y) >= DRAG_THRESHOLD)
        begin_window_move();
}

ErrorOr<void> RunePip::connect_input()
{
    m_input.on_key = [this](u32 evdev, u32 sym, bool down, bool repeat, u32 mods, String text) {
        if (m_hidden)
            return;
        auto event = rune_web_key(evdev, sym, down, repeat, mods, text);
        m_hub.async_view_enqueue_key_event(m_id, ++m_input_id, event);
    };

    m_input.on_button = [this](float x, float y, u32 button, bool down, u32 mods) {
        if (m_hidden)
            return;

        if (down && button == RuneInput::BUTTON_LEFT) {
            if (auto edges = m_window.resize_edges_for(x, y, RESIZE_MARGIN); edges != RuneWindow::ResizeEdge::None && m_input.seat()) {
                m_press.clear();
                m_window.start_resize(m_input.seat(), m_input.serial(), edges);
                return;
            }
        }

        if (!down && button == RuneInput::BUTTON_LEFT && m_press.has_value()) {
            bool moved_window = m_press->is_moving_window;
            m_press.clear();
            if (moved_window) {
                m_buttons &= ~Web::UIEvents::MouseButton::Primary;
                return;
            }
        }

        auto web_button = web_mouse_button(button);
        if (web_button == Web::UIEvents::None)
            return;
        if (down)
            m_buttons |= web_button;
        else
            m_buttons &= ~web_button;

        auto input_id = send_mouse_event(down ? Web::MouseEvent::Type::MouseDown : Web::MouseEvent::Type::MouseUp, x, y, mods, web_button);
        if (down && button == RuneInput::BUTTON_LEFT) {
            m_press = Press {
                .input_id = input_id,
                .serial = m_input.serial(),
                .x = x,
                .y = y,
                .last_x = x,
                .last_y = y,
            };
        }
    };

    m_input.on_move = [this](float x, float y, u32 mods) {
        if (m_hidden)
            return;

        if (m_buttons == Web::UIEvents::None)
            update_cursor(m_window.resize_edges_for(x, y, RESIZE_MARGIN));

        if (m_press.has_value()) {
            m_press->last_x = x;
            m_press->last_y = y;
            if (m_press->is_moving_window)
                return;
            if (m_press->claim == PressClaim::Window && fabsf(x - m_press->x) + fabsf(y - m_press->y) >= DRAG_THRESHOLD) {
                begin_window_move();
                return;
            }
        }

        send_mouse_event(Web::MouseEvent::Type::MouseMove, x, y, mods);
    };

    m_input.on_wheel = [this](float x, float y, RuneInput::WheelEvent wheel, u32 mods) {
        if (m_hidden)
            return;
        // The window is sized to its video, so its page is never zoomed.
        if (Web::wheel_step_zooms_the_browser(web_modifiers(mods), wheel.precision))
            return;
        send_mouse_event(Web::MouseEvent::Type::MouseWheel, x, y, mods, Web::UIEvents::None, wheel);
    };

    m_input.on_leave = [this] {
        if (m_hidden)
            return;
        if (m_press.has_value() && m_press->is_moving_window) {
            m_press.clear();
            m_buttons &= ~Web::UIEvents::MouseButton::Primary;
        }
        update_cursor(RuneWindow::ResizeEdge::None);
        Web::MouseEvent leave {};
        leave.type = Web::MouseEvent::Type::MouseLeave;
        m_hub.async_view_enqueue_mouse_event(m_id, ++m_input_id, leave);
    };

    return m_input.open(m_window.display(), m_window.surface());
}

void RunePip::handle_configure(int width, int height, float scale)
{
    if (!m_page || !m_root_viewport || m_hidden || width <= 0 || height <= 0)
        return;

    wp_viewport_set_destination(m_root_viewport, width, height);

    m_page->set_device_pixel_ratio(scale);
    m_page->set_rect({ 0, 0, width, height });
    m_page->set_visible(true);

    auto device_width = max(1, static_cast<int>(AK::round(width * scale)));
    auto device_height = max(1, static_cast<int>(AK::round(height * scale)));
    m_hub.async_view_set_viewport(m_id, { device_width, device_height }, scale);
    m_hub.async_view_set_window_size(m_id, { width, height });

    Gfx::IntSize new_size { width, height };
    if (new_size != m_size) {
        m_size = new_size;
        m_hub.async_pip_did_resize(m_id, m_size);
    }

    wl_surface_commit(m_window.surface());
    m_page->parent_committed();
    m_window.flush();
}

void RunePip::set_size_limits(Gfx::IntSize video_size)
{
    m_aspect_ratio = WebView::PictureInPictureWindow::aspect_ratio(video_size);
    auto minimum = WebView::PictureInPictureWindow::minimum_size(m_aspect_ratio);
    auto maximum = WebView::PictureInPictureWindow::maximum_size(m_aspect_ratio, m_screen_size);
    m_window.set_min_size(minimum.width(), minimum.height());
    m_window.set_max_size(maximum.width(), maximum.height());
}

void RunePip::update_cursor(Optional<RuneWindow::ResizeEdge> hovered_edges)
{
    if (hovered_edges.has_value())
        m_hovered_edges = *hovered_edges;
    auto shape = RuneWindow::cursor_for_resize_edges(m_hovered_edges).value_or(m_page_cursor);
    m_input.set_cursor(shape);
}

void RunePip::begin_window_move()
{
    if (!m_press.has_value() || m_press->is_moving_window)
        return;
    m_press->is_moving_window = true;
    m_buttons &= ~Web::UIEvents::MouseButton::Primary;
    cancel_mouse_press();
    if (m_input.seat())
        m_window.start_move(m_input.seat(), m_press->serial);
}

void RunePip::cancel_mouse_press()
{
    Web::MouseEvent cancel {};
    cancel.type = Web::MouseEvent::Type::MouseCancel;
    m_hub.async_view_enqueue_mouse_event(m_id, ++m_input_id, cancel);
}

u64 RunePip::send_mouse_event(Web::MouseEvent::Type type, float x, float y, u32 mods, Web::UIEvents::MouseButton button, RuneInput::WheelEvent wheel)
{
    auto scale = m_window.scale();
    if (type == Web::MouseEvent::Type::MouseDown) {
        bool consecutive = m_last_click.is_valid() && m_last_click.elapsed_milliseconds() < 400
            && button == m_click_button && fabsf(x - m_click_x) + fabsf(y - m_click_y) < 10.0f;
        m_click_count = consecutive ? m_click_count + 1 : 1;
        m_click_button = button;
        m_click_x = x;
        m_click_y = y;
        m_last_click.start();
    }

    Web::MouseEvent event {
        .type = type,
        .position = { static_cast<int>(x * scale), static_cast<int>(y * scale) },
        .screen_position = { static_cast<int>(x * scale), static_cast<int>(y * scale) },
        .button = button,
        .buttons = m_buttons,
        .modifiers = web_modifiers(mods),
        .click_count = button == Web::UIEvents::None ? 0 : m_click_count,
    };
    if (type == Web::MouseEvent::Type::MouseWheel)
        wheel.apply_to(event);
    auto input_id = ++m_input_id;
    m_hub.async_view_enqueue_mouse_event(m_id, input_id, event);
    return input_id;
}

}
