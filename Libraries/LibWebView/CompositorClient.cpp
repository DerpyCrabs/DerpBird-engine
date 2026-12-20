/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibWebView/CompositorClient.h>

#include <LibCore/EventLoop.h>

namespace WebView {

CompositorClient::CompositorClient(NonnullOwnPtr<IPC::Transport> transport)
    : IPC::ConnectionToServer<CompositorControlClientEndpoint, CompositorControlServerEndpoint>(*this, move(transport))
{
}

void CompositorClient::die()
{
    if (auto callback = move(on_death)) {
        Core::deferred_invoke([callback = move(callback)]() mutable {
            callback();
        });
    }
}

void CompositorClient::gpu_device_reported(Optional<Gfx::GpuDeviceIdentity> identity, Optional<Gfx::DrmRenderNode> render_node)
{
    if (on_gpu_device_reported)
        on_gpu_device_reported(move(identity), render_node);
}

void CompositorClient::did_take_screenshot(Compositing::ScreenshotRequestId request_id, Optional<Gfx::ShareableBitmap> screenshot)
{
    if (on_screenshot_taken)
        on_screenshot_taken(request_id, move(screenshot));
}

void CompositorClient::video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms)
{
    if (on_video_super_resolution_status_changed)
        on_video_super_resolution_status_changed(available, active, effective_quality, input_width, input_height, output_width, output_height, cost_ms);
}

}
