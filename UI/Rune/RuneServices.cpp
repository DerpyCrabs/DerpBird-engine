/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneServices.h"

#include <AK/JsonArray.h>
#include <AK/LexicalPath.h>
#include <AK/QuickSort.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Process.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/ImageFormats/PNGLoader.h>
#include <LibHTTP/Proxy.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace Ladybird {

RuneServices::RuneServices(HubServerEndpoint::Proxy& hub, Downloads const& downloads)
    : m_hub(hub)
    , m_downloads(downloads)
{
    m_download_timer->set_single_shot(true);
    m_download_timer->on_timeout = [this] { notify_change(); };
}

RuneServices::~RuneServices()
{
    on_remove_thumbnail = nullptr;
    m_download_timer->stop();
    clear_thumbnails();
    reap_orphaned_pids();
    if (m_sigchld_handler)
        Core::EventLoop::unregister_signal(m_sigchld_handler);
}

void RuneServices::start(Hub::InitialState const& state, bool is_private)
{
    m_is_private = is_private;
    m_profile_is_temporary = state.profile_is_temporary;

    m_download_timer->stop();
    clear_thumbnails();
    m_download_positions.clear();
    m_publish_all_downloads = true;
    m_changed_downloads.clear();

    m_proxy_undo_snapshot.clear();
    m_proxy_undo_message = {};
    m_proxy_profile = "direct"_string;

    (void)apply_settings_json(state.settings_json);
    refresh_proxy_profile();
}

String RuneServices::normalize_video_super_resolution_mode(StringView mode)
{
    if (mode == "off"sv)
        return "off"_string;
    if (mode == "low"sv)
        return "low"_string;
    if (mode == "medium"sv)
        return "medium"_string;
    if (mode == "high"sv)
        return "high"_string;
    if (mode == "ultra"sv)
        return "ultra"_string;
    return "adaptive"_string;
}

void RuneServices::notify_change()
{
    if (on_change)
        on_change();
}

void RuneServices::push_json(u32 kind, String const& payload)
{
    if (on_push_json)
        on_push_json(kind, payload);
}

void RuneServices::report_error(StringView message)
{
    push_json(PUSH_ERROR_TOAST, String::from_utf8_with_replacement_character(message, String::WithBOMHandling::No));
}

void RuneServices::send_request(u64 view_id, String method, JsonValue payload, Function<void(ErrorOr<JsonValue>)> completion)
{
    if (!on_request) {
        if (completion)
            completion(Error::from_string_literal("Hub request channel unavailable"));
        return;
    }
    on_request(view_id, move(method), move(payload), move(completion));
}

bool RuneServices::has_unresumable_downloads() const
{
    for (auto const& [_, download] : m_downloads) {
        if (WebView::FileDownloader::status_is_active(download.status) && !download.can_resume)
            return true;
    }
    return false;
}

void RuneServices::show_downloads()
{
    push_json(PUSH_SHOW_DOWNLOADS, String {});
}

void RuneServices::download_updated(Hub::DownloadState const& file, Hub::DownloadState const* previous)
{
    auto moved = previous && previous->is_private != file.is_private;
    if (!moved && file.is_private != privacy())
        return;
    if (previous && (moved || previous->destination != file.destination || file.status != WebView::FileDownloader::DownloadStatus::Completed))
        invalidate_download_thumbnail(file.id);
    if (!previous || moved)
        m_publish_all_downloads = true;
    else
        m_changed_downloads.set(file.id);

    if (!previous || moved || previous->status != file.status) {
        m_download_timer->stop();
        notify_change();
    } else if (!m_download_timer->is_active()) {
        m_download_timer->start(AK::Duration::from_milliseconds(150));
    }
}

void RuneServices::download_removed(u64 id, WebView::IsPrivate is_private)
{
    m_changed_downloads.remove(id);
    invalidate_download_thumbnail(id);
    if (is_private == privacy()) {
        m_publish_all_downloads = true;
        // A history clear can remove hundreds of rows in a single event loop turn.
        m_download_timer->start(AK::Duration::from_milliseconds(16));
    }
}

void RuneServices::video_super_resolution_status_changed(bool available, bool active, u8 effective_quality, u32 input_width, u32 input_height, u32 output_width, u32 output_height, double cost_ms)
{
    bool changed = m_vsr_status.available != available
        || m_vsr_status.active != active
        || (active
            && (m_vsr_status.effective_quality != effective_quality
                || m_vsr_status.input_width != input_width
                || m_vsr_status.input_height != input_height
                || m_vsr_status.output_width != output_width
                || m_vsr_status.output_height != output_height));

    m_vsr_status = {
        .available = available,
        .active = active,
        .effective_quality = effective_quality,
        .input_width = input_width,
        .input_height = input_height,
        .output_width = output_width,
        .output_height = output_height,
        .cost_ms = cost_ms,
    };

    if (changed)
        notify_change();
}

void RuneServices::settings_changed(ByteString settings_json, u64 last_applied_change_id)
{
    if (last_applied_change_id < m_settings_change_id)
        return;
    if (apply_settings_json(settings_json))
        notify_change();
}

bool RuneServices::apply_settings_json(StringView settings_json)
{
    if (settings_json.is_empty())
        return false;
    auto parsed = JsonValue::from_string(settings_json);
    if (parsed.is_error() || !parsed.value().is_object())
        return false;

    String next_mode = "adaptive"_string;
    if (auto config_variables = parsed.value().as_object().get_object("configVariables"sv); config_variables.has_value()) {
        if (auto vsr = config_variables->get_string("media.video_super_resolution"sv); vsr.has_value())
            next_mode = normalize_video_super_resolution_mode(*vsr);
    }

    if (next_mode == m_vsr_mode)
        return false;
    m_vsr_mode = move(next_mode);
    return true;
}

Hub::DownloadState const* RuneServices::find_download(u64 id) const
{
    if (auto download = m_downloads.get(id); download.has_value())
        return &*download;
    return nullptr;
}

void RuneServices::ensure_sigchld_handler()
{
    if (m_sigchld_handler)
        return;
    m_sigchld_handler = Core::EventLoop::register_signal(SIGCHLD, [self = make_weak_ptr()](int) {
        if (self)
            self->reap_thumbnail_jobs();
    });
}

void RuneServices::reap_orphaned_pids()
{
    for (size_t i = m_orphaned_pids.size(); i-- > 0;) {
        pid_t pid = m_orphaned_pids[i];
        int status = 0;
        pid_t result = -1;
        do {
            result = ::waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == pid || (result < 0 && errno == ECHILD))
            m_orphaned_pids.remove(i);
    }
}

void RuneServices::open_path(ByteString const& path)
{
    if (path.is_empty() || !FileSystem::exists(path)) {
        report_error("Downloaded file is no longer available"sv);
        return;
    }
    ensure_sigchld_handler();
    Array<ByteString, 1> arguments { path };
    Core::ProcessSpawnOptions options {
        .name = "xdg-open"sv,
        .executable = "xdg-open"sv,
        .search_for_executable_in_path = true,
        .arguments = arguments.span(),
    };
    auto spawned = Core::Process::spawn(options);
    if (spawned.is_error()) {
        report_error("Unable to open downloaded file"sv);
        return;
    }
    if (auto pid = spawned.value().pid(); pid > 0)
        m_orphaned_pids.append(pid);
    reap_orphaned_pids();
}

bool RuneServices::handle_local_drag(JsonObject const& data)
{
    if (data.get_string("type"sv) != "download.action"sv || data.get_string("action"sv) != "drag"sv)
        return false;
    auto id = data.get_string("id"sv).value_or(String {}).to_number<u64>();
    auto* file = id.has_value() ? find_download(*id) : nullptr;
    if (file && file->is_private == privacy() && file->status == WebView::FileDownloader::DownloadStatus::Completed
        && FileSystem::is_regular_file(file->destination) && on_drag)
        on_drag(file->destination);
    return true;
}

void RuneServices::handle_download_action(JsonObject const& data)
{
    auto action = data.get_string("action"sv).value_or(String {});
    if (action == "clear"sv) {
        m_hub.async_prune_inactive_downloads(privacy());
        return;
    }

    auto id = data.get_string("id"sv).value_or(String {}).to_number<u64>();
    if (!id.has_value()) {
        report_error("Invalid download ID"sv);
        return;
    }

    auto const* file = find_download(*id);
    if (!file || file->is_private != privacy()) {
        report_error("Download no longer available"sv);
        return;
    }

    using Status = WebView::FileDownloader::DownloadStatus;
    if (action == "pause"sv && file->can_resume && file->status == Status::InProgress) {
        m_hub.async_pause_download(*id);
    } else if (action == "resume"sv && file->can_resume && (file->status == Status::Paused || file->status == Status::Failed)) {
        m_hub.async_resume_download(*id);
    } else if (action == "retry"sv && file->can_retry && (file->status == Status::Failed || file->status == Status::Canceled)) {
        m_hub.async_retry_download(*id);
    } else if (action == "cancel"sv && WebView::FileDownloader::status_is_active(file->status)) {
        m_hub.async_cancel_download(*id);
    } else if (action == "remove"sv && !WebView::FileDownloader::status_is_active(file->status)) {
        m_hub.async_remove_inactive_download(*id);
    } else if (action == "open"sv && file->status == Status::Completed) {
        open_path(file->destination);
    } else if (action == "reveal"sv && file->status == Status::Completed) {
        open_path(LexicalPath { file->destination }.dirname());
    } else if (file->status == Status::Completed && action == "thumbnail"sv) {
        request_download_thumbnail(*file);
        return;
    } else {
        report_error("Unknown download action"sv);
    }
}

String RuneServices::thumbnail_key_for_download(u64 id)
{
    return MUST(String::formatted("download-thumb:{}"sv, id));
}

void RuneServices::request_download_thumbnail(Hub::DownloadState const& file)
{
    if (!on_thumbnail)
        return;
    if (file.destination.is_empty() || !FileSystem::is_regular_file(file.destination))
        return;
    if (m_download_thumbnails.contains(file.id) || m_thumbnail_jobs.contains(file.id))
        return;

    if (m_thumbnail_jobs.size() >= MAX_CONCURRENT_THUMBNAIL_JOBS) {
        if (!m_pending_thumbnail_ids.contains_slow(file.id) && m_pending_thumbnail_ids.size() < MAX_PENDING_THUMBNAIL_JOBS)
            m_pending_thumbnail_ids.append(file.id);
        return;
    }

    start_thumbnail_job(file);
}

void RuneServices::start_thumbnail_job(Hub::DownloadState const& file)
{
    if (file.destination.is_empty() || !FileSystem::is_regular_file(file.destination))
        return;

    ensure_sigchld_handler();

    auto stdout_pipe_or_error = Core::System::pipe2(O_CLOEXEC | O_NONBLOCK);
    if (stdout_pipe_or_error.is_error())
        return;
    auto stdout_pipe = stdout_pipe_or_error.release_value();

    Array<ByteString, 24> arguments {
        "-nostdin"sv,
        "-loglevel"sv, "error"sv,
        "-protocol_whitelist"sv, "file"sv,
        "-format_whitelist"sv, "image2,png_pipe,jpeg_pipe,gif,webp_pipe,bmp_pipe,mov,matroska,avi"sv,
        "-threads"sv, "1"sv,
        "-i"sv, ByteString::formatted("file:{}", file.destination),
        "-map"sv, "0:v:0"sv,
        "-frames:v"sv, "1"sv,
        "-vf"sv, "scale=64:64:force_original_aspect_ratio=decrease"sv,
        "-threads"sv, "1"sv,
        "-f"sv, "image2pipe"sv,
        "-c:v"sv, "png"sv,
        "pipe:1"sv,
    };

    Core::ProcessSpawnOptions options {
        .name = "ffmpeg"sv,
        .executable = "ffmpeg"sv,
        .search_for_executable_in_path = true,
        .die_with_parent = true,
        .arguments = arguments.span(),
        .standard_input = Core::StandardStream::null_device(),
        .standard_output = Core::StandardStream::handle(stdout_pipe[1]),
        .standard_error = Core::StandardStream::null_device(),
    };

    auto spawned = Core::Process::spawn(options);
    if (spawned.is_error())
        return;
    auto pid = spawned.value().pid();

    auto read_handle = move(stdout_pipe[0]);
    stdout_pipe[1].close();

    auto notifier = Core::Notifier::construct(read_handle.fd(), Core::Notifier::Type::Read);
    auto timeout = Core::Timer::create();
    timeout->set_single_shot(true);

    u64 id = file.id;
    notifier->on_activation = [self = make_weak_ptr(), id] {
        if (!self)
            return;
        auto it = self->m_thumbnail_jobs.find(id);
        if (it == self->m_thumbnail_jobs.end())
            return;
        NonnullRefPtr<Core::Notifier> notifier_guard = it->value->notifier;
        self->drain_thumbnail_stdout(*it->value);
        if (it->value->eof)
            self->check_thumbnail_job_completion(id);
    };
    timeout->on_timeout = [self = make_weak_ptr(), id] {
        if (!self)
            return;
        auto it = self->m_thumbnail_jobs.find(id);
        if (it == self->m_thumbnail_jobs.end())
            return;
        NonnullRefPtr<Core::Timer> timer_guard = it->value->timeout;
        self->cancel_thumbnail_job(id);
        self->pump_pending_thumbnails();
    };
    timeout->start(AK::Duration::from_milliseconds(THUMBNAIL_TIMEOUT_MS));

    auto job = make<ThumbnailJob>(id, pid, move(read_handle), move(notifier), move(timeout));
    m_thumbnail_jobs.set(id, move(job));
}

void RuneServices::pump_pending_thumbnails()
{
    using Status = WebView::FileDownloader::DownloadStatus;
    while (m_thumbnail_jobs.size() < MAX_CONCURRENT_THUMBNAIL_JOBS && !m_pending_thumbnail_ids.is_empty()) {
        u64 next_id = m_pending_thumbnail_ids.take_first();
        if (m_download_thumbnails.contains(next_id) || m_thumbnail_jobs.contains(next_id))
            continue;
        auto const* file = find_download(next_id);
        if (!file || file->is_private != privacy() || file->status != Status::Completed)
            continue;
        start_thumbnail_job(*file);
    }
}

void RuneServices::drain_thumbnail_stdout(ThumbnailJob& job)
{
    if (job.eof || !job.stdout_pipe.is_valid())
        return;

    u8 chunk[8192];
    for (;;) {
        auto n = ::read(job.stdout_pipe.fd(), chunk, sizeof(chunk));
        if (n > 0) {
            auto count = static_cast<size_t>(n);
            if (count > MAX_THUMBNAIL_PNG_BYTES - job.png_bytes.size() || job.png_bytes.try_append(chunk, count).is_error()) {
                job.failed = true;
                job.eof = true;
                job.notifier->set_enabled(false);
                job.stdout_pipe.close();
                if (!job.exited && job.pid > 0)
                    (void)Core::Process::terminate_process(job.pid, Core::Process::TerminationMode::Forceful);
                return;
            }
            continue;
        }
        if (n == 0) {
            job.eof = true;
            job.notifier->set_enabled(false);
            job.stdout_pipe.close();
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN)
            return;
        job.failed = true;
        job.eof = true;
        job.notifier->set_enabled(false);
        job.stdout_pipe.close();
        return;
    }
}

void RuneServices::reap_thumbnail_jobs()
{
    reap_orphaned_pids();

    Vector<u64> completed_ids;
    for (auto& [id, job] : m_thumbnail_jobs) {
        if (!job->exited && job->pid > 0) {
            int status = 0;
            pid_t result = -1;
            do {
                result = ::waitpid(job->pid, &status, WNOHANG);
            } while (result < 0 && errno == EINTR);

            if (result == job->pid) {
                job->exited = true;
                job->exit_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            } else if (result < 0 && errno == ECHILD) {
                job->exited = true;
                job->exit_ok = false;
            }
        }
        if (job->exited && !job->eof)
            drain_thumbnail_stdout(*job);
        if (job->exited && job->eof)
            completed_ids.append(id);
    }

    for (u64 id : completed_ids) {
        if (auto taken = m_thumbnail_jobs.take(id); taken.has_value())
            finish_thumbnail_job(taken.release_value());
    }
}

void RuneServices::check_thumbnail_job_completion(u64 id)
{
    auto it = m_thumbnail_jobs.find(id);
    if (it == m_thumbnail_jobs.end())
        return;
    auto& job = *it->value;
    if (!job.exited && job.pid > 0) {
        int status = 0;
        pid_t result = -1;
        do {
            result = ::waitpid(job.pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == job.pid) {
            job.exited = true;
            job.exit_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        } else if (result < 0 && errno == ECHILD) {
            job.exited = true;
            job.exit_ok = false;
        }
    }
    if (job.exited && job.eof) {
        if (auto taken = m_thumbnail_jobs.take(id); taken.has_value())
            finish_thumbnail_job(taken.release_value());
    }
}

void RuneServices::finish_thumbnail_job(NonnullOwnPtr<ThumbnailJob> job)
{
    job->timeout->stop();
    job->notifier->set_enabled(false);
    job->stdout_pipe.close();

    using Status = WebView::FileDownloader::DownloadStatus;
    if (!job->failed && job->exit_ok && !job->png_bytes.is_empty() && on_thumbnail) {
        auto const* file = find_download(job->id);
        if (file && file->is_private == privacy() && file->status == Status::Completed) {
            auto bytes = job->png_bytes.bytes();
            if (Gfx::PNGImageDecoderPlugin::sniff(bytes)) {
                auto decoder = Gfx::PNGImageDecoderPlugin::create(bytes);
                if (!decoder.is_error()) {
                    auto size = decoder.value()->size();
                    if (size.width() > 0 && size.height() > 0 && size.width() <= MAX_THUMBNAIL_DIMENSION && size.height() <= MAX_THUMBNAIL_DIMENSION) {
                        auto frame = decoder.value()->frame(0);
                        if (!frame.is_error()) {
                            auto const& bitmap = *frame.value().image;
                            if (bitmap.width() > 0 && bitmap.height() > 0 && bitmap.width() <= MAX_THUMBNAIL_DIMENSION && bitmap.height() <= MAX_THUMBNAIL_DIMENSION) {
                                auto key = thumbnail_key_for_download(job->id);
                                if (auto uploaded = on_thumbnail(key, bitmap); !uploaded.is_error()) {
                                    m_download_thumbnails.set(job->id, move(key));
                                    m_changed_downloads.set(job->id);
                                    notify_change();
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    pump_pending_thumbnails();
}

void RuneServices::cancel_thumbnail_job(u64 id)
{
    auto taken = m_thumbnail_jobs.take(id);
    if (!taken.has_value())
        return;
    auto& job = *taken.value();
    job.timeout->stop();
    job.notifier->set_enabled(false);
    job.stdout_pipe.close();
    if (!job.exited && job.pid > 0) {
        (void)Core::Process::terminate_process(job.pid, Core::Process::TerminationMode::Forceful);
        int status = 0;
        pid_t result = -1;
        do {
            result = ::waitpid(job.pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == 0) {
            ensure_sigchld_handler();
            m_orphaned_pids.append(job.pid);
        }
        job.exited = true;
    }
}

void RuneServices::invalidate_download_thumbnail(u64 id)
{
    m_pending_thumbnail_ids.remove_all_matching([&](u64 pending_id) { return pending_id == id; });
    cancel_thumbnail_job(id);
    if (auto key = m_download_thumbnails.take(id); key.has_value() && on_remove_thumbnail)
        on_remove_thumbnail(*key);
    pump_pending_thumbnails();
}

void RuneServices::clear_thumbnails()
{
    m_pending_thumbnail_ids.clear();
    Vector<u64> active_ids;
    for (auto const& [id, _] : m_thumbnail_jobs)
        active_ids.append(id);
    for (u64 id : active_ids)
        cancel_thumbnail_job(id);
    if (on_remove_thumbnail) {
        for (auto const& [_, key] : m_download_thumbnails)
            on_remove_thumbnail(key);
    }
    m_download_thumbnails.clear();
}

void RuneServices::refresh_proxy_profile()
{
    if (!on_request)
        return;
    send_request(0, "proxy.state"_string, JsonObject {}, [self = make_weak_ptr()](ErrorOr<JsonValue> result) {
        if (!self || result.is_error() || !result.value().is_object())
            return;
        auto active = result.value().as_object().get_string("active"sv).value_or("direct"_string);
        if (active != self->m_proxy_profile) {
            self->m_proxy_profile = move(active);
            self->notify_change();
        }
    });
}

void RuneServices::push_proxy_ui_state(u64 view_id)
{
    if (m_is_private || m_profile_is_temporary) {
        JsonObject err;
        err.set("error"sv, "Edit proxy settings in a regular persistent window"sv);
        push_json(PUSH_PROXY_UI, err.serialized());
        return;
    }

    send_request(0, "proxy.state"_string, JsonObject {}, [self = make_weak_ptr(), view_id](ErrorOr<JsonValue> state_res) {
        if (!self)
            return;
        if (state_res.is_error() || !state_res.value().is_object()) {
            JsonObject err;
            if (state_res.is_error())
                err.set("error"sv, String::from_utf8_with_replacement_character(state_res.error().string_literal(), String::WithBOMHandling::No));
            else
                err.set("error"sv, "Invalid proxy settings"sv);
            self->push_json(PUSH_PROXY_UI, err.serialized());
            return;
        }

        auto state = state_res.release_value().as_object();
        auto active = state.get_string("active"sv).value_or("direct"_string);
        if (active != self->m_proxy_profile) {
            self->m_proxy_profile = active;
            self->notify_change();
        }

        auto build_payload = [self, state = move(state)](Optional<JsonObject> site) {
            if (!self)
                return;
            JsonObject out;
            out.set("active"sv, state.get_string("active"sv).value_or("direct"_string));
            out.set("revision"sv, state.get_integer<u64>("revision"sv).value_or(0));
            if (!self->m_proxy_undo_message.is_empty() && self->m_proxy_undo_snapshot.has_value())
                out.set("undoMessage"sv, self->m_proxy_undo_message);
            else
                out.set("undoMessage"sv, ""sv);

            JsonArray profiles;
            if (auto options = state.get_object("options"sv); options.has_value()) {
                options->for_each_member([&](String const& key, JsonValue const& val) {
                    if (!key.bytes_as_string_view().starts_with("+"sv) || !val.is_object())
                        return;
                    auto const& obj = val.as_object();
                    JsonObject profile;
                    profile.set("name"sv, obj.get_string("name"sv).value_or(String::from_utf8_with_replacement_character(key.bytes_as_string_view().substring_view(1), String::WithBOMHandling::No)));
                    profile.set("profileType"sv, obj.get_string("profileType"sv).value_or("FixedProfile"_string));
                    if (auto color = obj.get_string("color"sv); color.has_value())
                        profile.set("color"sv, *color);
                    profiles.must_append(move(profile));
                });
            }
            out.set("profiles"sv, move(profiles));
            if (site.has_value())
                out.set("site"sv, move(*site));
            else
                out.set("site"sv, JsonValue {});
            self->push_json(PUSH_PROXY_UI, out.serialized());
        };

        if (view_id != 0) {
            if (auto desc = self->m_hub.try_view_description(view_id); !desc.is_error()) {
                auto const& url = desc.value().displayed_url;
                if (url.scheme().is_one_of("http"sv, "https"sv)) {
                    JsonObject req;
                    req.set("type"sv, "proxy.site"sv);
                    req.set("url"sv, url.serialize());
                    self->send_request(view_id, "proxy.site"_string, JsonValue { move(req) }, [self, build_payload = move(build_payload)](ErrorOr<JsonValue> site_res) mutable {
                        if (!self)
                            return;
                        if (!site_res.is_error() && site_res.value().is_object()) {
                            auto site = site_res.release_value().as_object();
                            if (auto profile = site.get_string("profile"sv); profile.has_value() && *profile != self->m_proxy_profile) {
                                self->m_proxy_profile = *profile;
                                self->notify_change();
                            }
                            build_payload(move(site));
                        } else {
                            build_payload({});
                        }
                    });
                    return;
                }
            }
        }

        build_payload({});
    });
}

void RuneServices::handle_proxy_action(String const& type, JsonObject const& cmd, u64 view_id)
{
    if (m_is_private || m_profile_is_temporary) {
        report_error("Edit proxy settings in a regular persistent window"sv);
        push_proxy_ui_state(view_id);
        return;
    }

    send_request(0, "proxy.state"_string, JsonObject {}, [self = make_weak_ptr(), type, cmd, view_id](ErrorOr<JsonValue> state_res) {
        if (!self)
            return;
        if (state_res.is_error() || !state_res.value().is_object()) {
            if (state_res.is_error())
                self->report_error(state_res.error().string_literal());
            else
                self->report_error("Invalid proxy settings"sv);
            self->push_proxy_ui_state(view_id);
            return;
        }

        auto state = state_res.release_value().as_object();
        auto prev_snapshot = state;
        JsonObject next = state;
        Optional<JsonObject> pending_undo_snapshot;
        String pending_undo_message;

        if (type == "proxy.ui-undo"sv) {
            if (!self->m_proxy_undo_snapshot.has_value()
                || self->m_proxy_undo_snapshot->get_integer<u64>("revision"sv).value_or(0) + 1 != state.get_integer<u64>("revision"sv).value_or(0)) {
                self->m_proxy_undo_snapshot.clear();
                self->m_proxy_undo_message = {};
                self->push_proxy_ui_state(view_id);
                return;
            }
            next = *self->m_proxy_undo_snapshot;
            next.set("revision"sv, state.get_integer<u64>("revision"sv).value_or(0));
        } else if (type == "proxy.ui-choose"sv) {
            auto profile = cmd.get_string("profile"sv).value_or("direct"_string);
            next.set("active"sv, profile);
            pending_undo_snapshot = move(prev_snapshot);
            pending_undo_message = MUST(String::formatted("Switched proxy to {}", profile));
        } else {
            auto host = cmd.get_string("host"sv).value_or(String {});
            bool enable = cmd.get_bool("enable"sv).value_or(true);
            auto active = state.get_string("active"sv).value_or("direct"_string);
            auto options = state.get_object("options"sv).value_or(JsonObject {});
            auto rules = options.get_object("-derpbirdDomainRules"sv).value_or(JsonObject {});
            if (!enable) {
                if (active == "direct"sv)
                    rules.remove(host);
                else
                    rules.set(host, "direct"_string);
                pending_undo_message = MUST(String::formatted("Bypassed proxy for {}", host));
            } else {
                auto desc = self->m_hub.try_view_description(view_id);
                if (desc.is_error())
                    return self->push_proxy_ui_state(view_id);
                auto url = desc.value().displayed_url;
                if (url.serialized_host() != host) {
                    // Failed subrequests can refer to a different host.
                    auto failed = URL::Parser::basic_parse(MUST(String::formatted("{}://{}/", url.scheme(), host)));
                    if (!failed.has_value() || failed->serialized_host() != host)
                        return self->push_proxy_ui_state(view_id);
                    url = failed.release_value();
                }
                // A switch profile can resolve straight back to direct. Test the
                // fixed endpoints with the same scheme and bypass rules as HTTP.
                String target_profile;
                options.for_each_member([&](String const& key, JsonValue const& value) {
                    if (!key.starts_with('+') || !value.is_object())
                        return;
                    auto const& profile = value.as_object();
                    auto name = profile.get_string("name"sv);
                    if (!name.has_value() || (!target_profile.is_empty() && *name != active)
                        || profile.get_string("profileType"sv) != "FixedProfile"sv)
                        return;
                    JsonObject candidate;
                    candidate.set("schemaVersion"sv, 2);
                    candidate.set(key, profile);
                    HTTP::ProxyConfiguration config;
                    if (!config.set_omega(move(candidate), *name).is_error() && config.proxy_for(url).has_value())
                        target_profile = *name;
                });
                if (target_profile.is_empty()) {
                    self->report_error("No fixed proxy profile can handle this domain. Check Manage profiles."sv);
                    return self->push_proxy_ui_state(view_id);
                }
                rules.set(host, target_profile);
                pending_undo_message = MUST(String::formatted("Proxied {} via {}", host, target_profile));
            }
            options.set("-derpbirdDomainRules"sv, move(rules));
            next.set("options"sv, move(options));
            pending_undo_snapshot = move(prev_snapshot);
        }

        self->send_request(0, "proxy.replace"_string, JsonValue { move(next) },
            [self, view_id, is_undo = (type == "proxy.ui-undo"sv), pending_undo_snapshot = move(pending_undo_snapshot), pending_undo_message = move(pending_undo_message)](ErrorOr<JsonValue> result) mutable {
                if (!self)
                    return;
                if (result.is_error()) {
                    self->report_error(result.error().string_literal());
                } else {
                    if (is_undo) {
                        self->m_proxy_undo_snapshot.clear();
                        self->m_proxy_undo_message = {};
                    } else {
                        self->m_proxy_undo_snapshot = move(pending_undo_snapshot);
                        self->m_proxy_undo_message = move(pending_undo_message);
                    }
                    if (result.value().is_object()) {
                        if (auto active = result.value().as_object().get_string("active"sv); active.has_value())
                            self->m_proxy_profile = *active;
                    }
                    self->notify_change();
                    if (view_id != 0)
                        self->m_hub.async_view_reload(view_id, WebView::BypassCache::No);
                }
                self->push_proxy_ui_state(view_id);
            });
    });
}

void RuneServices::handle_vsr_mode_command(JsonObject const& data)
{
    auto mode = data.get_string("mode"sv);
    if (!mode.has_value() || !mode->is_one_of("off"sv, "adaptive"sv, "low"sv, "medium"sv, "high"sv, "ultra"sv)) {
        report_error("Invalid video super resolution mode"sv);
        return;
    }

    m_vsr_mode = *mode;

    JsonObject config_variables;
    config_variables.set("media.video_super_resolution"sv, *mode);
    JsonObject changes;
    changes.set("configVariables"sv, move(config_variables));

    auto serialized = changes.serialized();
    m_settings_change_id = next_settings_change_id ? next_settings_change_id() : (m_settings_change_id + 1);
    m_hub.async_update_settings(m_settings_change_id, serialized.bytes_as_string_view());
    notify_change();
}

bool RuneServices::command(JsonObject const& data, u64 view_id)
{
    auto type = data.get_string("type"sv).value_or(String {});
    if (type.is_empty())
        return false;

    if (type == "download.action"sv) {
        handle_download_action(data);
        return true;
    }
    if (type == "proxy.ui-open"sv) {
        push_proxy_ui_state(view_id);
        return true;
    }
    if (type == "proxy.ui-choose"sv || type == "proxy.ui-toggle-domain"sv || type == "proxy.ui-undo"sv) {
        handle_proxy_action(type, data, view_id);
        return true;
    }
    if (type == "shell.set-video-super-resolution"sv) {
        handle_vsr_mode_command(data);
        return true;
    }
    return false;
}

void RuneServices::append_snapshot(JsonObject& state, bool incremental)
{
    JsonObject preferences = state.get_object("preferences"sv).value_or(JsonObject {});
    preferences.set("videoSuperResolution"sv, m_vsr_mode);
    state.set("preferences"sv, move(preferences));

    JsonObject vsr_status;
    vsr_status.set("available"sv, m_vsr_status.available);
    vsr_status.set("active"sv, m_vsr_status.active);
    vsr_status.set("effectiveQuality"sv, m_vsr_status.effective_quality);
    vsr_status.set("inputWidth"sv, m_vsr_status.input_width);
    vsr_status.set("inputHeight"sv, m_vsr_status.input_height);
    vsr_status.set("outputWidth"sv, m_vsr_status.output_width);
    vsr_status.set("outputHeight"sv, m_vsr_status.output_height);
    vsr_status.set("costMs"sv, m_vsr_status.cost_ms);
    state.set("videoSuperResolution"sv, move(vsr_status));

    state.set("proxyProfile"sv, m_proxy_profile);
    JsonArray downloads;
    if (!incremental || m_publish_all_downloads) {
        for (auto const& [_, file] : m_downloads) {
            if (file.is_private == privacy())
                downloads.must_append(download_snapshot(file));
        }
    } else {
        if (m_changed_downloads.is_empty())
            return;
        state.set("downloadPatch"sv, true);
        for (auto id : m_changed_downloads) {
            auto position = m_download_positions.get(id);
            auto const* file = find_download(id);
            if (!position.has_value() || !file || file->is_private != privacy())
                continue;
            auto row = download_snapshot(*file);
            row.set("index"sv, *position);
            downloads.must_append(move(row));
        }
    }
    state.set("downloads"sv, move(downloads));
}

void RuneServices::did_publish_downloads()
{
    if (m_publish_all_downloads) {
        // Index only the rows actually published to this window. A batch of
        // removals rebuilds the index once, at the end of the batch.
        m_download_positions.clear();
        for (auto const& [id, file] : m_downloads) {
            if (file.is_private == privacy())
                m_download_positions.set(id, m_download_positions.size());
        }
    }
    m_publish_all_downloads = false;
    m_changed_downloads.clear();
    m_download_timer->stop();
}

void RuneServices::append_download_toasts(JsonObject& state, HashTable<u64> const& ids) const
{
    JsonArray rows;
    auto sorted_ids = ids.values();
    quick_sort(sorted_ids);
    for (auto id : sorted_ids) {
        if (auto const* file = find_download(id); file && file->is_private == privacy())
            rows.must_append(download_snapshot(*file));
    }
    state.set("rows"sv, move(rows));
}

JsonObject RuneServices::download_snapshot(Hub::DownloadState const& file) const
{
    using Status = WebView::FileDownloader::DownloadStatus;
    LexicalPath destination { file.destination };
    JsonObject entry;
    entry.set("id"sv, String::number(file.id));
    entry.set("name"sv, String::from_utf8_with_replacement_character(destination.basename(), String::WithBOMHandling::No));
    entry.set("path"sv, String::from_utf8_with_replacement_character(destination.string().view(), String::WithBOMHandling::No));
    if (auto thumbnail_key = m_download_thumbnails.get(file.id); thumbnail_key.has_value() && !thumbnail_key->is_empty())
        entry.set("thumbnailKey"sv, *thumbnail_key);
    if (file.created_time > UnixDateTime {})
        entry.set("startedAt"sv, file.created_time.milliseconds_since_epoch());
    if (file.finished_time != UnixDateTime {})
        entry.set("finishedAt"sv, file.finished_time.milliseconds_since_epoch());
    entry.set("received"sv, file.downloaded_size);
    if (file.total_size.has_value())
        entry.set("total"sv, *file.total_size);
    entry.set("resumable"sv, file.can_resume);
    entry.set("retryable"sv, file.can_retry);
    switch (file.status) {
    case Status::InProgress:
        entry.set("status"sv, "Downloading"sv);
        break;
    case Status::Completed:
        entry.set("status"sv, "Finished"sv);
        break;
    case Status::Paused:
        entry.set("status"sv, "Paused"sv);
        break;
    case Status::Failed:
        entry.set("status"sv, "Failed"sv);
        break;
    case Status::Canceled:
        entry.set("status"sv, "Canceled"sv);
        break;
    }
    return entry;
}

} // namespace Ladybird
