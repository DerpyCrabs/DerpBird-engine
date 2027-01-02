/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibCore/Handle.h>
#include <LibCore/Notifier.h>
#include <LibCore/Timer.h>
#include <LibGfx/Bitmap.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/FileDownloader.h>
#include <sys/types.h>

namespace Ladybird {

class RuneServices final : public Weakable<RuneServices> {
    AK_MAKE_NONCOPYABLE(RuneServices);
    AK_MAKE_NONMOVABLE(RuneServices);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr u32 PUSH_PROXY_UI = 10u;
    static constexpr u32 PUSH_SHOW_DOWNLOADS = 16u;
    static constexpr u32 PUSH_ERROR_TOAST = 17u;

    using Downloads = OrderedHashMap<u64, Hub::DownloadState>;
    RuneServices(HubServerEndpoint::Proxy&, Downloads const&);
    ~RuneServices();

    void refresh_proxy_profile();
    void proxy_settings_applied()
    {
        m_proxy_undo_snapshot.clear();
        m_proxy_undo_message = {};
        refresh_proxy_profile();
    }
    void start(Hub::InitialState const& state, bool is_private);

    Function<void(u64, String, JsonValue, Function<void(ErrorOr<JsonValue>)>)> on_request;
    Function<void(u32, String const&)> on_push_json;
    Function<void()> on_change;
    Function<u64()> next_settings_change_id;
    // Uploads a decoded download thumbnail bitmap under `key` (e.g. `upload_image(m_ui, key, bitmap)`).
    // Once this succeeds, `append_snapshot` emits `thumbnailKey` for that download.
    Function<ErrorOr<u64>(StringView key, Gfx::Bitmap const& bitmap)> on_thumbnail;
    Function<void(StringView)> on_remove_thumbnail;

    bool command(JsonObject const& data, u64 view_id);
    void append_snapshot(JsonObject& state, bool incremental);
    void append_download_toasts(JsonObject&, HashTable<u64> const&) const;
    void did_publish_downloads();

    void show_downloads();
    bool has_unresumable_downloads() const;
    bool handle_local_drag(JsonObject const&);
    Function<void(ByteString const&)> on_drag;

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void download_updated(Hub::DownloadState const&, Hub::DownloadState const* previous);
    void download_removed(u64 id, WebView::IsPrivate is_private);
    void open_path(ByteString const& path);
    void video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms);
    void settings_changed(ByteString settings_json, u64 last_applied_change_id);

private:
    struct VideoSuperResolutionStatus {
        bool available { false };
        bool active { false };
        u8 effective_quality { 0 };
        u32 input_width { 0 };
        u32 input_height { 0 };
        u32 output_width { 0 };
        u32 output_height { 0 };
        double cost_ms { 0.0 };
    };

    struct ThumbnailJob {
        AK_MAKE_NONCOPYABLE(ThumbnailJob);
        AK_MAKE_NONMOVABLE(ThumbnailJob);

    public:
        AK_ALLOC_WITH_KMALLOC;

        ThumbnailJob(u64 download_id, pid_t process_id, Core::Handle pipe_read, NonnullRefPtr<Core::Notifier> read_notifier, NonnullRefPtr<Core::Timer> job_timeout)
            : id(download_id)
            , pid(process_id)
            , stdout_pipe(move(pipe_read))
            , notifier(move(read_notifier))
            , timeout(move(job_timeout))
        {
        }

        u64 id { 0 };
        pid_t pid { -1 };
        Core::Handle stdout_pipe;
        NonnullRefPtr<Core::Notifier> notifier;
        NonnullRefPtr<Core::Timer> timeout;
        ByteBuffer png_bytes;
        bool eof { false };
        bool exited { false };
        bool exit_ok { false };
        bool failed { false };
    };

    static constexpr size_t MAX_CONCURRENT_THUMBNAIL_JOBS = 4;
    static constexpr size_t MAX_PENDING_THUMBNAIL_JOBS = 32;
    static constexpr size_t MAX_THUMBNAIL_PNG_BYTES = 256 * 1024;
    static constexpr int MAX_THUMBNAIL_DIMENSION = 128;
    static constexpr i64 THUMBNAIL_TIMEOUT_MS = 10000;

    WebView::IsPrivate privacy() const { return m_is_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No; }
    static String normalize_video_super_resolution_mode(StringView mode);
    static String thumbnail_key_for_download(u64 id);

    void notify_change();
    void push_json(u32 kind, String const& payload);
    void report_error(StringView message);
    void send_request(u64 view_id, String method, JsonValue payload, Function<void(ErrorOr<JsonValue>)> completion);

    JsonObject download_snapshot(Hub::DownloadState const&) const;
    Hub::DownloadState const* find_download(u64 id) const;
    void handle_download_action(JsonObject const& data);

    void ensure_sigchld_handler();
    void reap_orphaned_pids();
    void request_download_thumbnail(Hub::DownloadState const& file);
    void start_thumbnail_job(Hub::DownloadState const& file);
    void pump_pending_thumbnails();
    void drain_thumbnail_stdout(ThumbnailJob& job);
    void reap_thumbnail_jobs();
    void check_thumbnail_job_completion(u64 id);
    void finish_thumbnail_job(NonnullOwnPtr<ThumbnailJob> job);
    void cancel_thumbnail_job(u64 id);
    void invalidate_download_thumbnail(u64 id);
    void clear_thumbnails();

    void push_proxy_ui_state(u64 view_id);
    void handle_proxy_action(String const& type, JsonObject const& cmd, u64 view_id);

    bool apply_settings_json(StringView settings_json);
    void handle_vsr_mode_command(JsonObject const& data);

    HubServerEndpoint::Proxy& m_hub;
    bool m_is_private { false };
    bool m_profile_is_temporary { false };

    Downloads const& m_downloads;
    HashMap<u64, size_t> m_download_positions;
    HashTable<u64> m_changed_downloads;
    bool m_publish_all_downloads { true };
    NonnullRefPtr<Core::Timer> m_download_timer { Core::Timer::create() };
    HashMap<u64, String> m_download_thumbnails;
    HashMap<u64, NonnullOwnPtr<ThumbnailJob>> m_thumbnail_jobs;
    Vector<u64> m_pending_thumbnail_ids;
    Vector<pid_t> m_orphaned_pids;
    int m_sigchld_handler { 0 };

    String m_proxy_profile { "direct"_string };
    Optional<JsonObject> m_proxy_undo_snapshot;
    String m_proxy_undo_message;

    VideoSuperResolutionStatus m_vsr_status;
    String m_vsr_mode { "adaptive"_string };
    u64 m_settings_change_id { 0 };
};

} // namespace Ladybird
