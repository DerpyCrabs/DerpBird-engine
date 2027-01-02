/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RunePointerLock.h"

#include <AK/HashMap.h>
#include <AK/NeverDestroyed.h>
#include <AK/WeakPtr.h>
#include <LibCore/EventLoop.h>
#include <UI/Qt/WaylandRegistry.h>
#include <wayland-client.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <relative-pointer-unstable-v1-client-protocol.h>
#pragma GCC diagnostic pop

namespace Ladybird {

namespace {

struct PointerLockGlobals {
    zwp_pointer_constraints_v1* constraints { nullptr };
    zwp_relative_pointer_manager_v1* relative_manager { nullptr };
};

static HashMap<wl_display*, PointerLockGlobals>& display_globals_cache()
{
    static NeverDestroyed<HashMap<wl_display*, PointerLockGlobals>> s_cache;
    return *s_cache;
}

static PointerLockGlobals const* ensure_pointer_lock_globals(wl_display* display)
{
    if (!display)
        return nullptr;

    auto& cache = display_globals_cache();
    if (auto it = cache.find(display); it != cache.end())
        return &it->value;

    auto registry = WaylandRegistry::create(display);
    if (!registry)
        return nullptr;

    auto* constraints = registry->bind<zwp_pointer_constraints_v1>(zwp_pointer_constraints_v1_interface, 1);
    auto* relative_manager = registry->bind<zwp_relative_pointer_manager_v1>(zwp_relative_pointer_manager_v1_interface, 1);
    if (!constraints || !relative_manager) {
        if (constraints)
            zwp_pointer_constraints_v1_destroy(constraints);
        if (relative_manager)
            zwp_relative_pointer_manager_v1_destroy(relative_manager);
        return nullptr;
    }

    WaylandRegistry::move_to_default_queue(constraints);
    WaylandRegistry::move_to_default_queue(relative_manager);
    cache.set(display, PointerLockGlobals { constraints, relative_manager });
    return &cache.find(display)->value;
}

} // namespace

RunePointerLock::~RunePointerLock()
{
    release();
}

void RunePointerLock::release()
{
    bool had_objects = m_relative != nullptr || m_lock != nullptr;
    if (m_relative) {
        zwp_relative_pointer_v1_destroy(m_relative);
        m_relative = nullptr;
    }
    if (m_lock) {
        zwp_locked_pointer_v1_destroy(m_lock);
        m_lock = nullptr;
    }
    m_active = false;
    m_acquiring = false;
    m_unadjusted = false;
    if (had_objects && m_display)
        wl_display_flush(m_display);
    m_display = nullptr;
}

bool RunePointerLock::set_locked(bool locked, bool unadjusted, wl_display* display, wl_surface* surface, wl_pointer* pointer)
{
    ++m_generation;
    release();
    if (!locked)
        return true;

    if (!display || !surface || !pointer)
        return false;

    auto const* globals = ensure_pointer_lock_globals(display);
    if (!globals || !globals->constraints || !globals->relative_manager)
        return false;

    m_lock = zwp_pointer_constraints_v1_lock_pointer(globals->constraints, surface, pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    m_relative = zwp_relative_pointer_manager_v1_get_relative_pointer(globals->relative_manager, pointer);
    if (!m_lock || !m_relative) {
        release();
        return false;
    }

    m_display = display;
    m_unadjusted = unadjusted;
    m_active = false;
    m_acquiring = false;

    static constexpr zwp_locked_pointer_v1_listener lock_events {
        .locked = [](void* data, zwp_locked_pointer_v1*) {
            static_cast<RunePointerLock*>(data)->m_active = true;
        },
        .unlocked = [](void* data, zwp_locked_pointer_v1*) {
            auto& self = *static_cast<RunePointerLock*>(data);
            self.m_active = false;
            auto generation = self.m_generation;
            // The listener is executing on the lock object. Dispose of it after dispatch returns.
            Core::EventLoop::current().deferred_invoke([weak = self.make_weak_ptr(), generation] {
                if (!weak || weak->m_generation != generation || weak->m_active)
                    return;
                weak->release();
                if (weak->on_lost)
                    weak->on_lost();
            });
        },
    };

    static constexpr zwp_relative_pointer_v1_listener motion_events {
        .relative_motion = [](void* data, zwp_relative_pointer_v1*, uint32_t, uint32_t, wl_fixed_t x, wl_fixed_t y, wl_fixed_t raw_x, wl_fixed_t raw_y) {
            auto& self = *static_cast<RunePointerLock*>(data);
            if (!self.m_active || !self.on_motion)
                return;
            auto dx = static_cast<float>(wl_fixed_to_double(self.m_unadjusted ? raw_x : x));
            auto dy = static_cast<float>(wl_fixed_to_double(self.m_unadjusted ? raw_y : y));
            self.on_motion(dx, dy);
        },
    };

    zwp_locked_pointer_v1_add_listener(m_lock, &lock_events, this);
    zwp_relative_pointer_v1_add_listener(m_relative, &motion_events, this);
    wl_display_flush(m_display);
    return true;
}

}
