#pragma once

#include <AK/Base64.h>
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/CharacterTypes.h>
#include <AK/Hex.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <LibCore/DirIterator.h>
#include <LibCore/EventLoop.h>
#include <LibCore/EventReceiver.h>
#include <LibCore/File.h>
#include <LibCore/MimeData.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <atomic>
#include <errno.h>
#include <memory>
#include <openssl/evp.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <utility>

namespace Ladybird {

inline ErrorOr<ByteBuffer> derpbird_hash_bytes(EVP_MD const* md, ReadonlyBytes bytes)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    if (!md || EVP_Digest(bytes.data(), bytes.size(), digest, &digest_len, md, nullptr) != 1)
        return Error::from_string_literal("Failed to compute cryptographic hash");
    return ByteBuffer::copy(digest, digest_len);
}

// Cache integrity is checked against the original URL, including after redirects.
// When multiple algorithms appear in a fragment, enforce the strongest supported
// hash (sha512 > sha384 > sha256 > sha1 > md5) to prevent downgrade attacks.
inline ErrorOr<void> verify_derpbird_dependency_fragment(StringView fragment, ReadonlyBytes bytes)
{
    if (fragment.is_empty())
        return {};
    EVP_MD const* algorithm = nullptr;
    int best_rank = 0;
    StringView expected;
    size_t start = 0;
    while (start <= fragment.length()) {
        size_t end = start;
        while (end < fragment.length() && fragment[end] != ',' && fragment[end] != ';')
            ++end;
        auto part = fragment.substring_view(start, end - start);
        start = end + 1;
        Optional<size_t> sep;
        for (size_t i = 0; i < part.length(); ++i) {
            if (part[i] == '=' || part[i] == '-') {
                sep = i;
                break;
            }
        }
        if (!sep.has_value() || *sep + 1 >= part.length())
            continue;
        auto name = part.substring_view(0, *sep);
        auto value = part.substring_view(*sep + 1);
        if (value.contains('\n'))
            continue;
        EVP_MD const* md = nullptr;
        int rank = 0;
        if (name == "md5"sv) {
            md = EVP_md5();
            rank = 1;
        } else if (name == "sha1"sv) {
            md = EVP_sha1();
            rank = 2;
        } else if (name == "sha256"sv) {
            md = EVP_sha256();
            rank = 3;
        } else if (name == "sha384"sv) {
            md = EVP_sha384();
            rank = 4;
        } else if (name == "sha512"sv) {
            md = EVP_sha512();
            rank = 5;
        } else {
            continue;
        }
        if (rank >= best_rank) {
            best_rank = rank;
            algorithm = md;
            expected = value;
        }
    }
    if (!algorithm)
        return Error::from_string_literal("Unsupported userscript dependency integrity fragment");
    auto digest = TRY(derpbird_hash_bytes(algorithm, bytes));
    auto hex = encode_hex(digest.bytes());
    auto base64 = TRY(encode_base64(digest.bytes()));
    if (!expected.equals_ignoring_ascii_case(hex) && expected != base64.bytes_as_string_view())
        return Error::from_string_literal("Userscript dependency integrity mismatch");
    return {};
}

inline ErrorOr<void> verify_derpbird_dependency(StringView address, ReadonlyBytes bytes)
{
    auto url = URL::Parser::basic_parse(address);
    if (!url.has_value() || (url->scheme() != "https"sv && url->scheme() != "http"sv)
        || !url->username().is_empty() || !url->password().is_empty())
        return Error::from_string_literal("Userscript dependencies require an HTTP(S) URL without credentials");
    return verify_derpbird_dependency_fragment(url->fragment().value_or(StringView {}), bytes);
}

struct DerpBirdLocalScript {
    ByteString root;
    ByteString path;
};

struct DerpBirdLocalDependency {
    ByteBuffer bytes;
    String mime;
};

struct DerpBirdParsedLocalDependency {
    ByteString path;
    StringView fragment;
};

inline bool derpbird_has_url_scheme(StringView address)
{
    if (address.is_empty() || !is_ascii_alpha(address[0]))
        return false;
    for (size_t i = 1; i < address.length(); ++i) {
        char ch = address[i];
        if (ch == ':')
            return true;
        if (!is_ascii_alphanumeric(ch) && ch != '+' && ch != '-' && ch != '.')
            return false;
    }
    return false;
}

inline bool derpbird_is_relative_local_dependency(StringView address)
{
    return !derpbird_has_url_scheme(address) && !address.starts_with("//"sv);
}

inline ErrorOr<DerpBirdParsedLocalDependency> derpbird_parse_local_dependency(StringView address)
{
    if (address.is_empty() || !derpbird_is_relative_local_dependency(address) || address.contains('\0'))
        return Error::from_string_literal("Local userscript dependency must be a relative path");
    auto hash = address.find('#');
    auto path_and_query = hash.has_value() ? address.substring_view(0, *hash) : address;
    auto fragment = hash.has_value() ? address.substring_view(*hash + 1) : StringView {};
    if (path_and_query.is_empty() || path_and_query.contains('?'))
        return Error::from_string_literal("Local userscript dependency must be a relative path");
    for (size_t i = 0; i < path_and_query.length(); ++i) {
        if (path_and_query[i] == '%') {
            if (i + 2 >= path_and_query.length()
                || !is_ascii_hex_digit(path_and_query[i + 1])
                || !is_ascii_hex_digit(path_and_query[i + 2]))
                return Error::from_string_literal("Local userscript dependency must be a relative path");
        }
    }
    auto decoded = URL::percent_decode(path_and_query);
    if (decoded.is_empty() || decoded.starts_with('/') || decoded.view().contains('\0'))
        return Error::from_string_literal("Local userscript dependency must be a relative path");
    return DerpBirdParsedLocalDependency { move(decoded), fragment };
}

inline ErrorOr<ByteBuffer> derpbird_read_regular_file_bounded(StringView path, size_t max_bytes, StringView error_message)
{
    auto file_or_error = Core::File::open(path, Core::File::OpenMode::Read);
    if (file_or_error.is_error())
        return Error::from_string_view(error_message);
    auto file = file_or_error.release_value();
    auto st = file->stat();
    if (st.is_error() || !S_ISREG(st.value().st_mode) || st.value().st_size < 0 || static_cast<u64>(st.value().st_size) > max_bytes)
        return Error::from_string_view(error_message);
    ByteBuffer bytes;
    u8 chunk[16384];
    while (!file->is_eof()) {
        auto nread = file->read_some(chunk);
        if (nread.is_error()) {
            if (nread.error().is_errno() && nread.error().code() == EINTR)
                continue;
            return Error::from_string_view(error_message);
        }
        auto slice = nread.value();
        if (slice.is_empty())
            break;
        if (bytes.size() + slice.size() > max_bytes)
            return Error::from_string_view(error_message);
        TRY(bytes.try_append(slice));
    }
    return bytes;
}

// Resolve identity through the native-selected directory registry. Editor paths
// never authorize filesystem access, and dependencies stay within that root.
inline ErrorOr<DerpBirdLocalScript> derpbird_local_script(StringView config_path, StringView id, std::atomic<bool> const* cancelled = nullptr)
{
    if (!id.starts_with("folder_"sv) || id.length() != 71)
        return Error::from_string_literal("Relative dependencies require a directory-backed userscript");
    constexpr size_t max_config_bytes = 128 * 1024;
    auto config_bytes = TRY(derpbird_read_regular_file_bounded(config_path, max_config_bytes, "Cannot read userscript directory configuration"sv));
    auto document = JsonValue::from_string(StringView { config_bytes.bytes() });
    if (document.is_error() || !document.value().is_array() || document.value().as_array().size() > 16)
        return Error::from_string_literal("Invalid userscript directory configuration");
    size_t visited = 0;
    for (auto const& value : document.value().as_array().values()) {
        if (cancelled && cancelled->load(std::memory_order_acquire))
            return Error::from_string_literal("Userscript installation cancelled");
        if (!value.is_string())
            continue;
        auto raw_dir = value.as_string().bytes_as_string_view();
        if (!raw_dir.starts_with('/'))
            continue;
        auto root_or_err = FileSystem::real_path(raw_dir);
        if (root_or_err.is_error() || root_or_err.value().is_empty() || !FileSystem::is_directory(root_or_err.value()))
            continue;
        auto root = root_or_err.release_value();
        Vector<ByteString> stack;
        stack.append(root);
        while (!stack.is_empty()) {
            if (cancelled && cancelled->load(std::memory_order_acquire))
                return Error::from_string_literal("Userscript installation cancelled");
            auto current_dir = stack.take_last();
            Core::DirIterator iterator(current_dir, Core::DirIterator::SkipParentAndBaseDir);
            if (iterator.has_error())
                continue;
            while (iterator.has_next()) {
                if (cancelled && cancelled->load(std::memory_order_acquire))
                    return Error::from_string_literal("Userscript installation cancelled");
                auto entry = iterator.next_path();
                if (++visited > 8192)
                    return Error::from_string_literal("Userscript directory exceeds entry limit");
                auto full_path = LexicalPath::join(current_dir, entry).string();
                auto st = Core::System::lstat(full_path);
                if (st.is_error() || S_ISLNK(st.value().st_mode))
                    continue;
                if (S_ISDIR(st.value().st_mode)) {
                    stack.append(move(full_path));
                    continue;
                }
                if (!S_ISREG(st.value().st_mode) || !full_path.ends_with(".js"sv))
                    continue;
                auto canonical = FileSystem::real_path(full_path);
                if (canonical.is_error() || canonical.value().is_empty())
                    continue;
                auto digest = TRY(derpbird_hash_bytes(EVP_sha256(), canonical.value().bytes()));
                auto key = ByteString::formatted("folder_{}", encode_hex(digest.bytes()));
                if (key == id)
                    return DerpBirdLocalScript { move(root), canonical.release_value() };
            }
        }
    }
    return Error::from_string_literal("Directory-backed userscript is no longer available");
}

inline ErrorOr<DerpBirdLocalDependency> derpbird_read_local_dependency(DerpBirdLocalScript const& script, StringView address)
{
    auto parsed = TRY(derpbird_parse_local_dependency(address));
    auto joined = LexicalPath::join(LexicalPath::dirname(script.path), parsed.path).string();
    auto canonical = FileSystem::real_path(joined);
    auto prefix = script.root.ends_with('/') ? script.root : ByteString::formatted("{}/", script.root);
    if (canonical.is_error() || canonical.value().is_empty()
        || !canonical.value().starts_with(prefix) || !FileSystem::is_regular_file(canonical.value()))
        return Error::from_string_literal("Local dependency is missing or outside the selected directory");
    constexpr size_t max_local_bytes = 2 * 1024 * 1024;
    auto bytes = TRY(derpbird_read_regular_file_bounded(canonical.value(), max_local_bytes, "Cannot read local dependency or it exceeds 2 MiB"sv));
    auto guessed_mime = Core::guess_mime_type_based_on_filename(canonical.value());
    auto mime = TRY(String::from_utf8(guessed_mime.is_empty() ? "application/octet-stream"sv : guessed_mime));
    return DerpBirdLocalDependency { move(bytes), move(mime) };
}

// One bounded install transaction. Network work uses Ladybird's RequestServer,
// without cookies or HTTP cache. No page navigation performs dependency I/O.
class DerpBirdScriptInstall final : public Core::EventReceiver {
    C_OBJECT(DerpBirdScriptInstall)
public:
    using Completion = Function<void(ErrorOr<JsonArray>)>;
    struct Transport {
        Function<u64(JsonValue, Function<void(ErrorOr<JsonValue>)>)> request;
        Function<void(u64)> cancel;
    };
    DerpBirdScriptInstall(JsonArray items, Completion completion, Transport transport, ByteString folder_config = {})
        : m_items(move(items))
        , m_completion(move(completion))
        , m_folder_config(move(folder_config))
        , m_transport(move(transport))
        , m_owner_loop(Core::EventLoop::current_weak())
    {
        m_timeout = Core::Timer::create_single_shot(AK::Duration::from_seconds(25), [this] {
            fail("Userscript dependency download timed out"sv);
        });
        m_overall_timeout = Core::Timer::create_single_shot(AK::Duration::from_seconds(120), [this] {
            fail("Userscript installation timed out"sv);
        });
    }
    ~DerpBirdScriptInstall() override
    {
        m_cancelled->store(true, std::memory_order_release);
        *m_alive = false;
        m_done = true;
        if (m_timeout)
            m_timeout->stop();
        if (m_overall_timeout)
            m_overall_timeout->stop();
        if (m_request)
            m_transport.cancel(exchange(m_request, 0));
        if (m_local_thread.joinable())
            m_local_thread.join();
        if (m_completion)
            m_completion(Error::from_string_literal("Userscript installation cancelled"));
    }
    void start()
    {
        m_overall_timeout->start();
        m_timeout->restart();
        // Account for all resident code before accepting additional downloads.
        for (auto const& item : m_items.values()) {
            m_bytes += item.as_object().get_string("source"sv)->bytes().size();
            if (auto cache = item.as_object().get_array("requiredSources"sv); cache.has_value())
                for (auto const& dependency : cache->values())
                    m_bytes += dependency.as_object().get_string("source"sv)->bytes().size();
        }
        for (auto const& item : m_items.values()) {
            if (auto cache = item.as_object().get_array("cachedResources"sv); cache.has_value())
                for (auto const& resource : cache->values())
                    m_bytes += resource.as_object().get_string("text"sv)->bytes().size() + resource.as_object().get_string("dataUrl"sv)->bytes().size();
        }
        next();
    }

private:
    void fail(StringView message)
    {
        finish(Error::from_string_view(message));
    }
    void finish(ErrorOr<JsonArray> result)
    {
        if (m_done)
            return;
        m_done = true;
        m_cancelled->store(true, std::memory_order_release);
        m_timeout->stop();
        m_overall_timeout->stop();
        if (m_request)
            m_transport.cancel(exchange(m_request, 0));
        auto completion = move(m_completion);
        // Completion may drop the owner's RefPtr synchronously.
        Core::deferred_invoke([protector = NonnullRefPtr { *this }] { });
        if (completion)
            completion(move(result));
    }
    void next()
    {
        if (m_done)
            return;
        if (m_bytes > max_total) {
            fail("Userscript registry exceeds 8 MiB"sv);
            return;
        }
        while (m_item < m_items.size()) {
            auto& record = m_items.values()[m_item].as_object();
            auto metadata = record.get_object("metadata"sv).value();
            auto required = metadata.get_array("requires"sv).value();
            auto resources = metadata.get_array("resources"sv).value();
            m_loading_resource = record.has("requiredSources"sv) || required.size() == 0;
            auto count = m_loading_resource ? resources.size() : required.size();
            auto cache_key = m_loading_resource ? "cachedResources"sv : "requiredSources"sv;
            if (m_loading_resource && (record.has(cache_key) || count == 0)) {
                ++m_item;
                continue;
            }
            if (count > 32) {
                fail("Too many userscript dependencies (maximum 32 per kind)"sv);
                return;
            }
            if (m_sources.size() == count) {
                record.set(cache_key, move(m_sources));
                m_sources = {};
                continue;
            }
            if (m_loading_resource) {
                auto resource = resources.at(m_sources.size()).as_object();
                m_original = resource.get_string("url"sv).value();
                m_resource_name = resource.get_string("name"sv).value();
            } else {
                m_original = required.at(m_sources.size()).as_string();
            }
            if (derpbird_is_relative_local_dependency(m_original.bytes_as_string_view())) {
                fetch_local();
                return;
            }
            auto url = URL::Parser::basic_parse(m_original);
            if (!url.has_value() || (url->scheme() != "http"sv && url->scheme() != "https"sv)
                || !url->username().is_empty() || !url->password().is_empty()) {
                fail("Userscript dependencies require an HTTP(S) URL without credentials"sv);
                return;
            }
            m_url = url.release_value();
            m_url.set_fragment({});
            fetch();
            return;
        }
        finish(move(m_items));
    }
    void fetch_local()
    {
        struct ThreadLocalResult {
            std::string root;
            std::string path;
            ByteBuffer bytes;
            std::string mime;
        };
        std::string config(m_folder_config.characters(), m_folder_config.length());
        auto id_view = m_items.at(m_item).as_object().get_string("id"sv).value().bytes_as_string_view();
        std::string id(id_view.characters_without_null_termination(), id_view.length());
        auto addr_view = m_original.bytes_as_string_view();
        std::string address(addr_view.characters_without_null_termination(), addr_view.length());
        Optional<std::pair<std::string, std::string>> cached_script;
        if (m_local_item == m_item && m_local_script.has_value()) {
            cached_script = std::pair<std::string, std::string> {
                std::string(m_local_script->root.characters(), m_local_script->root.length()),
                std::string(m_local_script->path.characters(), m_local_script->path.length()),
            };
        }
        if (m_local_thread.joinable())
            m_local_thread.join();
        m_timeout->restart();
        auto serial = ++m_serial;
        auto owner_loop = m_owner_loop;
        auto alive = m_alive;
        auto cancelled = m_cancelled;
        // Capture value-owned std::strings only: timeout or owner destruction
        // cancels and joins cleanly before accessing AK refcounts.
        m_local_thread = std::thread([this, owner_loop = move(owner_loop), alive = move(alive), cancelled = move(cancelled), config = move(config), id = move(id), address = move(address), cached_script = move(cached_script), serial]() mutable {
            auto result = [&]() -> ErrorOr<ThreadLocalResult> {
                if (cancelled->load(std::memory_order_acquire))
                    return Error::from_string_literal("Userscript installation cancelled");
                DerpBirdLocalScript script = cached_script.has_value()
                    ? DerpBirdLocalScript { ByteString(cached_script->first.data(), cached_script->first.size()), ByteString(cached_script->second.data(), cached_script->second.size()) }
                    : TRY(derpbird_local_script(StringView(config.data(), config.size()), StringView(id.data(), id.size()), cancelled.get()));
                if (cancelled->load(std::memory_order_acquire))
                    return Error::from_string_literal("Userscript installation cancelled");
                auto dependency = TRY(derpbird_read_local_dependency(script, StringView(address.data(), address.size())));
                auto mime_view = dependency.mime.bytes_as_string_view();
                return ThreadLocalResult {
                    std::string(script.root.characters(), script.root.length()),
                    std::string(script.path.characters(), script.path.length()),
                    move(dependency.bytes),
                    std::string(mime_view.characters_without_null_termination(), mime_view.length()),
                };
            }();
            owner_loop->deferred_invoke([this, alive = move(alive), result = move(result), serial, address = move(address)]() mutable {
                if (!*alive || m_done || serial != m_serial)
                    return;
                if (result.is_error()) {
                    finish(result.release_error());
                    return;
                }
                auto local = result.release_value();
                m_local_script = DerpBirdLocalScript {
                    ByteString(local.root.data(), local.root.size()),
                    ByteString(local.path.data(), local.path.size()),
                };
                m_local_item = m_item;
                m_body.clear();
                append(local.bytes.bytes());
                if (m_done)
                    return;
                auto parsed = derpbird_parse_local_dependency(StringView(address.data(), address.size()));
                if (parsed.is_error()) {
                    finish(parsed.release_error());
                    return;
                }
                auto integrity = verify_derpbird_dependency_fragment(parsed.value().fragment, m_body.bytes());
                if (integrity.is_error()) {
                    finish(integrity.release_error());
                    return;
                }
                auto mime = String::from_utf8(StringView(local.mime.data(), local.mime.size()));
                if (mime.is_error()) {
                    finish(mime.release_error());
                    return;
                }
                m_mime = mime.release_value();
                accept_dependency();
            });
        });
    }
    void fetch()
    {
        if (m_done)
            return;
        m_timeout->restart();
        m_body.clear();
        m_mime = "application/octet-stream"_string;
        JsonObject payload;
        payload.set("url"sv, m_url.serialize());
        payload.set("limit"sv, max_dependency);
        auto serial = ++m_serial;
        m_request = m_transport.request(move(payload), [self = make_weak_ptr<DerpBirdScriptInstall>(), serial](ErrorOr<JsonValue> response) {
            if (!self || self->m_done || self->m_serial != serial)
                return;
            self->m_request = 0;
            if (response.is_error()) {
                self->finish(response.release_error());
                return;
            }
            if (!response.value().is_object()) {
                self->fail("Invalid dependency response"sv);
                return;
            }
            auto const& result = response.value().as_object();
            auto encoded = result.get_string("body"sv);
            if (!encoded.has_value()) {
                self->fail("Invalid dependency response"sv);
                return;
            }
            auto bytes = decode_base64(*encoded);
            if (bytes.is_error()) {
                self->finish(bytes.release_error());
                return;
            }
            self->append(bytes.value().bytes());
            if (self->m_done)
                return;
            if (auto type = result.get_string("contentType"sv); type.has_value()) {
                auto mime = type->bytes_as_string_view().substring_view(0, type->find_byte_offset(';').value_or(type->bytes().size())).trim_whitespace();
                bool valid = !mime.is_empty() && mime.length() <= 128;
                for (auto ch : mime)
                    valid &= is_ascii_alphanumeric(ch) || ch == '/' || ch == '-' || ch == '+' || ch == '.' || ch == '_';
                if (valid) {
                    if (auto parsed_mime = String::from_utf8(mime); !parsed_mime.is_error())
                        self->m_mime = parsed_mime.release_value();
                }
            }
            auto integrity = verify_derpbird_dependency(self->m_original, self->m_body.bytes());
            if (integrity.is_error()) {
                self->finish(integrity.release_error());
                return;
            }
            self->accept_dependency();
        });
    }
    void accept_dependency()
    {
        JsonObject dependency;
        dependency.set("url"sv, m_original);
        if (m_loading_resource) {
            auto text = String::from_utf8_with_replacement_character(StringView { m_body.bytes() });
            auto base64 = encode_base64(m_body.bytes());
            if (base64.is_error()) {
                finish(base64.release_error());
                return;
            }
            auto data_url = String::formatted("data:{};base64,{}", m_mime, base64.value());
            if (data_url.is_error()) {
                finish(data_url.release_error());
                return;
            }
            m_bytes += text.bytes().size() + data_url.value().bytes().size();
            dependency.set("name"sv, m_resource_name);
            dependency.set("text"sv, move(text));
            dependency.set("dataUrl"sv, data_url.release_value());
        } else {
            auto source = String::from_utf8(StringView { m_body.bytes() });
            if (source.is_error()) {
                fail("Userscript dependency is not valid UTF-8"sv);
                return;
            }
            dependency.set("source"sv, source.release_value());
            m_bytes += m_body.size();
        }
        m_sources.must_append(move(dependency));
        ++m_serial;
        Core::deferred_invoke([self = make_weak_ptr<DerpBirdScriptInstall>()] {
            if (self)
                self->next();
        });
    }
    void append(ReadonlyBytes bytes)
    {
        if (bytes.size() > max_dependency - m_body.size() || bytes.size() > max_total - m_bytes - m_body.size()) {
            fail("Userscript dependency exceeds code size limit"sv);
            return;
        }
        auto result = m_body.try_append(bytes);
        if (result.is_error())
            finish(result.release_error());
    }
    static constexpr size_t max_dependency = 2 * 1024 * 1024;
    static constexpr size_t max_total = 8 * 1024 * 1024;
    JsonArray m_items;
    Completion m_completion;
    ByteString m_folder_config;
    Optional<DerpBirdLocalScript> m_local_script;
    size_t m_local_item { 0 };
    RefPtr<Core::Timer> m_timeout;
    RefPtr<Core::Timer> m_overall_timeout;
    Transport m_transport;
    NonnullRefPtr<Core::WeakEventLoopReference> m_owner_loop;
    std::shared_ptr<bool> m_alive { std::make_shared<bool>(true) };
    std::shared_ptr<std::atomic<bool>> m_cancelled { std::make_shared<std::atomic<bool>>(false) };
    std::thread m_local_thread;
    u64 m_request { 0 };
    JsonArray m_sources;
    ByteBuffer m_body;
    URL::URL m_url;
    String m_original;
    String m_resource_name;
    String m_mime;
    bool m_loading_resource { false };
    size_t m_item { 0 };
    size_t m_bytes { 0 };
    unsigned m_serial { 0 };
    bool m_done { false };
};

} // namespace Ladybird
