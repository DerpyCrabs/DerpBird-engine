#pragma once

#include "DerpBirdCredentialVault.h"
#include "DerpBirdTaskService.h"
#include <AK/ByteString.h>
#include <AK/JsonObject.h>
#include <AK/LexicalPath.h>
#include <AK/OwnPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/String.h>
#include <AK/Variant.h>
#include <AK/Vector.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <errno.h>
#include <memory>
#include <signal.h>
#include <unistd.h>

namespace Ladybird {

class DerpBirdCredentialService final {
public:
    using Catalog = WebView::DerpBirdCredentialStore;
    enum class Operation { ListAll, List, Save, Load, Reveal, Fill, Matches, ListExceptions, BlockOrigin, AllowOrigin, Remove, Cleanup };
    struct Request {
        Operation operation;
        String origin;
        String id;
        String username;
        Optional<DerpBirdSecret> secret;
        i64 revision { 0 };
    };
    struct FillValue { Catalog::Entry entry; DerpBirdSecret secret; };
    struct MatchValue { bool matches; bool blocked { false }; };
    using Response = Variant<JsonObject,Vector<Catalog::Entry>, Catalog::Entry, Optional<DerpBirdSecret>, FillValue, MatchValue, Vector<String>, size_t>;
    using Worker = DerpBirdTaskService<Request, Response>;
    using Completion = Worker::Completion;
    static constexpr size_t max_bytes = 64 * 1024 * 1024;

    // Persistent normal-profile service. Renderer callers must not choose profile,
    // origin or secret IDs. The future host supplies canonical document authority
    // and private-mode save policy; no renderer-facing entry point is installed here.
    DerpBirdCredentialService(String directory, String profile_id, int timeout_ms = 300000)
        : m_state(std::make_shared<State>(move(directory), move(profile_id)))
        , m_worker([state = m_state](Request const& request, GCancellable* cancel) { return state->execute(request, cancel); },
              admit, [state = m_state] { state->vault = nullptr; state->catalog = nullptr; state->lock.reset(); }, max_bytes, timeout_ms) { }
    ErrorOr<u64> submit(Request request, Completion completion) { return m_worker.submit(move(request), move(completion)); }
    bool cancel(u64 id) { return m_worker.cancel(id); }
    ErrorOr<void> close(Function<void()> completion) { return m_worker.close(move(completion)); }
    size_t pending() const { return m_worker.pending(); }
private:
    static ErrorOr<size_t> admit(Request const& request)
    {
        if (request.origin.bytes().size() > 2048 || request.id.bytes().size() > 64 || request.username.bytes().size() > 1024 || request.revision < 0)
            return Error::from_string_literal("Credential request exceeds limits");
        bool carries_secret = request.operation == Operation::Save || request.operation == Operation::Matches;
        if (carries_secret != request.secret.has_value()
            || (!carries_secret && !request.username.is_empty()))
            return Error::from_string_literal("Invalid credential request payload");
        auto bytes = request.secret.has_value() ? request.secret->bytes().size() : 0;
        if (bytes > DerpBirdSecretStore::max_secret_bytes) return Error::from_string_literal("Credential secret exceeds limit");
        switch (request.operation) {
        case Operation::ListExceptions:
        case Operation::ListAll:
            if (!request.origin.is_empty() || !request.id.is_empty() || request.revision)
                return Error::from_string_literal("Invalid credential listing");
            return Catalog::max_entries * (2048 + 1024 + 128 + 256);
        case Operation::List:
            if (!request.id.is_empty() || request.revision) return Error::from_string_literal("Invalid credential listing");
            return 256 * 1024;
        case Operation::BlockOrigin:
        case Operation::AllowOrigin:
            if (!request.id.is_empty() || request.revision) return Error::from_string_literal("Invalid credential save exception");
            return Catalog::max_entries * (2048 + 128);
        case Operation::Matches:
            if (!request.id.is_empty() || request.revision) return Error::from_string_literal("Invalid credential comparison");
            return bytes + DerpBirdSecretStore::max_secret_bytes + 256 * 1024;
        case Operation::Save:
            if (request.id.is_empty() != (request.revision == 0)) return Error::from_string_literal("Invalid credential save revision");
            return bytes + 8192;
        case Operation::Load:
            if (request.id.is_empty() || request.revision) return Error::from_string_literal("Invalid credential lookup");
            return DerpBirdSecretStore::max_secret_bytes + 4096;
        case Operation::Fill:
        case Operation::Reveal:
            if (request.id.is_empty() || !request.revision) return Error::from_string_literal("Invalid credential reveal");
            return DerpBirdSecretStore::max_secret_bytes + 4096;
        case Operation::Remove:
            if (request.id.is_empty() || !request.revision) return Error::from_string_literal("Invalid credential removal");
            return 4096;
        case Operation::Cleanup:
            if (!request.origin.is_empty() || !request.id.is_empty() || request.revision) return Error::from_string_literal("Invalid credential cleanup");
            return 8192;
        }
        return Error::from_string_literal("Unknown credential operation");
    }
    // QLockFile-compatible exclusive profile lock (stale-lock timeout = 0:
    // live PIDs on this host are never stolen; dead/recycled local PIDs are).
    class ProfileLock final {
    public:
        ProfileLock(ProfileLock const&) = delete;
        ProfileLock& operator=(ProfileLock const&) = delete;
        ~ProfileLock()
        {
            if (!m_owned)
                return;
            if (auto st = Core::System::lstat(m_path); !st.is_error() && st.value().st_dev == m_dev && st.value().st_ino == m_ino)
                (void)Core::System::unlink(m_path);
            m_owned = false;
        }

        static ErrorOr<std::unique_ptr<ProfileLock>> try_acquire(StringView directory)
        {
            auto lock_path = ByteString::formatted("{}/Credentials.lock", directory);
            auto appname = read_process_comm(0).value_or("DerpBird");
            auto host = local_hostname();
            auto payload = ByteString::formatted("{}\n{}\n{}\n", static_cast<long long>(::getpid()), appname, host);

            for (int attempt = 0; attempt < 2; ++attempt) {
                auto temp_template = ByteString::formatted("{}/.Credentials.lock.XXXXXX", directory);
                Vector<char> pattern;
                TRY(pattern.try_ensure_capacity(temp_template.length() + 1));
                pattern.append(temp_template.characters(), temp_template.length());
                pattern.append('\0');
                auto fd_or_error = Core::System::mkstemp(pattern.span());
                if (fd_or_error.is_error())
                    return Error::from_string_literal("Credential profile is already open");
                int fd = fd_or_error.release_value();
                StringView temp_path { pattern.data(), temp_template.length() };
                ScopeGuard cleanup_temp = [&] {
                    (void)Core::System::unlink(temp_path);
                };
                (void)Core::System::set_close_on_exec(fd, true);
                auto temp_file_or_error = Core::File::adopt_fd(fd, Core::File::OpenMode::Write);
                if (temp_file_or_error.is_error()) {
                    (void)Core::System::close(fd);
                    return Error::from_string_literal("Credential profile is already open");
                }
                auto temp_file = temp_file_or_error.release_value();
#if !defined(AK_OS_WINDOWS)
                if (Core::System::fchmod(temp_file->fd(), 0600).is_error())
                    return Error::from_string_literal("Credential profile is already open");
#endif
                if (temp_file->write_until_depleted(payload.bytes()).is_error())
                    return Error::from_string_literal("Credential profile is already open");
                auto st_or_error = temp_file->stat();
                if (st_or_error.is_error())
                    return Error::from_string_literal("Credential profile is already open");
                auto st = st_or_error.release_value();
                temp_file->close();

                auto linked = Core::System::link(temp_path, lock_path);
                if (!linked.is_error())
                    return std::unique_ptr<ProfileLock>(new ProfileLock(move(lock_path), st.st_dev, st.st_ino));

                bool exists = linked.error().is_errno() && linked.error().code() == EEXIST;
                if (!exists && linked.error().is_errno()
                    && (linked.error().code() == EPERM || linked.error().code() == EXDEV
                        || linked.error().code() == ENOTSUP || linked.error().code() == ENOSYS)) {
                    auto direct_or_error = Core::File::open(lock_path,
                        Core::File::OpenMode::Write | Core::File::OpenMode::MustBeNew | Core::File::OpenMode::NoFollow, 0600);
                    if (!direct_or_error.is_error()) {
                        auto direct = direct_or_error.release_value();
#if !defined(AK_OS_WINDOWS)
                        (void)Core::System::fchmod(direct->fd(), 0600);
#endif
                        if (!direct->write_until_depleted(payload.bytes()).is_error()) {
                            if (auto direct_st = direct->stat(); !direct_st.is_error()) {
                                direct->close();
                                return std::unique_ptr<ProfileLock>(new ProfileLock(move(lock_path), direct_st.value().st_dev, direct_st.value().st_ino));
                            }
                        }
                        direct->close();
                        (void)Core::System::unlink(lock_path);
                        return Error::from_string_literal("Credential profile is already open");
                    }
                    exists = direct_or_error.error().is_errno() && direct_or_error.error().code() == EEXIST;
                }

                if (exists && attempt == 0 && try_remove_stale_lock(lock_path))
                    continue;
                return Error::from_string_literal("Credential profile is already open");
            }
            return Error::from_string_literal("Credential profile is already open");
        }

    private:
        ProfileLock(ByteString path, dev_t dev, ino_t ino)
            : m_path(move(path))
            , m_dev(dev)
            , m_ino(ino)
            , m_owned(true)
        {
        }

        static ByteString local_hostname()
        {
            char host[256] {};
            if (::gethostname(host, sizeof(host) - 1) == 0) {
                host[sizeof(host) - 1] = '\0';
                return ByteString { host };
            }
            return {};
        }

        static Optional<ByteString> read_small_file(StringView path)
        {
            auto file_or_error = Core::File::open(path, Core::File::OpenMode::Read);
            if (file_or_error.is_error())
                return {};
            auto file = file_or_error.release_value();
            u8 buffer[4096];
            auto nread = file->read_some(buffer);
            if (nread.is_error())
                return {};
            return ByteString { reinterpret_cast<char const*>(nread.value().data()), nread.value().size() };
        }

        static Optional<ByteString> read_process_comm(pid_t pid)
        {
#if defined(AK_OS_LINUX)
            auto path = pid == 0 ? ByteString("/proc/self/comm") : ByteString::formatted("/proc/{}/comm", static_cast<long long>(pid));
            auto contents = read_small_file(path);
            if (!contents.has_value())
                return {};
            auto view = contents->view();
            while (view.ends_with('\n') || view.ends_with('\r'))
                view = view.substring_view(0, view.length() - 1);
            return ByteString { view };
#else
            (void)pid;
            return {};
#endif
        }

        static bool is_process_running(pid_t pid, StringView appname)
        {
            if (pid <= 0)
                return false;
            if (pid == ::getpid())
                return true;
            if (::kill(pid, 0) == -1) {
                if (errno == ESRCH)
                    return false;
                return true;
            }
#if defined(AK_OS_LINUX)
            auto comm = read_process_comm(pid);
            if (!comm.has_value())
                return false;
            if (appname.is_empty())
                return true;
            auto truncated = appname.substring_view(0, min(appname.length(), static_cast<size_t>(15)));
            if (comm->view() == truncated)
                return true;
            if (auto cmdline = read_small_file(ByteString::formatted("/proc/{}/cmdline", static_cast<long long>(pid))); cmdline.has_value()) {
                auto arg0 = cmdline->view();
                if (auto nul = arg0.find('\0'); nul.has_value())
                    arg0 = arg0.substring_view(0, *nul);
                if (LexicalPath::basename(arg0) == appname)
                    return true;
            }
            return false;
#else
            (void)appname;
            return true;
#endif
        }

        static bool try_remove_stale_lock(StringView lock_path)
        {
            auto file_or_error = Core::File::open(lock_path, Core::File::OpenMode::Read | Core::File::OpenMode::NoFollow);
            if (file_or_error.is_error())
                return false;
            auto file = file_or_error.release_value();
            auto st_or_error = file->stat();
            if (st_or_error.is_error() || !S_ISREG(st_or_error.value().st_mode))
                return false;
            auto st = st_or_error.release_value();
            u8 buffer[4096];
            auto nread = file->read_some(buffer);
            file->close();
            if (nread.is_error() || nread.value().is_empty())
                return false;
            StringView content { reinterpret_cast<char const*>(nread.value().data()), nread.value().size() };
            auto lines = content.split_view('\n', SplitBehavior::KeepEmpty);
            if (lines.is_empty())
                return false;
            auto trim_cr = [](StringView s) {
                return s.ends_with('\r') ? s.substring_view(0, s.length() - 1) : s;
            };
            auto pid = trim_cr(lines[0]).to_number<i64>();
            if (!pid.has_value() || *pid <= 0)
                return false;
            auto appname = lines.size() >= 2 ? trim_cr(lines[1]) : StringView {};
            auto hostname = lines.size() >= 3 ? trim_cr(lines[2]) : StringView {};
            auto local_host = local_hostname();
            if (!hostname.is_empty() && !local_host.is_empty() && hostname != local_host.view())
                return false;
            if (is_process_running(static_cast<pid_t>(*pid), appname))
                return false;
            auto current = Core::System::lstat(lock_path);
            if (current.is_error() || current.value().st_dev != st.st_dev || current.value().st_ino != st.st_ino)
                return false;
            auto unlinked = Core::System::unlink(lock_path);
            return !unlinked.is_error() || (unlinked.error().is_errno() && unlinked.error().code() == ENOENT);
        }

        ByteString m_path;
        dev_t m_dev { 0 };
        ino_t m_ino { 0 };
        bool m_owned { false };
    };

    struct State {
        State(String directory, String profile) : directory(move(directory)), profile(move(profile)) { }
        String directory;
        String profile;
        std::unique_ptr<ProfileLock> lock;
        OwnPtr<Catalog> catalog;
        OwnPtr<DerpBirdCredentialVault> vault;
        ErrorOr<void> initialize()
        {
            if (vault) return {};
            auto directory_view = directory.bytes_as_string_view();
            if (profile.is_empty() || profile.bytes().size() > 64 || !LexicalPath::is_absolute_path(directory_view))
                return Error::from_string_literal("Invalid credential profile");
            for (auto c : profile.bytes())
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'))
                    return Error::from_string_literal("Invalid credential profile identity");
            auto directory_or_error = Core::Directory::create(ByteString(directory_view), Core::Directory::CreateDirectories::Yes, 0700);
            if (directory_or_error.is_error())
                return Error::from_string_literal("Cannot create credential directory");
            auto dir = directory_or_error.release_value();
#if !defined(AK_OS_WINDOWS)
            if (Core::System::fchmod(dir.fd(), 0700).is_error())
                return Error::from_string_literal("Cannot create credential directory");
#endif
            if (!lock) {
                auto candidate = TRY(ProfileLock::try_acquire(directory_view));
                lock = move(candidate);
            }
            {
                auto file_or_error = dir.open("Credentials.db"sv, Core::File::OpenMode::ReadWrite | Core::File::OpenMode::NoFollow, 0600);
                if (file_or_error.is_error())
                    return Error::from_string_literal("Cannot create credential database");
                auto file = file_or_error.release_value();
#if !defined(AK_OS_WINDOWS)
                if (Core::System::fchmod(file->fd(), 0600).is_error())
                    return Error::from_string_literal("Cannot restrict credential database permissions");
#endif
                file->close();
            }
            Database::Database::Options options;
            options.synchronous = Database::Database::Synchronous::Full;
            options.foreign_keys = Database::Database::ForeignKeys::Yes;
            auto opened = TRY(Catalog::create(TRY(Database::Database::create(ByteString(directory_view), "Credentials"sv, options))));
            TRY(opened->recover_pending());
            catalog = move(opened);
            vault = adopt_own(*new DerpBirdCredentialVault(*catalog, profile));
            return {};
        }
        Worker::Result execute(Request const& request, GCancellable* cancel)
        {
            TRY(initialize());
            if (g_cancellable_is_cancelled(cancel)) return Error::from_string_literal("Credential request cancelled");
            if (request.operation == Operation::ListExceptions) return Response { TRY(catalog->save_exceptions()) };
            if (request.operation == Operation::ListAll) return Response { TRY(catalog->all()) };
            if (request.operation == Operation::Cleanup) return Response { TRY(vault->collect_garbage(cancel)) };
            auto document = URL::Parser::basic_parse(request.origin);
            if (!document.has_value() || TRY(Catalog::origin_for(*document)) != request.origin)
                return Error::from_string_literal("Invalid credential request origin");
            switch (request.operation) {
            case Operation::List: return Response { TRY(catalog->for_origin(*document)) };
            case Operation::Save: return Response { TRY(vault->save(request.id, *document, request.username, request.secret->bytes(), request.revision, cancel)) };
            case Operation::Load: return Response { TRY(vault->load(request.id, *document, cancel)) };
            case Operation::BlockOrigin:
            case Operation::AllowOrigin:
                TRY(catalog->set_save_exception(*document, request.operation == Operation::BlockOrigin));
                return Response { TRY(catalog->save_exceptions()) };
            case Operation::Matches: {
                if (TRY(catalog->save_suggestions_blocked(*document))) return Response { MatchValue { false, true } };
                auto entries = TRY(catalog->for_origin(*document));
                for (auto const& entry : entries) {
                    if (g_cancellable_is_cancelled(cancel)) return Error::from_string_literal("Credential comparison cancelled");
                    if (entry.username != request.username) continue;
                    // Query secret store directly so an externally deleted item
                    // (empty Optional) skips to remaining entries while a locked
                    // or failed keyring (Error) still aborts with an error.
                    auto saved = TRY(DerpBirdSecretStore::get(profile, entry.secret_id, cancel));
                    if (!saved.has_value()) continue;
                    if (request.secret->matches(*saved))
                        return Response { MatchValue { true } };
                }
                return Response { MatchValue { false } };
            }
            case Operation::Fill:
            case Operation::Reveal: {
                auto entry = TRY(catalog->get(request.id, *document));
                if (!entry.has_value() || entry->revision != request.revision)
                    return Error::from_string_literal("Credential changed; refresh before viewing");
                auto secret = TRY(vault->load(request.id, *document, cancel));
                if (request.operation == Operation::Fill) {
                    if (!secret.has_value()) return Error::from_string_literal("Saved credential is unavailable");
                    return Response { FillValue { entry.release_value(), secret.release_value() } };
                }
                return Response { move(secret) };
            }
            case Operation::Remove: TRY(vault->remove(request.id, *document, request.revision, cancel)); return Response { size_t { 0 } };
            case Operation::ListExceptions:
            case Operation::ListAll:
            case Operation::Cleanup: VERIFY_NOT_REACHED();
            }
            return Error::from_string_literal("Unknown credential operation");
        }
    };
    // Worker destroys all SQLite state before stopping; UI-owned state then has
    // only path/profile metadata left when the final shared reference is released.
    std::shared_ptr<State> m_state;
    Worker m_worker;
};

}
