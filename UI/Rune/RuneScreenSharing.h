#pragma once

#include <AK/Function.h>
#include <AK/RefPtr.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Notifier.h>
#include <LibCore/Process.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibIPC/File.h>
#include <LibWebCommon/WebView/Utilities.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>

namespace Ladybird {

// The portal helper owns the user's selection. Closing its control pipe stops
// capture, even when the browser exits or the initiating tab is destroyed.
class RuneScreenSharing : public Weakable<RuneScreenSharing> {
public:
    Function<void(u64)> on_change;

    ~RuneScreenSharing()
    {
        for (auto& stream : m_streams) {
            if (stream.stop_timer)
                stream.stop_timer->stop();
            stream.notifier->set_enabled(false);
            stream.control.close();
        }
        m_streams.clear();
        if (m_signal)
            Core::EventLoop::unregister_signal(m_signal);
    }

    ErrorOr<void> start(u64 view, IPC::File channel)
    {
        if (!m_signal)
            m_signal = Core::EventLoop::register_signal(SIGCHLD, [this](int) { reap(); });
        auto paths = TRY(WebView::get_paths_for_helper_process("DisplayCapture"sv));
        auto control = TRY(Core::System::pipe2(O_CLOEXEC));
        auto status = TRY(Core::System::pipe2(O_CLOEXEC | O_NONBLOCK));
        Core::ProcessSpawnOptions options {
            .name = "DisplayCapture"sv,
            .executable = paths.first(),
            .standard_input = Core::StandardStream::handle(control[0]),
            .standard_output = Core::StandardStream::handle(status[1]),
        };
        options.file_actions.append(Core::FileAction::DupFd { .write_fd = channel.fd(), .fd = 3 });
        auto process = TRY(Core::Process::spawn(options));
        auto notifier = Core::Notifier::construct(status[0].fd(), Core::Notifier::Type::Read);
        notifier->on_activation = [this, pid = process.pid()] {
            for (auto& stream : m_streams) {
                if (stream.pid != pid)
                    continue;
                auto n = ::read(stream.status.fd(), stream.reply + stream.used, sizeof(stream.reply) - stream.used);
                if (n < 0 && (errno == EAGAIN || errno == EINTR))
                    return;
                if (n > 0) {
                    stream.used += n;
                    if (stream.used < sizeof(stream.reply))
                        return;
                }
                stream.notifier->set_enabled(false);
                if (!stream.stopping && stream.used == 5 && !memcmp(stream.reply, "ready", 5) && on_change)
                    on_change(stream.view);
                return;
            }
        };
        m_streams.append(Stream { view, process.pid(), move(control[1]), move(status[0]), move(notifier) });
        return {};
    }

    bool active(u64 view) const
    {
        return m_streams.contains([&](auto const& stream) {
            return !stream.stopping && stream.view == view && stream.used == 5 && !memcmp(stream.reply, "ready", 5);
        });
    }

    void stop(u64 view)
    {
        for (auto& stream : m_streams) {
            if (stream.view != view || stream.stopping)
                continue;
            stream.stopping = true;
            stream.notifier->set_enabled(false);
            stream.control.close();
            if (!stream.stop_timer) {
                auto pid = stream.pid;
                stream.stop_timer = Core::Timer::create_single_shot(AK::Duration::from_seconds(2), [weak = make_weak_ptr(), pid] {
                    if (!weak)
                        return;
                    for (auto const& s : weak->m_streams) {
                        if (s.pid == pid && s.pid > 0) {
                            (void)::kill(s.pid, SIGTERM);
                            break;
                        }
                    }
                });
                stream.stop_timer->start();
            }
        }
    }

private:
    struct Stream {
        u64 view;
        pid_t pid;
        Core::Handle control;
        Core::Handle status;
        NonnullRefPtr<Core::Notifier> notifier;
        RefPtr<Core::Timer> stop_timer {};
        char reply[5] {};
        size_t used { 0 };
        bool stopping { false };
    };

    void reap()
    {
        for (size_t i = m_streams.size(); i-- > 0;) {
            auto pid = m_streams[i].pid;
            int status;
            pid_t result;
            do {
                result = ::waitpid(pid, &status, WNOHANG);
            } while (result < 0 && errno == EINTR);
            if (result == pid || (result < 0 && errno == ECHILD)) {
                auto stream = m_streams.take(i);
                if (stream.stop_timer)
                    stream.stop_timer->stop();
                if (on_change)
                    on_change(stream.view);
            }
        }
    }

    int m_signal { 0 };
    Vector<Stream> m_streams;
};

}
