/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/Time.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Notifier.h>
#include <LibCore/Timer.h>
#include <glib.h>

namespace Ladybird {

// Bridges a GLib GMainContext (private or default) onto LibCore's event loop
// using Core::Notifier and Core::Timer, safely handling self-destruction
// during g_main_context_dispatch / g_main_context_iteration.
class RuneGlibBridge final : public Weakable<RuneGlibBridge> {
    AK_MAKE_NONCOPYABLE(RuneGlibBridge);
    AK_MAKE_NONMOVABLE(RuneGlibBridge);

public:
    AK_ALLOC_WITH_KMALLOC;

    enum class Mode : u8 {
        Private,
        Default,
    };

    class ThreadDefaultGuard {
        AK_MAKE_NONCOPYABLE(ThreadDefaultGuard);
        AK_MAKE_NONMOVABLE(ThreadDefaultGuard);

    public:
        explicit ThreadDefaultGuard(GMainContext* context)
            : m_context(context ? g_main_context_ref(context) : nullptr)
        {
            if (m_context)
                g_main_context_push_thread_default(m_context);
        }

        ~ThreadDefaultGuard()
        {
            if (m_context) {
                g_main_context_pop_thread_default(m_context);
                g_main_context_unref(m_context);
            }
        }

    private:
        GMainContext* m_context { nullptr };
    };

    explicit RuneGlibBridge(Mode mode = Mode::Private, Function<bool()> should_arm = {})
        : m_mode(mode)
        , m_should_arm(move(should_arm))
    {
        m_timer->set_single_shot(true);
        m_timer->on_timeout = [weak = make_weak_ptr()] {
            if (auto* self = weak.ptr())
                self->schedule_pump();
        };
    }

    ~RuneGlibBridge()
    {
        m_should_arm = nullptr;
        disarm();
        if (m_context) {
            g_main_context_unref(m_context);
            m_context = nullptr;
        }
    }

    GMainContext* context() const { return m_context; }

    bool ensure_context()
    {
        if (!m_context) {
            m_context = (m_mode == Mode::Default)
                ? g_main_context_ref(g_main_context_default())
                : g_main_context_new();
        }
        return m_context != nullptr;
    }

    void schedule_pump()
    {
        if (m_pump_scheduled || !m_context)
            return;
        m_pump_scheduled = true;
        Core::EventLoop::current().deferred_invoke([weak = make_weak_ptr()] {
            if (auto* self = weak.ptr()) {
                self->m_pump_scheduled = false;
                self->pump();
            }
        });
    }

    void disarm()
    {
        m_notifiers.clear();
        m_timer->stop();

        if (!m_context || !m_prepared)
            return;

        for (auto& poll_fd : m_poll_fds)
            poll_fd.revents = 0;

        g_main_context_check(m_context, m_max_priority, m_poll_fds.data(), static_cast<gint>(m_poll_fds.size()));
        m_prepared = false;
        g_main_context_release(m_context);
    }

    void arm()
    {
        if (m_pumping || !m_context || m_prepared)
            return;
        if (m_should_arm && !m_should_arm())
            return;

        if (!g_main_context_acquire(m_context)) {
            m_timer->restart(AK::Duration::from_milliseconds(10));
            return;
        }

        gint max_priority = 0;
        gboolean ready_now = g_main_context_prepare(m_context, &max_priority);
        m_max_priority = max_priority;

        gint timeout_ms = -1;
        if (m_poll_fds.is_empty())
            m_poll_fds.resize(8);

        for (;;) {
            gint needed = g_main_context_query(
                m_context,
                max_priority,
                &timeout_ms,
                m_poll_fds.data(),
                static_cast<gint>(m_poll_fds.size()));
            if (needed <= static_cast<gint>(m_poll_fds.size())) {
                m_poll_fds.resize(static_cast<size_t>(needed));
                break;
            }
            m_poll_fds.resize(static_cast<size_t>(needed));
        }

        m_prepared = true;

        if (ready_now || timeout_ms == 0) {
            schedule_pump();
            return;
        }

        for (auto const& poll_fd : m_poll_fds) {
            auto type = notification_type_from_glib_events(poll_fd.events);
            if (poll_fd.fd < 0 || type == Core::NotificationType::None)
                continue;
            auto notifier = Core::Notifier::construct(poll_fd.fd, type);
            notifier->on_activation = [weak = make_weak_ptr(), raw = notifier.ptr()] {
                raw->set_enabled(false);
                if (auto* self = weak.ptr())
                    self->schedule_pump();
            };
            m_notifiers.append(move(notifier));
        }

        if (timeout_ms > 0)
            m_timer->restart(AK::Duration::from_milliseconds(timeout_ms));
    }

    void pump()
    {
        if (m_pumping || !m_context)
            return;

        auto weak = make_weak_ptr();
        GMainContext* ctx = g_main_context_ref(m_context);
        ScopeGuard unref_ctx = [ctx] { g_main_context_unref(ctx); };

        m_pumping = true;
        ScopeGuard finish_pump = [weak] {
            if (auto* self = weak.ptr()) {
                self->m_pumping = false;
                self->arm();
            }
        };

        bool const push_default = (m_mode == Mode::Private);
        if (push_default)
            g_main_context_push_thread_default(ctx);
        ScopeGuard pop_ctx = [ctx, push_default] {
            if (push_default)
                g_main_context_pop_thread_default(ctx);
        };

        m_notifiers.clear();
        m_timer->stop();

        if (m_prepared) {
            for (auto& poll_fd : m_poll_fds)
                poll_fd.revents = 0;

            if (!m_poll_fds.is_empty())
                g_poll(m_poll_fds.data(), static_cast<guint>(m_poll_fds.size()), 0);

            gboolean ready = g_main_context_check(
                ctx,
                m_max_priority,
                m_poll_fds.data(),
                static_cast<gint>(m_poll_fds.size()));
            m_prepared = false;

            ScopeGuard release_ctx = [ctx] { g_main_context_release(ctx); };
            if (ready)
                g_main_context_dispatch(ctx);
        }

        for (int i = 0; i < 16 && weak && g_main_context_iteration(ctx, FALSE); ++i) { }
    }

private:
    static Core::NotificationType notification_type_from_glib_events(gushort events)
    {
        auto type = Core::NotificationType::None;
        if (events & (G_IO_IN | G_IO_HUP | G_IO_ERR))
            type |= Core::NotificationType::Read;
        if (events & G_IO_OUT)
            type |= Core::NotificationType::Write;
        if (events & G_IO_HUP)
            type |= Core::NotificationType::HangUp;
        if (events & G_IO_ERR)
            type |= Core::NotificationType::Error;
        return type;
    }

    Mode m_mode { Mode::Private };
    Function<bool()> m_should_arm;
    GMainContext* m_context { nullptr };
    bool m_prepared { false };
    gint m_max_priority { 0 };
    Vector<GPollFD> m_poll_fds;
    Vector<NonnullRefPtr<Core::Notifier>> m_notifiers;
    NonnullRefPtr<Core::Timer> m_timer { Core::Timer::create() };
    bool m_pump_scheduled { false };
    bool m_pumping { false };
};

} // namespace Ladybird
