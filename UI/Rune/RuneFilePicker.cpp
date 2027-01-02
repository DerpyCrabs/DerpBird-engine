/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneFilePicker.h"
#include "RuneGlibBridge.h"

#include <AK/Debug.h>
#include <AK/Format.h>
#include <AK/HashMap.h>
#include <AK/LexicalPath.h>
#include <AK/ScopeGuard.h>
#include <AK/StringView.h>
#include <LibCore/StandardPaths.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/Utilities.h>
#include <gio/gio.h>
#include <glib.h>
#include <libportal/portal.h>

namespace Ladybird {

namespace {

constexpr u32 PORTAL_FILTER_RULE_GLOB = 0u;
constexpr u32 PORTAL_FILTER_RULE_MIME = 1u;

struct PortalRequest {
    AK_ALLOC_WITH_KMALLOC;

    Function<void(GVariant*, GError*)> on_complete;
};

struct PendingEntry {
    GCancellable* cancellable { nullptr };
    Optional<u64> view_id;
    OwnPtr<PortalRequest> request;
};

struct PortalCallbackTag {
    AK_ALLOC_WITH_KMALLOC;

    WeakPtr<RuneFilePicker> picker;
    u64 token { 0 };
};

struct DeferredPortalAction {
    Optional<u64> view_id;
    Function<void(bool available)> action;
};

static bool is_valid_utf8(ByteString const& value)
{
    return g_utf8_validate(value.characters(), static_cast<gssize>(value.length()), nullptr) != FALSE;
}

static Optional<ByteString> utf16_to_valid_utf8(Utf16String const& value)
{
    auto utf8 = value.utf16_view().to_byte_string(AllowLonelySurrogates::No);
    if (utf8.is_error())
        return {};
    auto result = utf8.release_value();
    if (result.is_empty() || !is_valid_utf8(result))
        return {};
    return result;
}

static void add_portal_filter(GVariantBuilder& filters_builder, char const* name, u32 rule_type, char const* pattern)
{
    GVariantBuilder rules_builder;
    g_variant_builder_init(&rules_builder, G_VARIANT_TYPE("a(us)"));
    g_variant_builder_add(&rules_builder, "(us)", rule_type, pattern);
    g_variant_builder_add(&filters_builder, "(sa(us))", name, &rules_builder);
}

static GVariant* build_portal_filters(Web::HTML::FileFilter const& accepted_file_types)
{
    struct FilterSpec {
        ByteString label;
        u32 rule_type { PORTAL_FILTER_RULE_GLOB };
        ByteString pattern;
    };

    Vector<FilterSpec> specs;
    for (auto const& filter : accepted_file_types.filters) {
        filter.visit(
            [&](Web::HTML::FileFilter::FileType type) {
                switch (type) {
                case Web::HTML::FileFilter::FileType::Audio:
                    specs.append({ "Audio files", PORTAL_FILTER_RULE_MIME, "audio/*" });
                    break;
                case Web::HTML::FileFilter::FileType::Image:
                    specs.append({ "Image files", PORTAL_FILTER_RULE_MIME, "image/*" });
                    break;
                case Web::HTML::FileFilter::FileType::Video:
                    specs.append({ "Video files", PORTAL_FILTER_RULE_MIME, "video/*" });
                    break;
                }
            },
            [&](Web::HTML::FileFilter::MimeType const& mime_filter) {
                auto mime = utf16_to_valid_utf8(mime_filter.value);
                if (!mime.has_value())
                    return;
                ByteString label = *mime;
                if (gchar* description = g_content_type_get_description(mime->characters())) {
                    if (description[0] != '\0' && g_utf8_validate(description, -1, nullptr))
                        label = ByteString(description);
                    g_free(description);
                }
                specs.append({ move(label), PORTAL_FILTER_RULE_MIME, move(*mime) });
            },
            [&](Web::HTML::FileFilter::Extension const& ext_filter) {
                auto ext = utf16_to_valid_utf8(ext_filter.value);
                if (!ext.has_value())
                    return;
                auto view = ext->view();
                while (view.starts_with('.'))
                    view = view.substring_view(1);
                if (view.is_empty())
                    return;
                auto pattern = ByteString::formatted("*.{}", view);
                specs.append({ pattern, PORTAL_FILTER_RULE_GLOB, pattern });
            });
    }

    if (specs.is_empty())
        return nullptr;

    GVariantBuilder filters_builder;
    g_variant_builder_init(&filters_builder, G_VARIANT_TYPE("a(sa(us))"));

    // Match Qt UI filter ordering: prepend "All files" when multiple specific filters exist,
    // otherwise append it after the single specific filter.
    if (specs.size() > 1)
        add_portal_filter(filters_builder, "All files", PORTAL_FILTER_RULE_GLOB, "*");

    for (auto const& spec : specs)
        add_portal_filter(filters_builder, spec.label.characters(), spec.rule_type, spec.pattern.characters());

    if (specs.size() == 1)
        add_portal_filter(filters_builder, "All files", PORTAL_FILTER_RULE_GLOB, "*");

    return g_variant_ref_sink(g_variant_builder_end(&filters_builder));
}

static Vector<ByteString> extract_local_paths(GVariant* result)
{
    Vector<ByteString> paths;
    if (!result)
        return paths;

    GVariant* uris_variant = g_variant_lookup_value(result, "uris", G_VARIANT_TYPE_STRING_ARRAY);
    if (!uris_variant)
        return paths;
    ScopeGuard unref_uris = [&] { g_variant_unref(uris_variant); };

    gsize count = 0;
    char const** uris = g_variant_get_strv(uris_variant, &count);
    if (!uris)
        return paths;
    ScopeGuard free_uris = [&] { g_free(uris); };

    for (gsize i = 0; i < count; ++i) {
        if (!uris[i] || uris[i][0] == '\0')
            continue;
        GError* uri_error = nullptr;
        gchar* filename = g_filename_from_uri(uris[i], nullptr, &uri_error);
        if (!filename) {
            if (uri_error) {
                warnln("RuneFilePicker: failed to convert portal URI '{}': {}", uris[i], uri_error->message);
                g_error_free(uri_error);
            }
            continue;
        }
        paths.append(ByteString(filename));
        g_free(filename);
    }

    return paths;
}

} // namespace

struct RuneFilePicker::GlibState {
    AK_ALLOC_WITH_KMALLOC;

    GlibState()
        : bridge(RuneGlibBridge::Mode::Private, [this] {
            return init_cancellable != nullptr || !pending_requests.is_empty();
        })
    {
    }

    RuneGlibBridge bridge;
    XdpPortal* portal { nullptr };
    GCancellable* init_cancellable { nullptr };
    Vector<DeferredPortalAction> deferred_actions;
    HashMap<u64, PendingEntry> pending_requests;
};

RuneFilePicker::RuneFilePicker(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
    , m_glib(make<GlibState>())
{
}

RuneFilePicker::~RuneFilePicker()
{
    if (m_glib) {
        m_glib->deferred_actions.clear();
        if (m_glib->init_cancellable) {
            g_cancellable_cancel(m_glib->init_cancellable);
            g_object_unref(m_glib->init_cancellable);
            m_glib->init_cancellable = nullptr;
        }
        for (auto& [token, entry] : m_glib->pending_requests) {
            (void)token;
            entry.request.clear();
            if (entry.cancellable) {
                g_cancellable_cancel(entry.cancellable);
                g_object_unref(entry.cancellable);
            }
        }
        m_glib->pending_requests.clear();
        m_glib->bridge.disarm();
        if (m_glib->portal) {
            g_object_unref(m_glib->portal);
            m_glib->portal = nullptr;
        }
    }
    m_glib.clear();
}

void RuneFilePicker::with_portal(Optional<u64> view_id, Function<void(bool available)> action)
{
    if (!m_glib || !m_glib->bridge.ensure_context()) {
        if (action)
            action(false);
        return;
    }

    if (m_glib->portal) {
        if (action)
            action(true);
        return;
    }

    m_glib->deferred_actions.append(DeferredPortalAction { view_id, move(action) });
    if (m_glib->init_cancellable)
        return;

    m_glib->bridge.disarm();
    GCancellable* cancellable = g_cancellable_new();
    m_glib->init_cancellable = cancellable;

    auto* weak_holder = new WeakPtr<RuneFilePicker>(make_weak_ptr());
    g_object_set_data_full(G_OBJECT(cancellable), "rune-portal-init", weak_holder, [](gpointer ptr) {
        delete static_cast<WeakPtr<RuneFilePicker>*>(ptr);
    });

    RuneGlibBridge::ThreadDefaultGuard context_guard { m_glib->bridge.context() };
    GTask* task = g_task_new(
        nullptr,
        cancellable,
        [](GObject*, GAsyncResult* async_result, gpointer user_data) {
            auto* weak = static_cast<WeakPtr<RuneFilePicker>*>(user_data);

            GError* error = nullptr;
            auto* portal = static_cast<XdpPortal*>(g_task_propagate_pointer(G_TASK(async_result), &error));
            ScopeGuard free_error = [&] {
                if (error)
                    g_error_free(error);
            };

            auto* self = weak ? weak->ptr() : nullptr;
            if (!self || !self->m_glib) {
                if (portal)
                    g_object_unref(portal);
                return;
            }

            if (self->m_glib->init_cancellable) {
                g_object_unref(self->m_glib->init_cancellable);
                self->m_glib->init_cancellable = nullptr;
            }

            if (portal) {
                if (self->m_glib->portal)
                    g_object_unref(self->m_glib->portal);
                self->m_glib->portal = portal;
            } else if (!error || !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                warnln("RuneFilePicker: failed to initialize xdg-desktop-portal: {}", error ? error->message : "unknown error");
            }

            bool available = self->m_glib->portal != nullptr;
            auto actions = move(self->m_glib->deferred_actions);
            auto self_weak = self->make_weak_ptr();
            for (auto& deferred : actions) {
                if (!self_weak)
                    return;
                if (deferred.action)
                    deferred.action(available);
            }
        },
        weak_holder);

    g_task_run_in_thread(task, [](GTask* running_task, gpointer, gpointer, GCancellable* running_cancellable) {
        if (g_cancellable_is_cancelled(running_cancellable)) {
            g_task_return_new_error(running_task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
            return;
        }
        GError* error = nullptr;
        XdpPortal* portal = xdp_portal_initable_new(&error);
        if (!portal) {
            if (error)
                g_task_return_error(running_task, error);
            else
                g_task_return_new_error(running_task, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to initialize portal");
            return;
        }
        g_task_return_pointer(running_task, portal, g_object_unref);
    });

    g_object_unref(task);
    m_glib->bridge.schedule_pump();
}

ByteString RuneFilePicker::resolve_save_directory(Optional<ByteString> const& initial_directory, Optional<ByteString> const& suggested_file) const
{
    ByteString directory;
    if (initial_directory.has_value() && !initial_directory->is_empty() && FileSystem::is_directory(*initial_directory))
        directory = *initial_directory;
    if (directory.is_empty() && suggested_file.has_value()) {
        auto suggested_path = LexicalPath { *suggested_file };
        if (suggested_path.is_absolute() && FileSystem::is_directory(suggested_path.dirname()))
            directory = suggested_path.dirname();
    }
    if (directory.is_empty() && !m_last_download_directory.is_empty() && FileSystem::is_directory(m_last_download_directory))
        directory = m_last_download_directory;
    if (directory.is_empty()) {
        auto downloads = Core::StandardPaths::downloads_directory();
        if (FileSystem::is_directory(downloads))
            directory = move(downloads);
    }
    if (directory.is_empty()) {
        auto home = Core::StandardPaths::home_directory();
        if (FileSystem::is_directory(home))
            directory = move(home);
    }
    return directory;
}

void RuneFilePicker::start_open_file_request(
    Optional<u64> view_id,
    ByteString title,
    Web::HTML::FileFilter filter,
    bool allow_multiple,
    Function<void(Optional<Vector<ByteString>>, Optional<ByteString> error_message)> on_complete)
{
    with_portal(view_id, [weak = make_weak_ptr(), view_id, title = move(title), filter = move(filter), allow_multiple, on_complete = move(on_complete)](bool available) mutable {
        auto* self = weak.ptr();
        if (!self || !self->m_glib)
            return;
        if (!available || !self->m_glib->portal) {
            if (on_complete)
                on_complete({}, {});
            return;
        }

        GVariant* filters = build_portal_filters(filter);
        ScopeGuard unref_filters = [&] {
            if (filters)
                g_variant_unref(filters);
        };

        self->m_glib->bridge.disarm();

        u64 token = self->m_next_token++;
        GCancellable* cancellable = g_cancellable_new();
        auto* tag = new PortalCallbackTag {
            .picker = self->make_weak_ptr(),
            .token = token,
        };
        g_object_set_data_full(G_OBJECT(cancellable), "rune-portal-tag", tag, [](gpointer ptr) {
            delete static_cast<PortalCallbackTag*>(ptr);
        });

        auto req = make<PortalRequest>(PortalRequest {
            .on_complete = [on_complete = move(on_complete)](GVariant* result, GError* error) mutable {
                if (!on_complete)
                    return;
                if (result) {
                    on_complete(extract_local_paths(result), {});
                    return;
                }
                Optional<ByteString> error_message;
                if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
                    error_message = ByteString { error->message };
                on_complete({}, move(error_message));
            },
        });

        self->m_glib->pending_requests.set(token, PendingEntry {
            .cancellable = cancellable,
            .view_id = view_id,
            .request = move(req),
        });

        XdpOpenFileFlags flags = allow_multiple ? XDP_OPEN_FILE_FLAG_MULTIPLE : XDP_OPEN_FILE_FLAG_NONE;
        RuneGlibBridge::ThreadDefaultGuard context_guard { self->m_glib->bridge.context() };

        xdp_portal_open_file(
            self->m_glib->portal,
            nullptr,
            title.characters(),
            filters,
            nullptr,
            nullptr,
            flags,
            cancellable,
            [](GObject* source_object, GAsyncResult* async_result, gpointer user_data) {
                auto* tag = static_cast<PortalCallbackTag*>(user_data);

                GError* error = nullptr;
                GVariant* result = xdp_portal_open_file_finish(XDP_PORTAL(source_object), async_result, &error);
                ScopeGuard cleanup = [&] {
                    if (result)
                        g_variant_unref(result);
                    if (error)
                        g_error_free(error);
                };

                auto* self = tag ? tag->picker.ptr() : nullptr;
                if (!self || !self->m_glib)
                    return;

                auto entry = self->m_glib->pending_requests.take(tag->token);
                if (!entry.has_value())
                    return;

                auto request = move(entry->request);
                if (entry->cancellable)
                    g_object_unref(entry->cancellable);

                if (request && request->on_complete)
                    request->on_complete(result, error);
            },
            tag);

        self->m_glib->bridge.schedule_pump();
    });
}

void RuneFilePicker::start_save_file_request(
    ByteString title,
    ByteString suggested_name,
    ByteString directory,
    Function<void(Optional<ByteString>, Optional<ByteString> error_message)> on_complete)
{
    with_portal({}, [weak = make_weak_ptr(), title = move(title), suggested_name = move(suggested_name), directory = move(directory), on_complete = move(on_complete)](bool available) mutable {
        auto* self = weak.ptr();
        if (!self || !self->m_glib)
            return;
        if (!available || !self->m_glib->portal) {
            if (on_complete)
                on_complete({}, {});
            return;
        }

        self->m_glib->bridge.disarm();

        u64 token = self->m_next_token++;
        GCancellable* cancellable = g_cancellable_new();
        auto* tag = new PortalCallbackTag {
            .picker = self->make_weak_ptr(),
            .token = token,
        };
        g_object_set_data_full(G_OBJECT(cancellable), "rune-portal-tag", tag, [](gpointer ptr) {
            delete static_cast<PortalCallbackTag*>(ptr);
        });

        auto req = make<PortalRequest>(PortalRequest {
            .on_complete = [on_complete = move(on_complete)](GVariant* result, GError* error) mutable {
                if (!on_complete)
                    return;
                if (result) {
                    auto paths = extract_local_paths(result);
                    if (!paths.is_empty() && !paths.first().is_empty()) {
                        on_complete(paths.first(), {});
                        return;
                    }
                    on_complete({}, {});
                    return;
                }
                Optional<ByteString> error_message;
                if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
                    error_message = ByteString { error->message };
                on_complete({}, move(error_message));
            },
        });

        self->m_glib->pending_requests.set(token, PendingEntry {
            .cancellable = cancellable,
            .view_id = {},
            .request = move(req),
        });

        RuneGlibBridge::ThreadDefaultGuard context_guard { self->m_glib->bridge.context() };

        xdp_portal_save_file(
            self->m_glib->portal,
            nullptr,
            title.characters(),
            suggested_name.is_empty() ? nullptr : suggested_name.characters(),
            directory.is_empty() ? nullptr : directory.characters(),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            XDP_SAVE_FILE_FLAG_NONE,
            cancellable,
            [](GObject* source_object, GAsyncResult* async_result, gpointer user_data) {
                auto* tag = static_cast<PortalCallbackTag*>(user_data);

                GError* error = nullptr;
                GVariant* result = xdp_portal_save_file_finish(XDP_PORTAL(source_object), async_result, &error);
                ScopeGuard cleanup = [&] {
                    if (result)
                        g_variant_unref(result);
                    if (error)
                        g_error_free(error);
                };

                auto* self = tag ? tag->picker.ptr() : nullptr;
                if (!self || !self->m_glib)
                    return;

                auto entry = self->m_glib->pending_requests.take(tag->token);
                if (!entry.has_value())
                    return;

                auto request = move(entry->request);
                if (entry->cancellable)
                    g_object_unref(entry->cancellable);

                if (request && request->on_complete)
                    request->on_complete(result, error);
            },
            tag);

        self->m_glib->bridge.schedule_pump();
    });
}

void RuneFilePicker::cancel_view(u64 view_id)
{
    if (!m_glib || view_id == 0)
        return;

    m_glib->deferred_actions.remove_all_matching([view_id](DeferredPortalAction const& deferred) {
        return deferred.view_id.has_value() && *deferred.view_id == view_id;
    });

    Vector<u64> tokens_to_cancel;
    for (auto const& [token, entry] : m_glib->pending_requests) {
        if (entry.view_id.has_value() && *entry.view_id == view_id)
            tokens_to_cancel.append(token);
    }

    if (tokens_to_cancel.is_empty())
        return;

    m_glib->bridge.disarm();

    for (auto token : tokens_to_cancel) {
        auto entry = m_glib->pending_requests.take(token);
        if (!entry.has_value())
            continue;
        entry->request.clear();
        if (entry->cancellable) {
            g_cancellable_cancel(entry->cancellable);
            g_object_unref(entry->cancellable);
        }
    }

    m_glib->bridge.arm();
}

void RuneFilePicker::app_ask_user_for_download_path(u64 request_id, ByteString file, Optional<ByteString> initial_directory)
{
    auto suggested_path = LexicalPath { file };
    auto directory = resolve_save_directory(initial_directory, file);
    ByteString suggested_name = suggested_path.basename();
    if (!is_valid_utf8(suggested_name))
        suggested_name = {};

    start_save_file_request("Select save location", move(suggested_name), move(directory),
        [weak = make_weak_ptr(), request_id](Optional<ByteString> selected_path, Optional<ByteString> error_message) {
            auto* self = weak.ptr();
            if (!self)
                return;
            if (selected_path.has_value() && !selected_path->is_empty())
                self->m_last_download_directory = LexicalPath::dirname(*selected_path);
            else if (error_message.has_value())
                warnln("RuneFilePicker: save file portal failed: {}", *error_message);
            self->m_hub.async_answer_download_path(request_id, selected_path);
        });
}

void RuneFilePicker::view_request_file_picker(u64 view_id, Web::HTML::FileFilter accepted_file_types, Web::HTML::AllowMultipleFiles allow_multiple_files)
{
    open_files(view_id, move(accepted_file_types), allow_multiple_files == Web::HTML::AllowMultipleFiles::Yes, false);
}

void RuneFilePicker::choose_extension_to_install()
{
    Web::HTML::FileFilter types;
    types.add_filter(Web::HTML::FileFilter::Extension { Utf16String::from_utf8("xpi"sv) });
    types.add_filter(Web::HTML::FileFilter::Extension { Utf16String::from_utf8("zip"sv) });
    open_files({}, move(types), false, true);
}

void RuneFilePicker::choose_proxy_import(Function<void(Optional<ByteString>)> callback)
{
    Web::HTML::FileFilter types;
    types.add_filter(Web::HTML::FileFilter::Extension { Utf16String::from_utf8("bak"sv) });
    types.add_filter(Web::HTML::FileFilter::Extension { Utf16String::from_utf8("json"sv) });

    start_open_file_request({}, "Import proxy configuration", move(types), false,
        [callback = move(callback)](Optional<Vector<ByteString>> paths, Optional<ByteString> error_message) mutable {
            Optional<ByteString> selected_path;
            if (paths.has_value() && !paths->is_empty() && !paths->first().is_empty())
                selected_path = paths->first();
            else if (error_message.has_value())
                warnln("RuneFilePicker: proxy import portal failed: {}", *error_message);
            if (callback)
                callback(move(selected_path));
        });
}

void RuneFilePicker::choose_proxy_export(Function<void(Optional<ByteString>)> callback)
{
    auto directory = resolve_save_directory({});
    start_save_file_request("Export proxy configuration", "ZeroOmegaOptions.bak", move(directory),
        [callback = move(callback)](Optional<ByteString> selected_path, Optional<ByteString> error_message) mutable {
            if (!selected_path.has_value() && error_message.has_value())
                warnln("RuneFilePicker: proxy export portal failed: {}", *error_message);
            if (callback)
                callback(move(selected_path));
        });
}

void RuneFilePicker::open_files(Optional<u64> view_id, Web::HTML::FileFilter accepted_file_types, bool allow_multiple, bool installing)
{
    char const* title = installing ? "Install extension" : allow_multiple ? "Select files" : "Select file";
    Optional<u64> tracked_view_id = installing ? Optional<u64> {} : view_id;

    start_open_file_request(tracked_view_id, title, move(accepted_file_types), allow_multiple,
        [weak = make_weak_ptr(), view_id, allow_multiple, installing](Optional<Vector<ByteString>> paths, Optional<ByteString> error_message) {
            auto* self = weak.ptr();
            if (!self)
                return;
            if (installing) {
                if (paths.has_value() && paths->size() == 1)
                    self->m_hub.async_install_extension_from_file(paths->first());
                else if (error_message.has_value())
                    warnln("RuneFilePicker: open file portal failed: {}", *error_message);
                return;
            }
            if (!view_id.has_value())
                return;
            Vector<Web::HTML::SelectedFile> selected_files;
            if (paths.has_value()) {
                for (auto const& file_path : *paths) {
                    auto file = WebView::create_selected_file(file_path);
                    if (file.is_error()) {
                        warnln("RuneFilePicker: unable to open file {}: {}", file_path, file.error());
                    } else {
                        selected_files.append(file.release_value());
                        if (!allow_multiple)
                            break;
                    }
                }
            } else if (error_message.has_value()) {
                warnln("RuneFilePicker: open file portal failed: {}", *error_message);
            }
            self->m_hub.async_view_file_picker_closed(*view_id, selected_files);
        });
}

} // namespace Ladybird
