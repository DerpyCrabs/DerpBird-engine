/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/Types.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>

struct wl_display;
struct wl_pointer;
struct wl_surface;
struct zwp_locked_pointer_v1;
struct zwp_relative_pointer_v1;

namespace Ladybird {

class RunePointerLock : public Weakable<RunePointerLock> {
    AK_MAKE_NONCOPYABLE(RunePointerLock);
    AK_MAKE_NONMOVABLE(RunePointerLock);

public:
    AK_ALLOC_WITH_KMALLOC;

    RunePointerLock() = default;
    ~RunePointerLock();

    bool set_locked(bool locked, bool unadjusted, wl_display*, wl_surface*, wl_pointer*);
    bool active() const { return m_active; }

    Function<void(float dx, float dy)> on_motion;
    Function<void()> on_lost;

private:
    void release();

    wl_display* m_display { nullptr };
    zwp_locked_pointer_v1* m_lock { nullptr };
    zwp_relative_pointer_v1* m_relative { nullptr };
    bool m_active { false };
    bool m_acquiring { false };
    bool m_unadjusted { false };
    u64 m_generation { 0 };
};

}
