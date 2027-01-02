#pragma once

#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonValue.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Weakable.h>
#include <LibCore/Promise.h>
#include <LibCore/Timer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibURL/Parser.h>
#include <LibHTTP/Header.h>
#include <LibHTTP/HeaderList.h>
#include <LibWeb/Page/DerpBirdValueProtocol.h>
#include <LibWebView/Application.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/FileDownloader.h>
#include <LibWebView/ViewImplementation.h>
#include <LibWebView/WebContentPage.h>
#include <LibWebView/WebContentClient.h>
#include <memory>

namespace Ladybird {

class DerpBirdScriptDownloads final : public Weakable<DerpBirdScriptDownloads>, public WebView::FileDownloaderObserver {
public:
    using Protocol = Web::DerpBirdValueProtocol;
    using Completion = Function<void(ErrorOr<ByteBuffer>)>;
    DerpBirdScriptDownloads() = default;
    ~DerpBirdScriptDownloads() { shutdown(); }
    Function<NonnullRefPtr<Core::Promise<LexicalPath>>(ByteString const&)> choose_path;
    void prune()
    {
        auto now = MonotonicTime::now();
        auto& downloader = WebView::Application::the().file_downloader();
        m_entries.remove_all_matching([&](auto const&, auto const& value) {
            if (!value->valid())
                return true;
            if (!value->pending && is_terminal(*value, downloader)) {
                if (!value->done_at.has_value())
                    value->done_at = now;
                else if ((now - *value->done_at) >= AK::Duration::from_seconds(5))
                    return true;
            }
            return false;
        });
    }
    void shutdown()
    {
        if (m_delivery_timer) m_delivery_timer->stop();
        if (m_prune_timer) m_prune_timer->stop();
        m_dirty_ids.clear();
        m_entries.clear();
    }
    ErrorOr<void> dispatch(WebView::WebContentPage& page, String const& token, Protocol::Request const& request,
        Function<bool()> valid, Completion completion)
    {
        auto key = TRY(String::formatted("{}:{}", token, request.key));
        prune();
        auto& app = WebView::Application::the();
        auto& downloader = app.file_downloader();
        if (request.method == Protocol::Method::Download || request.method == Protocol::Method::DownloadLegacy) {
            if (m_entries.size() >= 64) {
                m_entries.remove_all_matching([&](auto const&, auto const& value) {
                    return !value->pending && is_terminal(*value, downloader);
                });
            }
            if (m_entries.size() >= 64 || m_entries.contains(key)) return Error::from_string_literal("Too many or duplicate userscript downloads");
            auto json = TRY(JsonValue::from_string(request.updates[0].value->bytes()));
            if (!json.is_object()) return Error::from_string_literal("Invalid download options");
            auto const& options = json.as_object();
            auto text = options.get_string("url"sv);
            auto url = text.has_value() ? URL::Parser::basic_parse(*text) : Optional<URL::URL> {};
            if (!url.has_value() || !url->username().is_empty() || !url->password().is_empty())
                return Error::from_string_literal("Unsupported userscript download URL");
            Optional<u64> blob_size;
            if (options.has("blobSize"sv)) {
                blob_size = options.get_integer<u64>("blobSize"sv);
                if (!blob_size.has_value() || *blob_size > 9007199254740991ULL) return Error::from_string_literal("Invalid Blob download size");
            }
            // Producer downloads never fetch this URL: it identifies the source
            // document, which may itself be a blob or local page.
            if (!blob_size.has_value() && !url->scheme().is_one_of("http"sv, "https"sv))
                return Error::from_string_literal("Unsupported userscript download URL");
            RefPtr<HTTP::HeaderList> headers;
            if (options.has("headers"sv)) {
                auto fields = options.get_object("headers"sv);
                if (!fields.has_value() || fields->size() > 128) return Error::from_string_literal("Invalid download headers");
                headers = HTTP::HeaderList::create();
                Optional<Error> error;
                fields->for_each_member([&](auto const& name, auto const& value) {
                    if (error.has_value()) return;
                    if (!value.is_string() || !HTTP::is_header_name(name) || !HTTP::is_header_value(value.as_string())) {
                        error = Error::from_string_literal("Invalid download header"); return;
                    }
                    HTTP::Header header { name.to_byte_string(), value.as_string().to_byte_string() };
                    // Byte ranges and validators are owned by FileDownloader.
                    if (HTTP::is_forbidden_request_header(header.name, header.value) || header.name.equals_ignoring_ascii_case("Range"sv)
                        || header.name.equals_ignoring_ascii_case("If-Range"sv) || header.name.equals_ignoring_ascii_case("If-Match"sv)
                        || header.name.equals_ignoring_ascii_case("If-None-Match"sv) || header.name.equals_ignoring_ascii_case("If-Modified-Since"sv)
                        || header.name.equals_ignoring_ascii_case("If-Unmodified-Since"sv)) {
                        error = Error::from_string_literal("Forbidden or downloader-owned header"); return;
                    }
                    headers->set(move(header));
                });
                if (error.has_value()) return error.release_value();
            }
            auto conflict = options.get_string("conflictAction"sv).value_or("uniquify"_string);
            if (!conflict.is_one_of("uniquify"sv, "overwrite"sv, "prompt"sv)) return Error::from_string_literal("Invalid download conflict mode");
            if (options.has("saveAs"sv) && !options.get_bool("saveAs"sv).has_value()) return Error::from_string_literal("Invalid saveAs option");
            auto suggested = url->basename();
            if (suggested.is_empty()) suggested = "download";
            auto name = options.get_string("name"sv).value_or(TRY(String::from_utf8(suggested.view())));
            auto bytes = name.bytes_as_string_view();
            if (bytes.is_empty() || bytes.length() > 240 || bytes == "."sv || bytes == ".."sv
                || bytes.contains('/') || bytes.contains('\\')) return Error::from_string_literal("Download name must be a filename");
            for (auto ch : bytes) if (static_cast<u8>(ch) < 32 || ch == 127) return Error::from_string_literal("Invalid download filename");
            auto is_private = page.client().session().is_private();
            Optional<URL::URL> page_url;
            Optional<u64> source_view_id;
            if (auto* view = page.view_if_exists()) {
                page_url = view->url();
                source_view_id = view->view_id();
            } else if (page.has_traversable()) {
                page_url = page.traversable().active_document_url();
            }
            if (!blob_size.has_value() && page_url.has_value()
                && page_url->scheme().is_one_of("http"sv, "https"sv)
                && !page_url->origin().is_opaque()
                && !(page_url->scheme() == "https"sv && url->scheme() == "http"sv)) {
                if (!headers)
                    headers = HTTP::HeaderList::create();
                headers->set({ "Referer"sv, ByteString::formatted("{}/", page_url->origin().serialize()) });
            }
            Optional<ByteString> site_host;
            if (is_private == WebView::IsPrivate::No) {
                if (page_url.has_value() && page_url->scheme().is_one_of("http"sv, "https"sv) && !page_url->serialized_host().is_empty())
                    site_host = ByteString { page_url->serialized_host() };
                else if (url->scheme().is_one_of("http"sv, "https"sv) && !url->serialized_host().is_empty())
                    site_host = ByteString { url->serialized_host() };
            }
            auto entry = std::make_shared<Entry>(move(valid));
            entry->blob_size = blob_size;
            entry->downloader = downloader.make_weak_ptr();
            m_entries.set(key, entry);
            bool chosen = options.get_bool("saveAs"sv).value_or(false) || conflict == "prompt"sv;
            auto start = [self = make_weak_ptr(), entry, key, headers = move(headers), url = *url, chosen, is_private, source_view_id](ErrorOr<LexicalPath> path) mutable {
                if (!self || !entry->valid() || entry->canceled) return;
                if (path.is_error()) {
                    if (auto formatted = String::formatted("{}", path.error()); !formatted.is_error())
                        entry->failure = formatted.release_value();
                    else
                        entry->failure = "Download failed"_string;
                    entry->done_at = MonotonicTime::now();
                    self->schedule_prune();
                    self->deliver(key, entry, true);
                    return;
                }
                // Only allow replacing an existing destination when the user
                // explicitly confirmed it via a Save-As / prompt picker.
                auto replace = chosen && FileSystem::exists(path.value().string())
                    ? WebView::FileDownloader::MayReplaceDestination::Yes : WebView::FileDownloader::MayReplaceDestination::No;
                auto& downloader = WebView::Application::the().file_downloader();
                entry->id = entry->blob_size.has_value()
                    ? downloader.start_download(is_private, url, path.release_value(), entry->blob_size, replace, source_view_id)
                    : downloader.download_file(is_private, url, path.release_value(), replace, move(headers), source_view_id);
                if (entry->blob_size.has_value()) downloader.enable_producer_pause(*entry->id);
                self->deliver(key, entry, true);
            };
            // Acknowledge the handle before awaiting a potentially long-lived picker.
            auto lifetime = make_weak_ptr();
            completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
            if (!lifetime || !entry->valid() || entry->canceled) return {};
            if (chosen) {
                auto shared = std::make_shared<decltype(start)>(move(start));
                Optional<ByteString> initial_directory;
                if (site_host.has_value())
                    initial_directory = app.download_directory_for_site(site_host->view());
                auto picker = choose_path ? choose_path(ByteString(bytes)) : app.path_for_downloaded_file(ByteString(bytes), move(initial_directory));
                picker->when_resolved([shared, site_host = move(site_host), is_private](auto const& path) {
                    if (site_host.has_value() && is_private == WebView::IsPrivate::No)
                        WebView::Application::the().set_download_directory_for_site(site_host->view(), ByteString { path.dirname() });
                    (*shared)(path);
                })
                    .when_rejected([shared](auto const&) { (*shared)(Error::from_string_literal("Download canceled by user")); });
            } else {
                Optional<StringView> site_view = site_host.has_value() ? Optional<StringView> { site_host->view() } : Optional<StringView> {};
                auto path = app.default_path_for_downloaded_file_for_site(ByteString(bytes), site_view);
                start(move(path));
            }
            return {};
        }
        auto maybe_entry = m_entries.get(key);
        if (!maybe_entry.has_value()) return Error::from_string_literal("Unknown userscript download");
        auto entry = *maybe_entry;
        if (request.method == Protocol::Method::DownloadAbort) {
            entry->canceled = true;
            entry->done_at = MonotonicTime::now();
            if (entry->id.has_value()) downloader.cancel_download(*entry->id);
            if (!deliver(key, entry, true))
                schedule_prune();
            completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
            return {};
        }
        if (request.method == Protocol::Method::DownloadChunk || request.method == Protocol::Method::DownloadFinish) {
            if (!entry->blob_size.has_value() || !entry->id.has_value()) return Error::from_string_literal("Blob transfer is not ready");
            auto status = downloader.download(*entry->id);
            // Resuming makes the last segment's end explicit. Appending its
            // final bytes can therefore complete the native download before
            // the producer sends Finish. Acknowledge that exact completed
            // transfer; never accept extra chunks or incomplete producers.
            if (request.method == Protocol::Method::DownloadFinish && status.has_value()
                && status->status == WebView::FileDownloader::DownloadStatus::Completed
                && entry->written == *entry->blob_size) {
                completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                return {};
            }
            if (status.has_value() && status->status == WebView::FileDownloader::DownloadStatus::Paused) {
                // Do not retain chunks or hold an IPC request while a user pauses indefinitely.
                completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 1 }));
                return {};
            }
            if (!status.has_value() || status->status != WebView::FileDownloader::DownloadStatus::InProgress)
                return Error::from_string_literal("Blob download is no longer active");
            if (request.method == Protocol::Method::DownloadChunk) {
                auto bytes = request.updates[0].value->bytes();
                if (bytes.size() > *entry->blob_size - entry->written) return Error::from_string_literal("Blob download exceeds declared size");
                downloader.append_download_data(*entry->id, bytes);
                entry->written += bytes.size();
            } else {
                if (entry->written != *entry->blob_size) return Error::from_string_literal("Incomplete Blob download");
                downloader.finish_download(*entry->id);
            }
            completion(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
            return {};
        }
        if (entry->pending) return Error::from_string_literal("Download already has a progress observer");
        entry->pending = move(completion);
        if (deliver(key, entry)) return {};
        // Bound the long poll below the IPC deadline. No periodic JS polling.
        entry->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(20000), [self = make_weak_ptr(), key, weak = std::weak_ptr<Entry>(entry)] {
            if (auto item = weak.lock(); self && item && item->pending) {
                auto timer = item->timer;
                self->deliver(key, item, true);
            }
        });
        entry->timer->start();
        return {};
    }
private:
    struct Entry {
        explicit Entry(Function<bool()> valid) : valid(move(valid)) { }
        ~Entry() {
            if (timer) timer->stop();
            if (blob_size.has_value() && id.has_value() && downloader) downloader->cancel_download(*id);
        }
        WeakPtr<WebView::FileDownloader> downloader;
        Optional<u64> blob_size;
        u64 written { 0 };
        bool canceled { false };
        Optional<String> failure;
        Optional<MonotonicTime> done_at;
        Function<bool()> valid;
        RefPtr<Core::Timer> timer;
        Optional<u64> id;
        Completion pending;
        String last;
    };
    static bool is_terminal(Entry const& entry, WebView::FileDownloader const& downloader)
    {
        if (entry.canceled || entry.failure.has_value())
            return true;
        if (!entry.id.has_value())
            return false;
        auto download = downloader.download(*entry.id);
        return !download.has_value() || !WebView::FileDownloader::status_is_active(download->status);
    }
    void schedule_prune()
    {
        if (!m_prune_timer) {
            m_prune_timer = Core::Timer::create_single_shot(AK::Duration::from_seconds(5), [self = make_weak_ptr()] {
                if (self)
                    self->prune();
            });
        }
        if (!m_prune_timer->is_active())
            m_prune_timer->start();
    }
    bool deliver(String const& key, std::shared_ptr<Entry> const& entry, bool force = false)
    {
        if (!entry->pending) return false;
        if (!entry->valid()) { m_entries.remove(key); entry->pending = nullptr; return true; }
        auto download = entry->id.has_value() ? WebView::Application::the().file_downloader().download(*entry->id)
            : Optional<WebView::FileDownloader::Download const&> {};
        JsonObject state;
        bool terminal = true;
        if (download.has_value()) {
            using Status = WebView::FileDownloader::DownloadStatus;
            auto const& item = *download;
            auto status = item.status == Status::Completed ? "completed"sv : item.status == Status::Failed ? "failed"sv
                : item.status == Status::Canceled ? "canceled"sv : item.status == Status::Paused ? "paused"sv : "progress"sv;
            terminal = !WebView::FileDownloader::status_is_active(item.status);
            state.set("status"sv, status);
            state.set("loaded"sv, item.downloaded_size);
            state.set("total"sv, item.total_size.value_or(0));
            state.set("lengthComputable"sv, item.total_size.has_value());
            if (item.error.has_value()) state.set("message"sv, *item.error);
        } else {
            // A handle with an assigned ID was already started. Removing it
            // from the download manager must finish the observer, not turn it
            // back into an indefinitely pending file picker.
            bool removed = entry->id.has_value();
            terminal = removed || entry->canceled || entry->failure.has_value();
            state.set("status"sv, entry->canceled || removed ? "canceled"sv : entry->failure.has_value() ? "failed"sv : "waiting"sv);
            if (entry->failure.has_value()) state.set("message"sv, *entry->failure);
        }
        auto json = JsonValue(move(state)).serialized();
        if (!force && json == entry->last) return false;
        entry->last = json;
        if (entry->timer) { entry->timer->stop(); entry->timer = nullptr; }
        auto done = move(entry->pending);
        if (terminal) m_entries.remove(key);
        auto payload = ByteBuffer::copy(json.bytes());
        if (payload.is_error())
            done(payload.release_error());
        else
            done(Protocol::encode(Protocol::Response { Protocol::Kind::Network, {}, payload.release_value(), {}, 0 }));
        return true;
    }
    void download_updated(WebView::FileDownloader::Download const& download) override { changed(download.id); }
    void download_removed(u64 id, WebView::IsPrivate) override { changed(id); }
    void changed(u64 id)
    {
        // Ignore unrelated browser downloads and avoid re-entering FileDownloader maps.
        bool matched = false;
        for (auto const& [_, entry] : m_entries) {
            if (entry->id == id) {
                matched = true;
                break;
            }
        }
        if (!matched)
            return;
        m_dirty_ids.set(id);
        if (!m_delivery_timer) {
            m_delivery_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(50), [self = make_weak_ptr()] {
                if (!self) return;
                auto dirty = move(self->m_dirty_ids);
                auto& downloader = WebView::Application::the().file_downloader();
                bool has_unobserved_terminal = false;
                auto entries = self->m_entries;
                for (auto const& [key, entry] : entries) {
                    if (!self) return;
                    if (!entry->id.has_value() || !dirty.contains(*entry->id))
                        continue;
                    if (!self->deliver(key, entry) && !entry->pending && is_terminal(*entry, downloader)) {
                        if (!entry->done_at.has_value())
                            entry->done_at = MonotonicTime::now();
                        has_unobserved_terminal = true;
                    }
                }
                if (self && has_unobserved_terminal)
                    self->schedule_prune();
            });
        }
        if (!m_delivery_timer->is_active())
            m_delivery_timer->start();
    }
    HashTable<u64> m_dirty_ids;
    RefPtr<Core::Timer> m_delivery_timer;
    RefPtr<Core::Timer> m_prune_timer;
    HashMap<String, std::shared_ptr<Entry>> m_entries;
};
}
