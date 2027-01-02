/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/NeverDestroyed.h>
#include <AK/Optional.h>
#include <AK/ScopeGuard.h>
#include <AK/Vector.h>
#include <UI/Qt/WaylandGpu.h>

#ifdef USE_VULKAN_DMABUF_IMAGES
#    include <LibGfx/VulkanContext.h>
#    include <LibGfx/VulkanImage.h>
#    include <sys/sysmacros.h>
#endif

struct wl_display;

namespace Ladybird {

#ifdef USE_VULKAN_DMABUF_IMAGES

inline Optional<Gfx::GpuDeviceIdentity> rune_presentation_gpu_identity(wl_display* display)
{
    if (!display)
        return {};
    auto device = wayland_compositor_main_device(display);
    if (!device.has_value())
        return {};

    VkApplicationInfo app {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo create_info {};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app;

    VkInstance instance { VK_NULL_HANDLE };
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
        return {};
    ScopeGuard destroy_instance = [&] { vkDestroyInstance(instance, nullptr); };

    u32 count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0)
        return {};
    Vector<VkPhysicalDevice> devices;
    devices.resize(count);
    if (vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS)
        return {};

    for (auto gpu : devices) {
        VkPhysicalDeviceDrmPropertiesEXT drm {};
        drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 properties {};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &drm;
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        if ((drm.hasPrimary && makedev(drm.primaryMajor, drm.primaryMinor) == device->device)
            || (drm.hasRender && makedev(drm.renderMajor, drm.renderMinor) == device->device)) {
            return Gfx::gpu_device_identity_of(gpu);
        }
    }
    return {};
}

inline Gfx::VulkanContext const* rune_readback_vulkan_context(wl_display* display)
{
    static NeverDestroyed<Optional<Gfx::VulkanContext>> s_context;
    static bool s_initialized = false;
    if (!s_initialized) {
        s_initialized = true;
        auto preferred = rune_presentation_gpu_identity(display);
        auto context = Gfx::create_vulkan_context(preferred);
        if (context.is_error() && preferred.has_value())
            context = Gfx::create_vulkan_context({});
        if (!context.is_error())
            *s_context = context.release_value();
    }
    return s_context->has_value() ? &s_context->value() : nullptr;
}

#endif

} // namespace Ladybird
