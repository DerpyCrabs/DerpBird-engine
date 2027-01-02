#pragma once

#pragma push_macro("signals")
#undef signals
#include <gio/gio.h>
#pragma pop_macro("signals")
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/NumericLimits.h>
#include <AK/RefPtr.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#if defined(AK_OS_LINUX)
#    include <pthread.h>
#endif

namespace Ladybird {

// UI-owned service; all secret-service calls run serially on one worker. Cancel
// settles the caller immediately but retains admission credit until the worker
// releases its request/result. A slow provider cannot grow an unbounded queue.
template<typename Request, typename Value>
class DerpBirdTaskService {
    AK_MAKE_NONCOPYABLE(DerpBirdTaskService);
    AK_MAKE_NONMOVABLE(DerpBirdTaskService);

public:
    using Result = ErrorOr<Value>;
    using Completion = Function<void(Result)>;
    using Backend = Function<Result(Request const&, GCancellable*)>;
    using Admission = Function<ErrorOr<size_t>(Request const&)>;
    static constexpr size_t max_pending = 32;
    static constexpr size_t max_bytes = 1024 * 1024;

    bool is_owner_thread() const { return std::this_thread::get_id() == m_owner_thread; }

    explicit DerpBirdTaskService(Backend backend, Admission admission, Function<void()> cleanup = {}, size_t budget = max_bytes, int timeout_ms = 30000)
        : m_owner_thread(std::this_thread::get_id())
        , m_owner_loop(Core::EventLoop::current_weak())
        , m_backend(move(backend))
        , m_admission(move(admission))
        , m_cleanup(move(cleanup))
        , m_budget(budget)
        , m_timeout_ms(timeout_ms)
    {
        VERIFY(m_backend && m_admission && budget && timeout_ms > 0 && timeout_ms <= 300000);
        m_thread = std::thread(&DerpBirdTaskService::worker_main, this);
    }
    virtual ~DerpBirdTaskService()
    {
        VERIFY(is_owner_thread());
        *m_alive = false;
        m_discard_replies->store(true, std::memory_order_release);
        for (auto& entry : m_pending) {
            if (entry.value->timer)
                entry.value->timer->stop();
            g_cancellable_cancel(entry.value->cancel->raw);
        }
        stop_worker();
        if (m_thread.joinable())
            m_thread.join();
        // Dropped replies and alive flag prevent queued result delivery after
        // destruction. No completion runs from a destructor, and secrets remain
        // in native owning values.
        m_pending.clear();
    }
    ErrorOr<u64> submit(Request request, Completion completion)
    {
        VERIFY(is_owner_thread());
        if (m_closing || !completion)
            return Error::from_string_literal("Credential service is closed or invalid");
        auto bytes = TRY(m_admission(request));
        if (m_pending.size() >= max_pending || bytes > m_budget - m_bytes || m_next_id == NumericLimits<u64>::max())
            return Error::from_string_literal("Credential service queue is full");
        auto id = m_next_id++;
        auto task = std::make_shared<Task>();
        task->completion = move(completion);
        task->bytes = bytes;
        task->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(m_timeout_ms), [this, alive = m_alive, id] {
            if (!*alive)
                return;
            cancel(id);
        });
        m_pending.set(id, task);
        m_bytes += bytes;
        task->timer->start();
        post_to_worker([this, owner_loop = m_owner_loop, alive = m_alive, discard_replies = m_discard_replies, id, cancel = task->cancel, request = move(request)]() mutable {
            auto result = g_cancellable_is_cancelled(cancel->raw)
                ? Result { Error::from_string_literal("Credential operation cancelled") }
                : m_backend(request, cancel->raw);
            if (g_cancellable_is_cancelled(cancel->raw))
                result = Error::from_string_literal("Credential operation cancelled");
            if (discard_replies->load(std::memory_order_acquire))
                return;
            owner_loop->deferred_invoke([this, alive = move(alive), id, result = move(result)]() mutable {
                if (!*alive)
                    return;
                finish(id, move(result));
            });
        });
        return id;
    }
    bool cancel(u64 id)
    {
        VERIFY(is_owner_thread());
        auto found = m_pending.find(id);
        if (found == m_pending.end() || !found->value->completion)
            return false;
        auto task = found->value;
        auto timer = task->timer;
        if (timer)
            timer->stop();
        g_cancellable_cancel(task->cancel->raw);
        auto completion = move(task->completion);
        completion(Error::from_string_literal("Credential operation cancelled or timed out"));
        return true;
    }
    ErrorOr<void> close(Function<void()> completion)
    {
        VERIFY(is_owner_thread());
        if (m_closing)
            return Error::from_string_literal("Credential service already closing");
        m_closing = true;
        m_closed_callback = move(completion);
        // Queue the stop before calling reentrant completions: they may destroy us.
        stop_worker();
        Vector<u64> ids;
        for (auto const& entry : m_pending)
            ids.append(entry.key);
        auto alive = m_alive;
        for (auto id : ids) {
            cancel(id);
            if (!*alive)
                break;
        }
        return {};
    }
    size_t pending() const { return m_pending.size(); }
    size_t bytes() const { return m_bytes; }

private:
    struct CancelHandle {
        GCancellable* raw { g_cancellable_new() };
        ~CancelHandle() { g_object_unref(raw); }
    };
    struct Task {
        std::shared_ptr<CancelHandle> cancel { std::make_shared<CancelHandle>() };
        RefPtr<Core::Timer> timer;
        Completion completion;
        size_t bytes { 0 };
    };
    void worker_main()
    {
#if defined(AK_OS_LINUX)
        pthread_setname_np(pthread_self(), "DerpBirdSecrets");
#endif
        for (;;) {
            Function<void()> task;
            {
                std::unique_lock lock(m_worker_mutex);
                m_worker_cv.wait(lock, [this] { return !m_worker_tasks.empty() || m_worker_stop; });
                if (m_worker_tasks.empty()) {
                    if (m_worker_stop)
                        break;
                    continue;
                }
                task = move(m_worker_tasks.front());
                m_worker_tasks.pop_front();
            }
            task();
        }
    }
    void post_to_worker(Function<void()> task)
    {
        {
            std::lock_guard lock(m_worker_mutex);
            VERIFY(!m_worker_stop); // The owned worker lives until close() or the destructor stops it.
            m_worker_tasks.push_back(move(task));
        }
        m_worker_cv.notify_one();
    }
    void finish(u64 id, Result result)
    {
        auto task = m_pending.take(id);
        if (!task.has_value())
            return;
        m_bytes -= (*task)->bytes;
        auto timer = (*task)->timer;
        if (timer)
            timer->stop();
        auto completion = move((*task)->completion);
        if (completion)
            completion(move(result));
    }
    void stop_worker()
    {
        if (m_worker_stopping)
            return;
        m_worker_stopping = true;
        {
            std::lock_guard lock(m_worker_mutex);
            m_worker_tasks.push_back([this, owner_loop = m_owner_loop, alive = m_alive, discard_replies = m_discard_replies]() mutable {
                if (m_cleanup)
                    m_cleanup();
                if (discard_replies->load(std::memory_order_acquire))
                    return;
                owner_loop->deferred_invoke([this, alive = move(alive)]() mutable {
                    if (!*alive)
                        return;
                    VERIFY(m_pending.is_empty());
                    auto completion = move(m_closed_callback);
                    if (completion)
                        completion();
                });
            });
            m_worker_stop = true;
        }
        m_worker_cv.notify_one();
    }
    std::thread::id m_owner_thread;
    NonnullRefPtr<Core::WeakEventLoopReference> m_owner_loop;
    std::shared_ptr<bool> m_alive { std::make_shared<bool>(true) };
    std::shared_ptr<std::atomic<bool>> m_discard_replies { std::make_shared<std::atomic<bool>>(false) };
    Backend m_backend;
    Admission m_admission;
    Function<void()> m_cleanup;
    size_t m_budget;
    int m_timeout_ms;
    HashMap<u64, std::shared_ptr<Task>> m_pending;
    u64 m_next_id { 1 };
    size_t m_bytes { 0 };
    bool m_closing { false };
    bool m_worker_stopping { false };
    Function<void()> m_closed_callback;
    std::mutex m_worker_mutex;
    std::condition_variable m_worker_cv;
    std::deque<Function<void()>> m_worker_tasks;
    bool m_worker_stop { false };
    std::thread m_thread;
};

}
