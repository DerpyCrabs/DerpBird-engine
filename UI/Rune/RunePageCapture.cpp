/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RunePageCapture.h"
#include "RunePage.h"
#include "RuneVulkanReadback.h"

#include <AK/Math.h>
#include <AK/Vector.h>
#include <cmath>

namespace Ladybird {

namespace {

static RefPtr<Gfx::Bitmap const> read_shared_buffer_bitmap(wl_display* display, Gfx::SharedImageBuffer const& buffer)
{
    if (auto bitmap = buffer.bitmap_if_present())
        return bitmap;

#ifdef USE_VULKAN_DMABUF_IMAGES
    if (auto const* dmabuf = buffer.linux_dmabuf_handle()) {
        auto const* context = rune_readback_vulkan_context(display);
        if (!context)
            return {};
        auto bitmap = Gfx::read_linux_dmabuf_into_bitmap(*context, *dmabuf);
        if (!bitmap.is_error())
            return bitmap.release_value();
    }
#else
    (void)display;
#endif
    return {};
}

static RefPtr<Gfx::Bitmap> copy_frame_region(Gfx::Bitmap const& source, Gfx::IntRect region, bool opaque)
{
    auto clamped = region.intersected(source.rect());
    if (clamped.is_empty())
        return {};

    auto copy_or_error = Gfx::Bitmap::create(
        Gfx::BitmapFormat::BGRA8888,
        Gfx::AlphaType::Unpremultiplied,
        clamped.size());
    if (copy_or_error.is_error())
        return {};

    auto copy = copy_or_error.release_value();
    for (int row = 0; row < clamped.height(); ++row) {
        u32* dst_row = copy->scanline(row);
        u32 const* src_row = source.scanline(clamped.y() + row) + clamped.x();
        if (opaque) {
            for (int col = 0; col < clamped.width(); ++col)
                dst_row[col] = src_row[col] | 0xff000000u;
        } else {
            for (int col = 0; col < clamped.width(); ++col)
                dst_row[col] = src_row[col];
        }
    }
    return copy;
}

static RefPtr<Gfx::Bitmap> read_local_page_frame(RunePageCapture::PageTarget const& target)
{
    if (!target.page)
        return {};
    auto displayed = target.page->backing_stores().displayed_frame();
    if (!displayed.has_value() || !displayed->shared_image_buffer || displayed->size.is_empty())
        return {};

    auto source = read_shared_buffer_bitmap(target.display, *displayed->shared_image_buffer);
    if (!source || source->size().is_empty())
        return {};

    double dpr = displayed->device_pixel_ratio > 0.0
        ? displayed->device_pixel_ratio
        : (target.device_pixel_ratio > 0.0 ? target.device_pixel_ratio : 1.0);

    double src_w = min<double>(displayed->size.width(), source->width());
    double src_h = min<double>(displayed->size.height(), source->height());
    if (!target.viewport_rect.is_empty()) {
        src_w = min<double>(src_w, static_cast<double>(target.viewport_rect.width()) * dpr);
        src_h = min<double>(src_h, static_cast<double>(target.viewport_rect.height()) * dpr);
    }

    int px_w = clamp(static_cast<int>(AK::round(src_w)), 0, source->width());
    int px_h = clamp(static_cast<int>(AK::round(src_h)), 0, source->height());
    if (px_w <= 0 || px_h <= 0)
        return {};

    return copy_frame_region(*source, { 0, 0, px_w, px_h }, target.is_opaque);
}

static Optional<Gfx::IntRect> parse_logical_rect(JsonObject const& data)
{
    auto x_val = data.get("x"sv);
    auto y_val = data.get("y"sv);
    auto w_val = data.get("width"sv);
    auto h_val = data.get("height"sv);
    if (!x_val.has_value() || !y_val.has_value() || !w_val.has_value() || !h_val.has_value()
        || !x_val->is_number() || !y_val->is_number() || !w_val->is_number() || !h_val->is_number())
        return {};

    double x = x_val->get_double_with_precision_loss().value();
    double y = y_val->get_double_with_precision_loss().value();
    double w = w_val->get_double_with_precision_loss().value();
    double h = h_val->get_double_with_precision_loss().value();
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h))
        return {};

    if (w < 0.0) {
        x += w;
        w = -w;
    }
    if (h < 0.0) {
        y += h;
        h = -h;
    }

    int rx = static_cast<int>(AK::round(x));
    int ry = static_cast<int>(AK::round(y));
    int rw = static_cast<int>(AK::round(w));
    int rh = static_cast<int>(AK::round(h));
    return Gfx::IntRect { rx, ry, rw, rh };
}

} // namespace

RunePageCapture::RunePageCapture(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
{
}

RunePageCapture::~RunePageCapture() = default;

void RunePageCapture::set_viewport(Gfx::IntRect viewport_rect, float scale)
{
    m_viewport_rect = viewport_rect;
    m_scale = scale > 0.0f ? scale : 1.0f;

    if (m_active.has_value() && (m_active_view == 0 || m_active->view_id == m_active_view)) {
        if (m_active->viewport_rect != viewport_rect) {
            m_active->viewport_rect = viewport_rect;
            notify_change();
        }
    }
}

void RunePageCapture::set_active_view(u64 view_id)
{
    if (m_active_view == view_id)
        return;
    m_active_view = view_id;

    bool changed = false;
    if (m_pending_snapshot.has_value() && m_pending_snapshot->view_id != view_id)
        m_pending_snapshot.clear();
    if (m_active.has_value() && m_active->view_id != view_id) {
        m_active.clear();
        changed = true;
    }
    if (changed)
        notify_change();
}

void RunePageCapture::remove_view(u64 view_id)
{
    if (m_pending_snapshot.has_value() && m_pending_snapshot->view_id == view_id)
        m_pending_snapshot.clear();
    if (m_active.has_value() && m_active->view_id == view_id) {
        m_active.clear();
        notify_change();
    }
}

void RunePageCapture::view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason)
{
    remove_view(view_id);
}

Optional<u64> RunePageCapture::active_view_id() const
{
    if (!m_active.has_value())
        return {};
    return m_active->view_id;
}

void RunePageCapture::notify_change()
{
    if (on_change)
        on_change();
}

void RunePageCapture::view_request_screenshot(u64 view_id)
{
    start(view_id);
}

void RunePageCapture::start(u64 view_id)
{
    if (view_id == 0)
        return;
    // Match WebContentView::start_screenshot(): ignore if a selection overlay
    // or snapshot request is already in progress.
    if (m_active.has_value() || m_pending_snapshot.has_value())
        return;

    PageTarget target;
    target.viewport_rect = m_viewport_rect;
    target.device_pixel_ratio = static_cast<double>(m_scale > 0.0f ? m_scale : 1.0f);
    if (resolve_page) {
        if (auto resolved = resolve_page(view_id); resolved.has_value())
            target = *resolved;
    }

    if (auto local_frame = read_local_page_frame(target)) {
        begin_selection(view_id, target.viewport_rect, local_frame.release_nonnull());
        return;
    }

    // No locally readable backing store (e.g., remote layer or GPU readback unavailable):
    // ask Hub for a frame snapshot, falling back to Visible screenshot if none arrives.
    u64 request_id = m_next_snapshot_request_id++;
    m_pending_snapshot = PendingSnapshot {
        .request_id = request_id,
        .view_id = view_id,
        .viewport_rect = target.viewport_rect,
        .is_opaque = target.is_opaque,
    };
    m_hub.async_view_take_frame_snapshot(view_id, request_id);
}

void RunePageCapture::view_did_take_frame_snapshot(u64 view_id, u64 request_id, Optional<Gfx::ShareableBitmap> snapshot)
{
    if (!m_pending_snapshot.has_value()
        || m_pending_snapshot->view_id != view_id
        || m_pending_snapshot->request_id != request_id)
        return;

    auto pending = m_pending_snapshot.release_value();
    if (m_active.has_value())
        return;

    auto const* bitmap = (snapshot.has_value() && snapshot->is_valid()) ? snapshot->bitmap() : nullptr;
    if (!bitmap || bitmap->size().is_empty()) {
        // Match WebContentView::start_screenshot(): without a frame to select from,
        // save what the page currently shows.
        take_visible_screenshot(view_id);
        return;
    }

    auto owned_frame = copy_frame_region(*bitmap, bitmap->rect(), pending.is_opaque);
    if (!owned_frame) {
        take_visible_screenshot(view_id);
        return;
    }

    begin_selection(view_id, pending.viewport_rect, owned_frame.release_nonnull());
}

void RunePageCapture::begin_selection(u64 view_id, Gfx::IntRect viewport_rect, NonnullRefPtr<Gfx::Bitmap> frame)
{
    auto capture_id = MUST(String::formatted("capture-{}", m_next_capture_id++));
    m_active = ActiveCapture {
        .id = move(capture_id),
        .view_id = view_id,
        .viewport_rect = viewport_rect,
        .frame = move(frame),
    };
    notify_change();
}

void RunePageCapture::take_visible_screenshot(u64 view_id)
{
    if (view_id == 0)
        return;
    m_hub.async_view_take_and_save_screenshot(view_id, WebView::ViewImplementation::ScreenshotType::Visible);
}

void RunePageCapture::take_full_page_screenshot(u64 view_id)
{
    if (view_id == 0)
        return;
    m_hub.async_view_take_and_save_screenshot(view_id, WebView::ViewImplementation::ScreenshotType::Full);
}

void RunePageCapture::save_bitmap(u64 view_id, Gfx::Bitmap const& bitmap)
{
    auto shareable = bitmap.to_shareable_bitmap();
    if (!shareable.is_valid()) {
        take_visible_screenshot(view_id);
        return;
    }
    m_hub.async_view_save_screenshot(view_id, move(shareable));
}

Optional<Gfx::IntRect> RunePageCapture::map_selection_to_frame(
    Gfx::IntRect logical_area,
    Gfx::IntSize viewport_size,
    Gfx::IntSize frame_size)
{
    if (viewport_size.width() <= 0 || viewport_size.height() <= 0
        || frame_size.width() <= 0 || frame_size.height() <= 0)
        return {};

    auto clamped = logical_area.intersected({ 0, 0, viewport_size.width(), viewport_size.height() });
    if (clamped.width() < minimum_selection_size || clamped.height() < minimum_selection_size)
        return {};

    double scale_x = static_cast<double>(frame_size.width()) / static_cast<double>(viewport_size.width());
    double scale_y = static_cast<double>(frame_size.height()) / static_cast<double>(viewport_size.height());

    Gfx::IntRect frame_area {
        static_cast<int>(AK::round(static_cast<double>(clamped.x()) * scale_x)),
        static_cast<int>(AK::round(static_cast<double>(clamped.y()) * scale_y)),
        static_cast<int>(AK::round(static_cast<double>(clamped.width()) * scale_x)),
        static_cast<int>(AK::round(static_cast<double>(clamped.height()) * scale_y)),
    };
    frame_area = frame_area.intersected({ 0, 0, frame_size.width(), frame_size.height() });
    if (frame_area.is_empty())
        return {};
    return frame_area;
}

bool RunePageCapture::select_area(Gfx::IntRect logical_area)
{
    if (!m_active.has_value())
        return false;

    auto viewport_size = !m_active->viewport_rect.is_empty()
        ? m_active->viewport_rect.size()
        : m_active->frame->size();

    auto frame_area = map_selection_to_frame(logical_area, viewport_size, m_active->frame->size());
    if (!frame_area.has_value())
        return false;

    auto cropped_or_error = m_active->frame->cropped(*frame_area);
    if (cropped_or_error.is_error())
        return false;

    u64 view_id = m_active->view_id;
    auto cropped = cropped_or_error.release_value();

    // Dismiss the overlay before handing the screenshot to Hub, matching Qt.
    m_active.clear();
    notify_change();
    save_bitmap(view_id, *cropped);
    return true;
}

RefPtr<Gfx::Bitmap> RunePageCapture::read_frame(u64 view_id) const
{
    if (!resolve_page)
        return {};
    auto target = resolve_page(view_id);
    if (!target.has_value())
        return {};
    return read_local_page_frame(*target);
}

void RunePageCapture::capture_visible_frame()
{
    if (!m_active.has_value())
        return;

    u64 view_id = m_active->view_id;
    auto frame = m_active->frame;
    m_active.clear();
    notify_change();
    save_bitmap(view_id, *frame);
}

void RunePageCapture::capture_full_page()
{
    if (!m_active.has_value())
        return;

    u64 view_id = m_active->view_id;
    m_active.clear();
    notify_change();
    take_full_page_screenshot(view_id);
}

void RunePageCapture::cancel()
{
    m_pending_snapshot.clear();
    if (!m_active.has_value())
        return;
    m_active.clear();
    notify_change();
}

bool RunePageCapture::matches_active_id(JsonObject const& data) const
{
    if (!m_active.has_value())
        return false;
    auto id = data.get_string("id"sv);
    return !id.has_value() || id->is_empty() || *id == m_active->id;
}

Optional<u64> RunePageCapture::resolve_command_view_id(JsonObject const& data, u64 fallback_view_id) const
{
    if (auto tab_id = data.get_string("tabId"sv); tab_id.has_value()) {
        if (auto parsed = tab_id->to_number<u64>(); parsed.has_value() && *parsed != 0)
            return *parsed;
    }
    if (fallback_view_id != 0)
        return fallback_view_id;
    if (m_active_view != 0)
        return m_active_view;
    return {};
}

bool RunePageCapture::command(JsonObject const& data, u64 fallback_view_id)
{
    auto type = data.get_string("type"sv);
    if (!type.has_value())
        return false;

    if (*type == "page.screenshot"sv) {
        auto view_id = resolve_command_view_id(data, fallback_view_id);
        if (!view_id.has_value())
            return true;

        auto mode = data.get_string("mode"sv);
        if (mode.has_value()) {
            if (*mode == "visible"sv) {
                cancel();
                take_visible_screenshot(*view_id);
                return true;
            }
            if (*mode == "full"sv) {
                cancel();
                take_full_page_screenshot(*view_id);
                return true;
            }
        }

        start(*view_id);
        return true;
    }

    if (*type == "page.screenshot.select"sv) {
        if (!matches_active_id(data))
            return true;
        if (auto rect = parse_logical_rect(data); rect.has_value())
            (void)select_area(*rect);
        return true;
    }

    if (*type == "page.screenshot.visible"sv) {
        if (matches_active_id(data))
            capture_visible_frame();
        return true;
    }

    if (*type == "page.screenshot.full"sv) {
        if (matches_active_id(data))
            capture_full_page();
        return true;
    }

    if (*type == "page.screenshot.cancel"sv) {
        if (!m_active.has_value() || matches_active_id(data))
            cancel();
        return true;
    }

    return false;
}

void RunePageCapture::append_snapshot(JsonObject& state) const
{
    if (!m_active.has_value())
        return;
    if (m_active_view != 0 && m_active->view_id != m_active_view)
        return;

    JsonObject capture;
    capture.set("id"sv, m_active->id);
    capture.set("tabId"sv, String::number(m_active->view_id));
    capture.set("x"sv, static_cast<double>(m_active->viewport_rect.x()));
    capture.set("y"sv, static_cast<double>(m_active->viewport_rect.y()));
    capture.set("width"sv, static_cast<double>(m_active->viewport_rect.width()));
    capture.set("height"sv, static_cast<double>(m_active->viewport_rect.height()));
    capture.set("frameWidth"sv, static_cast<double>(m_active->frame->width()));
    capture.set("frameHeight"sv, static_cast<double>(m_active->frame->height()));
    capture.set("minSelectionSize"sv, minimum_selection_size);
    state.set("pageCapture"sv, move(capture));
}

} // namespace Ladybird
