#pragma once

#include "RuneImage.h"
#include "RuneScreenshot.h"
#include <AK/Math.h>
#include <AK/JsonObject.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <AK/Random.h>
#include <LibWebView/WebCompatReport.h>

namespace Ladybird {

// The page description is captured once. Navigation cannot change the site
// between review and confirmation. No page contents are attached implicitly.
class RuneWebsiteReport {
    using Report = WebView::WebCompatReport;
    enum class Step { Describe, Review, Sending, Sent };

public:
    Function<void()> on_change;

    ~RuneWebsiteReport()
    {
        on_change = {};
        if (m_report && m_report->is_sending())
            m_report->cancel_sending();
        clear_preview();
    }

    Function<RefPtr<Gfx::Bitmap>(u64)> capture;

    bool is_open() const { return m_report; }
    bool matches(u64 request) const { return m_report && request == m_request; }

    void page_dumps(u64 request, Optional<String> dumps)
    {
        if (matches(request) && dumps.has_value() && !dumps->is_empty()) {
            m_report->set_page_dumps(dumps.release_value());
            if (on_change)
                on_change();
        }
    }

    void platform_features(u64 request, ByteString description)
    {
        if (matches(request) && !description.is_empty()) {
            m_report->set_platform_features(String::from_utf8_with_replacement_character(description.view()));
            m_has_features = true;
            if (on_change)
                on_change();
        }
    }

    void url_changed(u64 view, URL::URL const& url)
    {
        if (m_report && m_view == view && m_report->page().url != url)
            dismiss(view);
    }

    void dismiss(u64 view)
    {
        if (!m_report || m_view != view)
            return;
        if (m_report->is_sending())
            m_report->cancel_sending();
        clear_preview();
        m_report.clear();
        m_description = {};
        m_error = {};
        m_has_features = m_with_dumps = m_with_features = m_with_image = false;
        if (on_change)
            on_change();
    }

    void open(Report::Page page, u64 view, u64 request, u8* ui)
    {
        if (m_report)
            return;
        m_view = view;
        m_request = request;
        m_ui = ui;
        m_report = make<Report>(move(page));
        m_report->on_sent = [this] { transition(Step::Sent); };
        m_report->on_failed = [this](auto, String reason) { transition(Step::Describe, move(reason)); };
        transition(Step::Describe);
    }

    JsonValue state(bool local = false) const
    {
        if (!m_report)
            return {};
        JsonObject dialog;
        dialog.set("id"sv, m_id);
        switch (m_step) {
        case Step::Describe:
            dialog.set("kind"sv, "website-report"sv);
            dialog.set("title"sv, "Report a broken site"sv);
            dialog.set("message"sv, m_error.is_empty() ? m_report->page().url.serialize() : m_error);
            if (local)
                dialog.set("value"sv, m_description);
            dialog.set("action"sv, "Review"sv);
            dialog.set("canIncludeLayout"sv, m_report->has_page_dumps());
            dialog.set("canIncludeGraphics"sv, m_has_features);
            dialog.set("includeLayout"sv, m_with_dumps);
            dialog.set("includeGraphics"sv, m_with_features);
            dialog.set("includeImage"sv, m_with_image);
            break;
        case Step::Review: {
            dialog.set("kind"sv, "website-report-review"sv);
            dialog.set("title"sv, "Send this report to Ladybird?"sv);
            if (local) {
                dialog.set("message"sv, MUST(String::from_utf8(m_review.bytes().slice(m_offset, m_end - m_offset))));
                dialog.set("previous"sv, m_offset > 0);
                dialog.set("next"sv, m_end < m_review.bytes().size());
                if (m_image_key) {
                    dialog.set("reportImage"sv, m_image_key);
                    dialog.set("imageAspect"sv, m_aspect);
                }
            } else {
                // Keep page dumps, platform details and the screenshot local to the dialog.
                dialog.set("message"sv, m_report->page().url.serialize());
                dialog.set("includeGraphics"sv, m_with_features);
                dialog.set("includeLayout"sv, m_with_dumps);
                dialog.set("hasImage"sv, m_image_key != 0);
            }
            dialog.set("action"sv, "Send report"sv);
            break;
        }
        case Step::Sending:
            dialog.set("kind"sv, "website-report-sending"sv);
            dialog.set("title"sv, "Sending report…"sv);
            break;
        case Step::Sent:
            dialog.set("kind"sv, "alert"sv);
            dialog.set("title"sv, "Report sent"sv);
            break;
        }
        return dialog;
    }

    // Only commands drained from Rune input can confirm a submission.
    bool answer(JsonObject const& data)
    {
        if (!m_report || data.get_string("type"sv) != "dialog.answer"sv || data.get_string("id"sv) != m_id)
            return false;
        if (m_step == Step::Review && !data.get_bool("accepted"sv).value_or(false)) {
            auto action = data.get_string("value"sv).value_or({});
            if (action == "edit"sv) {
                transition(Step::Describe);
                return true;
            }
            if (action == "next"sv || action == "previous"sv) {
                if (action == "next"sv && m_end < m_review.bytes().size())
                    set_chunk(m_index + 1);
                if (action == "previous"sv && m_offset)
                    set_chunk(m_index - 1);
                transition(Step::Review);
                return true;
            }
        }
        if (!data.get_bool("accepted"sv).value_or(false) || m_step == Step::Sent) {
            dismiss(m_view);
        } else if (m_step == Step::Describe) {
            m_description = data.get_string("value"sv).value_or({});
            m_with_features = m_has_features && data.get_bool("includeGraphics"sv).value_or(false);
            m_with_dumps = m_report->has_page_dumps() && data.get_bool("includeLayout"sv).value_or(false);
            m_with_image = data.get_bool("includeImage"sv).value_or(false);
            if (auto error = Report::validate(m_description); error.has_value())
                transition(Step::Describe, error.release_value());
            else if (m_with_image && !prepare_image())
                transition(Step::Describe, "Cannot attach this frame. Try again or uncheck the screenshot."_string);
            else {
                m_review = MUST(String::formatted("{}\n\n{}", m_description, m_report->diagnostics(dumps(), features())));
                set_chunk(0);
                transition(Step::Review);
            }
        } else if (m_step == Step::Review) {
            auto image = move(m_png);
            transition(Step::Sending);
            if (auto error = m_report->send(m_description, move(image), dumps(), features()); error.has_value())
                transition(Step::Describe, error.release_value());
        }
        return true;
    }

private:
    Report::IncludePageDumps dumps() const { return m_with_dumps ? Report::IncludePageDumps::Yes : Report::IncludePageDumps::No; }
    Report::IncludePlatformFeatures features() const { return m_with_features ? Report::IncludePlatformFeatures::Yes : Report::IncludePlatformFeatures::No; }

    bool prepare_image()
    {
        auto frame = capture(m_view);
        if (!frame || frame->size().is_empty())
            return false;
        auto pixels = static_cast<double>(frame->width()) * frame->height();
        if (pixels > Report::maximum_screenshot_pixels)
            frame = shrink_screenshot(*frame, AK::sqrt(Report::maximum_screenshot_pixels / pixels));

        // Preview the same scaled frame that fits the report's PNG byte budget.
        for (int attempt = 0; frame && attempt < 4; ++attempt) {
            auto png = Gfx::PNGWriter::encode(*frame);
            if (png.is_error())
                return false;
            if (png.value().size() <= Report::maximum_screenshot_bytes)
                return upload_preview(*frame, png.release_value());
            auto scale = AK::sqrt(static_cast<double>(Report::maximum_screenshot_bytes) / png.value().size());
            frame = shrink_screenshot(*frame, scale * 0.9);
        }
        return false;
    }

    bool upload_preview(Gfx::Bitmap const& frame, ByteBuffer png)
    {
        auto key = upload_image(m_ui, m_id, frame);
        if (key.is_error())
            return false;
        m_image_key = key.release_value();
        m_aspect = static_cast<double>(frame.width()) / frame.height();
        m_png = move(png);
        return true;
    }

    void clear_preview()
    {
        if (m_image_key && m_ui)
            derpbird_ui_remove_image(m_ui, m_image_key);
        m_image_key = 0;
        m_png.clear();
        m_review = {};
    }

    // Bound the text Rune lays out on a single frame even for multi-MiB page dumps.
    void set_chunk(size_t index)
    {
        auto bytes = m_review.bytes();
        m_offset = index * chunk_size;
        m_end = min(m_offset + chunk_size, bytes.size());
        while (m_offset && (bytes[m_offset] & 0xc0) == 0x80)
            --m_offset;
        while (m_end < bytes.size() && (bytes[m_end] & 0xc0) == 0x80)
            --m_end;
        m_index = index;
    }

    void transition(Step step, String error = {})
    {
        if (step != Step::Review)
            clear_preview();
        m_id = AK::generate_random_uuid();
        m_step = step;
        m_error = move(error);
        if (on_change)
            on_change();
    }

    static constexpr size_t chunk_size = 16384;
    u8* m_ui { nullptr };
    u64 m_request { 0 };
    u64 m_view { 0 };
    u64 m_image_key { 0 };
    double m_aspect { 1 };
    bool m_has_features { false };
    bool m_with_dumps { false };
    bool m_with_features { false };
    bool m_with_image { false };
    Optional<ByteBuffer> m_png;
    String m_review;
    size_t m_index { 0 };
    size_t m_offset { 0 };
    size_t m_end { 0 };
    Step m_step { Step::Describe };
    String m_id;
    String m_description;
    String m_error;
    OwnPtr<Report> m_report;
};

}
