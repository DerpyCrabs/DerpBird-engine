/*
 * Copyright (c) 2026, DerpBird contributors.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Atomic.h>
#include <AK/Forward.h>
#include <AK/HashMap.h>
#include <AK/Function.h>
#include <AK/NeverDestroyed.h>
#include <AK/Noncopyable.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/StringView.h>
#include <LibGfx/Forward.h>
#include <LibGfx/Size.h>
#include <LibMedia/VideoSinkHandle.h>

class SkImage;

template<typename T>
class sk_sp;

namespace Compositor {

enum class VideoSuperResolutionMode : u8 {
    Off = 0,
    Adaptive = 1,
    Low = 2,
    Medium = 3,
    High = 4,
    Ultra = 5,
};

VideoSuperResolutionMode video_super_resolution_mode();
void set_video_super_resolution_mode(VideoSuperResolutionMode);
u64 video_super_resolution_mode_generation();
VideoSuperResolutionMode parse_video_super_resolution_mode(StringView);
StringView video_super_resolution_mode_name(VideoSuperResolutionMode);

// Compute the NVIDIA VFX target output size for a source video and physical display rect.
// Returns an empty size when VSR should not run (e.g. downscaling, already 4K, or tiny thumbnails).
Gfx::IntSize choose_video_super_resolution_output_size(Gfx::IntSize source_size, Gfx::IntSize target_physical_size);

struct VideoSuperResolutionStatus {
    bool available { false };
    bool active { false };
    u8 effective_quality { 0 };
    u32 input_width { 0 };
    u32 input_height { 0 };
    u32 output_width { 0 };
    u32 output_height { 0 };
    double cost_ms { 0.0 };

    bool operator==(VideoSuperResolutionStatus const&) const = default;
};

class VideoSuperResolutionProcessor {
    AK_MAKE_NONCOPYABLE(VideoSuperResolutionProcessor);
    AK_MAKE_NONMOVABLE(VideoSuperResolutionProcessor);

public:
    static VideoSuperResolutionProcessor& the();

    void prewarm(Gfx::SkiaBackendContext& skia_backend_context);
    void set_status_callback(Function<void(VideoSuperResolutionStatus const&)>);
    VideoSuperResolutionStatus current_status() const;
    void notify_mode_changed(VideoSuperResolutionMode);

    sk_sp<SkImage> maybe_upscale(
        Media::VideoSinkHandle sink_handle,
        sk_sp<SkImage> const& source_image,
        Gfx::IntSize source_visible_size,
        Gfx::IntSize target_physical_size,
        RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context);

    void forget_video_sink(Media::VideoSinkHandle);

private:
    friend class AK::NeverDestroyed<VideoSuperResolutionProcessor>;
    VideoSuperResolutionProcessor();
    ~VideoSuperResolutionProcessor();

    struct Impl;
    OwnPtr<Impl> m_impl;
};

}
