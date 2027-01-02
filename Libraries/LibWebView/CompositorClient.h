/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <Compositor/CompositorControlClientEndpoint.h>
#include <Compositor/CompositorControlServerEndpoint.h>
#include <LibGfx/DrmRenderNode.h>
#include <LibGfx/GpuDeviceIdentity.h>
#include <LibGfx/ShareableBitmap.h>
#include <LibIPC/ConnectionToServer.h>
#include <LibWebView/Forward.h>

namespace WebView {

class WEBVIEW_API CompositorClient final
    : public IPC::ConnectionToServer<CompositorControlClientEndpoint, CompositorControlServerEndpoint>
    , public CompositorControlClientEndpoint {
    C_OBJECT_ABSTRACT(CompositorClient)

public:
    explicit CompositorClient(NonnullOwnPtr<IPC::Transport>);

    bool skipped_video_super_resolution_setup { false };
    Function<void()> on_death;
    Function<void(Optional<Gfx::GpuDeviceIdentity>, Optional<Gfx::DrmRenderNode>)> on_gpu_device_reported;
    Function<void(Compositing::ScreenshotRequestId, Optional<Gfx::ShareableBitmap>)> on_screenshot_taken;
    Function<void(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms)> on_video_super_resolution_status_changed;

private:
    virtual void die() override;

    virtual void gpu_device_reported(Optional<Gfx::GpuDeviceIdentity>, Optional<Gfx::DrmRenderNode>) override;
    virtual void did_take_screenshot(Compositing::ScreenshotRequestId, Optional<Gfx::ShareableBitmap>) override;
    virtual void video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms) override;
};

}
