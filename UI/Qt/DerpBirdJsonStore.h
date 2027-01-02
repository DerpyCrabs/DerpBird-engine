#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/Optional.h>
#include <AK/ScopeGuard.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <condition_variable>
#include <errno.h>
#include <mutex>
#include <thread>
#include <unistd.h>

#if defined(AK_OS_LINUX)
#    include <pthread.h>
#endif

namespace Ladybird::DerpBirdJsonStore {

inline ErrorOr<Optional<JsonArray>> read_versioned_items(
    StringView path,
    size_t max_file_bytes,
    StringView read_error,
    StringView size_error,
    StringView version_error,
    StringView missing_error)
{
    auto file_or_error = Core::File::open(path, Core::File::OpenMode::Read);
    if (file_or_error.is_error()) {
        if (file_or_error.error().is_errno() && file_or_error.error().code() == ENOENT)
            return Optional<JsonArray> {};
        return Error::from_string_view(read_error);
    }
    auto file = file_or_error.release_value();
    auto stat_or_error = file->stat();
    if (stat_or_error.is_error() || !S_ISREG(stat_or_error.value().st_mode))
        return Error::from_string_view(read_error);
    if (stat_or_error.value().st_size < 0 || static_cast<u64>(stat_or_error.value().st_size) > max_file_bytes)
        return Error::from_string_view(size_error);
    ByteBuffer bytes;
    u8 chunk[16384];
    while (!file->is_eof()) {
        auto nread_or_error = file->read_some(chunk);
        if (nread_or_error.is_error()) {
            if (nread_or_error.error().is_errno() && nread_or_error.error().code() == EINTR)
                continue;
            return Error::from_string_view(read_error);
        }
        auto slice = nread_or_error.value();
        if (slice.is_empty())
            break;
        if (bytes.size() + slice.size() > max_file_bytes)
            return Error::from_string_view(read_error);
        TRY(bytes.try_append(slice));
    }
    auto root = TRY(JsonValue::from_string(StringView { bytes.bytes() }));
    if (!root.is_object() || root.as_object().get_integer<int>("version"sv) != 1)
        return Error::from_string_view(version_error);
    auto items = root.as_object().get_array("items"sv);
    if (!items.has_value())
        return Error::from_string_view(missing_error);
    return Optional<JsonArray> { *items };
}

inline ErrorOr<void> validate_writable_path(StringView path, StringView dir_error, StringView save_error)
{
    if (path.is_empty() || path.ends_with('/'))
        return Error::from_string_view(save_error);
    if (auto existing = Core::System::lstat(path); !existing.is_error() && S_ISDIR(existing.value().st_mode))
        return Error::from_string_view(save_error);
    LexicalPath lexical_path { ByteString(path) };
    if (Core::Directory::create(ByteString(lexical_path.dirname()), Core::Directory::CreateDirectories::Yes).is_error())
        return Error::from_string_view(dir_error);
    return {};
}

inline ErrorOr<void> write_file_atomic(
    StringView path,
    ReadonlyBytes data,
    StringView dir_error,
    StringView save_error,
    StringView perm_error,
    StringView write_error,
    StringView commit_error)
{
    TRY(validate_writable_path(path, dir_error, save_error));
    LexicalPath lexical_path { ByteString(path) };
    auto temp_template = ByteString::formatted("{}/.{}.XXXXXX", lexical_path.dirname(), lexical_path.basename());
    Vector<char> pattern;
    TRY(pattern.try_ensure_capacity(temp_template.length() + 1));
    pattern.append(temp_template.characters(), temp_template.length());
    pattern.append('\0');
    auto fd_or_error = Core::System::mkstemp(pattern.span());
    if (fd_or_error.is_error())
        return Error::from_string_view(save_error);
    int fd = fd_or_error.release_value();
    StringView temp_path { pattern.data(), temp_template.length() };
    bool committed = false;
    ScopeGuard cleanup_temp = [&] {
        if (!committed)
            (void)Core::System::unlink(temp_path);
    };
    (void)Core::System::set_close_on_exec(fd, true);
    auto file_or_error = Core::File::adopt_fd(fd, Core::File::OpenMode::Write);
    if (file_or_error.is_error()) {
        (void)Core::System::close(fd);
        return Error::from_string_view(save_error);
    }
    auto file = file_or_error.release_value();
#if !defined(AK_OS_WINDOWS)
    if (Core::System::fchmod(file->fd(), 0600).is_error())
        return Error::from_string_view(perm_error);
#else
    (void)perm_error;
#endif
    if (file->write_until_depleted(data).is_error())
        return Error::from_string_view(write_error);
    if (::fsync(file->fd()) < 0 && errno != EINVAL)
        return Error::from_string_view(commit_error);
    file->close();
    if (Core::System::rename(temp_path, path).is_error())
        return Error::from_string_view(commit_error);
    committed = true;
    return {};
}

// Serialized background writer for atomic JSON store persistence. Coalesces
// superseded snapshots while a write/fsync is in flight and drains cleanly on
// flush() or destruction so no accepted writes are lost on process exit.
class AsyncWriter final {
public:
    AsyncWriter() = default;
    AsyncWriter(AsyncWriter const&) = delete;
    AsyncWriter& operator=(AsyncWriter const&) = delete;

    ~AsyncWriter()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_thread.joinable())
            m_thread.join();
    }

    void enqueue(ByteString path, JsonArray items, size_t max_file_bytes)
    {
        std::lock_guard lock(m_mutex);
        if (!m_thread.joinable())
            m_thread = std::thread(&AsyncWriter::worker_main, this);
        m_pending = PendingWrite { move(path), move(items), max_file_bytes };
        m_cv.notify_one();
    }

    void flush()
    {
        std::unique_lock lock(m_mutex);
        if (!m_thread.joinable())
            return;
        m_done_cv.wait(lock, [this] { return !m_pending.has_value() && !m_writing; });
    }

private:
    struct PendingWrite {
        ByteString path;
        JsonArray items;
        size_t max_file_bytes;
    };

    void worker_main()
    {
#if defined(AK_OS_LINUX)
        pthread_setname_np(pthread_self(), "DerpBirdStore");
#endif
        for (;;) {
            Optional<PendingWrite> job;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this] { return m_pending.has_value() || m_stop; });
                if (!m_pending.has_value()) {
                    if (m_stop)
                        break;
                    continue;
                }
                job = m_pending.release_value();
                m_writing = true;
            }
            JsonObject root;
            root.set("version"sv, 1);
            root.set("items"sv, move(job->items));
            auto data = JsonValue(move(root)).serialized();
            if (data.bytes().size() <= job->max_file_bytes) {
                auto written = write_file_atomic(job->path.view(), data.bytes(),
                    "Cannot create store directory"sv, "Cannot save store"sv,
                    "Cannot set store permissions"sv, "Cannot write store"sv, "Cannot commit store"sv);
                if (written.is_error())
                    warnln("Background JSON store write failed for {}: {}", job->path, written.error());
            } else {
                warnln("Background JSON store write skipped for {}: exceeds limit", job->path);
            }
            {
                std::lock_guard lock(m_mutex);
                m_writing = false;
            }
            m_done_cv.notify_all();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_done_cv;
    Optional<PendingWrite> m_pending;
    bool m_writing { false };
    bool m_stop { false };
    std::thread m_thread;
};

} // namespace Ladybird::DerpBirdJsonStore
