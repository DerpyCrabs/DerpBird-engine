#pragma once

#include "DerpBirdValueDispatcher.h"
#include "DerpBirdNetworkRequest.h"
#include "DerpBirdScriptTabs.h"
#include "DerpBirdScriptAudio.h"
#include "DerpBirdScriptDownloads.h"
#include "DerpBirdScriptNotifications.h"
#include "DerpBirdTabData.h"
#include "DerpBirdScriptCookies.h"
#include "DerpBirdScriptCommands.h"
#include <LibWebView/Application.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalNavigable.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/Profile.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>
#include <AK/Random.h>
#include <AK/WeakPtr.h>

namespace Ladybird {

class DerpBirdValueHost final : public Weakable<DerpBirdValueHost> {
public:
    AK_ALLOC_WITH_KMALLOC;
    DerpBirdScriptTabs tabs;
    DerpBirdScriptAudio audio;
    DerpBirdScriptDownloads downloads;
    DerpBirdScriptNotifications notifications;
    DerpBirdScriptCommands commands;
    Function<ErrorOr<void>(WebView::WebContentPage&, bool)> window_action;
    Function<void(WebView::WebContentPage&, bool, Function<void(ErrorOr<void>)>)> window_action_async;
    Function<void(WebView::WebContentPage&, String const&, ByteBuffer, Function<void(ErrorOr<void>)>)> clipboard_write_async;
    explicit DerpBirdValueHost(WebView::Application& application)
        : m_application(application)
    {
        m_application.on_derpbird_audio_changed = [this](auto& view) { audio.changed(view); };
        m_application.on_derpbird_scripts_changed = [this](JsonValue const& registry) {
            auto next_registry = std::make_shared<Web::DerpBirdScriptRegistry>();
            if (auto result = next_registry->replace(registry); result.is_error()) {
                warnln("Failed to update userscript host registry: {}", result.error());
                return;
            }
            m_registry = registry;
            m_menu_registry = move(next_registry);
            m_context_commands.clear();
            ++m_commands_generation;
            for (auto& [_, entry] : m_entries)
                entry->authority.replace_validated_registry(m_menu_registry);
            cancel_inactive_network();
            audio.prune();
            commands.prune();
            downloads.prune();
            notifications.prune();
            tabs.prune();
        };
        m_application.on_derpbird_value_request = [this](auto& page, auto& document, ByteBuffer payload, auto completion) {
            auto result = dispatch(page, document, payload.bytes(), completion);
            if (result.is_error()) completion(result.release_error());
        };
    }
    ~DerpBirdValueHost()
    {
        auto network = move(m_network);
        for (auto const& [_, item] : network) item.task->cancel();
        m_application.on_derpbird_audio_changed = nullptr;
        m_application.on_derpbird_value_request = nullptr;
        m_application.on_derpbird_scripts_changed = nullptr;
        // Normal quit uses shutdown() below. Unexpected teardown still drains
        // accepted writes before the storage workers exit.
        m_entries.clear();
        m_closing.clear();
    }
    u64 commands_generation() const { return m_commands_generation; }

    JsonArray list_commands(WebView::WebContentPage const& page, Optional<Web::HTML::CrossProcessId> clicked_document = {}, WeakPtr<WebView::CanonicalNavigable>* selected_out = nullptr)
    {
        auto result = commands.list(page, clicked_document);
        WebView::CanonicalNavigable const* selected = &page.traversable();
        if (clicked_document.has_value()) {
            selected = nullptr;
            page.traversable().for_each_in_inclusive_subtree([&](WebView::CanonicalNavigable const& navigable) {
                if (navigable.active_document().id() != *clicked_document) return IterationDecision::Continue;
                selected = &navigable; return IterationDecision::Break;
            });
            if (!selected) return JsonArray {};
        }
        if (selected_out)
            *selected_out = selected->make_weak_ptr();
        auto& document = selected->active_document();
        auto removed = m_context_commands.remove_all_matching([](auto const&, auto const& command) {
            auto* page = command.client ? command.client->page(command.page_id) : nullptr;
            return !command.document || !page || !page->is_open()
                || !active_document(*page, *command.document).has_value();
        });
        if (removed)
            ++m_commands_generation;
        Web::DerpBirdScriptMatchBudget budget;
        for (auto const& definition : m_menu_registry->definitions()) {
            if (result.size() >= 256) break;
            if (!definition.enabled || !definition.runs_in(page.client().session().is_private() == WebView::IsPrivate::Yes) || definition.run_at != Web::DerpBirdScriptRunAt::ContextMenu
                || definition.url_policy.evaluate(selected->active_document_url(), selected->is_top_level_traversable(), definition.file_access_granted, budget)
                    != Web::DerpBirdScriptEligibility::Allowed) continue;
            String key;
            for (auto const& [id, command] : m_context_commands) {
                if (command.document.ptr() == &document && command.script == definition.id && command.generation == definition.generation) {
                    key = id; break;
                }
            }
            if (key.is_empty()) {
                if (m_context_commands.size() >= 4096) break;
                key = generate_random_uuid();
                ++m_commands_generation;
                m_context_commands.set(key, ContextCommand { document.make_weak_ptr(), page.client().make_weak_ptr<WebView::WebContentClient>(), page.id(), definition.id, definition.generation, definition.configuration });
            }
            JsonObject item;
            item.set("id"sv, key);
            item.set("script"sv, definition.name);
            item.set("label"sv, "Run script"sv);
            item.set("title"sv, "Run on this page"sv);
            item.set("accessKey"sv, ""sv);
            item.set("autoClose"sv, true);
            result.must_append(move(item));
        }
        return result;
    }
    ErrorOr<void> invoke_command(WebView::WebContentPage const& page, String const& id, JsonObject const& event, Optional<Web::HTML::CrossProcessId> clicked_document = {})
    {
        if (clicked_document.has_value()) {
            bool active = false;
            page.traversable().for_each_in_inclusive_subtree([&](WebView::CanonicalNavigable const& navigable) {
                if (navigable.active_document().id() != *clicked_document) return IterationDecision::Continue;
                active = true;
                return IterationDecision::Break;
            });
            if (!active) return Error::from_string_literal("Context-menu document changed");
        }
        auto found = m_context_commands.find(id);
        if (found == m_context_commands.end()) return commands.invoke(page, id, event, clicked_document);
        auto const& command = found->value;
        auto* source_page = command.client ? command.client->page(command.page_id) : nullptr;
        if (!command.document || !source_page || !source_page->is_open()
            || !active_document(*source_page, *command.document).has_value()
            || (clicked_document.has_value() && command.document->id() != *clicked_document)
            || &source_page->traversable() != &page.traversable())
            return Error::from_string_literal("Context-menu script document changed");
        Optional<Web::HTML::CrossProcessId> selected_navigable;
        page.traversable().for_each_in_inclusive_subtree([&](WebView::CanonicalNavigable const& navigable) {
            if (&navigable.active_document() != command.document.ptr()) return IterationDecision::Continue;
            selected_navigable = navigable.id(); return IterationDecision::Break;
        });
        auto target = selected_navigable.has_value() ? page.page_hosting_navigable(*selected_navigable) : RefPtr<WebView::WebContentPage> {};
        if (!target || !target->is_open()) return Error::from_string_literal("Context-menu script page is unavailable");
        target->client().async_invoke_derpbird_context_script(target->id(), command.document->id(), command.script, command.configuration);
        return {};
    }
    void shutdown(Function<void()> completion)
    {
        m_shutdown.append(move(completion));
        if (m_stopping) { finish_shutdown(); return; }
        m_stopping = true;
        audio.shutdown();
        downloads.shutdown();
        notifications.shutdown();
        auto network = move(m_network);
        for (auto const& [_, item] : network) item.task->cancel();
        auto keys = m_entries.keys();
        for (auto key : keys) close_session(key);
        finish_shutdown();
    }

private:
    struct NetworkEntry {
        RefPtr<DerpBirdNetworkRequest> task;
        u64 connection { 0 };
        Web::PageId page { 0 };
        Web::HTML::CrossProcessId document {};
        FlatPtr session { 0 };
    };
    void prune_context_commands()
    {
        auto removed = m_context_commands.remove_all_matching([](auto const&, auto const& command) {
            auto* page = command.client ? command.client->page(command.page_id) : nullptr;
            return !command.document || !page || !page->is_open()
                || !active_document(*page, *command.document).has_value();
        });
        if (removed)
            ++m_commands_generation;
    }
    template<typename Predicate>
    void cancel_network_matching(Predicate&& predicate)
    {
        Vector<RefPtr<DerpBirdNetworkRequest>> to_cancel;
        auto keys = m_network.keys();
        for (auto const& id : keys) {
            if (auto found = m_network.find(id); found != m_network.end() && predicate(found->value)) {
                to_cancel.append(found->value.task);
                m_network.remove(found);
            }
        }
        for (auto& task : to_cancel)
            task->cancel();
    }
    void cancel_inactive_network()
    {
        cancel_network_matching([](NetworkEntry const& entry) { return !entry.task->is_active(); });
    }
    struct ContextCommand {
        WeakPtr<WebView::CanonicalDocument> document;
        WeakPtr<WebView::WebContentClient> client;
        Web::PageId page_id;
        String script;
        u64 generation;
        String configuration;
    };
    std::shared_ptr<Web::DerpBirdScriptRegistry const> m_menu_registry { std::make_shared<Web::DerpBirdScriptRegistry>() };
    u64 m_commands_generation { 0 };
    HashMap<String, ContextCommand> m_context_commands;
    struct Entry {
        Entry(String directory, bool is_private, u64 serial)
            : service(move(directory), is_private), authority(service, is_private), serial(serial) { }
        DerpBirdTabData tab_data;
        DerpBirdValueService service;
        DerpBirdValueAuthority authority;
        u64 serial;
    };
    static Optional<bool> active_document(WebView::WebContentPage& page, WebView::CanonicalDocument& document)
    {
        Optional<bool> top_level;
        page.traversable().for_each_in_inclusive_subtree([&](WebView::CanonicalNavigable const& navigable) {
            if (&navigable.active_document() != &document) return IterationDecision::Continue;
            top_level = navigable.is_top_level_traversable();
            return IterationDecision::Break;
        });
        return top_level;
    }
    ErrorOr<void> dispatch(WebView::WebContentPage& page, WebView::CanonicalDocument& document,
        ReadonlyBytes payload, DerpBirdValueDispatcher::Completion& completion)
    {
        if (m_stopping) return Error::from_string_literal("Userscript storage is shutting down");
        auto top_level = active_document(page, document);
        if (!top_level.has_value()) return Error::from_string_literal("Userscript document is not active");
        auto& session = page.client().session();
        auto key = reinterpret_cast<FlatPtr>(&session);
        auto entry = m_entries.get(key).value_or(nullptr);
        if (!entry) {
            bool is_private = session.is_private() == WebView::IsPrivate::Yes;
            auto directory = is_private ? String {} : TRY(String::formatted("{}/GMValues", WebView::Application::profile().paths().data));
            entry = std::make_shared<Entry>(move(directory), is_private, m_next_serial++);
            entry->authority.replace_validated_registry(m_menu_registry);
            m_entries.set(key, entry);
            session.on_derpbird_values_close = [weak = make_weak_ptr(), key] {
                if (weak) weak->close_session(key);
            };
        }
        auto context = DerpBirdValueAuthority::Context { page.client().child_id(), page.id(), document.id() };
        page.client().on_derpbird_values_close = [self = make_weak_ptr(), weak = std::weak_ptr<Entry>(entry), connection = context.connection] {
            if (auto owner = weak.lock()) owner->authority.revoke_connection(connection);
            if (self) {
                self->cancel_network_matching([connection](NetworkEntry const& item) { return item.connection == connection; });
                self->prune_context_commands();
                self->audio.prune();
                self->commands.prune();
                self->downloads.prune();
                self->notifications.prune();
                self->tabs.prune();
            }
        };
        document.on_derpbird_values_revoke = [self = make_weak_ptr(), weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(), context] {
            if (auto owner = weak.lock()) owner->authority.revoke_document(context);
            if (client) client->cancel_derpbird_value_events(context.page, context.document);
            if (self) {
                self->cancel_network_matching([context](NetworkEntry const& item) {
                    return item.connection == context.connection && item.page == context.page && item.document == context.document;
                });
                self->prune_context_commands();
                self->audio.prune();
                self->commands.prune();
                self->downloads.prune();
                self->notifications.prune();
                self->tabs.prune();
            }
        };
        // Shared completion holder also handles synchronous dispatch failure. It
        // does not own a session/document or keep private browsing alive.
        using Protocol = Web::DerpBirdValueProtocol;
        auto decoded = TRY(Protocol::decode_request(payload));
        auto done = std::make_shared<DerpBirdValueDispatcher::Completion>(move(completion));
        if (decoded.method == Protocol::Method::Cookie || decoded.method == Protocol::Method::CookieLegacy) {
            auto result = [&]() -> ErrorOr<ByteBuffer> {
                if (!session.cookie_jar) return Error::from_string_literal("Cookie store is unavailable");
                auto const& token = decoded.identity;
                return DerpBirdScriptCookies::dispatch(*session.cookie_jar, document.creation_url(), decoded, [&](URL::URL const& url) {
                    return entry->authority.cookie_permission(context, token, decoded.method, url);
                }, session.is_private() == WebView::IsPrivate::Yes);
            }();
            (*done)(move(result));
            return {};
        }
        if (decoded.method == Protocol::Method::Audio || decoded.method == Protocol::Method::AudioLegacy) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                TRY(entry->authority.audio_permission(context, token, decoded.method));
                auto valid = [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(), document = document.make_weak_ptr(), context, token, method = decoded.method] {
                    auto owner = weak.lock();
                    if (!owner || !client || !document) return false;
                    auto* page = client->page(context.page);
                    return page && page->is_open() && active_document(*page, *document).has_value()
                        && !owner->authority.audio_permission(context, token, method).is_error();
                };
                return audio.dispatch(page.view(), token, decoded, move(valid), [done](auto response) { (*done)(move(response)); });
            }();
            if (result.is_error()) (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::WindowClose || decoded.method == Protocol::Method::WindowFocus) {
            auto result = [&]() -> ErrorOr<ByteBuffer> {
                auto const& token = decoded.identity;
                TRY(entry->authority.window_permission(context, token, decoded.method));
                if (window_action_async) {
                    window_action_async(page, decoded.method == Protocol::Method::WindowClose, [done](ErrorOr<void> result) {
                        if (result.is_error()) (*done)(result.release_error());
                        else (*done)(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                    });
                    return ByteBuffer {};
                }
                if (!window_action) return Error::from_string_literal("Window host is unavailable");
                TRY(window_action(page, decoded.method == Protocol::Method::WindowClose));
                return Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 });
            }();
            if (result.is_error() || !result.value().is_empty()) (*done)(move(result));
            return {};
        }
        if (decoded.method == Protocol::Method::Notify || decoded.method == Protocol::Method::NotifyLegacy || decoded.method == Protocol::Method::NotifyWait || decoded.method == Protocol::Method::NotifyActivate) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                auto script=TRY(entry->authority.notification_permission(context,token,decoded.method));
                auto valid=[weak=std::weak_ptr<Entry>(entry),client=page.client().make_weak_ptr<WebView::WebContentClient>(),document=document.make_weak_ptr(),context,token]{
                    auto owner=weak.lock();if(!owner||!client||!document)return false;auto* page=client->page(context.page);
                    return page&&page->is_open()&&active_document(*page,*document).has_value()&&!owner->authority.notification_permission(context,token,Protocol::Method::NotifyWait).is_error();
                };
                auto scope = TRY(String::formatted("{}:{}", entry->serial, script.id));
                String configuration;
                for(auto const& definition:m_menu_registry->definitions())
                    if(definition.id==script.id)configuration=definition.configuration;
                auto keep_alive=[self=make_weak_ptr(),session=session.make_weak_ptr(),script=script.id,configuration]{
                    if(!self||!session||configuration.is_empty())return false;
                    for(auto const& definition:self->m_menu_registry->definitions())
                        if(definition.id==script&&definition.enabled&&definition.configuration==configuration)return true;
                    return false;
                };
                return notifications.dispatch(page,token,scope,script.name,decoded,move(valid),[done](auto response){(*done)(move(response));},move(keep_alive));
            }();
            if (result.is_error())
                (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::Download || decoded.method == Protocol::Method::DownloadLegacy
            || decoded.method == Protocol::Method::DownloadAbort || decoded.method == Protocol::Method::DownloadWatch
            || decoded.method == Protocol::Method::DownloadChunk || decoded.method == Protocol::Method::DownloadFinish) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                TRY(entry->authority.download_permission(context, token, decoded.method));
                auto valid = [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(),
                                 document = document.make_weak_ptr(), context, token] {
                    auto owner = weak.lock();
                    if (!owner || !client || !document) return false;
                    auto* page = client->page(context.page);
                    return page && page->is_open() && active_document(*page, *document).has_value()
                        && !owner->authority.download_permission(context, token, Protocol::Method::DownloadWatch).is_error();
                };
                return downloads.dispatch(page, token, decoded, move(valid), [done](auto result) { (*done)(move(result)); });
            }();
            if (result.is_error()) (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::TabGet || decoded.method == Protocol::Method::TabGetLegacy
            || decoded.method == Protocol::Method::TabSave || decoded.method == Protocol::Method::TabSaveLegacy
            || decoded.method == Protocol::Method::TabsGet || decoded.method == Protocol::Method::TabsGetLegacy) {
            auto result = [&]() -> ErrorOr<ByteBuffer> {
                auto const& token = decoded.identity;
                auto script = TRY(entry->authority.tab_data_permission(context, token, decoded.method));
                return entry->tab_data.dispatch(page.view(), script, decoded);
            }();
            (*done)(move(result));
            return {};
        }
        if (decoded.method == Protocol::Method::MenuRegister || decoded.method == Protocol::Method::MenuRegisterLegacy
            || decoded.method == Protocol::Method::MenuRemove || decoded.method == Protocol::Method::MenuRemoveLegacy || decoded.method == Protocol::Method::MenuWait) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                auto script = TRY(entry->authority.menu_permission(context, token, decoded.method));
                auto valid = [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(),
                                 document = document.make_weak_ptr(), context, token] {
                    auto owner = weak.lock();
                    if (!owner || !client || !document) return false;
                    auto* page = client->page(context.page);
                    return page && page->is_open() && active_document(*page, *document).has_value()
                        && !owner->authority.menu_permission(context, token, Protocol::Method::MenuWait).is_error();
                };
                return commands.dispatch(page, token, move(script.id), move(script.name), decoded, move(valid), [done](auto result) { (*done)(move(result)); }, context.document);
            }();
            if (result.is_error()) (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::TabOpen || decoded.method == Protocol::Method::TabOpenLegacy
            || decoded.method == Protocol::Method::TabClose || decoded.method == Protocol::Method::TabWatch) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                TRY(entry->authority.tab_permission(context, token, decoded.method));
                auto valid = [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(),
                                 document = document.make_weak_ptr(), context, token] {
                    auto owner = weak.lock();
                    if (!owner || !client || !document) return false;
                    auto* page = client->page(context.page);
                    return page && page->is_open() && active_document(*page, *document).has_value()
                        && !owner->authority.tab_permission(context, token, Protocol::Method::TabWatch).is_error();
                };
                return tabs.dispatch(page, token, decoded, move(valid), [done](auto result) { (*done)(move(result)); });
            }();
            if (result.is_error()) (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::Clipboard || decoded.method == Protocol::Method::ClipboardLegacy) {
            auto result = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                TRY(entry->authority.clipboard_permission(context, token, decoded.method));
                if (!clipboard_write_async)
                    return Error::from_string_literal("System clipboard is unavailable");
                clipboard_write_async(page, decoded.key, TRY(ByteBuffer::copy(decoded.updates[0].value->bytes())), [done](ErrorOr<void> result) {
                    if (result.is_error()) (*done)(result.release_error());
                    else (*done)(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                });
                return {};
            }();
            if (result.is_error()) (*done)(result.release_error());
            return {};
        }
        if (decoded.method == Protocol::Method::Network || decoded.method == Protocol::Method::NetworkLegacy || decoded.method == Protocol::Method::NetworkAbort || decoded.method == Protocol::Method::NetworkRead) {
            auto dispatch_network = [&]() -> ErrorOr<void> {
                auto const& token = decoded.identity;
                auto policy = TRY(entry->authority.network_policy(context, token, decoded.method));
                auto id = TRY(String::formatted("{}:{}", token, decoded.key));
                if (decoded.method == Protocol::Method::NetworkRead) {
                    auto found = m_network.find(id);
                    if (found == m_network.end()) return Error::from_string_literal("Unknown userscript response stream");
                    return found->value.task->read([done](auto response) { (*done)(move(response)); });
                }
                if (decoded.method == Protocol::Method::NetworkAbort) {
                    if (auto found = m_network.take(id); found.has_value()) found->task->cancel();
                    (*done)(Protocol::encode(Protocol::Response { Protocol::Kind::Revision, {}, {}, {}, 0 }));
                    return {};
                }
                if (m_network.size() >= 32 || m_network.contains(id))
                    return Error::from_string_literal("Too many or duplicate userscript network requests");
                auto valid = [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(),
                                 document = document.make_weak_ptr(), context, token, method = decoded.method] {
                    auto owner = weak.lock();
                    if (!owner || !client || !document) return false;
                    auto* page = client->page(context.page);
                    return page && page->is_open() && active_document(*page, *document).has_value()
                        && !owner->authority.network_policy(context, token, method).is_error();
                };
                auto task = DerpBirdNetworkRequest::construct(move(policy), document.creation_url(), session.is_private(), [valid] { return valid(); },
                    [done, valid](ErrorOr<ByteBuffer> response) mutable {
                        if (valid()) (*done)(move(response));
                    });
                m_network.set(id, NetworkEntry { task, context.connection, context.page, context.document, key });
                task->on_finished = [weak = make_weak_ptr(), id] {
                    if (weak) weak->m_network.remove(id);
                };
                auto result = task->start(decoded.updates[0].value->bytes());
                if (result.is_error()) {
                    m_network.remove(id);
                    return result.release_error();
                }
                return {};
            }();
            if (dispatch_network.is_error()) (*done)(dispatch_network.release_error());
            return {};
        }
        auto result = DerpBirdValueDispatcher::dispatch(entry->authority, context, document.creation_url(), *top_level, move(decoded),
            [done, weak_client = page.client().make_weak_ptr<WebView::WebContentClient>(), page_id = page.id(), weak_document = document.make_weak_ptr()](auto response) mutable {
                if (!weak_client || !weak_document) return;
                auto* page = weak_client->page(page_id);
                if (!page || !page->is_open() || !active_document(*page, *weak_document).has_value()) return;
                (*done)(move(response));
            }, {}, [weak = std::weak_ptr<Entry>(entry), client = page.client().make_weak_ptr<WebView::WebContentClient>(),
                       weak_document = document.make_weak_ptr(), context](u64 subscription, size_t bytes) -> ErrorOr<DerpBirdValueDispatcher::EventSink> {
                if (!client || !weak_document) return Error::from_string_literal("Userscript event document closed");
                auto* page = client->page(context.page);
                if (!page || !active_document(*page, *weak_document).has_value())
                    return Error::from_string_literal("Userscript event document inactive");
                auto reservation = TRY(client->reserve_derpbird_value_event(context.page, context.document, bytes));
                return DerpBirdValueDispatcher::EventSink { [weak, context, subscription, reservation = move(reservation)](ByteBuffer packet) {
                    auto cancel = [weak, context, subscription] {
                        if (auto owner = weak.lock()) owner->authority.cancel_subscription(context, subscription);
                    };
                    auto sent = reservation->enqueue(move(packet), [cancel](auto result) {
                        if (result.is_error()) cancel();
                    });
                    if (sent.is_error()) cancel();
                } };
            });
        if (result.is_error()) (*done)(result.release_error());
        return {};
    }
    void close_session(FlatPtr key)
    {
        auto entry = m_entries.take(key).value_or(nullptr);
        if (!entry) return;
        cancel_network_matching([key](NetworkEntry const& item) { return item.session == key; });
        entry->authority.replace_validated_registry(std::make_shared<Web::DerpBirdScriptRegistry>());
        auto serial = entry->serial;
        if (auto prefix = String::formatted("{}:", serial); !prefix.is_error())
            notifications.close_session(prefix.release_value());
        m_closing.set(serial, entry);
        if (auto result = entry->service.close([weak = make_weak_ptr(), serial] {
                if (!weak) return;
                weak->m_closing.remove(serial);
                weak->finish_shutdown();
            }); result.is_error()) {
            m_closing.remove(serial);
            finish_shutdown();
        }
    }
    void finish_shutdown()
    {
        if (m_stopping && m_entries.is_empty() && m_closing.is_empty() && !m_shutdown.is_empty()) {
            auto completions = move(m_shutdown);
            for (auto& completion : completions) completion();
        }
    }
    HashMap<String, NetworkEntry> m_network;
    WebView::Application& m_application;
    JsonValue m_registry { JsonArray {} };
    HashMap<FlatPtr, std::shared_ptr<Entry>> m_entries;
    HashMap<u64, std::shared_ptr<Entry>> m_closing;
    u64 m_next_serial { 1 };
    bool m_stopping { false };
    Vector<Function<void()>> m_shutdown;
};

}
