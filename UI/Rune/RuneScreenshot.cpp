/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneScreenshot.h"
#include "RunePage.h"
#include "RuneVulkanReadback.h"
#include "RuneWindow.h"

#include <AK/Base64.h>
#include <AK/Math.h>
#include <AK/Optional.h>
#include <AK/Vector.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <cmath>

extern "C" {
#include <UI/Rune/derpbird_ui.h>
}

namespace Ladybird {

namespace {

constexpr u64 MAX_CAPTURE_PIXELS = 64ull * 1024ull * 1024ull;
// Matches RuneBrowser's opaque root Wayland background buffer (0xff202124).
constexpr u32 WINDOW_BACKGROUND_BGRA = 0xff202124u;

struct PixelSurface {
    u32 const* pixels { nullptr };
    int width { 0 };
    int height { 0 };
    size_t pitch_pixels { 0 };
};

static u32 blend_premul_over(u32 dst, u32 src)
{
    u32 sa = src >> 24;
    if (sa == 0)
        return dst;
    if (sa == 255)
        return src;

    u32 inv_a = 255u - sa;
    u32 sb = src & 0xffu;
    u32 sg = (src >> 8) & 0xffu;
    u32 sr = (src >> 16) & 0xffu;

    u32 db = dst & 0xffu;
    u32 dg = (dst >> 8) & 0xffu;
    u32 dr = (dst >> 16) & 0xffu;
    u32 da = dst >> 24;

    u32 ob = min<u32>(255u, sb + (db * inv_a + 127u) / 255u);
    u32 og = min<u32>(255u, sg + (dg * inv_a + 127u) / 255u);
    u32 or_ = min<u32>(255u, sr + (dr * inv_a + 127u) / 255u);
    u32 oa = min<u32>(255u, sa + (da * inv_a + 127u) / 255u);

    return ob | (og << 8) | (or_ << 16) | (oa << 24);
}

static u32 sample_bilinear(PixelSurface const& src, double sx, double sy, int min_x, int min_y, int max_x, int max_y)
{
    int x0 = clamp(static_cast<int>(AK::floor(sx)), min_x, max_x);
    int y0 = clamp(static_cast<int>(AK::floor(sy)), min_y, max_y);
    int x1 = min(x0 + 1, max_x);
    int y1 = min(y0 + 1, max_y);

    double fx = clamp(sx - static_cast<double>(x0), 0.0, 1.0);
    double fy = clamp(sy - static_cast<double>(y0), 0.0, 1.0);

    u32 p00 = src.pixels[static_cast<size_t>(y0) * src.pitch_pixels + static_cast<size_t>(x0)];
    u32 p10 = src.pixels[static_cast<size_t>(y0) * src.pitch_pixels + static_cast<size_t>(x1)];
    u32 p01 = src.pixels[static_cast<size_t>(y1) * src.pitch_pixels + static_cast<size_t>(x0)];
    u32 p11 = src.pixels[static_cast<size_t>(y1) * src.pitch_pixels + static_cast<size_t>(x1)];

    double w00 = (1.0 - fx) * (1.0 - fy);
    double w10 = fx * (1.0 - fy);
    double w01 = (1.0 - fx) * fy;
    double w11 = fx * fy;

    auto interp = [&](int shift) -> u32 {
        double c = w00 * static_cast<double>((p00 >> shift) & 0xffu)
            + w10 * static_cast<double>((p10 >> shift) & 0xffu)
            + w01 * static_cast<double>((p01 >> shift) & 0xffu)
            + w11 * static_cast<double>((p11 >> shift) & 0xffu);
        return clamp<u32>(static_cast<u32>(AK::round(c)), 0u, 255u);
    };

    return interp(0) | (interp(8) << 8) | (interp(16) << 16) | (interp(24) << 24);
}

static void composite_surface(
    Gfx::Bitmap& dst,
    PixelSurface const& src,
    Gfx::IntRect src_rect,
    Gfx::IntRect dst_rect,
    bool opaque)
{
    if (!src.pixels || src.width <= 0 || src.height <= 0 || src_rect.is_empty() || dst_rect.is_empty())
        return;

    Gfx::IntRect clamped_src = src_rect.intersected({ 0, 0, src.width, src.height });
    if (clamped_src.is_empty())
        return;

    Gfx::IntRect clip = dst_rect.intersected(dst.rect());
    if (clip.is_empty())
        return;

    bool one_to_one = clamped_src.width() == dst_rect.width() && clamped_src.height() == dst_rect.height();
    if (one_to_one) {
        int dx_offset = clip.x() - dst_rect.x();
        int dy_offset = clip.y() - dst_rect.y();
        for (int row = 0; row < clip.height(); ++row) {
            u32* dst_row = dst.scanline(clip.y() + row) + clip.x();
            u32 const* src_row = src.pixels
                + static_cast<size_t>(clamped_src.y() + dy_offset + row) * src.pitch_pixels
                + static_cast<size_t>(clamped_src.x() + dx_offset);
            if (opaque) {
                for (int col = 0; col < clip.width(); ++col)
                    dst_row[col] = src_row[col] | 0xff000000u;
            } else {
                for (int col = 0; col < clip.width(); ++col)
                    dst_row[col] = blend_premul_over(dst_row[col], src_row[col]);
            }
        }
        return;
    }

    int min_x = clamped_src.x();
    int min_y = clamped_src.y();
    int max_x = clamped_src.x() + clamped_src.width() - 1;
    int max_y = clamped_src.y() + clamped_src.height() - 1;
    double scale_x = static_cast<double>(clamped_src.width()) / static_cast<double>(dst_rect.width());
    double scale_y = static_cast<double>(clamped_src.height()) / static_cast<double>(dst_rect.height());

    for (int y = clip.y(); y < clip.y() + clip.height(); ++y) {
        double sy = static_cast<double>(min_y) + (static_cast<double>(y - dst_rect.y()) + 0.5) * scale_y - 0.5;
        u32* dst_row = dst.scanline(y);
        for (int x = clip.x(); x < clip.x() + clip.width(); ++x) {
            double sx = static_cast<double>(min_x) + (static_cast<double>(x - dst_rect.x()) + 0.5) * scale_x - 0.5;
            u32 pixel = sample_bilinear(src, sx, sy, min_x, min_y, max_x, max_y);
            if (opaque)
                dst_row[x] = pixel | 0xff000000u;
            else
                dst_row[x] = blend_premul_over(dst_row[x], pixel);
        }
    }
}

static Gfx::IntRect scale_rect_to_pixels(Gfx::IntRect rect, double scale)
{
    int x0 = static_cast<int>(AK::round(static_cast<double>(rect.x()) * scale));
    int y0 = static_cast<int>(AK::round(static_cast<double>(rect.y()) * scale));
    int x1 = static_cast<int>(AK::round(static_cast<double>(rect.x() + rect.width()) * scale));
    int y1 = static_cast<int>(AK::round(static_cast<double>(rect.y() + rect.height()) * scale));
    return { x0, y0, max(0, x1 - x0), max(0, y1 - y0) };
}

static ErrorOr<RefPtr<Gfx::Bitmap const>> read_page_bitmap(wl_display* display, Gfx::SharedImageBuffer const& buffer)
{
    if (auto bitmap = buffer.bitmap_if_present())
        return RefPtr<Gfx::Bitmap const> { move(bitmap) };

#ifdef USE_VULKAN_DMABUF_IMAGES
    if (auto const* dmabuf = buffer.linux_dmabuf_handle()) {
        auto const* context = rune_readback_vulkan_context(display);
        if (!context)
            return Error::from_string_literal("Unable to create a Vulkan context to read page frames");
        auto bitmap = TRY(Gfx::read_linux_dmabuf_into_bitmap(*context, *dmabuf));
        return RefPtr<Gfx::Bitmap const> { move(bitmap) };
    }
#else
    (void)display;
#endif

    return Error::from_string_literal("Window changed or a rendered surface was unavailable during capture; retry the screenshot");
}

static ErrorOr<PixelSurface> capture_ui_host(uint8_t* host)
{
    bool direct = derpbird_ui_direct(host) != 0;
    derpbird_ui_request_capture(host);
    // Run a single unpaced update to produce the capture buffer. Callers are
    // responsible for re-syncing RuneWaylandSurface pacing and draining any
    // resulting UiFrameInfo commands/events afterwards.
    (void)derpbird_ui_update(host);
    if (direct && !derpbird_ui_capture_ready(host))
        return Error::from_string_literal("Window changed or a rendered surface was unavailable during capture; retry the screenshot");

    u32 width = 0;
    u32 height = 0;
    u32 const* pixels = derpbird_ui_pixels(host, &width, &height);
    if (!pixels || width == 0 || height == 0)
        return Error::from_string_literal("Window changed or a rendered surface was unavailable during capture; retry the screenshot");

    return PixelSurface {
        .pixels = pixels,
        .width = static_cast<int>(width),
        .height = static_cast<int>(height),
        .pitch_pixels = static_cast<size_t>(width),
    };
}

static ErrorOr<Optional<Gfx::IntRect>> parse_clip_option(JsonObject const& options, double scale, Gfx::IntRect bounds)
{
    auto clip = options.get_object("clip"sv);
    if (!clip.has_value())
        return Optional<Gfx::IntRect> {};

    auto x = clip->get("x"sv);
    auto y = clip->get("y"sv);
    auto w = clip->get("width"sv);
    auto h = clip->get("height"sv);
    if (!x.has_value() || !y.has_value() || !w.has_value() || !h.has_value()
        || !x->is_number() || !y->is_number() || !w->is_number() || !h->is_number())
        return Error::from_string_literal("Invalid screenshot clip option");

    double dx = x->get_double_with_precision_loss().value();
    double dy = y->get_double_with_precision_loss().value();
    double dw = w->get_double_with_precision_loss().value();
    double dh = h->get_double_with_precision_loss().value();
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dw) || !std::isfinite(dh) || dw <= 0.0 || dh <= 0.0)
        return Error::from_string_literal("Invalid screenshot clip option");

    int x0 = static_cast<int>(AK::round(dx * scale));
    int y0 = static_cast<int>(AK::round(dy * scale));
    int x1 = static_cast<int>(AK::round((dx + dw) * scale));
    int y1 = static_cast<int>(AK::round((dy + dh) * scale));
    Gfx::IntRect rect { x0, y0, max(0, x1 - x0), max(0, y1 - y0) };
    rect = rect.intersected(bounds);
    if (rect.is_empty())
        return Error::from_string_literal("Screenshot clip rect is outside the window");
    return Optional<Gfx::IntRect> { rect };
}

}

RefPtr<Gfx::Bitmap> shrink_screenshot(Gfx::Bitmap const& frame, double scale)
{
    Gfx::IntSize size { max(1, static_cast<int>(frame.width() * scale)), max(1, static_cast<int>(frame.height() * scale)) };
    auto resized = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Unpremultiplied, size);
    if (resized.is_error())
        return {};
    PixelSurface source { frame.scanline(0), frame.width(), frame.height(), frame.pitch() / sizeof(u32) };
    composite_surface(*resized.value(), source, frame.rect(), resized.value()->rect(), true);
    return resized.release_value();
}

ErrorOr<JsonValue> capture_window(
    RuneWindow& window,
    ReadonlySpan<RunePage*> pages,
    uint8_t* chrome,
    JsonObject const& options,
    uint8_t* tools,
    Gfx::IntRect tools_rect)
{
    int logical_width = window.width();
    int logical_height = window.height();
    double scale = window.scale() > 0.0f ? static_cast<double>(window.scale()) : 1.0;

    int pixel_width = static_cast<int>(AK::round(static_cast<double>(logical_width) * scale));
    int pixel_height = static_cast<int>(AK::round(static_cast<double>(logical_height) * scale));
    if (logical_width <= 0 || logical_height <= 0 || pixel_width <= 0 || pixel_height <= 0
        || static_cast<u64>(pixel_width) * static_cast<u64>(pixel_height) > MAX_CAPTURE_PIXELS) {
        return Error::from_string_literal("Window changed or a rendered surface was unavailable during capture; retry the screenshot");
    }

    auto canvas = TRY(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { pixel_width, pixel_height }));
    for (int y = 0; y < pixel_height; ++y) {
        u32* row = canvas->scanline(y);
        for (int x = 0; x < pixel_width; ++x)
            row[x] = WINDOW_BACKGROUND_BGRA;
    }

    // 1. Page layer (bottom subsurface, immediately above the opaque window background).
    for (auto* page : pages) {
        if (page->rect().is_empty())
            continue;
        auto displayed = page->backing_stores().displayed_frame();
        if (displayed.has_value() && displayed->shared_image_buffer && !displayed->size.is_empty()) {
            auto page_bitmap = TRY(read_page_bitmap(window.display(), *displayed->shared_image_buffer));
            if (page_bitmap && !page_bitmap->size().is_empty()) {
                Gfx::IntRect page_rect = page->rect();
                double dpr = displayed->device_pixel_ratio > 0 ? displayed->device_pixel_ratio : page->device_pixel_ratio();
                if (dpr <= 0.0)
                    dpr = 1.0;

                double src_w = min<double>(min<double>(displayed->size.width(), page_bitmap->width()), page_rect.width() * dpr);
                double src_h = min<double>(min<double>(displayed->size.height(), page_bitmap->height()), page_rect.height() * dpr);
                int dst_logical_w = min(page_rect.width(), static_cast<int>(AK::round(src_w / dpr)));
                int dst_logical_h = min(page_rect.height(), static_cast<int>(AK::round(src_h / dpr)));
                if (src_w > 0.0 && dst_logical_w <= 0)
                    dst_logical_w = 1;
                if (src_h > 0.0 && dst_logical_h <= 0)
                    dst_logical_h = 1;

                int src_px_w = clamp(static_cast<int>(AK::round(src_w)), 0, page_bitmap->width());
                int src_px_h = clamp(static_cast<int>(AK::round(src_h)), 0, page_bitmap->height());
                Gfx::IntRect dst_px_rect = scale_rect_to_pixels({ page_rect.x(), page_rect.y(), dst_logical_w, dst_logical_h }, scale);

                PixelSurface src_surface {
                    .pixels = page_bitmap->scanline(0),
                    .width = page_bitmap->width(),
                    .height = page_bitmap->height(),
                    .pitch_pixels = page_bitmap->pitch() / sizeof(u32),
                };
                composite_surface(*canvas, src_surface, { 0, 0, src_px_w, src_px_h }, dst_px_rect, page->is_opaque());
            }
        }
    }

    // 2. Optional DevTools overlay (positioned in tools_rect, below chrome popups).
    if (tools && !tools_rect.is_empty()) {
        auto tools_surface = TRY(capture_ui_host(tools));
        Gfx::IntRect dst_px_rect = scale_rect_to_pixels(tools_rect, scale);
        composite_surface(*canvas, tools_surface, { 0, 0, tools_surface.width, tools_surface.height }, dst_px_rect, false);
    }

    // 3. Transparent chrome layer (topmost full-window Rune layer).
    if (chrome) {
        auto chrome_surface = TRY(capture_ui_host(chrome));
        composite_surface(*canvas, chrome_surface, { 0, 0, chrome_surface.width, chrome_surface.height }, canvas->rect(), false);
    }

    window.schedule_dispatch_pending();

    // Ensure window dimensions did not change mid-capture.
    if (window.width() != logical_width || window.height() != logical_height)
        return Error::from_string_literal("Window changed or a rendered surface was unavailable during capture; retry the screenshot");

    NonnullRefPtr<Gfx::Bitmap> output = canvas;
    if (auto clip = TRY(parse_clip_option(options, scale, canvas->rect())); clip.has_value())
        output = TRY(canvas->cropped(*clip));

    auto png = TRY(Gfx::PNGWriter::encode(*output));
    auto encoded = TRY(encode_base64(png.bytes()));

    JsonObject result;
    result.set("data"sv, move(encoded));
    return JsonValue { move(result) };
}

}
