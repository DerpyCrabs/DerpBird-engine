/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneDevTools.h"
#include "RuneImage.h"

#include <AK/Base64.h>
#include <AK/ByteString.h>
#include <AK/Format.h>
#include <AK/Math.h>
#include <LibCore/EventLoop.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ImageFormats/ImageDecoder.h>
#include <cmath>

namespace Ladybird {

namespace {

constexpr size_t MAX_RESPONSE_BODY_BYTES = 8 * 1024 * 1024;
constexpr size_t MAX_IMAGE_BASE64_BYTES = 12 * 1024 * 1024;
constexpr size_t MAX_IMAGE_DECODED_BYTES = 8 * 1024 * 1024;
constexpr int MAX_IMAGE_DIMENSION = 8192;

int clamp_tools_extent(int available, double fraction, int min_tools, int min_page)
{
    if (available <= 0)
        return 0;
    int eff_min_tools = min(min_tools, available / 2);
    int eff_min_page = min(min_page, available - eff_min_tools);
    int max_tools = max(eff_min_tools, available - eff_min_page);
    int desired = static_cast<int>(AK::round(available * fraction));
    return clamp(desired, eff_min_tools, max_tools);
}

}

RuneDevTools::RuneDevTools(RuneWindow& window, RuneInput& input, RequestCallback request)
    : on_request(move(request))
    , m_window(window)
    , m_input(input)
    , m_window_focused(window.is_focused())
    , m_scale(window.scale() > 0.0f ? window.scale() : 1.0f)
{
    m_layer.on_frame = [this] { flush(); };
    m_tick_timer->set_single_shot(true);
    m_tick_timer->on_timeout = [this] {
        if (!m_open || !m_ui)
            return;
        derpbird_ui_tick(m_ui);
        flush();
    };

    m_flush_timer->set_single_shot(true);
    m_flush_timer->on_timeout = [this] {
        if (!m_open || !m_ui)
            return;
        if (m_split_layout_dirty)
            apply_pending_split_layout();
        if (m_flush_queued && m_open && m_ui)
            flush();
    };
}

RuneDevTools::~RuneDevTools()
{
    on_layout_changed = nullptr;
    on_focus_requested = nullptr;
    on_page_focus_requested = nullptr;
    on_closed = nullptr;
    close();
}

void RuneDevTools::set_chrome_surface(RuneWaylandSurface const* chrome_surface)
{
    m_chrome_surface = chrome_surface;
    if (m_chrome_surface && m_layer.active()) {
        m_layer.place_below(*m_chrome_surface);
        commit_parent_surface();
    }
}

void RuneDevTools::open(u64 view_id, Optional<i64> node_id)
{
    if (view_id == 0)
        return;

    if (m_open && m_view_id != view_id)
        close();

    bool fresh = !m_open;
    if (fresh) {
        m_view_id = view_id;
        m_open = true;
        m_picking = false;
        m_window_focused = m_window.is_focused();
        if (m_window.scale() > 0.0f)
            m_scale = m_window.scale();

        auto layout = compute_layout(m_available_rect);
        m_page_rect = layout.page;
        m_splitter_rect = layout.splitter;
        m_devtools_rect = layout.devtools;

        if (!ensure_surface()) {
            m_open = false;
            m_view_id = 0;
            m_page_rect = m_available_rect;
            m_splitter_rect = {};
            m_devtools_rect = {};
            return;
        }

        sync_surface_geometry();
        publish_theme();
        bootstrap(node_id);
        notify_layout_changed();
    } else if (node_id.has_value()) {
        select_node(*node_id);
    }

    set_focused(true);
    if (on_focus_requested)
        on_focus_requested();
}

void RuneDevTools::inspect(u64 view_id, Optional<i64> node_id)
{
    open(view_id, node_id);
}

void RuneDevTools::close()
{
    if (!m_open)
        return;

    u64 closing_view = m_view_id;
    bool was_picking = m_picking;
    bool restore_cursor = m_pointer_inside || m_hovering_splitter || m_dragging_splitter;

    m_picking = false;
    m_focused = false;
    m_pointer_inside = false;
    m_hovering_splitter = false;
    m_dragging_splitter = false;
    m_split_layout_dirty = false;
    m_pressed_buttons = 0u;
    m_flush_queued = false;
    m_tick_timer->stop();
    m_flush_timer->stop();

    if (closing_view != 0) {
        if (was_picking)
            send_request(closing_view, "picker.stop"_string, JsonValue {});
        JsonObject payload;
        payload.set("type"sv, "devtools.close"sv);
        send_request(closing_view, "devtools"_string, JsonValue { move(payload) });
    }

    m_layer.detach();
    if (m_ui) {
        derpbird_ui_destroy(m_ui);
        m_ui = nullptr;
    }

    m_open = false;
    m_view_id = 0;
    m_info = {};
    m_placed_rect = {};
    m_last_ui_w = 0.0f;
    m_last_ui_h = 0.0f;
    m_last_ui_scale = 0.0f;
    m_last_cursor = CURSOR_DEFAULT;
    m_devtools_rect = {};
    m_splitter_rect = {};
    m_page_rect = m_available_rect;

    if (restore_cursor)
        m_input.set_cursor(CURSOR_DEFAULT);
    commit_parent_surface();

    notify_layout_changed();
    if (on_closed)
        on_closed();
}

void RuneDevTools::toggle(u64 view_id)
{
    if (m_open && m_view_id == view_id)
        close();
    else
        open(view_id);
}

void RuneDevTools::handle_view_closed(u64 view_id)
{
    if (!m_open || m_view_id != view_id)
        return;
    // Prevent sending IPC requests to a view that has already closed.
    m_view_id = 0;
    close();
}

void RuneDevTools::set_dark(bool dark)
{
    if (m_dark == dark)
        return;
    m_dark = dark;
    if (m_open && m_ui)
        publish_theme();
}

void RuneDevTools::set_dock(Dock dock)
{
    if (m_dock == dock) {
        if (m_open && m_ui)
            publish_controls();
        return;
    }
    m_dock = dock;
    if (!m_open)
        return;

    auto layout = compute_layout(m_available_rect);
    bool changed = layout.page != m_page_rect || layout.devtools != m_devtools_rect || layout.splitter != m_splitter_rect;
    m_page_rect = layout.page;
    m_splitter_rect = layout.splitter;
    m_devtools_rect = layout.devtools;

    sync_surface_geometry();
    publish_controls();
    if (changed)
        notify_layout_changed();
}

void RuneDevTools::set_split_fraction(double fraction)
{
    if (!std::isfinite(fraction))
        return;
    double clamped = clamp(fraction, 0.1, 0.85);
    auto& slot = fraction_for(m_dock);
    if (AK::fabs(slot - clamped) < 1e-4)
        return;
    slot = clamped;
    if (!m_open)
        return;

    auto layout = compute_layout(m_available_rect);
    bool changed = layout.page != m_page_rect || layout.devtools != m_devtools_rect || layout.splitter != m_splitter_rect;
    m_page_rect = layout.page;
    m_splitter_rect = layout.splitter;
    m_devtools_rect = layout.devtools;

    sync_surface_geometry();
    if (changed)
        notify_layout_changed();
}

double RuneDevTools::split_fraction() const
{
    return fraction_for(m_dock);
}

Gfx::IntRect RuneDevTools::set_bounds(Gfx::IntRect available_rect, float scale)
{
    m_available_rect = available_rect;
    if (scale > 0.0f)
        m_scale = scale;

    if (!m_open) {
        m_page_rect = available_rect;
        m_splitter_rect = {};
        m_devtools_rect = {};
        return m_page_rect;
    }

    auto layout = compute_layout(available_rect);
    m_page_rect = layout.page;
    m_splitter_rect = layout.splitter;
    m_devtools_rect = layout.devtools;

    sync_surface_geometry();
    return m_page_rect;
}

Gfx::IntRect RuneDevTools::main_page_rect(Gfx::IntRect available_rect) const
{
    return compute_layout(available_rect).page;
}

bool RuneDevTools::handle_ui_event(u64 view_id, StringView event, JsonValue const& data)
{
    if (event == "devtools.inspect"sv) {
        Optional<i64> node_id;
        if (data.is_object())
            node_id = data.as_object().get_integer<i64>("node"sv);
        open(view_id, node_id);
        return true;
    }

    if (!m_open || view_id != m_view_id)
        return false;

    if (event == "devtools"sv) {
        if (m_ui)
            push_json(PUSH_DT_PACKET, data.serialized(), 16);
        return true;
    }

    if (event == "picker"sv) {
        if (m_picking && data.is_object())
            handle_picker_event(data.as_object());
        return true;
    }

    return false;
}

bool RuneDevTools::hit_test(float x, float y) const
{
    if (!m_open)
        return false;
    return m_dragging_splitter || m_pressed_buttons != 0u || contains(x, y) || over_splitter(x, y);
}

bool RuneDevTools::contains(float x, float y) const
{
    if (!m_open || m_devtools_rect.is_empty())
        return false;
    return m_devtools_rect.contains(static_cast<int>(x), static_cast<int>(y));
}

bool RuneDevTools::over_splitter(float x, float y) const
{
    if (!m_open || m_splitter_rect.is_empty())
        return false;
    return m_splitter_rect.contains(static_cast<int>(x), static_cast<int>(y));
}

void RuneDevTools::set_focused(bool focused)
{
    if (m_focused == focused)
        return;
    m_focused = focused;
    if (m_open && m_ui) {
        derpbird_ui_focus_changed(m_ui, (m_focused && m_window_focused) ? 1u : 0u);
        flush();
    }
}

void RuneDevTools::set_window_focused(bool focused)
{
    if (m_window_focused == focused)
        return;
    m_window_focused = focused;
    if (m_open && m_ui && m_focused) {
        derpbird_ui_focus_changed(m_ui, focused ? 1u : 0u);
        flush();
    }
}

bool RuneDevTools::handle_pointer_move(float x, float y, u32 mods)
{
    if (!m_open || !m_ui)
        return false;

    if (m_dragging_splitter) {
        double next_fraction = fraction_for(m_dock);
        if (m_dock == Dock::Bottom) {
            int avail = max(1, m_available_rect.height() - SPLITTER_SIZE);
            double tools_h = static_cast<double>(m_available_rect.y() + m_available_rect.height()) - static_cast<double>(y) - (SPLITTER_SIZE * 0.5);
            next_fraction = tools_h / static_cast<double>(avail);
        } else if (m_dock == Dock::Left) {
            int avail = max(1, m_available_rect.width() - SPLITTER_SIZE);
            double tools_w = static_cast<double>(x) - static_cast<double>(m_available_rect.x()) - (SPLITTER_SIZE * 0.5);
            next_fraction = tools_w / static_cast<double>(avail);
        } else {
            int avail = max(1, m_available_rect.width() - SPLITTER_SIZE);
            double tools_w = static_cast<double>(m_available_rect.x() + m_available_rect.width()) - static_cast<double>(x) - (SPLITTER_SIZE * 0.5);
            next_fraction = tools_w / static_cast<double>(avail);
        }
        if (std::isfinite(next_fraction)) {
            double clamped = clamp(next_fraction, 0.1, 0.85);
            auto& slot = fraction_for(m_dock);
            if (AK::fabs(slot - clamped) >= 1e-4) {
                slot = clamped;
                m_split_layout_dirty = true;
                schedule_flush(8);
            }
        }
        m_input.set_cursor(splitter_cursor());
        return true;
    }

    bool was_inside = m_pointer_inside;
    if (m_pressed_buttons != 0u || contains(x, y)) {
        m_pointer_inside = true;
        if (!was_inside || m_hovering_splitter)
            m_last_cursor = UINT32_MAX;
        m_hovering_splitter = false;
        float lx = x - static_cast<float>(m_devtools_rect.x());
        float ly = y - static_cast<float>(m_devtools_rect.y());
        derpbird_ui_pointer_move(m_ui, lx, ly, mods);
        schedule_flush(8);
        return true;
    }

    if (over_splitter(x, y)) {
        if (m_pointer_inside) {
            m_pointer_inside = false;
            derpbird_ui_pointer_leave(m_ui);
            flush();
        }
        m_hovering_splitter = true;
        m_last_cursor = UINT32_MAX;
        m_input.set_cursor(splitter_cursor());
        return true;
    }

    if (m_pointer_inside) {
        m_pointer_inside = false;
        m_last_cursor = UINT32_MAX;
        derpbird_ui_pointer_leave(m_ui);
        flush();
    }
    if (m_hovering_splitter) {
        m_hovering_splitter = false;
        m_last_cursor = UINT32_MAX;
        m_input.set_cursor(CURSOR_DEFAULT);
    }
    return false;
}

bool RuneDevTools::handle_pointer_button(float x, float y, u32 button, bool down, u32 mods)
{
    if (!m_open || !m_ui)
        return false;

    if (m_dragging_splitter) {
        if (!down && button == RuneInput::BUTTON_LEFT) {
            m_dragging_splitter = false;
            apply_pending_split_layout();
            if (over_splitter(x, y)) {
                m_hovering_splitter = true;
                m_input.set_cursor(splitter_cursor());
            } else {
                m_hovering_splitter = false;
                m_input.set_cursor(CURSOR_DEFAULT);
            }
        }
        return true;
    }

    if (down && button == RuneInput::BUTTON_LEFT && over_splitter(x, y)) {
        if (m_pointer_inside) {
            m_pointer_inside = false;
            derpbird_ui_pointer_leave(m_ui);
            flush();
        }
        m_dragging_splitter = true;
        m_hovering_splitter = true;
        m_input.set_cursor(splitter_cursor());
        return true;
    }

    bool inside = contains(x, y);
    if (m_pressed_buttons != 0u || inside) {
        u32 bit = button < 32u ? (1u << button) : 0u;
        if (down) {
            m_pressed_buttons |= bit;
            if (!m_focused)
                set_focused(true);
            if (on_focus_requested)
                on_focus_requested();
        } else {
            m_pressed_buttons &= ~bit;
        }
        m_pointer_inside = inside;
        float lx = x - static_cast<float>(m_devtools_rect.x());
        float ly = y - static_cast<float>(m_devtools_rect.y());
        derpbird_ui_pointer_button(m_ui, lx, ly, button, down ? 1u : 0u, mods);
        flush();
        return true;
    }

    if (down && m_focused)
        set_focused(false);
    return false;
}

bool RuneDevTools::handle_pointer_wheel(float x, float y, float dx, float dy, u32 mods)
{
    if (!m_open || !m_ui || !contains(x, y))
        return false;
    m_pointer_inside = true;
    float lx = x - static_cast<float>(m_devtools_rect.x());
    float ly = y - static_cast<float>(m_devtools_rect.y());
    derpbird_ui_pointer_wheel(m_ui, lx, ly, dx, dy, mods);
    schedule_flush(8);
    return true;
}

void RuneDevTools::handle_pointer_leave()
{
    if (!m_open || !m_ui)
        return;
    if (m_pointer_inside) {
        m_pointer_inside = false;
        derpbird_ui_pointer_leave(m_ui);
        flush();
    }
    if (m_hovering_splitter && !m_dragging_splitter) {
        m_hovering_splitter = false;
        m_input.set_cursor(CURSOR_DEFAULT);
    }
}

bool RuneDevTools::handle_key(u32 evdev, u32 sym, bool down, bool repeat, u32 mods, StringView text)
{
    if (!m_open || !m_ui || !m_focused)
        return false;
    derpbird_ui_key(m_ui, evdev, sym, down ? 1u : 0u, repeat ? 1u : 0u, mods,
        text.is_empty() ? nullptr : reinterpret_cast<uint8_t const*>(text.characters_without_null_termination()),
        text.length());
    flush();
    return true;
}

RuneDevTools::LayoutRects RuneDevTools::compute_layout(Gfx::IntRect available_rect) const
{
    if (!m_open || available_rect.is_empty())
        return { .page = available_rect, .splitter = {}, .devtools = {} };

    int x = available_rect.x();
    int y = available_rect.y();
    int w = available_rect.width();
    int h = available_rect.height();

    if (m_dock == Dock::Bottom) {
        int splitter_h = min(SPLITTER_SIZE, h);
        int avail_h = max(0, h - splitter_h);
        int tools_h = clamp_tools_extent(avail_h, fraction_for(m_dock), MIN_TOOLS_HEIGHT, MIN_PAGE_HEIGHT);
        int page_h = avail_h - tools_h;
        return {
            .page = { x, y, w, page_h },
            .splitter = { x, y + page_h, w, splitter_h },
            .devtools = { x, y + page_h + splitter_h, w, tools_h },
        };
    }

    int splitter_w = min(SPLITTER_SIZE, w);
    int avail_w = max(0, w - splitter_w);
    int tools_w = clamp_tools_extent(avail_w, fraction_for(m_dock), MIN_TOOLS_WIDTH, MIN_PAGE_WIDTH);
    int page_w = avail_w - tools_w;

    if (m_dock == Dock::Left) {
        return {
            .page = { x + tools_w + splitter_w, y, page_w, h },
            .splitter = { x + tools_w, y, splitter_w, h },
            .devtools = { x, y, tools_w, h },
        };
    }

    return {
        .page = { x, y, page_w, h },
        .splitter = { x + page_w, y, splitter_w, h },
        .devtools = { x + page_w + splitter_w, y, tools_w, h },
    };
}

StringView RuneDevTools::dock_name(Dock dock)
{
    switch (dock) {
    case Dock::Bottom:
        return "bottom"sv;
    case Dock::Left:
        return "left"sv;
    case Dock::Right:
    default:
        return "right"sv;
    }
}

double& RuneDevTools::fraction_for(Dock dock)
{
    switch (dock) {
    case Dock::Bottom:
        return m_fraction_bottom;
    case Dock::Left:
        return m_fraction_left;
    case Dock::Right:
    default:
        return m_fraction_right;
    }
}

double RuneDevTools::fraction_for(Dock dock) const
{
    switch (dock) {
    case Dock::Bottom:
        return m_fraction_bottom;
    case Dock::Left:
        return m_fraction_left;
    case Dock::Right:
    default:
        return m_fraction_right;
    }
}

bool RuneDevTools::ensure_surface()
{
    float w = static_cast<float>(max(1, m_devtools_rect.width()));
    float h = static_cast<float>(max(1, m_devtools_rect.height()));
    float scale = m_scale > 0.0f ? m_scale : 1.0f;

    if (!m_ui) {
        m_ui = derpbird_ui_create(KIND_DEVTOOLS, w, h, scale);
        if (!m_ui) {
            warnln("RuneDevTools: Failed to create Rune UI host");
            return false;
        }
        m_last_ui_w = w;
        m_last_ui_h = h;
        m_last_ui_scale = scale;
    }

    if (!m_layer.active()) {
        if (!m_layer.attach(m_ui, m_window.display(), m_window.compositor(), m_window.surface())) {
            warnln("RuneDevTools: Failed to attach Wayland subsurface");
            derpbird_ui_destroy(m_ui);
            m_ui = nullptr;
            return false;
        }
        if (m_chrome_surface)
            m_layer.place_below(*m_chrome_surface);
        m_placed_rect = {};
    }

    return true;
}

void RuneDevTools::sync_surface_geometry()
{
    if (!m_open || !m_ui || !m_layer.active())
        return;

    int w = max(1, m_devtools_rect.width());
    int h = max(1, m_devtools_rect.height());
    Gfx::IntRect target_rect { m_devtools_rect.x(), m_devtools_rect.y(), w, h };

    bool placed_changed = target_rect != m_placed_rect;
    if (placed_changed) {
        m_placed_rect = target_rect;
        m_layer.place(target_rect.x(), target_rect.y(), target_rect.width(), target_rect.height());
    }

    float fw = static_cast<float>(w);
    float fh = static_cast<float>(h);
    float scale = m_scale > 0.0f ? m_scale : 1.0f;
    bool resized = AK::fabs(fw - m_last_ui_w) > 0.25f || AK::fabs(fh - m_last_ui_h) > 0.25f || AK::fabs(scale - m_last_ui_scale) > 0.005f;
    if (resized) {
        m_last_ui_w = fw;
        m_last_ui_h = fh;
        m_last_ui_scale = scale;
        derpbird_ui_resize(m_ui, fw, fh, scale);
    }

    if (placed_changed || resized) {
        flush();
        commit_parent_surface();
    }
}

void RuneDevTools::apply_pending_split_layout()
{
    if (!m_split_layout_dirty || !m_open)
        return;
    m_split_layout_dirty = false;
    auto layout = compute_layout(m_available_rect);
    bool changed = layout.page != m_page_rect || layout.devtools != m_devtools_rect || layout.splitter != m_splitter_rect;
    m_page_rect = layout.page;
    m_splitter_rect = layout.splitter;
    m_devtools_rect = layout.devtools;

    sync_surface_geometry();
    if (changed)
        notify_layout_changed();
}

void RuneDevTools::commit_parent_surface()
{
    if (auto* surface = m_window.surface())
        wl_surface_commit(surface);
    m_window.flush();
}

void RuneDevTools::notify_layout_changed()
{
    if (on_layout_changed)
        on_layout_changed();
}

void RuneDevTools::bootstrap(Optional<i64> initial_node_id)
{
    if (!m_open || !m_ui || m_view_id == 0)
        return;

    u64 view_id = m_view_id;
    JsonObject req;
    req.set("type"sv, "devtools.bootstrap"sv);
    send_request(view_id, "devtools"_string, JsonValue { move(req) },
        [weak = make_weak_ptr(), view_id, initial_node_id](ErrorOr<JsonValue> result) {
            auto* self = weak.ptr();
            if (!self || !self->m_open || !self->m_ui || self->m_view_id != view_id)
                return;
            if (result.is_error()) {
                JsonObject err;
                err.set("error"sv, result.error().string_literal());
                self->push_json(PUSH_DT_PACKET, err.serialized());
                return;
            }
            auto val = result.release_value();
            if (val.is_object()) {
                val.as_object().set("dock"sv, dock_name(self->m_dock));
                val.as_object().set("picking"sv, self->m_picking);
                val.as_object().set("dark"sv, self->m_dark);
                self->push_json(PUSH_DT_PACKET, val.serialized());
            }

            JsonObject panel_req;
            panel_req.set("type"sv, "devtools.panel"sv);
            panel_req.set("panel"sv, "Elements"sv);
            self->send_request(view_id, "devtools"_string, JsonValue { move(panel_req) });

            if (initial_node_id.has_value())
                self->select_node(*initial_node_id);
        });
}

void RuneDevTools::select_node(i64 node_id)
{
    if (!m_open || m_view_id == 0)
        return;
    JsonObject payload;
    payload.set("type"sv, "devtools.select"sv);
    payload.set("id"sv, String::number(node_id));
    send_request(m_view_id, "devtools"_string, JsonValue { move(payload) });
}

void RuneDevTools::send_request(u64 view_id, String command, JsonValue payload, Function<void(ErrorOr<JsonValue>)> completion)
{
    if (!on_request || view_id == 0) {
        if (completion)
            completion(Error::from_string_literal("DevTools request handler unavailable"));
        return;
    }
    if (!completion)
        completion = [](ErrorOr<JsonValue>) {};
    on_request(view_id, move(command), move(payload), move(completion));
}

void RuneDevTools::handle_command(JsonObject const& cmd)
{
    if (!m_open || m_view_id == 0)
        return;

    auto type = cmd.get_string("type"sv);
    if (!type.has_value())
        return;

    u64 view_id = m_view_id;

    if (*type == "devtools.dock"sv) {
        auto position = cmd.get_string("position"sv);
        if (!position.has_value())
            return;
        if (*position == "bottom"sv)
            set_dock(Dock::Bottom);
        else if (*position == "left"sv)
            set_dock(Dock::Left);
        else if (*position == "right"sv)
            set_dock(Dock::Right);
        else
            publish_controls();
        return;
    }

    if (*type == "devtools.dismiss"sv) {
        Core::EventLoop::current().deferred_invoke([weak = make_weak_ptr()] {
            if (auto* self = weak.ptr())
                self->close();
        });
        return;
    }

    if (*type == "devtools.pick"sv) {
        if (m_picking) {
            stop_picker();
        } else {
            m_picking = true;
            publish_controls();
            send_request(view_id, "picker.start"_string, JsonValue {});
            set_focused(false);
            if (on_page_focus_requested)
                on_page_focus_requested();
        }
        return;
    }

    if (*type == "devtools.source"sv) {
        auto id = cmd.get_string("id"sv).value_or(String {});
        JsonObject payload = cmd;
        send_request(view_id, "devtools"_string, JsonValue { move(payload) },
            [weak = make_weak_ptr(), view_id, id = move(id)](ErrorOr<JsonValue> result) {
                auto* self = weak.ptr();
                if (!self || !self->m_open || !self->m_ui || self->m_view_id != view_id)
                    return;
                JsonObject out;
                out.set("id"sv, id);
                if (result.is_error())
                    out.set("error"sv, result.error().string_literal());
                else if (result.value().is_string())
                    out.set("text"sv, result.value().as_string());
                else
                    out.set("text"sv, result.value().serialized());
                self->push_json(PUSH_DT_SOURCE, out.serialized());
            });
        return;
    }

    if (*type == "devtools.complete"sv) {
        send_request(view_id, "devtools"_string, JsonValue { cmd },
            [weak = make_weak_ptr(), view_id](ErrorOr<JsonValue> result) {
                if (weak && weak->m_open && weak->m_ui && weak->m_view_id == view_id && !result.is_error())
                    weak->push_json(PUSH_DT_COMPLETIONS, result.value().serialized());
            });
        return;
    }

    if (*type == "devtools.evaluate"sv) {
        JsonObject payload = cmd;
        send_request(view_id, "devtools"_string, JsonValue { move(payload) },
            [weak = make_weak_ptr(), view_id](ErrorOr<JsonValue> result) {
                auto* self = weak.ptr();
                if (!self || !self->m_open || !self->m_ui || self->m_view_id != view_id)
                    return;
                JsonObject out;
                if (result.is_error())
                    out.set("error"sv, result.error().string_literal());
                else if (result.value().is_string())
                    out.set("text"sv, result.value().as_string());
                else if (!result.value().is_null())
                    out.set("text"sv, result.value().serialized());
                self->push_json(PUSH_DT_EVAL, out.serialized());
            });
        return;
    }

    if (*type == "devtools.response"sv) {
        auto id = cmd.get_string("id"sv).value_or(String {});
        if (!id.is_empty())
            fetch_response_chunk(view_id, move(id), 0, ByteBuffer {});
        return;
    }

    // Forward remaining commands (devtools.panel, devtools.select, devtools.clearHighlight,
    // devtools.clear, devtools.refresh, devtools.preview, etc.)
    JsonObject payload = cmd;
    send_request(view_id, "devtools"_string, JsonValue { move(payload) },
        [weak = make_weak_ptr(), view_id](ErrorOr<JsonValue> result) {
            auto* self = weak.ptr();
            if (!result.is_error() || !self || !self->m_open || !self->m_ui || self->m_view_id != view_id)
                return;
            JsonObject err;
            err.set("error"sv, result.error().string_literal());
            self->push_json(PUSH_DT_PACKET, err.serialized());
        });
}

void RuneDevTools::fetch_response_chunk(u64 view_id, String id, size_t offset, ByteBuffer accum)
{
    if (!m_open || !m_ui || m_view_id != view_id)
        return;

    JsonObject payload;
    payload.set("type"sv, "devtools.response"sv);
    payload.set("id"sv, id);
    payload.set("offset"sv, static_cast<u64>(offset));

    send_request(view_id, "devtools"_string, JsonValue { move(payload) },
        [weak = make_weak_ptr(), view_id, id = move(id), offset, accum = move(accum)](ErrorOr<JsonValue> result) mutable {
            auto* self = weak.ptr();
            if (!self || !self->m_open || !self->m_ui || self->m_view_id != view_id)
                return;

            if (result.is_error()) {
                JsonObject out;
                out.set("id"sv, id);
                out.set("error"sv, result.error().string_literal());
                self->push_json(PUSH_DT_RESPONSE, out.serialized());
                return;
            }

            auto const& val = result.value();
            if (val.is_string()) {
                auto const& str = val.as_string();
                JsonObject out;
                out.set("id"sv, id);
                if (str.bytes().size() > MAX_RESPONSE_BODY_BYTES) {
                    auto raw = str.bytes();
                    size_t end = MAX_RESPONSE_BODY_BYTES;
                    while (end > 0 && (raw[end] & 0xC0) == 0x80)
                        --end;
                    auto truncated = MUST(String::formatted("{}\n\n[Response truncated at 8 MiB]",
                        String::from_utf8_with_replacement_character(StringView { raw.slice(0, end) }, String::WithBOMHandling::No)));
                    out.set("body"sv, move(truncated));
                } else {
                    out.set("body"sv, str);
                }
                self->push_json(PUSH_DT_RESPONSE, out.serialized());
                return;
            }

            if (val.is_object()) {
                auto const& obj = val.as_object();
                if (auto text = obj.get_string("text"sv); text.has_value()) {
                    auto bytes = text->bytes();
                    bool truncated = false;
                    if (bytes.size() > MAX_RESPONSE_BODY_BYTES - accum.size()) {
                        bytes = bytes.slice(0, MAX_RESPONSE_BODY_BYTES - accum.size());
                        truncated = true;
                    }
                    if (auto append_res = accum.try_append(bytes); append_res.is_error()) {
                        JsonObject out;
                        out.set("id"sv, id);
                        out.set("error"sv, "Out of memory while reading response body."sv);
                        self->push_json(PUSH_DT_RESPONSE, out.serialized());
                        return;
                    }
                    bool complete = obj.get_bool("complete"sv).value_or(true);
                    if (!truncated && !complete && !bytes.is_empty() && accum.size() < MAX_RESPONSE_BODY_BYTES) {
                        self->fetch_response_chunk(view_id, move(id), offset + bytes.size(), move(accum));
                        return;
                    }
                    JsonObject out;
                    out.set("id"sv, id);
                    auto body = String::from_utf8_with_replacement_character(StringView { accum.bytes() }, String::WithBOMHandling::No);
                    if (truncated || (!complete && accum.size() >= MAX_RESPONSE_BODY_BYTES))
                        body = MUST(String::formatted("{}\n\n[Response truncated at 8 MiB]", body));
                    out.set("body"sv, move(body));
                    self->push_json(PUSH_DT_RESPONSE, out.serialized());
                    return;
                }

                if (obj.get_string("encoding"sv) == "base64"sv) {
                    auto mime = obj.get_string("mimeType"sv).value_or("image/png"_string);
                    auto b64 = obj.get_string("data"sv).value_or(String {});
                    auto bytes_count = obj.get_integer<i64>("bytes"sv).value_or(0);

                    JsonObject out;
                    out.set("id"sv, id);
                    if (b64.bytes().size() > MAX_IMAGE_BASE64_BYTES) {
                        out.set("error"sv, "Image response exceeds maximum preview size."sv);
                        self->push_json(PUSH_DT_RESPONSE, out.serialized());
                        return;
                    }

                    auto decoded = decode_base64(b64.bytes_as_string_view());
                    if (decoded.is_error() || decoded.value().size() > MAX_IMAGE_DECODED_BYTES) {
                        out.set("error"sv, decoded.is_error() ? "Unable to decode this image response."sv : "Image response exceeds maximum preview size."sv);
                        self->push_json(PUSH_DT_RESPONSE, out.serialized());
                        return;
                    }

                    RefPtr<Gfx::Bitmap> bitmap;
                    bool too_large = false;
                    auto decoder = Gfx::ImageDecoder::try_create_for_raw_bytes(decoded.value().bytes(), mime.to_byte_string());
                    if (!decoder.is_error() && decoder.value()) {
                        auto size = decoder.value()->size();
                        if (size.width() > MAX_IMAGE_DIMENSION || size.height() > MAX_IMAGE_DIMENSION) {
                            too_large = true;
                        } else if (size.width() > 0 && size.height() > 0) {
                            auto frame = decoder.value()->frame(0);
                            if (!frame.is_error())
                                bitmap = move(frame.value().image);
                        }
                    }

                    if (too_large) {
                        out.set("error"sv, "Image response exceeds maximum preview dimensions."sv);
                    } else if (!bitmap || bitmap->width() <= 0 || bitmap->height() <= 0 || bitmap->width() > MAX_IMAGE_DIMENSION || bitmap->height() > MAX_IMAGE_DIMENSION) {
                        out.set("error"sv, "Unable to decode this image response."sv);
                    } else {
                        int bw = bitmap->width();
                        int bh = bitmap->height();
                        auto key = upload_image(self->m_ui, id, *bitmap);
                        if (key.is_error()) {
                            out.set("error"sv, "Unable to upload this image response."sv);
                        } else {
                            JsonObject img_obj;
                            img_obj.set("mimeType"sv, mime);
                            img_obj.set("bytes"sv, bytes_count);
                            img_obj.set("width"sv, bw);
                            img_obj.set("height"sv, bh);
                            img_obj.set("key"sv, key.value());
                            out.set("image"sv, move(img_obj));
                        }
                    }
                    self->push_json(PUSH_DT_RESPONSE, out.serialized());
                    return;
                }
            }

            JsonObject out;
            out.set("id"sv, id);
            out.set("body"sv, val.serialized());
            self->push_json(PUSH_DT_RESPONSE, out.serialized());
        });
}

void RuneDevTools::handle_picker_event(JsonObject const& data)
{
    if (!m_open || !m_picking || m_view_id == 0)
        return;

    auto type = data.get_integer<u8>("type"sv);
    if (!type.has_value() || *type > 3u)
        return;

    auto node_id = data.get_integer<i64>("node"sv);
    u64 view_id = m_view_id;

    // Matches DevTools::DevToolsDelegate::NodePickerEvent::Type:
    // 0 = Hovered, 1 = Picked, 2 = Previewed, 3 = Canceled.
    if (*type == 0u) {
        if (node_id.has_value()) {
            JsonObject payload;
            payload.set("node"sv, *node_id);
            send_request(view_id, "picker.highlight"_string, JsonValue { move(payload) });
        }
        return;
    }

    if (*type != 1u && *type != 3u)
        return;

    bool picked = (*type == 1u);
    Core::EventLoop::current().deferred_invoke([weak = make_weak_ptr(), view_id, picked, node_id] {
        auto* self = weak.ptr();
        if (!self || !self->m_open || self->m_view_id != view_id)
            return;
        self->stop_picker();
        if (picked && node_id.has_value()) {
            JsonObject refresh;
            refresh.set("type"sv, "devtools.refresh"sv);
            self->send_request(view_id, "devtools"_string, JsonValue { move(refresh) });
            self->inspect(view_id, node_id);
        }
    });
}

void RuneDevTools::stop_picker()
{
    if (!m_picking)
        return;
    m_picking = false;
    if (m_view_id != 0)
        send_request(m_view_id, "picker.stop"_string, JsonValue {});
    if (m_open && m_ui)
        publish_controls();
}

void RuneDevTools::push_json(u32 kind, StringView json, int coalesce_ms)
{
    if (!m_open || !m_ui)
        return;
    derpbird_ui_push_json(m_ui, kind,
        reinterpret_cast<uint8_t const*>(json.characters_without_null_termination()),
        json.length());
    schedule_flush(coalesce_ms);
}

void RuneDevTools::publish_theme()
{
    if (!m_open || !m_ui)
        return;
    JsonObject packet;
    packet.set("dark"sv, m_dark);
    push_json(PUSH_DT_THEME, packet.serialized());
}

void RuneDevTools::publish_controls()
{
    if (!m_open || !m_ui)
        return;
    JsonObject packet;
    packet.set("dock"sv, dock_name(m_dock));
    packet.set("picking"sv, m_picking);
    push_json(PUSH_DT_PACKET, packet.serialized());
}

void RuneDevTools::schedule_flush(int delay_ms)
{
    if (!m_open || !m_ui)
        return;
    m_flush_queued = true;
    int clamped = max(0, delay_ms);
    if (!m_flush_timer->is_active() || clamped == 0)
        m_flush_timer->restart(AK::Duration::from_milliseconds(clamped));
}

void RuneDevTools::flush()
{
    if (!m_open || !m_ui || m_in_flush)
        return;

    m_flush_queued = false;
    m_flush_timer->stop();
    m_in_flush = true;

    if (m_layer.active())
        m_layer.update();
    else
        derpbird_ui_update(m_ui);
    derpbird_ui_info(m_ui, &m_info);
    if (on_ime_change)
        on_ime_change();

    if (m_layer.active() && !derpbird_ui_direct(m_ui)) {
        warnln("RuneDevTools: Rune Vulkan presentation failed");
        m_layer.detach();
    }

    if (m_info.has_clipboard) {
        size_t len = 0;
        auto const* ptr = derpbird_ui_clipboard_ptr(m_ui, &len);
        if (ptr && len > 0)
            m_input.copy(String::from_utf8_with_replacement_character(StringView { ReadonlyBytes { ptr, len } }));
    }

    if (m_info.paste_target != 0) {
        u64 target = m_info.paste_target;
        m_input.paste([weak = make_weak_ptr(), target](String text) {
            auto* self = weak.ptr();
            if (!self || !self->m_open || !self->m_ui)
                return;
            auto bytes = text.bytes();
            derpbird_ui_paste(self->m_ui, target, bytes.data(), bytes.size());
            self->flush();
        });
    }

    if (m_pointer_inside && !m_dragging_splitter && !m_hovering_splitter && m_info.cursor != m_last_cursor) {
        m_last_cursor = m_info.cursor;
        m_input.set_cursor(m_info.cursor);
    }

    if (m_info.next_timer_ms >= 0) {
        int delay = m_info.next_timer_ms == 0 ? 8 : m_info.next_timer_ms;
        m_tick_timer->restart(AK::Duration::from_milliseconds(delay));
    } else {
        m_tick_timer->stop();
    }

    ByteString pending_commands;
    if (m_info.has_commands) {
        size_t len = 0;
        auto const* ptr = derpbird_ui_commands_ptr(m_ui, &len);
        if (ptr && len > 0)
            pending_commands = ByteString { reinterpret_cast<char const*>(ptr), len };
        derpbird_ui_commands_clear(m_ui);
    }

    m_window.flush();
    m_in_flush = false;

    if (!pending_commands.is_empty()) {
        for (auto line : pending_commands.view().split_view('\n')) {
            if (!m_open)
                break;
            auto trimmed = line.trim_whitespace();
            if (trimmed.is_empty())
                continue;
            auto parsed = JsonValue::from_string(trimmed);
            if (!parsed.is_error() && parsed.value().is_object())
                handle_command(parsed.value().as_object());
        }
    }

    if (m_flush_queued && m_open && m_ui && !m_flush_timer->is_active())
        m_flush_timer->restart(AK::Duration::from_milliseconds(0));
}

}
