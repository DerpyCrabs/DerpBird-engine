/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Random.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <LibCore/BrowserVersion.h>
#include <LibWebView/CrashReport.h>
#include <LibWebView/CrashReportOutbox.h>
#include <LibWebView/CrashReportReview.h>
#include <LibWebView/CrashReportStore.h>
#include <LibWebView/Options.h>
#include <LibWebView/ReportDetail.h>
#include <LibWebView/ReportSubmission.h>
#include <LibWebView/ViewImplementation.h>

namespace Ladybird {

// Qt-free local crash report review & dialog backend for Rune windows.
//
// Mirrors Qt WebContentView + CrashReportReviewWidget behavior for crashed tabs:
// - Tracks per-view crash overlay and saved crash report metadata from Hub::ViewState.
// - Opens local crash reports via WebView::CrashReportReview for inspection before any
//   user-confirmed submission.
// - Retains local privacy: website URLs are never included by default (and never offered
//   for private windows), reports stay on device unless explicitly confirmed via a
//   per-step random dialog ID from local Rune UI input, and cancel stops sending or
//   dismisses without transmitting anything.
class RuneCrashReport {
    AK_MAKE_NONCOPYABLE(RuneCrashReport);
    AK_MAKE_NONMOVABLE(RuneCrashReport);

public:
    AK_ALLOC_WITH_KMALLOC;

    enum class Step : u8 {
        Closed,
        Review,
        ReportText,
        Sending,
        Sent,
        AlreadySending,
        Failed,
    };

    // Application-level crash report store setup (mirrors Qt Application::Application).
    static void configure_store(
        ByteString directory,
        bool initialize_browser_crash_handler = true,
        WebView::DisableSandbox disable_sandbox = WebView::DisableSandbox::No,
        WebView::CrashReportStore& store = WebView::CrashReportStore::the())
    {
        WebView::CrashReport::set_sandbox_is_disabled(disable_sandbox);
        store.set_directory(move(directory));
        if (initialize_browser_crash_handler) {
            if (auto result = store.initialize_browser_crash_handler(); result.is_error())
                warnln("Could not prepare UI crash reporting: {}", result.error());
        }
    }

    static void start_removing_expired_reports(WebView::CrashReportOutbox& outbox = WebView::CrashReportOutbox::the())
    {
        outbox.start_removing_expired_reports();
    }

    static void notify_crash_reports_changed(WebView::CrashReportOutbox& outbox = WebView::CrashReportOutbox::the())
    {
        outbox.reports_changed();
    }

    static int progress_percent(WebView::ReportSubmission::Stage stage)
    {
        using Stage = WebView::ReportSubmission::Stage;
        switch (stage) {
        case Stage::Preparing:
            return 15;
        case Stage::RequestingChallenge:
            return 40;
        case Stage::SolvingProof:
            return 65;
        case Stage::Sending:
            return 85;
        }
        VERIFY_NOT_REACHED();
    }

    explicit RuneCrashReport(
        WebView::CrashReportStore& store = WebView::CrashReportStore::the(),
        WebView::CrashReportOutbox& outbox = WebView::CrashReportOutbox::the())
        : m_store(store)
        , m_outbox(outbox)
    {
    }

    ~RuneCrashReport()
    {
        on_change = {};
        on_reload_tab = {};
        m_views.clear();
    }

    // Invoked whenever dialog or tab crash-report state changes (wire to window refresh()).
    Function<void()> on_change;

    // Optional callback invoked when the user confirms the terminal exit action ("Reload page").
    Function<void(u64 view_id)> on_reload_tab;

    void view_web_content_crashed(u64 view_id, WebView::ViewImplementation::WebContentCrashReason reason)
    {
        auto& view = ensure_view(view_id);
        view.crash_overlay_active = true;
        view.crash_overlay_is_for_memory_limit = reason == WebView::ViewImplementation::WebContentCrashReason::ExceededMemoryLimit;
        // A new crash supersedes any previously closed/dismissed review on this tab.
        if (view.step != Step::Closed)
            reset_review(view);
        notify_change();
    }

    void view_crash_overlay_state_change(u64 view_id, bool active)
    {
        auto* view = find_view(view_id);
        if (!active) {
            if (!view)
                return;
            bool changed = view->crash_overlay_active || view->step != Step::Closed || view->report_name.has_value();
            clear_crash_state(*view);
            if (changed)
                notify_change();
            return;
        }

        auto& active_view = view ? *view : ensure_view(view_id);
        bool changed = !active_view.crash_overlay_active;
        active_view.crash_overlay_active = true;
        if (changed)
            notify_change();
    }

    void view_crash_report_saved(u64 view_id)
    {
        auto* view = find_view(view_id);
        if (!view || !view->crash_overlay_active)
            return;
        notify_change();
    }

    void view_state_changed(u64 view_id, Hub::ViewState const& state, bool is_private)
    {
        if (!state.crash_overlay_active) {
            if (auto* view = find_view(view_id)) {
                bool changed = view->crash_overlay_active || view->step != Step::Closed || view->report_name.has_value();
                clear_crash_state(*view);
                if (changed)
                    notify_change();
            }
            return;
        }

        auto& view = ensure_view(view_id);
        bool report_changed = view.report_name != state.crash_report_name;
        bool overlay_changed = !view.crash_overlay_active
            || view.crash_overlay_is_for_memory_limit != state.crash_overlay_is_for_memory_limit
            || view.failed_url != state.crash_overlay_failed_url;

        view.crash_overlay_active = true;
        view.crash_overlay_is_for_memory_limit = state.crash_overlay_is_for_memory_limit;
        view.failed_url = state.crash_overlay_failed_url;
        view.report_name = state.crash_report_name;
        view.website = is_private ? Optional<String> {} : state.crash_report_website;
        if (report_changed)
            view.declined = false;

        if (report_changed && view.step != Step::Closed && view.review && view.review->report_name() != view.report_name.value_or({}))
            reset_review(view);

        if (report_changed || overlay_changed)
            notify_change();
    }

    void remove_view(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it == m_views.end())
            return;
        bool had_dialog = it->value->step != Step::Closed;
        m_views.remove(it);
        if (had_dialog)
            notify_change();
    }

    // --- Explicit local review controls ---

    ErrorOr<void> open_review(u64 view_id)
    {
        auto* view = find_view(view_id);
        if (!view || !view->crash_overlay_active || !view->report_name.has_value())
            return Error::from_string_literal("No saved crash report for this tab");
        return open_review_for_view(*view, *view->report_name);
    }

    ErrorOr<void> show_report_text(u64 view_id)
    {
        auto* view = find_view(view_id);
        if (!view || !view->review)
            return Error::from_string_literal("No crash report is open");

        auto text = view->review->report_text();
        if (text.is_error()) {
            view->error = "The crash report could not be read."_string;
            notify_change();
            return text.release_error();
        }

        static constexpr size_t max_report_preview_bytes = 64 * 1024;
        auto raw = text.value().view();
        if (raw.length() > max_report_preview_bytes) {
            size_t end = max_report_preview_bytes;
            while (end > 0 && (static_cast<u8>(raw[end]) & 0xC0) == 0x80)
                --end;
            StringBuilder preview;
            preview.append(String::from_utf8_with_replacement_character(raw.substring_view(0, end)));
            preview.appendff("\n\n[Truncated — showing first {} of {} bytes]", end, raw.length());
            view->full_report_text = MUST(preview.to_string());
        } else {
            view->full_report_text = String::from_utf8_with_replacement_character(raw);
        }
        transition(*view, Step::ReportText);
        return {};
    }

    bool is_open(u64 active_view) const
    {
        auto const* view = find_view(active_view);
        return view && view->step != Step::Closed;
    }

    bool has_report(u64 view_id) const
    {
        auto const* view = find_view(view_id);
        return view && !view->declined && view->crash_overlay_active && view->report_name.has_value();
    }

    JsonValue state(u64 active_view) const
    {
        auto const* view = find_view(active_view);
        if (!view || view->step == Step::Closed)
            return {};

        JsonObject dialog;
        dialog.set("id"sv, view->dialog_id);
        dialog.set("kind"sv, "crash-report"sv);
        dialog.set("step"sv, step_name(view->step));

        auto exit_action = on_reload_tab ? "Reload page"sv : "Done"sv;

        switch (view->step) {
        case Step::Closed:
            return {};
        case Step::Review:
            dialog.set("kind"sv, "crash-report-review"sv);
            dialog.set("title"sv, "Send crash report?"sv);
            dialog.set("message"sv, format_review_message(*view));
            dialog.set("action"sv, "Send report"sv);
            dialog.set("value"sv, view->description);
            if (view->website.has_value()) {
                dialog.set("hasWebsite"sv, true);
                dialog.set("url"sv, view->edited_url);
                dialog.set("includeWebsite"sv, view->include_url);
            }
            break;
        case Step::ReportText:
            dialog.set("kind"sv, "crash-report-details"sv);
            dialog.set("title"sv, "Crash report details"sv);
            dialog.set("message"sv, view->full_report_text);
            dialog.set("action"sv, "Back"sv);
            break;
        case Step::Sending:
            dialog.set("kind"sv, "crash-report-sending"sv);
            dialog.set("title"sv, "Sending crash report"sv);
            dialog.set("message"sv, view->status_message);
            dialog.set("action"sv, "Sending…"sv);
            dialog.set("progress"sv, progress_percent(view->stage));
            break;
        case Step::Sent:
            dialog.set("title"sv, "Report sent"sv);
            dialog.set("message"sv, "Thank you for helping " BROWSER_NAME "."sv);
            dialog.set("action"sv, exit_action);
            dialog.set("progress"sv, 100);
            break;
        case Step::AlreadySending:
            dialog.set("title"sv, "Report already on its way"sv);
            dialog.set("message"sv, "This report is being sent from the list of crash reports."sv);
            dialog.set("action"sv, exit_action);
            break;
        case Step::Failed:
            dialog.set("title"sv, "Couldn’t send report"sv);
            dialog.set("message"sv, view->status_message);
            dialog.set("action"sv,
                view->failure == WebView::ReportSubmission::Failure::Sending
                    ? "Try sending again"sv
                    : exit_action);
            break;
        }
        return dialog;
    }

    // Only commands drained from local Rune UI input can confirm or cancel a crash report.
    bool answer(u64 active_view, JsonObject const& data)
    {
        if (data.get_string("type"sv) != "dialog.answer"sv)
            return false;
        auto id = data.get_string("id"sv);
        if (!id.has_value() || id->is_empty())
            return false;

        auto* view = find_view(active_view);
        if (!view || view->step == Step::Closed || view->dialog_id != *id)
            return false;

        return handle_answer(active_view, *view, data);
    }

private:
    struct ViewCrashState {
        AK_ALLOC_WITH_KMALLOC;

        u64 view_id { 0 };
        bool crash_overlay_active { false };
        bool crash_overlay_is_for_memory_limit { false };
        String failed_url;
        Optional<ByteString> report_name;
        Optional<String> website;
        String edited_url;
        bool include_url { false };
        bool declined { false };

        Step step { Step::Closed };
        String dialog_id;
        OwnPtr<WebView::CrashReportReview> review;
        String description;
        String error;
        String status_message;
        String full_report_text;
        WebView::ReportSubmission::Stage stage { WebView::ReportSubmission::Stage::Preparing };
        WebView::ReportSubmission::Failure failure { WebView::ReportSubmission::Failure::Sending };
    };

    static StringView step_name(Step step)
    {
        switch (step) {
        case Step::Closed:
            return "closed"sv;
        case Step::Review:
            return "review"sv;
        case Step::ReportText:
            return "report-text"sv;
        case Step::Sending:
            return "sending"sv;
        case Step::Sent:
            return "sent"sv;
        case Step::AlreadySending:
            return "already-sending"sv;
        case Step::Failed:
            return "failed"sv;
        }
        VERIFY_NOT_REACHED();
    }

    static String format_review_message(ViewCrashState const& view)
    {
        StringBuilder builder;
        if (!view.error.is_empty()) {
            builder.append(view.error);
            builder.append("\n\n"sv);
        }
        builder.append("The report includes crash diagnostics, browser version and system information."sv);
        return MUST(builder.to_string());
    }

    ViewCrashState* find_view(u64 view_id)
    {
        auto it = m_views.find(view_id);
        return it == m_views.end() ? nullptr : it->value.ptr();
    }

    ViewCrashState const* find_view(u64 view_id) const
    {
        auto it = m_views.find(view_id);
        return it == m_views.end() ? nullptr : it->value.ptr();
    }

    ViewCrashState& ensure_view(u64 view_id)
    {
        auto it = m_views.find(view_id);
        if (it != m_views.end())
            return *it->value;
        auto state = make<ViewCrashState>();
        state->view_id = view_id;
        auto& ref = *state;
        m_views.set(view_id, move(state));
        return ref;
    }

    ErrorOr<void> open_review_for_view(ViewCrashState& view, ByteString const& report_name)
    {
        auto review = make<WebView::CrashReportReview>(m_store);
        (void)TRY(review->open(report_name));

        u64 view_id = view.view_id;
        review->on_progress = [this, view_id](WebView::ReportSubmission::Stage stage) {
            if (auto* current = find_view(view_id); current && current->step == Step::Sending)
                show_progress(*current, stage);
        };
        review->on_retry = [this, view_id](String reason, u32 retry_number, u32 maximum_retries, u32 delay_seconds) {
            if (auto* current = find_view(view_id); current && current->step == Step::Sending) {
                current->status_message = MUST(String::formatted("{} Trying again in {} seconds ({} of {})…",
                    reason, delay_seconds, retry_number, maximum_retries));
                notify_change();
            }
        };
        review->on_sent = [this, view_id] {
            if (auto* current = find_view(view_id)) {
                transition(*current, Step::Sent);
            }
        };
        review->on_failed = [this, view_id](WebView::ReportSubmission::Failure failure, String reason) {
            if (auto* current = find_view(view_id))
                show_failure(*current, failure, move(reason));
        };

        view.review = move(review);
        view.description = {};
        view.include_url = false;
        view.edited_url = view.website.value_or(String {});
        view.error = {};
        view.status_message = {};
        view.full_report_text = {};
        transition(view, Step::Review);
        return {};
    }

    bool handle_answer(u64 view_id, ViewCrashState& view, JsonObject const& data)
    {
        bool accepted = data.get_bool("accepted"sv).value_or(false);

        switch (view.step) {
        case Step::Closed:
            return false;
        case Step::Review: {
            view.description = data.get_string("description"sv).value_or(String {});
            view.include_url = view.website.has_value() && data.get_bool("includeWebsite"sv).value_or(false);
            if (view.website.has_value())
                view.edited_url = data.get_string("url"sv).value_or(view.edited_url);
            if (!accepted) {
                if (data.get_string("value"sv) == "details"sv) {
                    (void)show_report_text(view_id);
                    return true;
                }
                if (data.get_string("value"sv) == "decline"sv) {
                    if (!view.review || view.review->decline().is_error()) {
                        view.error = "The report could not be marked as reviewed."_string;
                        notify_change();
                        return true;
                    }
                    view.declined = true;
                }
                dismiss_view(view);
                return true;
            }
            start_sending(view);
            return true;
        }
        case Step::ReportText:
            transition(view, Step::Review);
            return true;
        case Step::Sending:
            if (!accepted) {
                if (view.review)
                    view.review->cancel_sending();
                transition(view, Step::Review);
            }
            return true;
        case Step::Failed:
            if (view.failure == WebView::ReportSubmission::Failure::Sending) {
                if (accepted) {
                    start_sending(view);
                } else {
                    if (view.review)
                        view.review->cancel_sending();
                    transition(view, Step::Review);
                }
                return true;
            }
            dismiss_view(view);
            if (accepted && on_reload_tab)
                on_reload_tab(view_id);
            return true;
        case Step::Sent:
        case Step::AlreadySending:
            dismiss_view(view);
            if (accepted && on_reload_tab)
                on_reload_tab(view_id);
            return true;
        }
        VERIFY_NOT_REACHED();
    }

    void start_sending(ViewCrashState& view)
    {
        if (!view.review)
            return;

        Optional<String> url;
        if (view.website.has_value() && view.include_url)
            url = MUST(String::from_utf8(view.edited_url.bytes_as_string_view().trim_whitespace()));
        show_progress(view, WebView::ReportSubmission::Stage::Preparing);
        if (auto reason = m_outbox.send_from_review(*view.review, view.description, url); reason.has_value()) {
            if (m_outbox.is_sending(view.review->report_name())) {
                show_already_sending(view);
            } else {
                view.error = reason.release_value();
                transition(view, Step::Review);
            }
        }
    }

    void show_progress(ViewCrashState& view, WebView::ReportSubmission::Stage stage)
    {
        view.stage = stage;
        view.status_message = stage == WebView::ReportSubmission::Stage::Sending
            ? "Sending crash report…"_string
            : "Preparing report…"_string;
        if (view.step != Step::Sending)
            transition(view, Step::Sending);
        else
            notify_change();
    }

    void show_already_sending(ViewCrashState& view)
    {
        transition(view, Step::AlreadySending);
    }

    void show_failure(ViewCrashState& view, WebView::ReportSubmission::Failure failure, String reason)
    {
        view.failure = failure;
        view.status_message = move(reason);
        transition(view, Step::Failed);
    }

    void dismiss_view(ViewCrashState& view)
    {
        reset_review(view);
        notify_change();
    }

    void reset_review(ViewCrashState& view)
    {
        view.review.clear();
        view.description = {};
        view.include_url = false;
        view.edited_url = view.website.value_or(String {});
        view.error = {};
        view.status_message = {};
        view.full_report_text = {};
        view.dialog_id = {};
        view.step = Step::Closed;
    }

    void clear_crash_state(ViewCrashState& view)
    {
        view.crash_overlay_active = false;
        view.crash_overlay_is_for_memory_limit = false;
        view.failed_url = {};
        view.report_name.clear();
        view.website.clear();
        view.declined = false;
        reset_review(view);
    }

    void transition(ViewCrashState& view, Step step)
    {
        view.step = step;
        view.dialog_id = step == Step::Closed ? String {} : AK::generate_random_uuid();
        notify_change();
    }

    void notify_change()
    {
        if (on_change)
            on_change();
    }

    WebView::CrashReportStore& m_store;
    WebView::CrashReportOutbox& m_outbox;
    HashMap<u64, NonnullOwnPtr<ViewCrashState>> m_views;
};

}
