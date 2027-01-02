#pragma once

#include <AK/Array.h>
#include <AK/Atomic.h>
#include <AK/OwnPtr.h>
#include <AK/kmalloc.h>
#include <LibCore/Timer.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

namespace Ladybird::RuneLatency {

inline bool enabled()
{
    static bool const is_enabled = [] {
        auto const* value = getenv("DERPBIRD_INPUT_TRACE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return is_enabled;
}

// All windows share the UI thread. Keep their history together, using the
// same monotonic clock as the compositor. Never store input values or URLs.
inline u64 now()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<u64>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

struct Event {
    u64 window;
    u64 view;
    char const* stage;
    u64 start;
    u64 end;
    u64 input_id;
};

struct History {
    AK_ALLOC_WITH_KMALLOC;
    Array<Event, 16384> events {};
    size_t next { 0 };
    u64 trigger { 0 };
    unsigned slot { 0 };
    bool interactive { false };
};

inline OwnPtr<History> history_storage;
inline RefPtr<Core::Timer> capture_timer;
inline Event awaiting_frame {};
inline bool writer_thread_active { false };
inline pthread_t writer_thread {};
inline Atomic<bool> writer_thread_done { true };

inline History& history()
{
    if (!history_storage)
        history_storage = make<History>();
    return *history_storage;
}

inline void shutdown()
{
    if (capture_timer) {
        capture_timer->stop();
        capture_timer = nullptr;
    }
    if (writer_thread_active) {
        pthread_join(writer_thread, nullptr);
        writer_thread_active = false;
    }
    history_storage.clear();
}

inline void write_trace(History const& snapshot)
{
    auto* dir = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    char temp[PATH_MAX];
    if (!dir || !*dir || snprintf(path, sizeof(path), "%s/derpbird-lag-%u.jsonl", dir, snapshot.slot) >= PATH_MAX
        || snprintf(temp, sizeof(temp), "%s.XXXXXX", path) >= PATH_MAX)
        return;
    int fd = mkstemp(temp);
    if (fd < 0)
        return;
    auto* file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(temp);
        return;
    }
    fprintf(file, "{\"pid\":%d,\"trigger_ns\":%" PRIu64 ",\"clock\":\"monotonic\"}\n", getpid(), snapshot.trigger);
    for (size_t i = 0; i < snapshot.events.size(); ++i) {
        auto const& e = snapshot.events[(snapshot.next + i) % snapshot.events.size()];
        if (!e.stage || e.end + 5'000'000'000 < snapshot.trigger)
            continue;
        fprintf(file, "{\"window\":%" PRIu64 ",\"view\":%" PRIu64 ",\"stage\":\"%s\",\"start_ns\":%" PRIu64 ",\"duration_us\":%" PRIu64 ",\"input_id\":%" PRIu64 "}\n",
            e.window, e.view, e.stage, e.start, (e.end - e.start) / 1000, e.input_id);
    }
    bool ok = !ferror(file);
    if (fclose(file) != 0 || !ok || rename(temp, path) != 0)
        unlink(temp);
}

inline void record(u64 window, u64 view, char const* stage, u64 start, u64 end, u64 input_id = 0)
{
    if (!enabled() || !start || end < start)
        return;
    auto& h = history();
    h.events[h.next++ % h.events.size()] = { window, view, stage, start, end, input_id };
    // Keep cold-start work as context without consuming the first capture.
    if (!h.interactive || !view || end - start < 50'000'000 || (h.trigger && end < h.trigger + 5'000'000'000))
        return;
    h.trigger = end;
    // Include enclosing scopes and the next page frame if one arrives.
    // Only arm this timer on a capture. File I/O stays off the UI thread.
    capture_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(250), [] {
        awaiting_frame = {};
        if (!history_storage)
            return;
        if (writer_thread_active) {
            if (!writer_thread_done.load(AK::memory_order_acquire))
                return;
            pthread_join(writer_thread, nullptr);
            writer_thread_active = false;
        }
        auto& h = *history_storage;
        auto* snapshot = new History(h);
        h.slot = (h.slot + 1) % 8;
        writer_thread_done.store(false, AK::memory_order_release);
        auto writer = [](void* data) -> void* {
            auto* copy = static_cast<History*>(data);
            write_trace(*copy);
            delete copy;
            writer_thread_done.store(true, AK::memory_order_release);
            return nullptr;
        };
        if (pthread_create(&writer_thread, nullptr, writer, snapshot) == 0) {
            writer_thread_active = true;
        } else {
            writer_thread_done.store(true, AK::memory_order_release);
            delete snapshot;
        }
    });
    capture_timer->start();
}

struct Scope {
    u64 window;
    u64 view;
    char const* stage;
    u64 start { enabled() ? now() : 0 };
    ~Scope()
    {
        if (start)
            record(window, view, stage, start, now());
    }
};

struct InputScope : Scope {
    InputScope(u64 window_id, u64 view_id, char const* kind)
        : Scope { window_id, view_id, kind }
    {
        if (enabled())
            history().interactive = true;
    }
};

// The Hub can coalesce mouse moves and only returns unhandled keys.
// Match by ID, never by queue position, and bound unanswered requests.
struct Pending {
    u64 id;
    u64 window;
    u64 view;
    u64 start;
};
inline Array<Pending, 4096> pending {};

inline void sent(u64 id, u64 window, u64 view)
{
    if (!enabled())
        return;
    auto start = now();
    pending[id % pending.size()] = { id, window, view, start };
    record(window, view, "engine_send", start, start, id);
}

inline void reply(u64 id, u64 view, char const* stage, Web::MouseInputTiming const* timing = nullptr)
{
    if (!enabled())
        return;
    auto& p = pending[id % pending.size()];
    if (!id || id != p.id || view != p.view)
        return;
    auto end = now();
    record(p.window, view, stage, p.start, end, id);
    if (timing && end - p.start >= 50'000'000) {
        if (history().trigger == end)
            awaiting_frame = { p.window, view, "next_page_frame", end, 0, id };
        // Frame forwarding and compositor routing can skip stages. Accept
        // only ordered samples from the same monotonic time interval.
        auto const& t = *timing;
        auto const& r = t.renderer;
        if (p.start <= t.hub_received_ns && t.hub_received_ns <= t.hub_dispatched_ns
            && t.hub_dispatched_ns <= t.hub_finished_ns && t.hub_finished_ns <= end) {
            record(p.window, view, "ui_to_hub", p.start, t.hub_received_ns, id);
            record(p.window, view, "hub_queue", t.hub_received_ns, t.hub_dispatched_ns, id);
            if (t.hub_dispatched_ns <= r.received_ns && r.received_ns <= r.started_ns
                && r.started_ns <= r.finished_ns && r.finished_ns <= t.hub_finished_ns) {
                record(p.window, view, "hub_to_renderer", t.hub_dispatched_ns, r.received_ns, id);
                record(p.window, view, "renderer_queue", r.received_ns, r.started_ns, id);
                record(p.window, view, "renderer_handle", r.started_ns, r.finished_ns, id);
                record(p.window, view, "renderer_to_hub", r.finished_ns, t.hub_finished_ns, id);
            }
            record(p.window, view, "hub_to_ui", t.hub_finished_ns, end, id);
        }
    }
    p = {};
}

inline void page_frame(u64 view)
{
    if (!enabled())
        return;
    if (awaiting_frame.input_id && awaiting_frame.view == view) {
        auto frame = exchange(awaiting_frame, {});
        record(frame.window, view, frame.stage, frame.start, now(), frame.input_id);
    }
}

}
