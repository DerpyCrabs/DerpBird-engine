/*
 * Copyright (c) 2026, DerpBird contributors.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Time.h>
#include <Compositor/SkiaBackendContext.h>
#include <Compositor/VideoSuperResolution.h>
#include <LibGfx/VulkanContext.h>
#include <LibMedia/VideoSinkHandle.h>
#include <LibTest/TestCase.h>
#include <core/SkBitmap.h>
#include <core/SkCanvas.h>
#include <core/SkColorSpace.h>
#include <core/SkImage.h>
#include <core/SkPaint.h>
#include <core/SkSurface.h>
#include <gpu/ganesh/GrDirectContext.h>

TEST_CASE(vsr_output_size_supersamples_sub_4k_up_to_5k)
{
    auto fixed_size = [](Gfx::IntSize source, Gfx::IntSize target) {
        return Compositor::choose_video_super_resolution_output_size(source, target, Compositor::VideoSuperResolutionMode::Ultra);
    };

    // 360p / 480p / 720p always get 4x even when target_physical_size is 1:1 or smaller.
    EXPECT_EQ(fixed_size({ 640, 360 }, { 640, 360 }), (Gfx::IntSize { 2560, 1440 }));
    EXPECT_EQ(fixed_size({ 640, 360 }, { 480, 270 }), (Gfx::IntSize { 2560, 1440 }));
    EXPECT_EQ(fixed_size({ 854, 480 }, { 854, 480 }), (Gfx::IntSize { 3416, 1920 }));
    EXPECT_EQ(fixed_size({ 1280, 720 }, { 1280, 720 }), (Gfx::IntSize { 5120, 2880 }));

    // 1080p -> 2x (4K), 1440p -> 2x (5K), ultrawide 1440p -> 4/3x within 5K ceiling.
    EXPECT_EQ(fixed_size({ 1920, 1080 }, { 1920, 1080 }), (Gfx::IntSize { 3840, 2160 }));
    EXPECT_EQ(fixed_size({ 2560, 1440 }, { 2560, 1440 }), (Gfx::IntSize { 5120, 2880 }));
    EXPECT_EQ(fixed_size({ 3440, 1440 }, { 3440, 1440 }), (Gfx::IntSize { 4588, 1920 }));

    // Portrait videos use orientation-agnostic bounds.
    EXPECT_EQ(fixed_size({ 720, 1280 }, { 720, 1280 }), (Gfx::IntSize { 2880, 5120 }));
    EXPECT_EQ(fixed_size({ 1080, 1920 }, { 1080, 1920 }), (Gfx::IntSize { 2160, 3840 }));

    // Tiny thumbnails, already-4K+, and empty display rects are skipped.
    EXPECT(fixed_size({ 160, 90 }, { 640, 360 }).is_empty());
    EXPECT(fixed_size({ 3840, 2160 }, { 3840, 2160 }).is_empty());
    EXPECT(fixed_size({ 2160, 3840 }, { 2160, 3840 }).is_empty());
    EXPECT(fixed_size({ 1280, 720 }, { 0, 0 }).is_empty());
}

TEST_CASE(vsr_auto_matches_the_physical_target_and_skips_downscales)
{
    auto adaptive_size = [](Gfx::IntSize source, Gfx::IntSize target) {
        return Compositor::choose_video_super_resolution_output_size(source, target, Compositor::VideoSuperResolutionMode::Adaptive);
    };
    EXPECT(adaptive_size({ 1280, 720 }, { 240, 135 }).is_empty());
    EXPECT(adaptive_size({ 1280, 720 }, { 1280, 720 }).is_empty());
    EXPECT_EQ(adaptive_size({ 1280, 720 }, { 1920, 1080 }), (Gfx::IntSize { 1920, 1080 }));
    EXPECT_EQ(adaptive_size({ 720, 1280 }, { 1350, 2400 }), (Gfx::IntSize { 1440, 2560 }));
    EXPECT_EQ(adaptive_size({ 1280, 720 }, { 7680, 4320 }), (Gfx::IntSize { 5120, 2880 }));
    EXPECT(Compositor::choose_video_super_resolution_output_size({ 1280, 720 }, { 1920, 1080 }, Compositor::VideoSuperResolutionMode::Off).is_empty());
}


#if defined(USE_VULKAN) && defined(USE_VULKAN_DMABUF_IMAGES)
namespace {

sk_sp<SkImage> make_test_pattern_image(int width, int height)
{
    auto info = SkImageInfo::Make(width, height, kRGBA_8888_SkColorType, kOpaque_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::Raster(info);
    VERIFY(surface != nullptr);
    auto* canvas = surface->getCanvas();
    canvas->clear(SkColorSetARGB(255, 24, 32, 48));

    SkPaint paint;
    paint.setAntiAlias(false);
    paint.setColor(SkColorSetARGB(255, 220, 180, 60));
    canvas->drawRect(SkRect::MakeXYWH(width * 0.25f, height * 0.25f, width * 0.5f, height * 0.5f), paint);

    paint.setColor(SkColorSetARGB(255, 40, 200, 220));
    canvas->drawRect(SkRect::MakeXYWH(width * 0.35f, height * 0.35f, width * 0.3f, height * 0.3f), paint);
    return surface->makeImageSnapshot();
}

}

TEST_CASE(vsr_vulkan_cuda_async_ultra_pipeline)
{
    auto vk_or_err = Gfx::create_vulkan_context();
    if (vk_or_err.is_error())
        return;
    auto vk = vk_or_err.release_value();
    auto skia_ctx = Gfx::SkiaBackendContext::create_vulkan_context(vk);
    if (!skia_ctx || !skia_ctx->sk_context())
        return;

    auto prev_mode = Compositor::video_super_resolution_mode();
    Compositor::set_video_super_resolution_mode(Compositor::VideoSuperResolutionMode::Ultra);

    auto& processor = Compositor::VideoSuperResolutionProcessor::the();
    processor.prewarm(*skia_ctx);
    if (!processor.current_status().available) {
        Compositor::set_video_super_resolution_mode(prev_mode);
        return;
    }

    // Verify external semaphore export is wired up on Vulkan when supported.
    EXPECT(vk.ext_procs.get_semaphore_fd != nullptr);

    Media::VideoSinkHandle sink { 9001 };

    // 1. Test 360p -> 4x (2560x1440) even at 1:1 target size across multiple pipelined frames.
    auto src_360 = make_test_pattern_image(640, 360);
    sk_sp<SkImage> out_360;
    for (int i = 0; i < 4; ++i) {
        out_360 = processor.maybe_upscale(sink, src_360, { 640, 360 }, { 640, 360 }, skia_ctx);
        VERIFY(out_360 != nullptr);
        EXPECT_EQ(out_360->width(), 2560);
        EXPECT_EQ(out_360->height(), 1440);
    }

    // Verify GPU output pixels are valid and match the central cyan pattern.
    SkBitmap center_pixel;
    center_pixel.allocPixels(SkImageInfo::Make(1, 1, kRGBA_8888_SkColorType, kOpaque_SkAlphaType, SkColorSpace::MakeSRGB()));
    EXPECT(out_360->readPixels(skia_ctx->sk_context(), center_pixel.pixmap(), 1280, 720));
    auto px = center_pixel.getColor(0, 0);
    EXPECT(SkColorGetR(px) < 120);
    EXPECT(SkColorGetG(px) > 150);
    EXPECT(SkColorGetB(px) > 170);
    EXPECT_EQ(processor.current_status().effective_quality, 4u);
    EXPECT(processor.current_status().cost_ms > 0.0);
    dbgln("TestVSR 360p->1440p (4x) Ultra: gpu={:.2f}ms", processor.current_status().cost_ms);

    // 2. Test 1440p -> 2x (5120x2880) in Ultra mode and verify it stays pinned at Q4.
    auto src_1440 = make_test_pattern_image(2560, 1440);
    sk_sp<SkImage> out_5k;
    for (int i = 0; i < 4; ++i) {
        out_5k = processor.maybe_upscale(sink, src_1440, { 2560, 1440 }, { 2560, 1440 }, skia_ctx);
        VERIFY(out_5k != nullptr);
        EXPECT_EQ(out_5k->width(), 5120);
        EXPECT_EQ(out_5k->height(), 2880);
    }
    EXPECT(out_5k->readPixels(skia_ctx->sk_context(), center_pixel.pixmap(), 2560, 1440));
    auto px5k = center_pixel.getColor(0, 0);
    EXPECT(SkColorGetR(px5k) < 120);
    EXPECT(SkColorGetG(px5k) > 150);
    EXPECT(SkColorGetB(px5k) > 170);
    EXPECT_EQ(processor.current_status().effective_quality, 4u);
    EXPECT(processor.current_status().cost_ms > 0.0);
    dbgln("TestVSR 1440p->5K (2x) Ultra: gpu={:.2f}ms", processor.current_status().cost_ms);

    // 3. Test Adaptive mode on 1440p -> 5K stays at Q4 on fast GPU (e.g. RTX 4090).
    Compositor::set_video_super_resolution_mode(Compositor::VideoSuperResolutionMode::Adaptive);
    EXPECT(!processor.maybe_upscale(sink, src_1440, { 2560, 1440 }, { 960, 540 }, skia_ctx));
    for (int i = 0; i < 10; ++i) {
        out_5k = processor.maybe_upscale(sink, src_1440, { 2560, 1440 }, { 5120, 2880 }, skia_ctx);
        VERIFY(out_5k != nullptr);
    }

    dbgln("TestVSR 1440p->5K (2x) Adaptive: q={} gpu={:.2f}ms", processor.current_status().effective_quality, processor.current_status().cost_ms);
    if (processor.current_status().cost_ms < 9.0)
        EXPECT_EQ(processor.current_status().effective_quality, 4u);

    processor.forget_video_sink(sink);
    Compositor::set_video_super_resolution_mode(prev_mode);
}
#endif
