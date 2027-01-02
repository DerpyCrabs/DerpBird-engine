/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Array.h>
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/LocalServer.h>
#include <LibCore/Notifier.h>
#include <LibCore/Socket.h>
#include <LibCore/SocketAddress.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Ladybird {

// Private, owner-only local IPC for RuneBrowser. BiDi owns page semantics;
// this transport only correlates requests, routes window operations, and forwards
// Hub automation events over NDJSON matching NativeConnection.
class RuneAutomation final : public Weakable<RuneAutomation> {
    AK_MAKE_NONCOPYABLE(RuneAutomation);
    AK_MAKE_NONMOVABLE(RuneAutomation);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr size_t max_clients = 16;
    static constexpr size_t max_pending = 256;
    static constexpr size_t max_packet = 16 * 1024 * 1024;
    static constexpr size_t max_write_buffer = max_packet * 4;
    static constexpr AK::Duration request_timeout = AK::Duration::from_seconds(60);

    using Completion = Function<void(ErrorOr<JsonValue>)>;
    using WindowRequest = Function<void(JsonValue const&, Completion)>;

    struct Backend {
        // The socket stays discoverable independently of the Hub subscription.
        Function<void(Completion)> enable;
        // Best-effort Hub disable hook (e.g. "automation.disable").
        Function<void()> disable;
        // Async Hub BiDi command hook (e.g. "automation.command" with { method, params }).
        Function<void(String const& method, JsonObject const& params, Completion)> command;
    };

    struct Window {
        AK_ALLOC_WITH_KMALLOC;

        // Optional liveness predicate; when unset, the window is live until remove_window().
        Function<bool()> alive;
        Function<JsonValue()> state;
        WindowRequest request;
        Function<void()> changed;

        bool is_alive() const { return !alive || alive(); }
    };

    static RuneAutomation& the()
    {
        if (s_instance)
            return *s_instance;
        static RuneAutomation instance;
        return instance;
    }

    static RuneAutomation* the_if_exists() { return s_instance; }

    explicit RuneAutomation(Backend backend = {})
        : m_backend(move(backend))
    {
        VERIFY(!s_instance);
        s_instance = this;
    }

    ~RuneAutomation()
    {
        shutdown_transport(false);
        if (s_instance == this)
            s_instance = nullptr;
    }

    void set_backend(Backend backend) { m_backend = move(backend); }

    void add_window(String id, Window window)
    {
        m_windows.set(move(id), make<Window>(move(window)));
    }

    void remove_window(StringView id)
    {
        m_windows.remove(id);
    }

    bool has_window(StringView id) const { return m_windows.contains(id); }
    size_t window_count() const { return m_windows.size(); }

    bool enabled() const { return m_server != nullptr; }
    String const& endpoint() const { return m_endpoint; }
    size_t client_count() const { return m_clients.size(); }

    ErrorOr<void> enable()
    {
        if (enabled())
            return {};

        ByteString path;
        if (auto env = Core::Environment::get("DERPBIRD_AUTOMATION_SOCKET"sv); env.has_value() && !env->is_empty()) {
            path = *env;
        } else {
            auto runtime_dir = TRY(Core::StandardPaths::runtime_directory());
            path = ByteString::formatted("{}/derpbird-automation-{}.sock", runtime_dir, Core::System::getpid());
        }

        auto endpoint_string = TRY(String::from_byte_string(path));

        auto parent_dir = LexicalPath { path }.parent();
        if (!parent_dir.string().is_empty())
            TRY(Core::Directory::create(parent_dir, Core::Directory::CreateDirectories::Yes, 0700));

        auto socket_address = Core::SocketAddress::local(path);
        auto un = socket_address.to_sockaddr_un();
        if (!un.has_value())
            return Error::from_string_literal("Automation socket path is too long");

        int raw_fd = ::socket(AF_LOCAL, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (raw_fd < 0)
            return Error::from_syscall("socket"sv, errno);
        auto socket_handle = Core::SocketHandle::adopt(raw_fd);

        if (::bind(socket_handle.fd(), reinterpret_cast<sockaddr const*>(&*un), sizeof(*un)) < 0)
            return Error::from_syscall("bind"sv, errno);

        struct stat st {};
        if (::lstat(path.characters(), &st) < 0 || !S_ISSOCK(st.st_mode)) {
            int saved_errno = errno ? errno : EINVAL;
            (void)::unlink(path.characters());
            return Error::from_syscall("lstat"sv, saved_errno);
        }

        if (::chmod(path.characters(), 0600) < 0) {
            int saved_errno = errno;
            (void)::unlink(path.characters());
            return Error::from_syscall("chmod"sv, saved_errno);
        }

        if (::listen(socket_handle.fd(), static_cast<int>(max_clients)) < 0) {
            int saved_errno = errno;
            (void)::unlink(path.characters());
            return Error::from_syscall("listen"sv, saved_errno);
        }

        RefPtr<Core::LocalServer> server = Core::LocalServer::construct();
        if (auto taken = server->take_over_socket(move(socket_handle)); taken.is_error()) {
            server.clear();
            (void)::unlink(path.characters());
            return taken.release_error();
        }

        server->on_accept = [this](NonnullOwnPtr<Core::LocalSocket> client_socket) {
            accept_client(move(client_socket));
        };

        m_endpoint = move(endpoint_string);
        m_endpoint_path = move(path);
        m_server = move(server);
        notify_windows();
        return {};
    }

    void publish_event(JsonValue packet)
    {
        if (m_clients.is_empty())
            return;
        auto serialized = packet.serialized();
        auto client_ids = m_clients.keys();
        for (auto client_id : client_ids)
            send(client_id, serialized.bytes());
    }

    void disable()
    {
        shutdown_transport(true);
        detach_backend();
        notify_windows();
    }

private:
    enum class BackendState { Idle, Attaching, Active };

    void detach_backend()
    {
        if (exchange(m_backend_state, BackendState::Idle) == BackendState::Idle)
            return;
        ++m_generation;
        if (m_backend.disable)
            m_backend.disable();
    }

    struct Client {
        AK_ALLOC_WITH_KMALLOC;

        NonnullOwnPtr<Core::LocalSocket> socket;
        RefPtr<Core::Notifier> write_notifier;
        ByteBuffer read_buffer;
        size_t read_offset { 0 };
        ByteBuffer write_buffer;
        size_t write_offset { 0 };
    };

    struct Pending {
        u64 client_id { 0 };
        u64 request_id { 0 };
        NonnullRefPtr<Core::Timer> timer;
    };

    void shutdown_transport(bool defer_client_destruction)
    {
        if (m_server) {
            m_server->on_accept = nullptr;
            m_server->on_accept_error = nullptr;
            m_server.clear();
        }

        if (!m_endpoint_path.is_empty()) {
            (void)::unlink(m_endpoint_path.characters());
            m_endpoint_path = {};
        }
        m_endpoint = {};

        for (auto& [_, pending] : m_pending)
            pending.timer->stop();
        m_pending.clear();

        if (!m_clients.is_empty()) {
            Vector<OwnPtr<Client>> dead_clients;
            dead_clients.ensure_capacity(m_clients.size());
            for (auto& [_, client] : m_clients) {
                close_client_handles(*client);
                dead_clients.append(move(client));
            }
            m_clients.clear();
            if (defer_client_destruction && Core::EventLoop::is_running())
                Core::deferred_invoke([clients = move(dead_clients)] {});
        }
    }

    static void close_client_handles(Client& client)
    {
        if (client.write_notifier) {
            client.write_notifier->on_activation = nullptr;
            client.write_notifier->close();
        }
        client.socket->on_ready_to_read = nullptr;
        client.socket->set_notifications_enabled(false);
        client.socket->close();
    }

    void accept_client(NonnullOwnPtr<Core::LocalSocket> socket)
    {
#ifdef SO_PEERCRED
        struct ucred cred {};
        socklen_t cred_len = sizeof(cred);
        if (::getsockopt(socket->handle().fd(), SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0
            || cred_len != sizeof(cred)
            || cred.uid != ::geteuid()) {
            socket->close();
            return;
        }
#endif
        if (m_clients.size() >= max_clients) {
            socket->close();
            return;
        }

        // A client may write its first command as soon as connect() returns.
        // Leave those bytes queued until Hub has installed the event handlers.
        if (m_backend.enable && m_backend_state != BackendState::Active)
            socket->set_notifications_enabled(false);
        auto client_id = ++m_next_client_id;
        auto write_notifier = Core::Notifier::construct(socket->handle(), Core::Notifier::Type::Write);
        write_notifier->set_enabled(false);
        write_notifier->on_activation = [this, client_id] {
            flush_writes(client_id);
        };
        socket->on_ready_to_read = [this, client_id] {
            on_client_readable(client_id);
        };

        auto client = make<Client>(Client {
            .socket = move(socket),
            .write_notifier = move(write_notifier),
            .read_buffer = {},
            .read_offset = 0,
            .write_buffer = {},
            .write_offset = 0,
        });
        m_clients.set(client_id, move(client));
        if (m_backend.enable && m_backend_state == BackendState::Idle) {
            m_backend_state = BackendState::Attaching;
            m_backend.enable([weak = make_weak_ptr(), generation = m_generation](ErrorOr<JsonValue> result) {
                if (!weak || generation != weak->m_generation)
                    return;
                if (result.is_error()) {
                    warnln("Cannot attach automation: {}", result.error());
                    weak->m_backend_state = BackendState::Idle;
                    for (auto id : weak->m_clients.keys())
                        weak->disconnect_client(id);
                    return;
                }
                weak->m_backend_state = BackendState::Active;
                for (auto& entry : weak->m_clients)
                    entry.value->socket->set_notifications_enabled(true);
            });
        }
        notify_windows();
    }

    void disconnect_client(u64 client_id)
    {
        auto maybe_client = m_clients.take(client_id);
        if (!maybe_client.has_value())
            return;

        auto client = maybe_client.release_value();
        close_client_handles(*client);

        Vector<u64> stale_requests;
        for (auto const& [req_id, pending] : m_pending) {
            if (pending.client_id == client_id)
                stale_requests.append(req_id);
        }
        for (auto req_id : stale_requests) {
            if (auto pending = m_pending.take(req_id); pending.has_value())
                pending->timer->stop();
        }

        if (Core::EventLoop::is_running())
            Core::deferred_invoke([dead = move(client)] {});

        if (m_clients.is_empty())
            detach_backend();
        notify_windows();
    }

    void notify_windows()
    {
        auto ids = m_windows.keys();
        for (auto const& id : ids) {
            auto it = m_windows.find(id);
            if (it != m_windows.end() && it->value->is_alive() && it->value->changed)
                it->value->changed();
        }
    }

    void on_client_readable(u64 client_id)
    {
        Array<u8, 65536> chunk;
        for (;;) {
            auto it = m_clients.find(client_id);
            if (it == m_clients.end())
                return;
            auto& client = *it->value;

            auto read_result = client.socket->read_some(chunk.span());
            if (read_result.is_error()) {
                auto const& error = read_result.error();
                if (error.is_errno() && error.code() == EINTR)
                    continue;
                if (error.is_errno() && (error.code() == EAGAIN || error.code() == EWOULDBLOCK))
                    break;
                disconnect_client(client_id);
                return;
            }

            auto bytes = read_result.release_value();
            bool const reached_eof = bytes.is_empty();
            if (!reached_eof) {
                auto const unread = client.read_buffer.size() - client.read_offset;
                if (unread + bytes.size() > max_packet) {
                    disconnect_client(client_id);
                    return;
                }
                if (client.read_offset > 0 && client.read_buffer.size() + bytes.size() > max_packet) {
                    if (unread > 0)
                        ::memmove(client.read_buffer.data(), client.read_buffer.data() + client.read_offset, unread);
                    client.read_buffer.resize(unread);
                    client.read_offset = 0;
                }
                if (client.read_buffer.try_append(bytes).is_error()) {
                    disconnect_client(client_id);
                    return;
                }
            }

            while (true) {
                auto current_it = m_clients.find(client_id);
                if (current_it == m_clients.end())
                    return;
                auto& current = *current_it->value;
                auto span = current.read_buffer.span().slice(current.read_offset);
                auto const* newline = static_cast<u8 const*>(::memchr(span.data(), '\n', span.size()));
                if (!newline)
                    break;

                auto const line_length = static_cast<size_t>(newline - span.data());
                ByteString line { reinterpret_cast<char const*>(span.data()), line_length };
                current.read_offset += line_length + 1;
                if (current.read_offset >= current.read_buffer.size()) {
                    current.read_buffer.clear();
                    current.read_offset = 0;
                } else if (current.read_offset >= 65536 && current.read_offset * 2 >= current.read_buffer.size()) {
                    auto const remaining = current.read_buffer.size() - current.read_offset;
                    ::memmove(current.read_buffer.data(), current.read_buffer.data() + current.read_offset, remaining);
                    current.read_buffer.resize(remaining);
                    current.read_offset = 0;
                }

                receive(client_id, line.view());
                if (!m_clients.contains(client_id))
                    return;
            }

            if (reached_eof) {
                disconnect_client(client_id);
                return;
            }
        }
    }

    void send(u64 client_id, ReadonlyBytes bytes)
    {
        auto it = m_clients.find(client_id);
        if (it == m_clients.end())
            return;
        auto& client = *it->value;

        auto const pending_bytes = client.write_buffer.size() - client.write_offset;
        if (pending_bytes + bytes.size() + 1 > max_write_buffer) {
            disconnect_client(client_id);
            return;
        }

        if (client.write_buffer.try_append(bytes).is_error() || client.write_buffer.try_append("\n"sv.bytes()).is_error()) {
            disconnect_client(client_id);
            return;
        }

        flush_writes(client_id);
    }

    void flush_writes(u64 client_id)
    {
        auto it = m_clients.find(client_id);
        if (it == m_clients.end())
            return;
        auto& client = *it->value;

        while (client.write_offset < client.write_buffer.size()) {
            auto remaining = client.write_buffer.span().slice(client.write_offset);
            auto written = client.socket->write_some(remaining);
            if (written.is_error()) {
                auto const& error = written.error();
                if (error.is_errno() && error.code() == EINTR)
                    continue;
                if (error.is_errno() && (error.code() == EAGAIN || error.code() == EWOULDBLOCK)) {
                    if (client.write_offset >= 65536 && client.write_offset * 2 >= client.write_buffer.size()) {
                        auto const left = client.write_buffer.size() - client.write_offset;
                        ::memmove(client.write_buffer.data(), client.write_buffer.data() + client.write_offset, left);
                        client.write_buffer.resize(left);
                        client.write_offset = 0;
                    }
                    client.write_notifier->set_enabled(true);
                    return;
                }
                disconnect_client(client_id);
                return;
            }
            if (written.value() == 0) {
                disconnect_client(client_id);
                return;
            }
            client.write_offset += written.value();
        }

        client.write_buffer.clear();
        client.write_offset = 0;
        client.write_notifier->set_enabled(false);
    }

    void finish(u64 id, JsonValue result, Optional<String> error = {}, Optional<String> message = {})
    {
        auto maybe_pending = m_pending.take(id);
        if (!maybe_pending.has_value())
            return;
        maybe_pending->timer->stop();
        if (!m_clients.contains(maybe_pending->client_id))
            return;

        JsonObject packet;
        packet.set("id"sv, maybe_pending->request_id);
        bool const is_error = error.has_value() && !error->is_empty();
        packet.set("type"sv, is_error ? "error"sv : "success"sv);
        if (!is_error) {
            packet.set("result"sv, move(result));
        } else {
            packet.set("error"sv, move(*error));
            packet.set("message"sv, message.value_or(String {}));
        }
        auto serialized = packet.serialized();
        send(maybe_pending->client_id, serialized.bytes());
    }

    void receive(u64 client_id, StringView line)
    {
        auto value = JsonValue::from_string(line);
        if (value.is_error() || !value.value().is_object()) {
            disconnect_client(client_id);
            return;
        }
        auto const& packet = value.value().as_object();
        auto original_id = packet.get_integer<u64>("id"sv);
        auto method = packet.get_string("method"sv);
        auto params = packet.get_object("params"sv);
        if (!original_id.has_value() || !method.has_value() || !params.has_value() || m_pending.size() >= max_pending) {
            disconnect_client(client_id);
            return;
        }
        for (auto const& [_, pending] : m_pending) {
            if (pending.client_id == client_id && pending.request_id == *original_id) {
                disconnect_client(client_id);
                return;
            }
        }

        auto id = ++m_next_request_id;
        auto timer = Core::Timer::create_single_shot(request_timeout, [weak = make_weak_ptr(), id] {
            if (weak)
                weak->finish(id, {}, "timeout"_string, "Automation command timed out"_string);
        });
        timer->start();
        m_pending.set(id, Pending { client_id, *original_id, move(timer) });

        if (*method == "derpbird.windows"sv) {
            JsonArray windows;
            for (auto const& [window_id, window] : m_windows) {
                if (!window->is_alive() || !window->state)
                    continue;
                auto state = window->state();
                if (state.is_object()) {
                    state.as_object().set("windowId"sv, window_id);
                } else {
                    JsonObject object;
                    object.set("windowId"sv, window_id);
                    state = JsonValue { move(object) };
                }
                windows.must_append(move(state));
            }
            JsonObject result;
            result.set("windows"sv, move(windows));
            finish(id, JsonValue { move(result) });
            return;
        }

        if (*method == "derpbird.request"sv) {
            auto window_id = params->get_string("windowId"sv);
            auto payload = params->get("payload"sv);
            auto it = window_id.has_value() ? m_windows.find(*window_id) : m_windows.end();
            if (it == m_windows.end() || !it->value->is_alive() || !it->value->request || !payload.has_value()) {
                finish(id, {}, "no such window"_string, "Select an available DerpBird window"_string);
                return;
            }
            it->value->request(*payload, [weak = make_weak_ptr(), id](ErrorOr<JsonValue> result) {
                if (!weak)
                    return;
                if (result.is_error())
                    weak->finish(id, {}, "unknown error"_string, MUST(String::formatted("{}", result.error())));
                else
                    weak->finish(id, result.release_value());
            });
            return;
        }

        if (!m_backend.command) {
            finish(id, {}, "unknown error"_string, "Automation backend is not configured"_string);
            return;
        }

        m_backend.command(*method, *params, [weak = make_weak_ptr(), id](ErrorOr<JsonValue> result) {
            if (!weak)
                return;
            if (result.is_error()) {
                weak->finish(id, {}, "unknown error"_string, MUST(String::formatted("{}", result.error())));
                return;
            }
            auto packet = result.release_value();
            if (!packet.is_object()) {
                weak->finish(id, {}, "unknown error"_string, "Invalid automation response"_string);
                return;
            }
            auto const& object = packet.as_object();
            if (object.get_string("type"sv) == "error"sv) {
                weak->finish(
                    id,
                    {},
                    object.get_string("error"sv).value_or("unknown error"_string),
                    object.get_string("message"sv).value_or(String {}));
            } else {
                weak->finish(id, object.get("result"sv).value_or(JsonValue {}));
            }
        });
    }

    static inline RuneAutomation* s_instance { nullptr };

    Backend m_backend;
    BackendState m_backend_state { BackendState::Idle };
    u64 m_generation { 0 };
    RefPtr<Core::LocalServer> m_server;
    String m_endpoint;
    ByteString m_endpoint_path;
    HashMap<u64, NonnullOwnPtr<Client>> m_clients;
    HashMap<u64, Pending> m_pending;
    OrderedHashMap<String, NonnullOwnPtr<Window>> m_windows;
    u64 m_next_client_id { 0 };
    u64 m_next_request_id { 0 };
};

}
