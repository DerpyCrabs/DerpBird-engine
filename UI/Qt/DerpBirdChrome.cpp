#include <UI/Qt/DerpBirdActivityOverlay.h>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <UI/Qt/PlainText.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/QuickSort.h>
#include <LibURL/Parser.h>
#include <QAction>
#include <LibWebView/BrowsingSession.h>
#include <UI/Qt/SessionStore.h>
#include <LibWebView/Profile.h>
#include <LibWebView/WebUI.h>
#include <UI/Qt/DerpBirdImport.h>
#include <UI/Qt/DerpBirdFilePicker.h>
#include <UI/Qt/DerpBirdProxy.h>
#include <UI/Qt/DerpBirdPageSources.h>
#include <QRegion>
#include <QLayout>
#include <QScopedValueRollback>
#include <cmath>
#include <QBuffer>
#include <LibWebView/URL.h>
#include <QResizeEvent>
#include <QTimer>
#include <QWindow>
#include <QShortcut>
#include <QKeyEvent>
#include <QUuid>
#include <UI/Qt/Application.h>
#include <UI/Qt/Bookmarks.h>
#include <UI/Qt/BrowserWindow.h>
#include <UI/Qt/DerpBirdChrome.h>
#include <UI/Qt/DerpBirdTabPolicy.h>
#include <UI/Qt/DerpBirdDialog.h>
#include <UI/Qt/DerpBirdAutomation.h>
#include <UI/Qt/DerpBirdWindowScreenshot.h>
#include <QToolTip>
#include <UI/Qt/DerpBirdDevTools.h>
#include <UI/Qt/DerpBirdCredentialFill.h>
#include <UI/Qt/DerpBirdStyleStore.h>
#include <UI/Qt/DerpBirdScriptStore.h>
#include <UI/Qt/DerpBirdScriptInstall.h>
#include <UI/Qt/DerpBirdSourceFolders.h>
#include <QThread>
#include <memory>
#include <LibWebCommon/WebView/PageInfo.h>
#include <UI/Qt/DerpBirdSourceDownload.h>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QPainter>
#include <QCursor>
#include <QProcess>
#include <QFileInfo>
#include <UI/Qt/NavigationPolicy.h>
#include <UI/Qt/StringUtils.h>
#include <UI/Qt/Tab.h>
#include <UI/Qt/SystemAppearance.h>
#include <UI/Qt/Theme.h>
#include <UI/Qt/WebContentView.h>

namespace Ladybird {

static String tab_id(Tab const& tab)
{
    return ak_string_from_qstring(tab.property("derpbirdId").toString());
}

static constexpr char const* DERPBIRD_TAB_DRAG_MIME = "application/x-derpbird-tab";
struct ActiveExternalTabDrag {
    QPointer<BrowserWindow> source_window;
    QPointer<Tab> tab;
    bool dropped_in_browser { false };
};
static ActiveExternalTabDrag s_active_tab_drag;

static String chrome_window_id(BrowserWindow const& window, QString const& fallback)
{
    if (auto id = window.session_window_id(); id.has_value())
        return String::number(*id);
    return ak_string_from_qstring(fallback);
}

static void record_address_engagement(WebView::Autocomplete& autocomplete, JsonObject const& data, String const& committed_text, URL::URL const& parsed)
{
    auto destination_url = parsed.serialize();
    if (destination_url == "about:settings#search"sv || destination_url == "about:derpbird"sv)
        return;
    auto kind_str = data.get_string("destinationKind"sv);
    WebView::OmniboxDestinationKind destination_kind;
    if (kind_str == "search"sv)
        destination_kind = WebView::OmniboxDestinationKind::Search;
    else if (kind_str == "url"sv)
        destination_kind = WebView::OmniboxDestinationKind::URL;
    else
        destination_kind = WebView::classify_user_input(committed_text).classification == WebView::UserInputClassification::Search
            ? WebView::OmniboxDestinationKind::Search
            : WebView::OmniboxDestinationKind::URL;
    auto query = data.get_string("query"sv);
    auto input = (query.has_value() && !query->bytes_as_string_view().trim_whitespace().is_empty()) ? *query : committed_text;
    auto destination = destination_kind == WebView::OmniboxDestinationKind::URL ? destination_url : committed_text;
    autocomplete.record_engagement({
        .input = AK::move(input),
        .destination_kind = destination_kind,
        .destination = AK::move(destination),
        .was_explicit = data.get_bool("explicit"sv).value_or(false),
    });
}

static bool is_shell_new_tab_page(Tab const* tab);

static String normalize_video_super_resolution_mode(StringView mode)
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

DerpBirdChrome::DerpBirdChrome(BrowserWindow& window)
    : QWidget(&window)
    , WebView::SettingsObserver(Application::settings())
    , m_window(window)
{
    if (auto result = Application::the().derpbird_style_store(); result.is_error())
        warnln("Unable to load user styles: {}", result.error());
    if (auto result = Application::the().derpbird_script_store(); result.is_error())
        warnln("Unable to load userscripts: {}", result.error());
    m_shell_preferences = std::make_unique<QSettings>(QString::fromUtf8(Application::the().derpbird_profile_paths().config.characters()) + "/DerpBirdChrome.ini", QSettings::IniFormat);
    m_always_close = m_shell_preferences->value("alwaysClose", true).toBool();
    m_wrap_tabs = m_shell_preferences->value("wrapTabs", false).toBool();
    m_preferences_timer.setSingleShot(true);
    connect(&m_preferences_timer, &QTimer::timeout, this, [this] { m_shell_preferences->sync(); });
    m_download_timer.setSingleShot(true);
    connect(&m_download_timer, &QTimer::timeout, this, &DerpBirdChrome::queue_snapshot);
    m_tree_restore_timer.setSingleShot(true);
    connect(&m_tree_restore_timer, &QTimer::timeout, this, [this] {
        if (m_restore_pending) {
            m_restore_pending = false;
            restore_splits();
        }
        normalize_tree_order();
        queue_snapshot();
        schedule_prewarm();
    });
    // Upgrade the legacy shell-only theme to the browser-wide appearance setting once.
    if (m_shell_preferences->contains("theme")) {
        auto appearance = Application::settings().appearance();
        if (appearance.interface_theme == WebView::ThemePreference::System) {
            appearance.interface_theme = m_shell_preferences->value("theme").toString() == "light"
                ? WebView::ThemePreference::Light : WebView::ThemePreference::Dark;
            Application::settings().set_appearance(appearance);
        }
        m_shell_preferences->remove("theme");
    }
    connect(&SystemAppearance::the(), &SystemAppearance::interface_appearance_changed, this, [this] { queue_snapshot(); });
    Application::the().add_video_super_resolution_status_listener(this, [this] { queue_snapshot(); });
    m_window_dialog.changed = [this] { queue_snapshot(); };
    load_workspaces();
    // Browser commands must also work while focus belongs to a web page.
    // The native menu/toolbar is hidden when this chrome is active.
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_H), &window, [this] {
        JsonObject request;
        request.set("type"sv, "browser.open-page"sv);
        request.set("page"sv, "history"sv);
        if (auto result = command(request); result.is_error())
            warnln("Unable to open history: {}", result.error());
    });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_M), &window, [] {
        Application::the().show_process_manager();
    });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_D), &window, [this] {
        if (auto* tab = m_window.current_tab()) {
            tab->ensure_loaded();
            tab->show_bookmark_popover();
        }
    });
    new QShortcut(QKeySequence(Qt::Key_F12), &window, [this] { if (auto* tab = m_window.current_tab()) { if (auto result = inspect_tab(*tab); result.is_error()) warnln("{}", result.error()); } });
    WebContentViewInitialState initial;
    initial.is_private = window.is_private();
    initial.maximum_frames_per_second = window.refresh_rate();
    initial.display_id = window.display_id();
    m_shell = new WebContentView(this, {}, initial);
    m_shell->show_in_page_host_of_its_own();
    // Loading profile stores can dispatch a resize before the shell exists.
    // Apply the current size even if Qt does not send another resize.
    m_shell->set_device_pixel_ratio(devicePixelRatioF());
    m_shell->setGeometry(rect());
    m_shell->set_transparent_background(true);
    setAcceptDrops(true);
    m_shell->setAcceptDrops(true);
    m_shell->installEventFilter(this);
    m_file_picker = new DerpBirdFilePicker(this);
    m_shell->on_request_file_picker = [this](auto const& types, auto multiple) {
        m_file_picker->open(types, multiple, [this](auto files) { m_shell->file_picker_closed(AK::move(files)); });
    };
    m_surface_state_timer.setSingleShot(true);
    connect(&m_surface_state_timer, &QTimer::timeout, this, [this] { apply_pending_surface_state(); });
    connect(m_shell, &WebContentView::ready_to_paint, this, [this] { apply_pending_surface_state(); });
    m_source_watcher = new QFileSystemWatcher(this);
    auto* source_timer = new QTimer(this);
    source_timer->setSingleShot(true);
    source_timer->setInterval(500);
    connect(m_source_watcher, &QFileSystemWatcher::directoryChanged, source_timer, [source_timer] { source_timer->start(); });
    connect(m_source_watcher, &QFileSystemWatcher::fileChanged, source_timer, [source_timer] { source_timer->start(); });
    connect(source_timer, &QTimer::timeout, this, [this] {
        m_shell->send_derpbird_shell_message("derpbird.sources-changed"_string, JsonValue {});
    });
    m_autocomplete = std::make_unique<WebView::Autocomplete>(Application::the(), window.is_private());
    m_autocomplete->on_autocomplete_query_complete = [this](u64 query, auto suggestions, auto) {
        if (query != m_suggestion_query)
            return;
        JsonArray items;
        for (auto const& suggestion : suggestions) {
            if (suggestion.text == "about:derpbird"sv) continue;
            if (items.size() >= 8) break;
            JsonObject item;
            item.set("text"sv, suggestion.text);
            item.set("title"sv, suggestion.title.value_or(suggestion.text));
            if (suggestion.favicon_png.has_value()) {
                auto const& bytes = *suggestion.favicon_png;
                auto icon = QImage::fromData(bytes.data(), static_cast<int>(bytes.size()), "PNG");
                if (!icon.isNull()) {
                    QByteArray png;
                    QBuffer buffer(&png);
                    buffer.open(QIODevice::WriteOnly);
                    if (icon.scaled(24, 24, Qt::KeepAspectRatio, Qt::SmoothTransformation).save(&buffer, "PNG"))
                        item.set("favicon"sv, ak_string_from_qstring("data:image/png;base64," + QString::fromLatin1(png.toBase64())));
                }
            }
            if (suggestion.subtitle.has_value()) item.set("subtitle"sv, *suggestion.subtitle);
            if (suggestion.can_be_automatically_selected) item.set("autoSelect"sv, true);
            if (suggestion.can_be_inline_completed) item.set("inlineComplete"sv, true);
            if (suggestion.is_verbatim) item.set("verbatim"sv, true);
            using Source = WebView::AutocompleteSuggestionSource;
            switch (suggestion.source) {
            case Source::Search: item.set("source"sv, "search"sv); break;
            case Source::History:
            case Source::Adaptive: item.set("source"sv, "history"sv); break;
            case Source::Bookmark: item.set("source"sv, "bookmark"sv); break;
            case Source::ChooseSearchEngine: item.set("source"sv, "settings"sv); break;
            default: item.set("source"sv, "page"sv); break;
            }
            items.must_append(AK::move(item));
        }
        JsonObject result;
        result.set("query"sv, query);
        result.set("items"sv, AK::move(items));
        m_address_suggestions = AK::move(result);
        queue_snapshot();
    };
    m_credential_proposal.on_change = [this] { queue_snapshot(); };
    m_shell->on_derpbird_request = [this](auto const& data, auto completion) {
        if (data.is_object()) {
            auto type = data.as_object().get_string("type"sv);
            if (type.has_value() && type->bytes_as_string_view().starts_with("proxy."sv)) {
                if (m_window.is_private() == WebView::IsPrivate::Yes || Application::the().derpbird_profile_is_temporary()) {
                    completion(Error::from_string_literal("Edit proxy settings in a regular persistent window")); return;
                }
                auto matches_active_proxy_page = [](Tab const* tab, Optional<String const&> requested) {
                    if (!tab || !tab->is_loaded() || !requested.has_value())
                        return false;
                    auto const& active = tab->view().displayed_url();
                    if (active.serialize() == *requested)
                        return true;
                    if (!active.scheme().is_one_of("http"sv, "https"sv))
                        return false;
                    auto parsed = URL::Parser::basic_parse(*requested);
                    return parsed.has_value()
                        && parsed->scheme().is_one_of("http"sv, "https"sv)
                        && parsed->serialized_host() == active.serialized_host();
                };
                if (type == "proxy.site"sv) {
                    auto* tab = m_window.current_tab();
                    auto requested = data.as_object().get_string("url"sv);
                    if (!matches_active_proxy_page(tab, requested)) {
                        completion(Error::from_string_literal("The active page changed; reopen the proxy switcher")); return;
                    }
                    tab->view().derpbird_command("proxy.site"_string, data, AK::move(completion)); return;
                }
                if (type == "proxy.get"sv) {
                    auto state = DerpBirdProxy::state();
                    if (state.is_error()) completion(state.release_error());
                    else completion(JsonValue(state.release_value()));
                    return;
                }
                if (type == "proxy.replace"sv) {
                    if (auto current_url = data.as_object().get_string("currentURL"sv); current_url.has_value()) {
                        auto* tab = m_window.current_tab();
                        if (!matches_active_proxy_page(tab, current_url)) {
                            completion(Error::from_string_literal("The active page changed; reopen the proxy switcher")); return;
                        }
                    }
                    auto result = DerpBirdProxy::replace(data.as_object());
                    if (!result.is_error()) {
                        for (auto* widget : QApplication::topLevelWidgets())
                            if (auto* window = as_if<BrowserWindow>(widget); window && window->derpbird_chrome()) {
                                window->derpbird_chrome()->m_proxy_url.clear();
                                window->derpbird_chrome()->queue_snapshot();
                            }
                    }
                    completion(AK::move(result)); return;
                }
                completion(Error::from_string_literal("Unknown proxy operation")); return;
            }
            if (type.has_value() && (type->bytes_as_string_view().starts_with("import."sv) || type == "credentials.import-csv"sv)) {
                if (m_window.is_private() == WebView::IsPrivate::Yes || Application::the().derpbird_profile_is_temporary()) {
                    completion(Error::from_string_literal("Import requires a regular persistent profile")); return;
                }
                if (type == "import.status"sv) { completion(DerpBirdImport::status()); return; }
                if (type == "import.dismiss"sv) { completion(DerpBirdImport::dismiss()); return; }
                if (type == "import.passwords"sv) {
                    if (m_password_import) { completion(Error::from_string_literal("Password import is already running")); return; }
                    m_password_import = true;
                    auto done = std::make_shared<decltype(completion)>(AK::move(completion));
                    auto* picker = new QFileDialog(&m_window, "Import Chrome passwords", QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation), "CSV files (*.csv)");
                    picker->setAttribute(Qt::WA_DeleteOnClose);
                    picker->setFileMode(QFileDialog::ExistingFile);
                    connect(picker, &QDialog::finished, this, [this, picker, done](int result) mutable {
                        auto paths = result == QDialog::Accepted ? picker->selectedFiles() : QStringList {};
                        if (paths.isEmpty()) {
                            m_password_import = false;
                            JsonObject cancelled;
                            cancelled.set("cancelled"sv, true);
                            (*done)(JsonValue { AK::move(cancelled) });
                            return;
                        }
                        JsonObject request;
                        request.set("type"sv, "credentials.import-csv"sv);
                        request.set("path"sv, ak_string_from_qstring(paths.first()));
                        Application::the().derpbird_credentials_request(JsonValue { AK::move(request) }, false,
                            [self = QPointer(this), done](auto result) mutable { if (self) self->m_password_import = false; (*done)(AK::move(result)); });
                    });
                    picker->open();
                    return;
                }
                if (type == "import.chrome"sv) {
                    if (m_import) { completion(Error::from_string_literal("Import is already running")); return; }
                    auto profile = data.as_object().get_string("profile"sv);
                    bool found = false;
                    QString selected;
                    if (profile.has_value()) selected = QString::fromUtf8(profile->bytes_as_string_view().characters_without_null_termination(), profile->bytes().size());
                    for (auto const& item : DerpBirdImport::profiles()) if (item.toObject()["id"].toString() == selected) found = true;
                    if (!found) { completion(Error::from_string_literal("Chrome profile no longer exists")); return; }
                    auto serialized = data.serialized();
                    auto request = QJsonDocument::fromJson(QByteArray(serialized.bytes_as_string_view().characters_without_null_termination(), serialized.bytes().size())).object();
                    m_import = new DerpBirdImport(this);
                    auto result = m_import->start(AK::move(request), [this](QString const& text, bool pinned) {
                        auto parsed = URL::Parser::basic_parse(ak_string_from_qstring(text));
                        if (!parsed.has_value()) return;
                        auto& tab = m_window.new_tab_from_url(*parsed, Web::HTML::ActivateTab::No, BrowserWindow::TabLocation::end());
                        if (pinned) tab.set_pinned(true);
                    }, AK::move(completion));
                    if (result.is_error()) warnln("{}", "Import could not start");
                    return;
                }
                completion(Error::from_string_literal("Unknown import operation")); return;
            }
            if (type == "styles.status"sv) {
                auto* tab = m_window.current_tab();
                if (!tab || !tab->is_loaded()) {
                    completion(Error::from_string_literal("Откройте страницу для просмотра состояния стилей.")); return;
                }
                auto store = Application::the().derpbird_style_store();
                if (store.is_error()) { completion(store.release_error()); return; }
                auto revision = store.value()->revision();
                auto shell_document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                auto top_document = tab->view().derpbird_document();
                auto valid = [self = QPointer { this }, target = QPointer { tab }, view = QPointer { &tab->view() }, shell_document, channel, top_document, revision] {
                    if (!self || !target || !view || self->m_window.current_tab() != target || !target->is_loaded()
                        || &target->view() != view || view->crash_overlay_active()
                        || view->derpbird_document() != top_document
                        || !self->m_shell->derpbird_page_open() || self->m_shell->crash_overlay_active()
                        || self->m_shell->derpbird_shell_channel() != channel
                        || self->m_shell->derpbird_document() != shell_document) return false;
                    auto current = Application::the().derpbird_style_store();
                    return !current.is_error() && current.value()->revision() == revision;
                };
                auto reply = std::make_shared<decltype(completion)>(AK::move(completion));
                tab->view().request_internal_page_info(WebView::PageInfoType::DerpBirdStyleStatus)
                    ->when_resolved([reply, valid, revision](auto const& text) {
                        if (!valid()) { (*reply)(Error::from_string_literal("Страница или стили изменились; запросите состояние заново.")); return; }
                        auto value = JsonValue::from_string(text);
                        if (value.is_error() || !value.value().is_object()) {
                            (*reply)(Error::from_string_literal("Состояние стилей пока недоступно.")); return;
                        }
                        auto status = value.release_value().as_object();
                        status.set("revision"sv, revision);
                        (*reply)(JsonValue(AK::move(status)));
                    })
                    .when_rejected([reply](auto const&) { (*reply)(Error::from_string_literal("Не удалось получить состояние стилей страницы.")); });
                return;
            }
            if (type == "scripts.folders"sv || type == "styles.folders"sv) {
                bool scripts = type == "scripts.folders"sv;
                if (m_window.is_private() == WebView::IsPrivate::Yes || m_source_scans.contains(scripts)) {
                    completion(Error::from_string_literal("Source directories require a regular window and no pending scan")); return;
                }
                auto path = QString::fromUtf8(Application::the().derpbird_profile_paths().data.characters())
                    + (scripts ? "/DerpBirdScriptFolders.json" : "/DerpBirdStyleFolders.json");
                // Only the native picker/config mutation touches the GUI thread.
                if (data.as_object().get_string("action"sv) != "list"sv) {
                    auto configured = derpbird_source_folders(this, path, scripts, data.as_object(), false);
                    if (configured.is_error()) { completion(configured.release_error()); return; }
                }
                m_source_scans.insert(scripts);
                auto document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                struct ScanResult { Optional<ErrorOr<JsonValue>> result; QStringList watches; };
                auto scan = std::make_shared<ScanResult>();
                auto* thread = QThread::create([scan, path, scripts] {
                    JsonObject request; request.set("action"sv, "list"sv);
                    scan->result = derpbird_source_folders(nullptr, path, scripts, request, true, &scan->watches);
                });
                connect(thread, &QThread::finished, this, [this, scan, scripts, document, channel, completion = AK::move(completion)]() mutable {
                    m_source_scans.remove(scripts);
                    if (!m_shell->derpbird_page_open() || m_shell->derpbird_shell_channel() != channel
                        || m_shell->derpbird_document() != document) {
                        completion(Error::from_string_literal("Source editor document expired")); return;
                    }
                    // The worker already enumerated all paths; avoid a second tree walk here.
                    m_source_watch_paths.insert(scripts, scan->watches);
                    QSet<QString> desired;
                    for (auto const& paths : m_source_watch_paths) for (auto const& path : paths) desired.insert(path);
                    auto current = m_source_watcher->directories() + m_source_watcher->files();
                    QSet<QString> existing(current.begin(), current.end());
                    auto removed = existing - desired;
                    auto added = desired - existing;
                    if (!removed.isEmpty()) m_source_watcher->removePaths(removed.values());
                    if (!added.isEmpty()) m_source_watcher->addPaths(added.values());
                    VERIFY(scan->result.has_value());
                    completion(scan->result.release_value());
                });
                connect(thread, &QThread::finished, thread, &QObject::deleteLater);
                thread->start();
                return;
            }
            if (type == "sources.cancel"sv) {
                auto token = data.as_object().get_string("downloadToken"sv);
                if (token.has_value() && *token == m_source_download_token && m_source_download)
                    m_source_download->cancel();
                completion(JsonValue {});
                return;
            }
            if (type == "scripts.fetch"sv || type == "styles.fetch"sv) {
                auto address = data.as_object().get_string("url"sv);
                auto token = data.as_object().get_string("downloadToken"sv);
                if (!token.has_value() || token->is_empty() || token->bytes().size() > 32 || !address.has_value() || address->bytes().size() > 8192 || m_source_download || m_window.is_private() == WebView::IsPrivate::Yes) {
                    completion(Error::from_string_literal("Source download requires a regular window and no pending download")); return;
                }
                auto document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                m_source_download_token = *token;
                m_source_download = new DerpBirdSourceDownload(this, *address,
                    [self = QPointer { this }, document, channel, completion = AK::move(completion)](ErrorOr<JsonValue> result) mutable {
                        if (self) self->m_source_download = nullptr;
                        if (!self || !self->m_shell->derpbird_page_open() || self->m_shell->derpbird_shell_channel() != channel
                            || self->m_shell->derpbird_document() != document) {
                            completion(Error::from_string_literal("Source editor document expired")); return;
                        }
                        completion(AK::move(result));
                    });
                m_source_download->start();
                return;
            }
            if (type == "scripts.replace"sv) {
                if (m_window.is_private() == WebView::IsPrivate::Yes || m_script_install) {
                    completion(Error::from_string_literal("Edit userscripts from a regular window; wait for the current installation")); return;
                }
                auto revision = data.as_object().template get_integer<u64>("revision"sv);
                auto items = data.as_object().get_array("items"sv);
                if (!revision.has_value() || !items.has_value()) {
                    completion(Error::from_string_literal("Missing userscripts or revision")); return;
                }
                auto store = Application::the().derpbird_script_store();
                if (store.is_error()) { completion(store.release_error()); return; }
                auto prepared = store.value()->prepare_from_editor(*items, *revision);
                if (prepared.is_error()) { completion(prepared.release_error()); return; }
                auto document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                m_script_install = new DerpBirdScriptInstall(this, prepared.release_value(),
                    [self = QPointer { this }, document, channel, revision = *revision, completion = AK::move(completion)](ErrorOr<JsonArray> result) mutable {
                        if (self) self->m_script_install = nullptr;
                        if (!self || !self->m_shell->derpbird_page_open() || self->m_shell->crash_overlay_active()
                            || self->m_shell->derpbird_shell_channel() != channel
                            || self->m_shell->derpbird_document() != document
                            || self->m_shell->url().serialize() != "about:derpbird"sv) {
                            completion(Error::from_string_literal("Userscript editor document expired")); return;
                        }
                        if (result.is_error()) { completion(result.release_error()); return; }
                        auto committed = [&]() -> ErrorOr<JsonValue> {
                            auto& store = *TRY(Application::the().derpbird_script_store());
                            TRY(store.replace(result.release_value(), revision));
                            TRY(Application::the().set_derpbird_user_scripts(JsonValue { store.items() }));
                            JsonObject snapshot;
                            snapshot.set("revision"sv, store.revision());
                            snapshot.set("items"sv, store.items());
                            return snapshot;
                        }();
                        completion(AK::move(committed));
                    }, {
                        .request = [](JsonValue payload, Function<void(ErrorOr<JsonValue>)> done) {
                            return HubConnection::the().request_derpbird(0, "network.fetch"_string, AK::move(payload), AK::move(done));
                        },
                        .cancel = [](u64 id) { if (auto* hub = HubConnection::the_if_connected()) hub->cancel_derpbird_request(id); },
                    }, QString::fromUtf8(Application::the().derpbird_profile_paths().data.characters()) + "/DerpBirdScriptFolders.json");
                m_script_install->start();
                return;
            }
            if (type == "credentials.autofill-dismiss"sv) { clear_autofill(); completion(JsonValue {}); return; }
            if (type == "credentials.autofill"sv) {
                auto token = data.as_object().get_string("token"sv);
                auto id = data.as_object().get_string("id"sv);
                auto guard = QPointer(this);
                auto valid = token.has_value() && id.has_value() && *token == String::number(m_autofill_generation) && is_autofill_valid(m_autofill_generation);
                if (!guard) return;
                if (!valid || !m_credential_autofill.is_object()) {
                    completion(Error::from_string_literal("Login suggestion expired; focus the field again")); return;
                }
                auto items = m_credential_autofill.as_object().get_array("items"sv);
                if (items.has_value()) for (auto const& item : items->values()) {
                    if (!item.is_object() || item.as_object().get_string("id"sv) != id) continue;
                    JsonObject request = item.as_object(); request.set("type"sv, "credentials.fill"sv);
                    m_credential_autofill = JsonValue {}; queue_snapshot();
                    m_shell->on_derpbird_request(JsonValue { AK::move(request) },
                        [self = QPointer(this), completion = AK::move(completion)](auto result) mutable {
                            if (self && !result.is_error() && self->m_autofill_view) self->m_autofill_view->setFocus();
                            if (self) self->clear_autofill();
                            completion(AK::move(result));
                        }); return;
                }
                completion(Error::from_string_literal("Login suggestion unavailable")); return;
            }
            if (type == "credentials.capture-save"sv || type == "credentials.capture-cancel"sv || type == "credentials.capture-never"sv) {
                auto token = data.as_object().get_string("token"sv);
                if (!token.has_value() || token->bytes().size() > 64 || m_window.is_private() == WebView::IsPrivate::Yes) {
                    completion(Error::from_string_literal("Invalid credential proposal"));
                    return;
                }
                if (type == "credentials.capture-cancel"sv) {
                    m_credential_proposal.cancel(*token);
                    completion(JsonValue {});
                    return;
                }
                if (type == "credentials.capture-never"sv) {
                    auto metadata = m_credential_proposal.metadata();
                    if (!metadata.is_object() || metadata.as_object().get_string("token"sv) != *token) {
                        completion(Error::from_string_literal("Credential proposal expired")); return;
                    }
                    JsonObject policy;
                    policy.set("type"sv, "credentials.block-origin"sv);
                    policy.set("origin"sv, metadata.as_object().get_string("origin"sv).value());
                    policy.set("id"sv, ""sv); policy.set("revision"sv, "0"sv);
                    Application::the().derpbird_credentials_request(JsonValue { AK::move(policy) }, false,
                        [self = QPointer(this), token = *token, completion = AK::move(completion)](ErrorOr<JsonValue> result) mutable {
                            if (!result.is_error() && self) self->m_credential_proposal.cancel(token);
                            completion(AK::move(result));
                        });
                    return;
                }
                auto id = data.as_object().get_string("id"sv);
                auto revision = data.as_object().get_string("revision"sv);
                if (!id.has_value() || !revision.has_value()) { completion(Error::from_string_literal("Missing credential update identity")); return; }
                auto payload = m_credential_proposal.take(*token, *id, *revision);
                if (payload.is_error()) { completion(payload.release_error()); return; }
                Application::the().derpbird_credentials_request(payload.release_value(), false, AK::move(completion));
                return;
            }
            if (type == "credentials.fill"sv || type == "credentials.capture"sv) {
                auto* tab = m_window.current_tab();
                if (m_window.is_private() == WebView::IsPrivate::Yes || !tab || !tab->is_loaded() || m_credential_fill) {
                    completion(Error::from_string_literal("Откройте обычную вкладку и выберите поле пароля."));
                    return;
                }
                auto shell_document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                auto top_document = tab->view().derpbird_document();
                auto valid = [self = QPointer { this }, target = QPointer { tab }, view = QPointer { &tab->view() }, shell_document, channel, top_document] {
                    return self && target && view && self->m_window.current_tab() == target && target->is_loaded()
                        && &target->view() == view && !view->crash_overlay_active()
                        && view->derpbird_document() == top_document
                        && self->m_shell->derpbird_page_open() && !self->m_shell->crash_overlay_active()
                        && self->m_shell->derpbird_shell_channel() == channel
                        && self->m_shell->derpbird_document() == shell_document
                        && self->m_shell->url().serialize() == "about:derpbird"sv;
                };
                bool capture = type == "credentials.capture"sv;
                if (capture) {
                    m_submitted_credential_token = {};
                    m_credential_proposal.clear();
                    auto finish_capture = [self = QPointer { this }, authority = valid, completion = AK::move(completion)](ErrorOr<JsonValue> result) mutable {
                        if (!self || !authority()) { completion(Error::from_string_literal("Credential capture document expired")); return; }
                        if (result.is_error()) { completion(result.release_error()); return; }
                        auto value = result.release_value();
                        if (!value.is_object()) { completion(Error::from_string_literal("Invalid credential capture")); return; }
                        auto origin = value.as_object().get_string("origin"sv);
                        auto username = value.as_object().get_string("username"sv);
                        auto password = value.as_object().get_string("password"sv);
                        if (!origin.has_value() || !username.has_value() || !password.has_value()) { completion(Error::from_string_literal("Invalid credential capture")); return; }
                        if (!self->m_credential_fill) { completion(Error::from_string_literal("Credential capture expired")); return; }
                        auto document_authority = self->m_credential_fill->document_authority();
                        completion(self->m_credential_proposal.propose(*origin, *username, *password,
                            [authority = AK::move(authority), document_authority = AK::move(document_authority)] { return authority() && document_authority(); }));
                    };
                    m_credential_fill = new DerpBirdCredentialFill(this, tab->view(), data, AK::move(valid), AK::move(finish_capture), DerpBirdCredentialFill::Mode::Capture);
                } else {
                    m_credential_fill = new DerpBirdCredentialFill(this, tab->view(), data, AK::move(valid), AK::move(completion));
                }
                m_credential_fill->start();
                return;
            }
            if (type == "credentials.for-origin"sv || type == "credentials.for-fill"sv || type == "credentials.matches"sv || type == "credentials.block-origin"sv) {
                completion(Error::from_string_literal("Internal credential operation"));
                return;
            }
            if (type == "credentials.copy"sv) {
                auto document = m_shell->derpbird_document();
                auto channel = m_shell->derpbird_shell_channel();
                auto ticket = m_secret_clipboard.ticket();
                auto payload = data;
                payload.as_object().set("type"sv, "credentials.reveal"sv);
                Application::the().derpbird_credentials_request(payload, m_window.is_private() == WebView::IsPrivate::Yes,
                    [self = QPointer { this }, document, channel, ticket, completion = AK::move(completion)](ErrorOr<JsonValue> result) mutable {
                        if (!self || !self->m_shell->derpbird_page_open() || self->m_shell->crash_overlay_active()
                            || self->m_shell->derpbird_shell_channel() != channel
                            || self->m_shell->derpbird_document() != document
                            || self->m_shell->url().serialize() != "about:derpbird"sv) {
                            completion(Error::from_string_literal("Password copy document expired"));
                            return;
                        }
                        if (result.is_error()) { completion(result.release_error()); return; }
                        auto value = result.release_value();
                        auto password = value.is_object() ? value.as_object().get_string("password"sv) : Optional<String> {};
                        if (!password.has_value() || !self->m_secret_clipboard.publish(qstring_from_ak_string(*password), ticket)) {
                            completion(Error::from_string_literal("Clipboard changed or could not accept password; copy again"));
                            return;
                        }
                        // Do not send the copied password into the web UI.
                        completion(JsonValue {});
                    });
                return;
            }
            if (type.has_value() && type->bytes_as_string_view().starts_with("credentials."sv)) {
                Application::the().derpbird_credentials_request(data, m_window.is_private() == WebView::IsPrivate::Yes, AK::move(completion));
                return;
            }
        }
        completion(request(data));
    };
    m_shell->on_load_start = [this] {
        m_delta_document = {};
        m_sent_icons.clear();
        m_sent_thumbnails.clear();
        m_file_picker->cancel();
        if (m_window_dialog.is_open()) m_window_dialog.dismiss();
        if (m_source_download) m_source_download->cancel();
        m_credential_proposal.clear();
        m_surface_state_timer.stop();
        m_pending_surface_state.clear();
        m_surface_state.invalidate();
        m_content->hide();
    };
    connect(m_shell, &WebContentView::crash_overlay_changed, this, [this] {
        if (m_shell->crash_overlay_active()) {
            m_file_picker->dismiss();
            if (m_window_dialog.is_open()) m_window_dialog.dismiss();
            if (m_source_download) m_source_download->cancel();
            m_pending_surface_state.clear();
            m_surface_state.invalidate();
            m_content->hide();
        }
    });
    m_shell->on_load_finish = [this](auto const&) { queue_snapshot(); };
    m_content = window.tab_widget().detach_page_stack(this);
    m_content->hide();
    m_content->layout()->setEnabled(false);
    m_transition_hold_timer = new QTimer(this);
    m_transition_hold_timer->setSingleShot(true);
    m_transition_hold_timer->setInterval(150);
    connect(m_transition_hold_timer, &QTimer::timeout, this, [this] { finish_tab_transition(true); });
    m_prewarm_timer = new QTimer(this);
    m_prewarm_timer->setSingleShot(true);
    m_prewarm_timer->setInterval(50);
    connect(m_prewarm_timer, &QTimer::timeout, this, [this] { prewarm_next_tabs(); });
    m_preload_timer = new QTimer(this);
    m_preload_timer->setSingleShot(true);
    m_preload_timer->setInterval(150);
    connect(m_preload_timer, &QTimer::timeout, this, [this] { preload_next_tab(); });
    connect(&window.tab_widget(), &TabWidget::current_tab_changed, this,
        [this] { workspace_tab_changed(); clear_autofill(); if (m_credential_fill) m_credential_fill->cancel(); m_credential_proposal.clear(); place_content(); queue_snapshot(); });
    connect(window.tab_widget().tab_bar(), &QTabBar::tabMoved, this,
        [this] { if (!m_reordering_tree) m_tree_restore_timer.start(0); });
    for (int i = 0; i < window.tab_count(); ++i)
        observe_tab(*window.tab_at(i));
    m_automation_window_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    DerpBirdAutomation::the().add_window(m_automation_window_id, {
        .owner = this,
        .state = [this] {
            JsonObject state;
            state.set("activityFeedback"sv, true);
            state.set("agentId"sv, ak_string_from_qstring(m_window.property("derpbirdAgentId").toString()));
            state.set("private"sv, m_window.is_private() == WebView::IsPrivate::Yes);
            state.set("profile"sv, String::from_utf8_with_replacement_character(Application::the().derpbird_profile_paths().data.view(), String::WithBOMHandling::No));
            JsonArray tabs;
            for (int i = 0; i < m_window.tab_count(); ++i) {
                auto& tab = *m_window.tab_at(i);
                JsonObject item;
                item.set("id"sv, tab_id(tab));
                item.set("url"sv, tab.url().serialize());
                item.set("title"sv, ak_string_from_qstring(tab.title()));
                item.set("workspace"sv, ak_string_from_qstring(tab_workspace(tab)));
                item.set("active"sv, m_window.current_tab() == &tab);
                item.set("fileChooser"sv, tab.has_file_picker());
                if (tab.is_loaded()) item.set("context"sv, tab.view().handle());
                MUST(tabs.append(AK::move(item)));
            }
            state.set("tabs"sv, AK::move(tabs));
            return JsonValue { AK::move(state) };
        },
        .request = [this](JsonValue const& data, auto done) {
            if (data.is_object() && data.as_object().get_string("type"sv) == "automation.activity"sv) {
                auto const& obj = data.as_object();
                auto id = obj.get_string("tabId"sv), kind = obj.get_string("kind"sv);
                if (!id.has_value() || !kind.has_value()) { done(Error::from_string_literal("Missing activity target")); return; }
                Tab* target = nullptr;
                for (int i = 0; i < m_window.tab_count(); ++i)
                    if (tab_id(*m_window.tab_at(i)) == *id) target = m_window.tab_at(i);
                if (!target || !target->is_loaded()) { done(JsonValue {}); return; }
                auto key = qstring_from_ak_string(*id);
                auto& overlay = m_activity_overlays[key];
                if (!overlay) overlay = new DerpBirdActivityOverlay(target->view());
                auto point = [&](StringView name) -> Optional<QPointF> {
                    auto value = obj.get_object(name);
                    if (!value.has_value()) return {};
                    auto x = value->get("x"sv), y = value->get("y"sv);
                    if (!x.has_value() || !y.has_value() || !x->is_number() || !y->is_number()) return {};
                    auto px=x->get_double_with_precision_loss().value(), py=y->get_double_with_precision_loss().value();
                    if (!std::isfinite(px) || !std::isfinite(py)) return {};
                    return QPointF(px, py);
                };
                Optional<QRectF> field;
                auto bounds = obj.get_object("field"sv);
                if (bounds.has_value()) {
                    auto x=bounds->get("x"sv), y=bounds->get("y"sv), w=bounds->get("width"sv), h=bounds->get("height"sv);
                    if (x.has_value() && y.has_value() && w.has_value() && h.has_value() && x->is_number() && y->is_number() && w->is_number() && h->is_number())
                        field = QRectF(x->get_double_with_precision_loss().value(), y->get_double_with_precision_loss().value(), w->get_double_with_precision_loss().value(), h->get_double_with_precision_loss().value());
                }
                overlay->activity(qstring_from_ak_string(*kind), point("point"sv), point("from"sv), field);
                done(JsonValue {}); return;
            }
            if (data.is_object() && data.as_object().get_string("type"sv) == "automation.screenshot"sv) {
                DerpBirdWindowScreenshot::capture(m_window, AK::move(done));
                return;
            }
            if (data.is_object() && data.as_object().get_string("type"sv) == "automation.resize"sv) {
                auto width = data.as_object().get_integer<int>("width"sv);
                auto height = data.as_object().get_integer<int>("height"sv);
                if (!width.has_value() || !height.has_value() || *width < 1 || *height < 1 || *width > 8192 || *height > 8192) { done(Error::from_string_literal("Invalid window size")); return; }
                m_window.resize(*width, *height);
                done(JsonValue {}); return;
            }
            if (data.is_object() && data.as_object().get_string("type"sv) == "automation.files"sv) {
                auto id = data.as_object().get_string("tabId"sv);
                auto paths = data.as_object().get_array("paths"sv);
                if (!id.has_value() || !paths.has_value() || paths->size() > 100) { done(Error::from_string_literal("Invalid file selection")); return; }
                QStringList files;
                for (auto const& path : paths->values()) {
                    if (!path.is_string()) { done(Error::from_string_literal("Invalid file path")); return; }
                    files.append(qstring_from_ak_string(path.as_string()));
                }
                for (int i = 0; i < m_window.tab_count(); ++i) {
                    auto& tab = *m_window.tab_at(i);
                    if (tab_id(tab) != *id) continue;
                    auto result = tab.complete_file_picker(files);
                    if (result.is_error()) done(result.release_error()); else done(JsonValue {});
                    return;
                }
                done(Error::from_string_literal("File chooser tab closed")); return;
            }
            if (data.is_object() && data.as_object().get_string("type"sv) == "automation.devtools"sv) {
                auto id = data.as_object().get_string("tabId"sv);
                auto request = data.as_object().get_object("request"sv);
                auto type = request.has_value() ? request->get_string("type"sv) : Optional<String> {};
                if (!id.has_value() || !type.has_value() || !type->is_one_of("devtools.snapshot"sv, "devtools.response"sv, "devtools.source"sv, "devtools.refresh"sv, "devtools.clear"sv)) {
                    done(Error::from_string_literal("Invalid automation developer tools request")); return;
                }
                for (int i = 0; i < m_window.tab_count(); ++i) {
                    auto& tab = *m_window.tab_at(i);
                    if (tab_id(tab) != *id) continue;
                    if (auto result = inspect_tab(tab); result.is_error()) { done(result.release_error()); return; }
                    tab.view().derpbird_command("devtools"_string, JsonValue { *request }, AK::move(done)); return;
                }
                done(Error::from_string_literal("Inspected tab closed")); return;
            }
            m_shell->on_derpbird_request(data, AK::move(done));
        },
        .changed = [this] { queue_snapshot(); },
    });
    // Same-user local automation is available for every browser by default.
    if (auto result = DerpBirdAutomation::the().enable(); result.is_error()) warnln("Automation: {}", result.error());
    m_shell->load(URL::Parser::basic_parse("about:derpbird"sv).release_value());
}

DerpBirdChrome::~DerpBirdChrome()
{
    Application::the().remove_video_super_resolution_status_listener(this);
    if (m_preferences_timer.isActive()) m_shell_preferences->sync();
    for (auto* process : findChildren<QProcess*>()) {
        process->disconnect(this);
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(100);
        }
    }
    if (m_transition_hold_timer) m_transition_hold_timer->stop();
    if (m_prewarm_timer) m_prewarm_timer->stop();
    if (m_preload_timer) m_preload_timer->stop();
    if (m_transition_hold_tab && m_transition_hold_is_closing) {
        auto* held = m_transition_hold_tab.data();
        m_transition_hold_tab = nullptr;
        m_transition_hold_is_closing = false;
        delete held;
    }
    m_window_dialog.changed = {};
    if (m_window_dialog.is_open()) m_window_dialog.dismiss();
    DerpBirdAutomation::the().remove_window(m_automation_window_id);
    if (m_request_log_view) m_request_log_view->set_request_logging(false);
    if (m_autocomplete) { m_autocomplete->on_autocomplete_query_complete = nullptr; m_autocomplete->cancel_pending_query(); }
    if (m_source_download) delete m_source_download.data();
    m_credential_proposal.on_change = {};
    if (m_credential_fill) delete m_credential_fill.data();
    if (m_script_install) delete m_script_install.data();
    m_shell->on_derpbird_request = nullptr;
    while (!m_observed_tabs.isEmpty())
        release_observation(m_observed_tabs.begin().key());
}

ErrorOr<void> DerpBirdChrome::inspect_tab(Tab& tab, Optional<Web::UniqueNodeID> node)
{
    tab.ensure_loaded();
    auto& tools = m_devtools[&tab];
    if (!tools) {
        auto& view = tab.view();
        if (view.on_derpbird_devtools)
            return Error::from_string_literal("This tab is already attached to another debugger");
        tools = new DerpBirdDevTools(view, &m_window, *m_shell_preferences);
        tools->on_dock_changed = [this] { place_content(); };
        if (auto* ui = tools->ui_view())
            connect(ui, &WebContentView::native_surface_changed, this, [this] { place_content(); }, Qt::QueuedConnection);
        connect(tools, &QObject::destroyed, this, [this] { place_content(); }, Qt::QueuedConnection);
    }
    tools->inspect(node);
    return {};
}

void DerpBirdChrome::offer_credentials(Tab& tab, String origin, String username, String password)
{
    auto self = QPointer(this);
    auto target = QPointer(&tab);
    auto view = QPointer(&tab.view());
    if (!self || !target || !view || self->m_credential_fill
        || self->m_window.is_private() == WebView::IsPrivate::Yes
        || self->m_window.current_tab() != target || !target->is_loaded()) return;
    auto shell_document = self->m_shell->derpbird_document();
    auto channel = self->m_shell->derpbird_shell_channel();
    auto authority = [self, target, view, shell_document, channel] {
        // The source was validated by WebContentPage at receipt. Login
        // navigation may replace it; keep its captured origin immutable.
        return self && target && view && self->m_window.current_tab() == target
            && self->m_window.is_private() == WebView::IsPrivate::No
            && target->is_loaded() && &target->view() == view
            && view->derpbird_page_open() && !view->crash_overlay_active()
            && self->m_shell->derpbird_page_open() && !self->m_shell->crash_overlay_active()
            && self->m_shell->derpbird_shell_channel() == channel
            && self->m_shell->derpbird_document() == shell_document
            && self->m_shell->url().serialize() == "about:derpbird"sv;
    };
    auto proposal = self->m_credential_proposal.propose(AK::move(origin), AK::move(username), password, AK::move(authority));
    if (proposal.is_error()) return;
    auto token = proposal.value().as_object().get_string("token"sv).value();
    self->m_submitted_credential_token = {};
    JsonObject comparison;
    comparison.set("type"sv, "credentials.matches"sv);
    comparison.set("id"sv, ""sv);
    comparison.set("revision"sv, "0"sv);
    comparison.set("origin"sv, proposal.value().as_object().get_string("origin"sv).value());
    comparison.set("username"sv, proposal.value().as_object().get_string("username"sv).value());
    comparison.set("password"sv, AK::move(password));
    Application::the().derpbird_credentials_request(JsonValue { AK::move(comparison) }, false,
        [self, token](ErrorOr<JsonValue> result) {
            if (!self) return;
            auto current = self->m_credential_proposal.metadata();
            // A tab change, newer submission, manual capture or expiry
            // can revoke this proposal while the keyring is responding.
            if (!current.is_object() || current.as_object().get_string("token"sv) != token) return;
            if (!result.is_error() && result.value().is_object()
                && (result.value().as_object().get_bool("matches"sv).value_or(false)
                    || result.value().as_object().get_bool("blocked"sv).value_or(false))) {
                self->m_credential_proposal.cancel(token);
                return;
            }
            // Provider failure is not proof that a credential matches.
            // Preserve explicit save choice; never write automatically.
            self->m_submitted_credential_token = token;
            self->queue_snapshot();
        });
}

void DerpBirdChrome::observe_tab(Tab& tab, bool restore_workspace)
{
    if (m_observed_tabs.contains(&tab))
        return;
    if (tab.session_tab_id().has_value()) {
        m_tree_tabs.insert(*tab.session_tab_id(), &tab);
        auto parent = m_window.session().tab_tree_parent(*tab.session_tab_id());
        if (!parent.is_error()) tab.setProperty("derpbirdTreeParent", static_cast<qlonglong>(parent.value().value_or(0)));
    }
    m_restore_pending = true;
    m_tree_restore_timer.start(0);
    auto workspace = m_workspace;
    if (restore_workspace && m_window.is_private() == WebView::IsPrivate::No && tab.session_tab_id().has_value())
        workspace = m_shell_preferences->value(QString("workspaceTabs/%1").arg(*tab.session_tab_id()), workspace).toString();
    if (std::none_of(m_workspaces.begin(), m_workspaces.end(), [&](auto const& w) { return w.id == workspace; })) workspace = "default";
    assign_workspace(tab, workspace);
    if (m_window.current_tab() == &tab) {
        if (m_pending_new_tab_opener && m_pending_new_tab_opener != &tab) {
            record_return_opener(tab, m_pending_new_tab_opener.data(), true);
            m_pending_new_tab_opener = nullptr;
        }
        workspace_tab_changed(true);
    }
    auto* scope = new QObject(this);
    m_observed_tabs.insert(&tab, Observation { .scope = scope });
    if (tab.property("derpbirdId").isNull())
        tab.setProperty("derpbirdId",
            QUuid::createUuid().toString(QUuid::WithoutBraces));
    connect(&tab, &Tab::title_changed, scope, [this] { queue_snapshot(); });
    connect(&tab, &Tab::favicon_changed, scope, [this] { queue_snapshot(); });
    connect(&tab, &Tab::loading_changed, scope, [this] { queue_snapshot(); });
    connect(&tab, &Tab::audio_state_changed, scope, [this] { queue_snapshot(); });
    connect(&tab, &QObject::destroyed, scope, [this, pointer = &tab, session_id = tab.session_tab_id()] {
        if (session_id.has_value()) m_tree_tabs.remove(*session_id);
        // Tab's derived lifetime has ended. Only release the stored observation;
        // do not call any Tab methods from QObject::destroyed.
        release_observation(pointer);
        queue_snapshot();
    });
    auto observe_view = [this, &tab, scope] {
        auto& observation = m_observed_tabs[&tab];
        observation.view = &tab.view();
        tab.view().on_derpbird_request = [this, &tab](JsonValue const& payload, auto complete) {
            if (tab.url().serialize(URL::ExcludeFragment::Yes) != "about:settings"sv || !payload.is_object()) {
                complete(Error::from_string_literal("Settings page is no longer open"));
                return;
            }
            auto request = payload.as_object().get_object("settings"sv);
            auto type = request.has_value() ? request->get_string("type"sv).value_or(String {}) : String {};
            if (type != "read"sv) {
                if (!type.is_one_of("window.client-frame"sv, "shell.set-always-close"sv, "shell.set-wrap-tabs"sv, "shell.set-sidebar-width"sv, "shell.set-video-super-resolution"sv, "workspace.switch"sv, "workspace.update"sv)) {
                    complete(Error::from_string_literal("Unknown settings operation"));
                    return;
                }
                JsonObject forwarded = *request;
                if (type == "shell.set-sidebar-width"sv && !forwarded.has("scope"sv))
                    forwarded.set("scope"sv, "global"sv);
                auto result = command(JsonValue { AK::move(forwarded) });
                if (result.is_error()) { complete(result.release_error()); return; }
            }
            auto settings = settings_snapshot();
            if (auto name = m_window.window_name(); name.has_value()) {
                settings.set("windowName"sv, *name);
                settings.set("clientFrame"sv, m_window.windowFlags().testFlag(Qt::FramelessWindowHint));
            }
            complete(JsonValue { AK::move(settings) });
        };
        tab.view().on_blocking_log_change = [this] { if (m_blocking_log_visible) queue_snapshot(); };
        tab.view().installEventFilter(this);
        tab.view().on_derpbird_inspect = [self = QPointer(this), target = QPointer(&tab)](Web::UniqueNodeID node) {
            if (self && target) { if (auto result = self->inspect_tab(*target, node); result.is_error()) warnln("{}", result.error()); }
        };
        tab.view().on_derpbird_credential_focus = [self = QPointer(this), target = QPointer(&tab), view = QPointer(&tab.view())](auto& document, bool available, Gfx::IntRect bounds) {
            if (!self || !target || !view || self->m_window.current_tab() != target) return;
            self->clear_autofill();
            if (!available || self->m_credential_fill || self->m_window.is_private() == WebView::IsPrivate::Yes || !target->is_loaded()) return;
            self->m_autofill_anchor = QRect(bounds.x(), bounds.y(), bounds.width(), bounds.height());
            auto generation = self->m_autofill_generation;
            auto document_id = document.id();
            auto origin = document.origin().serialize();
            self->m_autofill_active = true;
            self->m_autofill_tab = target;
            self->m_autofill_view = view;
            self->m_autofill_document_id = document_id;
            self->m_autofill_origin = origin;
            JsonObject request; request.set("type"sv, "credentials.for-origin"sv); request.set("origin"sv, origin);
            request.set("id"sv, ""sv); request.set("revision"sv, "0"sv);
            Application::the().derpbird_credentials_request(JsonValue { AK::move(request) }, false,
                [self, generation, origin](ErrorOr<JsonValue> result) mutable {
                    if (!self || !self->is_autofill_valid(generation) || !self || result.is_error()) return;
                    auto value = result.release_value();
                    auto items = value.is_object() ? value.as_object().get_array("items"sv) : Optional<JsonArray const&> {};
                    if (!items.has_value() || items->is_empty()) return;
                    JsonObject suggestion; suggestion.set("token"sv, String::number(generation)); suggestion.set("origin"sv, origin);
                    suggestion.set("items"sv, *items);
                    self->m_credential_autofill = JsonValue { AK::move(suggestion) }; self->queue_snapshot();
                });
        };
        tab.view().on_derpbird_credential_submission = [self = QPointer(this), target = QPointer(&tab), view = QPointer(&tab.view())](auto& document, String username, String password) {
            if (self && target && view && target->is_loaded() && &target->view() == view)
                self->offer_credentials(*target, document.origin().serialize(), AK::move(username), AK::move(password));
        };
        connect(&tab.location_edit(), &QLineEdit::textChanged, scope, [this] {
            if (m_content->isHidden()) place_content();
            queue_snapshot();
        });
        // Native surfaces can change while QStackedWidget is removing a page,
        // before its stack and tab bar have matching indices again.
        connect(&tab.view(), &WebContentView::native_surface_changed, scope, [this] { place_content(); }, Qt::QueuedConnection);
        connect(&tab.view(), &WebContentView::ready_to_paint, scope, [this, target = QPointer(&tab)] {
            if (target && target == m_transition_target_tab)
                maybe_finish_tab_transition();
        });
        connect(&tab.view().navigate_back_action(), &QAction::changed, scope, [this] { queue_snapshot(); });
        connect(&tab.view().navigate_forward_action(), &QAction::changed, scope, [this] { queue_snapshot(); });
        tab.view().on_find_in_page = [self = QPointer(this), target = QPointer(&tab)](size_t current_match_index, Optional<size_t> const& total_match_count) {
            if (!self || !target) return;
            auto it = self->m_find_states.find(target.data());
            if (it == self->m_find_states.end()) return;
            it->current_match_index = current_match_index;
            it->total_match_count = total_match_count;
            self->queue_snapshot();
        };
        WebView::ViewImplementation::NavigationListener listener;
        listener.on_load_start = [self = QPointer(this), target = QPointer(&tab), view = QPointer(&tab.view())](auto const&) {
            if (!self) return;
            if (self->m_autofill_view == view) self->clear_autofill();
            if (target) {
                if (auto it = self->m_find_states.find(target.data()); it != self->m_find_states.end()) {
                    it->current_match_index = 0;
                    it->total_match_count.clear();
                    self->queue_snapshot();
                }
            }
        };
        listener.on_load_finish = [self = QPointer(this), target = QPointer(&tab)](auto const&) {
            if (self) {
                if (self->m_content->isHidden()) self->place_content();
                self->queue_snapshot();
                if (target && target != self->m_window.current_tab()) {
                    if (auto* active = self->m_window.current_tab(); active && self->peek_successor_for_close(*active) == target)
                        self->prewarm_tab(target, true);
                }
            }
        };
        observation.navigation_listener = tab.view().add_navigation_listener(AK::move(listener));
        if (&tab != m_window.current_tab() && m_content) {
            auto placement = m_surface_state.placement(rect());
            if (placement.visible() && !placement.viewport.isEmpty() && !tab.has_had_real_size()) {
                tab.setGeometry(QRect(QPoint(), placement.viewport.size()));
                tab.did_get_real_size();
                tab.view().push_viewport_size();
            }
        }
        place_content();
    };
    if (tab.is_loaded())
        observe_view();
    else
        connect(&tab, &Tab::loaded, scope, observe_view, Qt::SingleShotConnection);
    queue_snapshot();
}

void DerpBirdChrome::release_observation(Tab* tab)
{
    if (auto tools = m_devtools.take(tab)) delete tools;
    m_favicon_cache.remove(tab);
    m_find_states.remove(tab);
    auto found = m_observed_tabs.find(tab);
    if (found == m_observed_tabs.end())
        return;
    auto observation = found.value();
    m_observed_tabs.erase(found);
    delete observation.scope;
    if (auto view = observation.view) {
        view->on_derpbird_request = nullptr;
        view->on_blocking_log_change = nullptr;
        view->on_derpbird_inspect = nullptr;
        view->on_derpbird_credential_focus = nullptr;
        view->on_find_in_page = nullptr;
        view->removeEventFilter(this);
        view->on_derpbird_credential_submission = nullptr;
        if (observation.navigation_listener.has_value())
            view->remove_navigation_listener(*observation.navigation_listener);
    }
}

void DerpBirdChrome::forget_return_opener(Tab* tab)
{
    if (!tab) return;
    auto replacement = m_return_openers.take(tab);
    for (auto it = m_return_openers.begin(); it != m_return_openers.end();) {
        if (it.value().opener == tab) {
            if (replacement.opener && replacement.opener != it.key())
                it.value().opener = replacement.opener;
            else
                it = m_return_openers.erase(it);
        } else {
            ++it;
        }
    }
    if (m_child_batch_owner == tab) {
        m_child_batch_owner = nullptr;
        m_child_batch.clear();
    } else {
        m_child_batch.removeAll(tab);
    }
}

void DerpBirdChrome::did_replace_tab(Tab& old_tab, Tab& new_tab)
{
    if (auto id = old_tab.property("derpbirdId"); !id.isNull())
        new_tab.setProperty("derpbirdId", id);
    if (auto workspace = old_tab.property("derpbirdWorkspace"); !workspace.isNull())
        new_tab.setProperty("derpbirdWorkspace", workspace);
    if (auto parent = old_tab.property("derpbirdTreeParent"); !parent.isNull())
        new_tab.setProperty("derpbirdTreeParent", parent);
    for (auto& split : m_splits) {
        if (split.first == &old_tab) split.first = &new_tab;
        if (split.second == &old_tab) split.second = &new_tab;
    }
    for (auto& workspace : m_workspaces) {
        if (workspace.last_tab == &old_tab) workspace.last_tab = &new_tab;
    }
    for (auto& placement : m_closed_placements) {
        if (placement.prev_sibling == &old_tab) placement.prev_sibling = &new_tab;
        for (auto& child : placement.children) {
            if (child == &old_tab) child = &new_tab;
        }
    }
    if (m_return_openers.contains(&old_tab)) {
        auto link = m_return_openers.take(&old_tab);
        m_return_openers.insert(&new_tab, link);
    }
    for (auto& link : m_return_openers) {
        if (link.opener == &old_tab) link.opener = &new_tab;
    }
    if (m_child_batch_owner == &old_tab) m_child_batch_owner = &new_tab;
    for (auto& entry : m_child_batch) {
        if (entry == &old_tab) entry = &new_tab;
    }
    if (old_tab.session_tab_id().has_value())
        m_tree_tabs.insert(*old_tab.session_tab_id(), &new_tab);
    if (!new_tab.is_loaded()) {
        m_skip_preload_tab = &new_tab;
        m_skip_preload_active = m_window.current_tab();
    }
}

void DerpBirdChrome::unobserve_tab(Tab& tab)
{
    if (&tab == m_last_visible_tab) m_last_visible_tab = nullptr;
    if (&tab == m_placed_active || &tab == m_placed_first || &tab == m_placed_second) {
        if (&tab == m_placed_active) m_placed_active = nullptr;
        if (&tab == m_placed_first) m_placed_first = nullptr;
        if (&tab == m_placed_second) m_placed_second = nullptr;
        if (m_shell) m_shell->set_compositing_above(nullptr);
    }
    if (&tab == m_transition_hold_tab && !m_transition_hold_is_closing) finish_tab_transition(false);
    auto overlay = m_activity_overlays.take(qstring_from_ak_string(tab_id(tab)));
    if (overlay) delete overlay;
    if (tab.session_tab_id().has_value() && m_tree_tabs.value(*tab.session_tab_id()).data() == &tab)
        m_tree_tabs.remove(*tab.session_tab_id());
    forget_return_opener(&tab);
    remove_split(&tab);
    m_favicon_cache.remove(&tab);
    release_observation(&tab);
    queue_snapshot();
    schedule_prewarm();
}

Tab* DerpBirdChrome::tree_parent(Tab& tab) const
{
    auto id = tab.property("derpbirdTreeParent").toLongLong();
    if (!id || tab.is_pinned()) return nullptr;
    auto* candidate = m_tree_tabs.value(id).data();
    if (candidate && candidate != &tab && !candidate->is_pinned()
        && !candidate->property("derpbirdTreeParent").toLongLong()) return candidate;
    return nullptr;
}

bool DerpBirdChrome::has_tree_children(Tab const& tab) const
{
    for (int i = 0; i < m_window.tab_count(); ++i) {
        if (tree_parent(*m_window.tab_at(i)) == &tab) return true;
    }
    return false;
}

ErrorOr<void> DerpBirdChrome::set_tree_parent(Tab& tab, Tab* parent)
{
    if (!tab.session_tab_id().has_value() || (parent && !parent->session_tab_id().has_value()))
        return Error::from_string_literal("Tab session is unavailable");
    Optional<SessionTabId> id = parent ? parent->session_tab_id() : Optional<SessionTabId> {};
    TRY(m_window.session().set_tab_tree_parent(*tab.session_tab_id(), id));
    tab.setProperty("derpbirdTreeParent", static_cast<qlonglong>(id.value_or(0)));
    m_tree_restore_timer.start(0);
    queue_snapshot();
    return {};
}

ErrorOr<void> DerpBirdChrome::detach_tree_tab(Tab& tab)
{
    // Closing or extracting a half leaves its partner selected as an ordinary tab.
    if (auto* split = split_for(&tab)) {
        auto* survivor = split->first == &tab ? split->second.data() : split->first.data();
        if (m_window.current_tab() == &tab && survivor) activate_close_successor(*survivor);
        remove_split(&tab);
        place_content();
    }
    // Every close path (including Ctrl+W, script close and native menus) promotes children.
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* child = m_window.tab_at(i);
        if (tree_parent(*child) == &tab) TRY(set_tree_parent(*child, nullptr));
    }
    if (tab.property("derpbirdTreeParent").toLongLong()) TRY(set_tree_parent(tab, nullptr));
    forget_return_opener(&tab);
    return {};
}

void DerpBirdChrome::normalize_tree_order()
{
    if (m_reordering_tree) return;
    QVector<Tab*> ordered;
    QHash<Tab*, QVector<Tab*>> children;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (auto* parent = tree_parent(*tab)) children[parent].append(tab);
    }
    QSet<Tab*> paired;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (tree_parent(*tab) || paired.contains(tab)) continue;
        if (auto* split = split_for(tab)) {
            // Keep the split halves adjacent first, followed by their group's children,
            // so native tab order matches visual order (for Ctrl+Tab, close-right, etc.).
            ordered.append(split->first.data());
            ordered.append(split->second.data());
            ordered.append(children.value(split->first.data()));
            ordered.append(children.value(split->second.data()));
            paired.insert(split->first.data());
            paired.insert(split->second.data());
        } else {
            ordered.append(tab);
            ordered.append(children.value(tab));
        }
    }
    m_reordering_tree = true;
    for (int i = 0; i < ordered.size(); ++i)
        if (m_window.tab_at(i) != ordered[i]) m_window.move_tab(m_window.tab_index(ordered[i]), i);
    m_reordering_tree = false;
}

QVector<Tab*> DerpBirdChrome::workspace_tabs_ordered(QString const& workspace)
{
    normalize_tree_order();
    QVector<Tab*> tabs;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (tab_workspace(*tab) == workspace) tabs.append(tab);
    }
    return tabs;
}

void DerpBirdChrome::remember_closed_tab(Tab& tab)
{
    if (!tab.session_tab_id().has_value()) return;
    normalize_tree_order();
    QPointer<Tab> prev_sibling;
    if (auto* parent = tree_parent(tab)) {
        for (int i = m_window.tab_index(&tab) - 1; i >= 0; --i) {
            auto* candidate = m_window.tab_at(i);
            if (tree_parent(*candidate) == parent) { prev_sibling = candidate; break; }
            if (candidate == parent) break;
        }
    }
    ClosedPlacement placement { *tab.session_tab_id(), tab.property("derpbirdTreeParent").toLongLong(), prev_sibling, tab_workspace(tab), {} };
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* child = m_window.tab_at(i);
        if (tree_parent(*child) == &tab) placement.children.append(child);
    }
    m_closed_placements.append(placement);
    if (m_closed_placements.size() > 100) m_closed_placements.removeFirst();
}

void DerpBirdChrome::restore_closed_tab(Tab& tab, qlonglong old_id)
{
    auto it = std::find_if(m_closed_placements.begin(), m_closed_placements.end(), [&](auto const& item) { return item.id == old_id; });
    if (it == m_closed_placements.end() || !tab.session_tab_id().has_value()) return;
    auto placement = *it;
    m_closed_placements.erase(it);
    auto new_id = *tab.session_tab_id();
    for (auto& saved : m_closed_placements) {
        if (saved.parent == old_id) saved.parent = new_id;
    }
    if (std::any_of(m_workspaces.begin(), m_workspaces.end(), [&](auto const& w) { return w.id == placement.workspace; }))
        assign_workspace(tab, placement.workspace);
    auto can_attach = [&](Tab& child, Tab& parent) {
        return !child.is_pinned() && !parent.is_pinned() && !tree_parent(child) && !tree_parent(parent)
            && !has_tree_children(child) && !split_for(&child) && tab_workspace(child) == tab_workspace(parent);
    };
    if (auto* parent = m_tree_tabs.value(placement.parent).data(); parent && can_attach(tab, *parent)) {
        if (placement.prev_sibling && tree_parent(*placement.prev_sibling) == parent) {
            if (auto result = move_tree_tab(tab, *placement.prev_sibling, "after"sv); result.is_error())
                warnln("Cannot restore tab group position: {}", result.error());
        } else {
            if (auto result = place_as_first_child(tab, *parent); result.is_error())
                warnln("Cannot restore tab group: {}", result.error());
        }
    }
    for (auto& child : placement.children) {
        if (child && can_attach(*child, tab)) {
            if (auto result = set_tree_parent(*child, &tab); result.is_error())
                warnln("Cannot restore tab group: {}", result.error());
        }
    }
    normalize_tree_order();
    queue_snapshot();
}

int DerpBirdChrome::end_of_workspace_index(QString const& workspace) const
{
    auto target_workspace = workspace.isEmpty() ? m_workspace : workspace;
    int last = -1;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        if (tab_workspace(*m_window.tab_at(i)) == target_workspace) last = i;
    }
    int index = last >= 0 ? last + 1 : m_window.tab_count();
    return max(index, m_window.pinned_tab_count());
}

int DerpBirdChrome::new_tab_index() const
{
    m_pending_new_tab_opener = m_window.current_tab();
    return end_of_workspace_index(m_workspace);
}

void DerpBirdChrome::record_return_opener(Tab& tab, Tab* opener, bool activated_on_open)
{
    if (!opener || opener == &tab || tab_workspace(*opener) != tab_workspace(tab)) return;
    m_return_openers[&tab] = { opener, activated_on_open };
}

void DerpBirdChrome::activate_close_successor(Tab& successor)
{
    auto index = m_window.tab_index(&successor);
    if (index < 0) return;
    QScopedValueRollback internal(m_internal_tab_switch, true);
    m_window.activate_tab(index);
}

Tab* DerpBirdChrome::create_workspace_replacement_tab(Tab& closing)
{
    auto workspace = tab_workspace(closing);
    auto location = BrowserWindow::TabLocation::at_index(end_of_workspace_index(workspace));
    auto& replacement = m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::No, location);
    if (tab_workspace(replacement) != workspace) assign_workspace(replacement, workspace);
    replacement.set_url_is_hidden(true);
    return &replacement;
}

Tab* DerpBirdChrome::peek_successor_for_close(Tab& closing)
{
    auto workspace = tab_workspace(closing);
    auto tabs = workspace_tabs_ordered(workspace);
    int closing_index = tabs.indexOf(&closing);
    if (closing_index < 0 || tabs.size() <= 1) return nullptr;

    QHash<Tab*, int> local_ids;
    local_ids.reserve(tabs.size());
    for (int i = 0; i < tabs.size(); ++i) local_ids.insert(tabs[i], i + 1);

    QVector<TabPolicy::TabNode> nodes;
    nodes.reserve(tabs.size());
    for (int i = 0; i < tabs.size(); ++i) {
        auto* tab = tabs[i];
        Tab* partner = nullptr;
        if (auto* split = split_for(tab))
            partner = split->first == tab ? split->second.data() : split->first.data();
        auto opener_link = m_return_openers.value(tab);
        nodes.append({
            .id = i + 1,
            .tree_parent = local_ids.value(tree_parent(*tab), 0),
            .split_partner = local_ids.value(partner, 0),
            .script_parent = local_ids.value(tab->derpbird_script_parent(), 0),
            .return_opener = local_ids.value(opener_link.opener.data(), 0),
            .activated_on_open = opener_link.activated_on_open,
            .pinned = tab->is_pinned(),
        });
    }

    QVector<int> batch_ids;
    if (m_child_batch_owner == &closing) {
        for (auto const& entry : m_child_batch) {
            if (auto id = local_ids.value(entry.data(), 0)) batch_ids.append(id);
        }
    }

    int target = TabPolicy::successor_index_for_close(nodes, closing_index, batch_ids);
    return target >= 0 ? tabs[target] : nullptr;
}

Tab* DerpBirdChrome::successor_for_close(Tab& closing)
{
    auto workspace = tab_workspace(closing);
    auto tabs = workspace_tabs_ordered(workspace);
    int closing_index = tabs.indexOf(&closing);
    if (closing_index < 0) return nullptr;
    if (tabs.size() <= 1) {
        if (m_window.tab_count() > 1) {
            auto* replacement = create_workspace_replacement_tab(closing);
            m_pending_close_successor = replacement;
            return replacement;
        }
        return nullptr;
    }

    auto* next = peek_successor_for_close(closing);
    m_pending_close_successor = next;
    return next;
}

ErrorOr<void> DerpBirdChrome::place_as_first_child(Tab& child, Tab& target)
{
    if (tab_workspace(child) != tab_workspace(target)) return Error::from_string_literal("Tabs belong to different workspaces");
    if (&child == &target) return {};
    if (child.is_pinned() || target.is_pinned()) return Error::from_string_literal("Unpin the tab before grouping it");
    auto* split = split_for(&target);
    auto* parent = split ? split->first.data() : tree_parent(target) ? tree_parent(target) : &target;
    if (parent == &child) return Error::from_string_literal("A group cannot be moved into itself");
    if (has_tree_children(child)) return Error::from_string_literal("Tab groups support two levels only");

    normalize_tree_order();
    QVector<Tab*> remaining;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (tab != &child) remaining.append(tab);
    }
    int destination = remaining.indexOf(parent) + 1;
    if (split && destination < remaining.size() && remaining[destination] == split->second.data())
        ++destination;
    if (parent->property("derpbirdTreeParent").toLongLong()) TRY(set_tree_parent(*parent, nullptr));
    TRY(set_tree_parent(child, parent));
    remove_split(&child);
    remaining.insert(destination, &child);
    m_reordering_tree = true;
    for (int i = 0; i < remaining.size(); ++i)
        if (m_window.tab_at(i) != remaining[i]) m_window.move_tab(m_window.tab_index(remaining[i]), i);
    m_reordering_tree = false;
    place_content();
    queue_snapshot();
    return {};
}

void DerpBirdChrome::group_tab_from_view(Tab& child, Optional<u64> source_view_id, bool activated_on_open)
{
    if (!source_view_id.has_value()) return;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* source = m_window.tab_at(i);
        if (source == &child || !source->is_loaded() || source->view().view_id() != *source_view_id) continue;
        auto source_workspace = tab_workspace(*source);
        if (!source_workspace.isEmpty() && tab_workspace(child) != source_workspace)
            assign_workspace(child, source_workspace);
        record_return_opener(child, source, activated_on_open);

        if (m_child_batch_owner != source) {
            m_child_batch_owner = source;
            m_child_batch.clear();
        }
        if (source->is_pinned()) {
            normalize_tree_order();
            Tab* anchor = nullptr;
            for (int j = m_child_batch.size() - 1; j >= 0; --j) {
                auto* candidate = m_child_batch[j].data();
                if (candidate && candidate != &child && !candidate->is_pinned() && !tree_parent(*candidate) && tab_workspace(*candidate) == source_workspace) {
                    anchor = candidate;
                    break;
                }
            }
            if (anchor) {
                if (auto result = move_tree_tab(child, *anchor, "after"sv); result.is_error())
                    warnln("Cannot place tab opened from pinned page: {}", result.error());
            } else {
                int destination = -1;
                for (int j = m_window.pinned_tab_count(); j < m_window.tab_count(); ++j) {
                    auto* candidate = m_window.tab_at(j);
                    if (candidate == &child) continue;
                    if (tab_workspace(*candidate) == source_workspace) { destination = j; break; }
                }
                if (destination < 0) destination = end_of_workspace_index(source_workspace);
                int from = m_window.tab_index(&child);
                int target_index = from < destination ? destination - 1 : destination;
                m_reordering_tree = true;
                m_window.move_tab(from, target_index);
                m_reordering_tree = false;
                queue_snapshot();
            }
            if (activated_on_open) {
                m_child_batch_owner = nullptr;
                m_child_batch.clear();
            } else {
                m_child_batch.append(&child);
            }
            return;
        }
        if (auto result = place_new_child(child, *source); result.is_error())
            warnln("Cannot group tab opened from page: {}", result.error());
        if (activated_on_open) {
            m_child_batch_owner = nullptr;
            m_child_batch.clear();
        }
        return;
    }
}

void DerpBirdChrome::place_duplicated_tab(Tab& duplicate, Tab& source, bool activated_on_open)
{
    auto source_workspace = tab_workspace(source);
    if (!source_workspace.isEmpty() && tab_workspace(duplicate) != source_workspace)
        assign_workspace(duplicate, source_workspace);
    record_return_opener(duplicate, &source, activated_on_open);
    if (source.is_pinned()) {
        int destination = -1;
        for (int j = m_window.pinned_tab_count(); j < m_window.tab_count(); ++j) {
            auto* candidate = m_window.tab_at(j);
            if (candidate == &duplicate) continue;
            if (tab_workspace(*candidate) == source_workspace) { destination = j; break; }
        }
        if (destination < 0) destination = end_of_workspace_index(source_workspace);
        int from = m_window.tab_index(&duplicate);
        int target_index = from < destination ? destination - 1 : destination;
        m_reordering_tree = true;
        m_window.move_tab(from, target_index);
        m_reordering_tree = false;
        queue_snapshot();
        return;
    }
    if (auto result = move_tree_tab(duplicate, source, "after"sv); result.is_error())
        warnln("Cannot place duplicated tab: {}", result.error());
}

ErrorOr<void> DerpBirdChrome::place_new_child(Tab& child, Tab& opener)
{
    normalize_tree_order();
    auto* split = split_for(&opener);
    auto* expected_parent = split ? split->first.data() : tree_parent(opener) ? tree_parent(opener) : &opener;
    if (m_child_batch_owner != &opener) {
        m_child_batch_owner = &opener;
        m_child_batch.clear();
    }
    Tab* anchor = nullptr;
    for (int i = m_child_batch.size() - 1; i >= 0; --i) {
        auto* candidate = m_child_batch[i].data();
        if (candidate && candidate != &child && tree_parent(*candidate) == expected_parent && tab_workspace(*candidate) == tab_workspace(opener)) {
            anchor = candidate;
            break;
        }
    }
    if (anchor) {
        TRY(move_tree_tab(child, *anchor, "after"sv));
    } else if (!tree_parent(opener) || split) {
        TRY(place_as_first_child(child, opener));
    } else {
        TRY(move_tree_tab(child, opener, "after"sv));
    }
    m_child_batch.append(&child);
    return {};
}

ErrorOr<void> DerpBirdChrome::move_tree_tab(Tab& source, Tab& target, StringView placement)
{
    if (tab_workspace(source) != tab_workspace(target)) return Error::from_string_literal("Tabs belong to different workspaces");
    if (&source == &target) return {};
    if (!placement.is_one_of("before"sv, "after"sv, "inside"sv)) return Error::from_string_literal("Invalid drop position");
    if (source.is_pinned() != target.is_pinned()) return Error::from_string_literal("Unpin the tab before grouping it");
    normalize_tree_order();
    QVector<Tab*> block { &source };
    QVector<Tab*> remaining;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (tree_parent(*tab) == &source) block.append(tab);
        else if (tab != &source) remaining.append(tab);
    }
    if (block.contains(&target)) return Error::from_string_literal("A group cannot be moved into itself");
    auto* target_split = split_for(&target);
    auto* parent = tree_parent(target);
    if (placement == "inside"sv) {
        // Either half opens children under the same split-tab item.
        parent = target_split ? target_split->first.data() : parent ? parent : &target;
    }
    if (parent == &source) return Error::from_string_literal("A group cannot be moved into itself");
    if (parent && (source.is_pinned() || block.size() > 1)) return Error::from_string_literal("Tab groups support two levels only");
    int destination = remaining.indexOf(&target);
    if (placement == "inside"sv) {
        destination = remaining.indexOf(parent) + 1;
        if (auto* parent_split = split_for(parent); parent_split && destination < remaining.size() && remaining[destination] == parent_split->second.data())
            ++destination;
        while (destination < remaining.size() && tree_parent(*remaining[destination]) == parent) ++destination;
    } else if (placement == "before"sv) {
        if (target_split && target_split->second == &target) {
            if (auto first_index = remaining.indexOf(target_split->first.data()); first_index >= 0)
                destination = first_index;
        }
    } else if (placement == "after"sv) {
        ++destination;
        if (!parent) {
            if (target_split && target_split->first == &target && destination < remaining.size() && remaining[destination] == target_split->second.data())
                ++destination;
            auto* group_root = target_split ? target_split->first.data() : &target;
            while (destination < remaining.size() && tree_parent(*remaining[destination]) == group_root) ++destination;
        }
    }
    if (parent && parent->property("derpbirdTreeParent").toLongLong()) TRY(set_tree_parent(*parent, nullptr));
    TRY(set_tree_parent(source, parent));
    remove_split(&source);

    for (int i = 0; i < block.size(); ++i) remaining.insert(destination + i, block[i]);
    m_reordering_tree = true;
    for (int i = 0; i < remaining.size(); ++i)
        if (m_window.tab_at(i) != remaining[i]) m_window.move_tab(m_window.tab_index(remaining[i]), i);
    m_reordering_tree = false;
    place_content();
    queue_snapshot();
    return {};
}

void DerpBirdChrome::download_updated(RemoteDownloads::Download const& download)
{
    if (download.is_private != m_window.is_private()) return;
    auto previous = m_download_status.constFind(download.id);
    if (previous == m_download_status.cend() || *previous != download.status) {
        m_download_status.insert(download.id, download.status);
        m_download_timer.stop();
        queue_snapshot();
    } else if (!m_download_timer.isActive()) {
        m_download_timer.start(150);
    }
}

void DerpBirdChrome::download_removed(u64 id, WebView::IsPrivate session)
{
    m_download_status.remove(id);
    m_sent_thumbnails.remove(id);
    m_download_thumbnails.remove(id);
    if (session == m_window.is_private()) queue_snapshot();
}

void DerpBirdChrome::show_downloads()
{
    m_shell->setFocus(Qt::ShortcutFocusReason);
    m_shell->run_javascript("window.dispatchEvent(new Event('derpbird-open-downloads'))"_string);
}

void DerpBirdChrome::show_find_in_page(Tab& tab)
{
    tab.ensure_loaded();
    auto& state = m_find_states[&tab];
    state.open = true;
    auto previous_query = state.query;
    auto request_id = ++state.selected_text_request_id;
    tab.view().selected_text()->when_resolved([self = QPointer(this), target = QPointer(&tab), request_id, previous_query](auto& selected_text) {
        if (!self || !target) return;
        auto it = self->m_find_states.find(target.data());
        if (it == self->m_find_states.end() || !it->open || it->selected_text_request_id != request_id || it->query != previous_query)
            return;
        if (!selected_text.is_empty()) {
            it->query = qstring_from_ak_string(selected_text).left(4096);
            it->current_match_index = 0;
            it->total_match_count.clear();
            auto sensitivity = it->case_sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
            target->view().find_in_page(utf16_string_from_qstring(it->query), sensitivity);
            self->m_focus_find_pending = true;
            self->queue_snapshot();
        }
    });
    if (!state.query.isEmpty()) {
        auto sensitivity = state.case_sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
        tab.view().find_in_page(utf16_string_from_qstring(state.query), sensitivity);
    }
    m_focus_find_pending = true;
    m_shell->setFocus(Qt::ShortcutFocusReason);
    queue_snapshot();
}

void DerpBirdChrome::find_in_page_query(Tab& tab, QString const& query, bool case_sensitive)
{
    tab.ensure_loaded();
    auto& state = m_find_states[&tab];
    state.open = true;
    ++state.selected_text_request_id;
    state.query = query.left(4096);
    state.case_sensitive = case_sensitive;
    auto sensitivity = case_sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
    if (state.query.isEmpty()) {
        state.current_match_index = 0;
        state.total_match_count.clear();
        tab.view().find_in_page(Utf16String {}, sensitivity);
        tab.view().find_in_page_end();
    } else {
        tab.view().find_in_page(utf16_string_from_qstring(state.query), sensitivity);
    }
    queue_snapshot();
}

void DerpBirdChrome::find_next(Tab& tab)
{
    tab.ensure_loaded();
    auto& state = m_find_states[&tab];
    if (!state.open) {
        state.open = true;
        m_focus_find_pending = true;
        m_shell->setFocus(Qt::ShortcutFocusReason);
        if (!state.query.isEmpty()) {
            auto sensitivity = state.case_sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
            tab.view().find_in_page(utf16_string_from_qstring(state.query), sensitivity);
        }
        queue_snapshot();
    }
    if (!state.query.isEmpty())
        tab.view().find_in_page_next_match();
}

void DerpBirdChrome::find_previous(Tab& tab)
{
    tab.ensure_loaded();
    auto& state = m_find_states[&tab];
    if (!state.open) {
        state.open = true;
        m_focus_find_pending = true;
        m_shell->setFocus(Qt::ShortcutFocusReason);
        if (!state.query.isEmpty()) {
            auto sensitivity = state.case_sensitive ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
            tab.view().find_in_page(utf16_string_from_qstring(state.query), sensitivity);
        }
        queue_snapshot();
    }
    if (!state.query.isEmpty())
        tab.view().find_in_page_previous_match();
}

void DerpBirdChrome::close_find_in_page(Tab& tab)
{
    if (auto it = m_find_states.find(&tab); it != m_find_states.end()) {
        it->open = false;
        ++it->selected_text_request_id;
        it->current_match_index = 0;
        it->total_match_count.clear();
    }
    if (tab.is_loaded())
        tab.view().find_in_page_end();
    if (&tab == m_window.current_tab() && tab.is_loaded() && m_shell->hasFocus())
        tab.view().setFocus();
    queue_snapshot();
}

void DerpBirdChrome::tab_settings_changed()
{
    m_always_close = m_shell_preferences->value("alwaysClose", true).toBool();
    m_wrap_tabs = m_shell_preferences->value("wrapTabs", false).toBool();
    queue_snapshot();
}

void DerpBirdChrome::config_variable_changed(WebView::ConfigVariableID id)
{
    if (id == WebView::ConfigVariableID::VideoSuperResolution)
        queue_snapshot();
}

Optional<JsonObject> DerpBirdChrome::raw_window_layout_overrides() const
{
    if (m_window.is_private() == WebView::IsPrivate::Yes)
        return m_private_layout_overrides;
    if (!m_window.session_window_id().has_value())
        return {};
    auto raw = m_window.session().window_layout_overrides(*m_window.session_window_id());
    if (!raw.has_value())
        return {};
    auto parsed = JsonValue::from_string(*raw);
    if (parsed.is_error() || !parsed.value().is_object())
        return {};
    return parsed.value().as_object();
}

DerpBirdChrome::EffectiveLayout DerpBirdChrome::effective_layout() const
{
    auto const& settings = Application::settings().tab_settings();
    EffectiveLayout layout {
        .preset = settings.vertical_tabs_enabled ? (settings.everything_in_sidebar ? "compact"_string : "sidebar"_string) : (settings.address_bar_on_bottom ? "bottom"_string : "classic"_string),
        .side = settings.vertical_tabs_position == WebView::VerticalTabsPosition::Right ? "right"_string : "left"_string,
        .address = settings.address_bar_on_bottom ? "bottom"_string : "top"_string,
        .auto_hide = settings.auto_hide_chrome,
        .sidebar_width = clamp<int>(settings.vertical_tabs_expanded_width.value_or(196), 120, 600),
        .has_overrides = false,
    };
    auto overrides = raw_window_layout_overrides();
    if (!overrides.has_value() || overrides->is_empty())
        return layout;
    layout.has_overrides = true;
    if (auto preset = overrides->get_string("preset"sv); preset.has_value() && preset->is_one_of("classic"sv, "sidebar"sv, "bottom"sv, "compact"sv))
        layout.preset = *preset;
    if (auto side = overrides->get_string("side"sv); side.has_value() && side->is_one_of("left"sv, "right"sv))
        layout.side = *side;
    if (auto address = overrides->get_string("address"sv); address.has_value() && address->is_one_of("top"sv, "bottom"sv))
        layout.address = *address;
    if (auto auto_hide = overrides->get_bool("autoHide"sv); auto_hide.has_value())
        layout.auto_hide = *auto_hide;
    if (auto width = overrides->get_integer<int>("sidebarWidth"sv); width.has_value() && *width >= 120 && *width <= 600)
        layout.sidebar_width = *width;
    return layout;
}

ErrorOr<void> DerpBirdChrome::save_window_layout_overrides(Optional<JsonObject> overrides)
{
    if (overrides.has_value() && overrides->is_empty())
        overrides.clear();
    if (m_window.is_private() == WebView::IsPrivate::Yes) {
        m_private_layout_overrides = AK::move(overrides);
        queue_snapshot();
        return {};
    }
    if (!m_window.session_window_id().has_value())
        return Error::from_string_literal("Window has no session identity");
    Optional<String> serialized;
    if (overrides.has_value())
        serialized = overrides->serialized();
    TRY(m_window.session().set_window_layout_overrides(*m_window.session_window_id(), AK::move(serialized)));
    queue_snapshot();
    Application::the().broadcast_windows_changed();
    return {};
}

static QString frame_key(String const& name)
{
    return QStringLiteral("windowFrames/") + QString::fromLatin1(QByteArray(name.bytes_as_string_view().characters_without_null_termination(), name.bytes().size()).toHex());
}

bool DerpBirdChrome::wants_client_frame() const
{
    auto name = m_window.window_name();
    return name.has_value() && m_shell_preferences->value(frame_key(*name), false).toBool();
}

void DerpBirdChrome::apply_client_frame()
{
    auto enabled = wants_client_frame();
    if (m_window.windowFlags().testFlag(Qt::FramelessWindowHint) == enabled)
        return;
    bool visible = m_window.isVisible();
    m_window.setWindowFlag(Qt::FramelessWindowHint, enabled);
    if (visible)
        m_window.show();
    queue_snapshot();
}

JsonObject DerpBirdChrome::window_info_snapshot() const
{
    JsonObject info;
    auto current_id = chrome_window_id(m_window, m_automation_window_id);
    auto current_name = m_window.window_name();
    bool can_name = m_window.is_private() == WebView::IsPrivate::No && !m_window.is_app_window() && m_window.property("derpbirdAgentId").toString().isEmpty();
    bool is_primary = can_name && m_window.session_window_id().has_value() && m_window.session().is_primary_window(*m_window.session_window_id());
    info.set("id"sv, current_id);
    if (current_name.has_value())
        info.set("name"sv, *current_name);
    info.set("isPrimary"sv, is_primary);
    info.set("hasLayoutOverrides"sv, effective_layout().has_overrides);
    info.set("canName"sv, can_name);
    info.set("sharingDisplay"sv, findChild<QProcess*>("displayCapture") != nullptr);
    info.set("clientFrame"sv, m_window.windowFlags().testFlag(Qt::FramelessWindowHint));

    struct OpenEntry {
        String id;
        Optional<String> name;
        String title;
        int tab_count { 0 };
        bool is_primary { false };
        bool current { false };
    };
    Vector<OpenEntry> open_entries;
    for (auto* widget : QApplication::topLevelWidgets()) {
        auto* candidate = as_if<BrowserWindow>(widget);
        if (!candidate || candidate->is_private() != m_window.is_private() || candidate->is_app_window() || !candidate->property("derpbirdAgentId").toString().isEmpty() || !candidate->derpbird_chrome())
            continue;
        auto* active = candidate->current_tab();
        auto title = active ? ak_string_from_qstring(active->title()) : "New tab"_string;
        auto candidate_id = chrome_window_id(*candidate, candidate->derpbird_chrome()->m_automation_window_id);
        auto candidate_name = candidate->window_name();
        bool candidate_primary = candidate->is_private() == WebView::IsPrivate::No && candidate->session_window_id().has_value() && candidate->session().is_primary_window(*candidate->session_window_id());
        open_entries.append({
            .id = AK::move(candidate_id),
            .name = AK::move(candidate_name),
            .title = AK::move(title),
            .tab_count = candidate->tab_count(),
            .is_primary = candidate_primary,
            .current = candidate == &m_window,
        });
    }
    quick_sort(open_entries, [](auto const& a, auto const& b) {
        if (a.name.has_value() != b.name.has_value())
            return a.name.has_value();
        if (a.name.has_value() && b.name.has_value() && *a.name != *b.name)
            return *a.name < *b.name;
        return a.id < b.id;
    });

    JsonArray open_array;
    for (auto const& entry : open_entries) {
        JsonObject row;
        row.set("id"sv, entry.id);
        if (entry.name.has_value())
            row.set("name"sv, *entry.name);
        row.set("title"sv, entry.title);
        row.set("tabCount"sv, entry.tab_count);
        row.set("isPrimary"sv, entry.is_primary);
        row.set("current"sv, entry.current);
        open_array.must_append(AK::move(row));
    }
    info.set("open"sv, AK::move(open_array));

    JsonArray closed_named;
    JsonArray recently_closed;
    if (can_name) {
        auto is_blank_url = [](Optional<URL::URL> const& url) {
            if (!url.has_value()) return true;
            auto s = url->serialize();
            return s == "about:newtab"sv || s == "about:blank"sv;
        };
        auto format_window_url = [&](Optional<URL::URL> const& url) -> String {
            if (is_blank_url(url))
                return "New tab"_string;
            auto serialized = url->serialize();
            auto view = serialized.bytes_as_string_view();
            if (view.starts_with("https://"sv))
                view = view.substring_view(8);
            else if (view.starts_with("http://"sv))
                view = view.substring_view(7);
            if (view.starts_with("www."sv))
                view = view.substring_view(4);
            while (view.ends_with('/'))
                view = view.substring_view(0, view.length() - 1);
            return MUST(String::from_utf8(view));
        };
        auto closed = m_window.session().closed_windows();
        Vector<SavedWindowSummary> named_list;
        Vector<SavedWindowSummary> unnamed_list;
        for (auto const& saved : closed) {
            if (saved.name.has_value()) {
                named_list.append(saved);
            } else {
                if (saved.tab_count == 0)
                    continue;
                if (saved.tab_count == 1 && is_blank_url(saved.active_url))
                    continue;
                if (unnamed_list.size() < 5)
                    unnamed_list.append(saved);
            }
        }
        quick_sort(named_list, [](auto const& a, auto const& b) {
            return a.name.value() < b.name.value();
        });
        for (auto const& saved : named_list) {
            JsonObject row;
            row.set("id"sv, String::number(saved.window_id));
            row.set("tabCount"sv, static_cast<i64>(saved.tab_count));
            row.set("title"sv, format_window_url(saved.active_url));
            row.set("isPrimary"sv, saved.is_primary);
            row.set("name"sv, *saved.name);
            row.set("hasLayoutOverrides"sv, saved.has_layout_overrides);
            closed_named.must_append(AK::move(row));
        }
        for (auto const& saved : unnamed_list) {
            JsonObject row;
            row.set("id"sv, String::number(saved.window_id));
            row.set("tabCount"sv, static_cast<i64>(saved.tab_count));
            row.set("title"sv, format_window_url(saved.active_url));
            row.set("isPrimary"sv, saved.is_primary);
            recently_closed.must_append(AK::move(row));
        }
    }
    info.set("closedNamed"sv, AK::move(closed_named));
    info.set("recentlyClosed"sv, AK::move(recently_closed));
    return info;
}

ErrorOr<void> DerpBirdChrome::transfer_tab_to_window(Tab& tab, BrowserWindow* target)
{
    if (m_window.tab_index(&tab) < 0)
        return Error::from_string_literal("Tab not found");
    if (target == &m_window)
        return {};
    if (target && target->is_private() != m_window.is_private())
        return Error::from_string_literal("Cannot move tab between regular and private windows");

    normalize_tree_order();
    auto source_index = m_window.tab_index(&tab);
    QVector<QPointer<Tab>> bundle;
    bundle.append(&tab);
    if (!tree_parent(tab)) {
        for (int i = 0; i < m_window.tab_count(); ++i) {
            auto* candidate = m_window.tab_at(i);
            if (candidate != &tab && tree_parent(*candidate) == &tab && tab_workspace(*candidate) == tab_workspace(tab))
                bundle.append(candidate);
        }
    }
    if (!target && m_window.tab_count() <= bundle.size())
        return Error::from_string_literal("Cannot detach all tabs from a window");
    for (auto member : bundle) {
        if (member) {
            remove_split(member);
            forget_return_opener(member);
        }
    }

    QPointer<DerpBirdChrome> self(this);
    QPointer<BrowserWindow> source_window(&m_window);
    QPointer<BrowserWindow> target_window(target);
    QPointer<Tab> primary_tab(&tab);

    if (!target_window) {
        auto pos = QCursor::pos();
        QPointer<BrowserWindow> created(&m_window.detach_tab_to_new_window(source_index, pos, BrowserWindow::DetachedWindowFollowsPointer::No));
        for (int i = 1; i < bundle.size(); ++i) {
            auto* child = bundle[i].data();
            if (!child || !source_window || !created) continue;
            auto idx = source_window->tab_index(child);
            if (idx >= 0) {
                source_window->move_tab_to_window(idx, *created, created->tab_count());
                if (created && created->derpbird_chrome())
                    created->derpbird_chrome()->assign_workspace(*child, created->derpbird_chrome()->m_workspace);
            }
        }
        if (created) {
            if (auto* target_chrome = created->derpbird_chrome()) {
                if (primary_tab)
                    target_chrome->assign_workspace(*primary_tab, target_chrome->m_workspace);
                target_chrome->place_content();
                target_chrome->queue_snapshot();
            }
            if (primary_tab) {
                if (auto idx = created->tab_index(primary_tab); idx >= 0)
                    created->activate_tab(idx);
            }
        }
        if (self && source_window) {
            self->place_content();
            self->queue_snapshot();
        }
        Application::the().broadcast_windows_changed();
        return {};
    }

    auto* target_chrome = target_window->derpbird_chrome();
    auto target_workspace = target_chrome ? target_chrome->m_workspace : QStringLiteral("default");
    int target_index = target_chrome ? target_chrome->end_of_workspace_index(target_workspace) : target_window->tab_count();
    for (auto member : bundle) {
        if (!member || !source_window || !target_window) continue;
        auto idx = source_window->tab_index(member);
        if (idx < 0) continue;
        // adopt_tab activates the tab synchronously. Its workspace must already
        // match the destination when observe_tab reads the saved assignment.
        if (target_chrome)
            target_chrome->assign_workspace(*member, target_workspace);
        source_window->move_tab_to_window(idx, *target_window, target_index++);
        if (target_window && target_chrome && member && primary_tab && member != primary_tab && target_window->tab_index(member) >= 0)
            TRY(target_chrome->set_tree_parent(*member, primary_tab));
    }
    if (target_window) {
        if (primary_tab) {
            if (auto idx = target_window->tab_index(primary_tab); idx >= 0)
                target_window->activate_tab(idx);
        }
        if (auto* chrome = target_window->derpbird_chrome()) {
            chrome->place_content();
            chrome->queue_snapshot();
        }
        target_window->show();
        target_window->raise();
        target_window->activateWindow();
    }
    if (self && source_window) {
        self->place_content();
        self->queue_snapshot();
    }
    Application::the().broadcast_windows_changed();
    return {};
}

void DerpBirdChrome::notify_external_tab_drag(Tab* tab, QPoint position, bool dropped)
{
    if (!m_shell || !m_shell->derpbird_page_open())
        return;
    JsonObject detail;
    detail.set("active"sv, tab && !dropped);
    if (tab) {
        detail.set("tabId"sv, tab_id(*tab));
        detail.set("pinned"sv, tab->is_pinned());
        detail.set("x"sv, position.x());
        detail.set("y"sv, position.y());
        detail.set("dropped"sv, dropped);
    }
    m_shell->run_javascript(MUST(String::formatted("window.dispatchEvent(new CustomEvent('derpbird-external-tab-drag',{{detail:{}}}))", detail.serialized())));
}

void DerpBirdChrome::start_external_tab_drag(Tab& tab)
{
    s_active_tab_drag = { .source_window = &m_window, .tab = &tab, .dropped_in_browser = false };
    auto* drag = new QDrag(&m_window);
    auto* mime = new QMimeData;
    JsonObject payload;
    payload.set("windowId"sv, chrome_window_id(m_window, m_automation_window_id));
    payload.set("tabId"sv, tab_id(tab));
    auto serialized = payload.serialized();
    mime->setData(QString::fromLatin1(DERPBIRD_TAB_DRAG_MIME), QByteArray(serialized.bytes_as_string_view().characters_without_null_termination(), serialized.bytes_as_string_view().length()));
    drag->setMimeData(mime);

    QPixmap pixmap(200, 32);
    pixmap.fill(Qt::transparent);
    {
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setBrush(Theme::is_dark() ? QColor(36, 38, 44, 235) : QColor(248, 249, 251, 235));
        painter.setPen(QPen(Theme::is_dark() ? QColor(90, 96, 110, 220) : QColor(180, 185, 195, 220), 1));
        painter.drawRoundedRect(QRectF(0.5, 0.5, 199, 31), 8, 8);
        auto icon = tab.favicon();
        int text_x = 10;
        if (!icon.isNull()) {
            icon.paint(&painter, QRect(8, 8, 16, 16));
            text_x = 30;
        }
        painter.setPen(Theme::is_dark() ? QColor(238, 240, 245) : QColor(28, 30, 36));
        auto title = painter.fontMetrics().elidedText(tab.title().isEmpty() ? QStringLiteral("New tab") : tab.title(), Qt::ElideRight, 190 - text_x);
        painter.drawText(QRect(text_x, 0, 190 - text_x, 32), Qt::AlignVCenter | Qt::AlignLeft, title);
    }
    drag->setPixmap(pixmap);
    drag->setHotSpot(QPoint(20, 16));

    QPointer<DerpBirdChrome> self(this);
    QPointer<Tab> dragged_tab(&tab);
    auto result = drag->exec(Qt::MoveAction);
    bool dropped_in_browser = s_active_tab_drag.dropped_in_browser;
    s_active_tab_drag = {};
    drag->deleteLater();
    if (result == Qt::IgnoreAction && !dropped_in_browser && self && dragged_tab && self->m_window.tab_index(dragged_tab) >= 0) {
        if (!self->m_window.geometry().contains(QCursor::pos()) && self->m_window.tab_count() > 1)
            (void)self->transfer_tab_to_window(*dragged_tab, nullptr);
    }
}

bool DerpBirdChrome::handle_tab_drag(QDropEvent& event, QWidget& receiver)
{
    auto source = s_active_tab_drag.source_window;
    auto tab = s_active_tab_drag.tab;
    if (!source || !tab || source->is_private() != m_window.is_private()
        || !event.mimeData()->hasFormat(QString::fromLatin1(DERPBIRD_TAB_DRAG_MIME)))
        return false;

    event.setDropAction(Qt::MoveAction);
    event.accept();
    // The content view and the tab strip have different local origins.
    auto position = receiver.mapTo(this, event.position().toPoint());
    if (event.type() != QEvent::Drop) {
        notify_external_tab_drag(tab, position);
        return true;
    }

    s_active_tab_drag.dropped_in_browser = true;
    // Let QDrag unwind first. Resolve the final position against the preview
    // rows before the queued snapshot changes them.
    QTimer::singleShot(0, this, [this, source, tab, position] {
        if (source && tab && source != &m_window && source->derpbird_chrome())
            (void)source->derpbird_chrome()->transfer_tab_to_window(*tab, &m_window);
        notify_external_tab_drag(tab && m_window.tab_index(tab) >= 0 ? tab.data() : nullptr, position, true);
    });
    return true;
}

void DerpBirdChrome::dragEnterEvent(QDragEnterEvent* event)
{
    if (!handle_tab_drag(*event, *this))
        QWidget::dragEnterEvent(event);
}

void DerpBirdChrome::dragMoveEvent(QDragMoveEvent* event)
{
    if (!handle_tab_drag(*event, *this))
        QWidget::dragMoveEvent(event);
}

void DerpBirdChrome::dragLeaveEvent(QDragLeaveEvent* event)
{
    notify_external_tab_drag(nullptr);
    QWidget::dragLeaveEvent(event);
}

void DerpBirdChrome::dropEvent(QDropEvent* event)
{
    if (!handle_tab_drag(*event, *this))
        QWidget::dropEvent(event);
}

JsonObject DerpBirdChrome::settings_snapshot(bool use_window_overrides) const
{
    JsonObject state;
    JsonObject workspaces;
    JsonArray workspace_items;
    for (auto const& w : m_workspaces) {
        JsonObject item;
        item.set("id"sv, ak_string_from_qstring(w.id));
        item.set("name"sv, ak_string_from_qstring(w.name));
        item.set("icon"sv, ak_string_from_qstring(w.icon));
        item.set("color"sv, ak_string_from_qstring(w.color));
        workspace_items.must_append(AK::move(item));
    }
    workspaces.set("active"sv, ak_string_from_qstring(m_workspace));
    workspaces.set("items"sv, AK::move(workspace_items));
    state.set("workspaces"sv, AK::move(workspaces));
    JsonObject preferences;
    if (use_window_overrides) {
        auto layout = effective_layout();
        preferences.set("layout"sv, layout.preset.is_one_of("sidebar"sv, "compact"sv) ? "vertical"sv : "horizontal"sv);
        JsonObject chrome_layout;
        chrome_layout.set("preset"sv, layout.preset);
        chrome_layout.set("side"sv, layout.side);
        chrome_layout.set("address"sv, layout.address);
        chrome_layout.set("autoHide"sv, layout.auto_hide);
        preferences.set("chromeLayout"sv, AK::move(chrome_layout));
        preferences.set("sidebarWidth"sv, layout.sidebar_width);
    } else {
        auto const& settings = Application::settings().tab_settings();
        preferences.set("layout"sv, settings.vertical_tabs_enabled ? "vertical"sv : "horizontal"sv);
        JsonObject chrome_layout;
        chrome_layout.set("preset"sv, settings.vertical_tabs_enabled ? (settings.everything_in_sidebar ? "compact"sv : "sidebar"sv) : (settings.address_bar_on_bottom ? "bottom"sv : "classic"sv));
        chrome_layout.set("side"sv, settings.vertical_tabs_position == WebView::VerticalTabsPosition::Right ? "right"sv : "left"sv);
        chrome_layout.set("address"sv, settings.address_bar_on_bottom ? "bottom"sv : "top"sv);
        chrome_layout.set("autoHide"sv, settings.auto_hide_chrome);
        preferences.set("chromeLayout"sv, AK::move(chrome_layout));
        preferences.set("sidebarWidth"sv, clamp<int>(settings.vertical_tabs_expanded_width.value_or(196), 120, 600));
    }
    preferences.set("theme"sv, Theme::is_dark() ? "dark"sv : "light"sv);
    preferences.set("alwaysClose"sv, m_always_close);
    preferences.set("wrapTabs"sv, m_wrap_tabs);
    auto const& vsr_value = Application::settings().config_variable(WebView::ConfigVariableID::VideoSuperResolution);
    preferences.set("videoSuperResolution"sv, normalize_video_super_resolution_mode(vsr_value.is_string() ? vsr_value.as_string().bytes_as_string_view() : "adaptive"sv));
    state.set("preferences"sv, AK::move(preferences));
    return state;
}

JsonValue DerpBirdChrome::snapshot(bool delta)
{
    auto document = m_shell->derpbird_document();
    if (!delta || document != m_image_document) {
        m_sent_icons.clear();
        m_sent_thumbnails.clear();
        m_image_document = document;
    }
    JsonArray tabs;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto& tab = *m_window.tab_at(i);
        if (tab_workspace(tab) != m_workspace) continue;
        JsonObject entry;
        auto display_url = tab.is_loaded() ? tab.view().displayed_url() : tab.url();
        entry.set("id"sv, tab_id(tab));
        entry.set("url"sv, display_url.serialize());
        if (tab.is_loaded() && display_url == URL::about_blank() && tab.url_is_hidden())
            entry.set("blankNewTab"sv, true);
        entry.set("title"sv, ak_string_from_qstring(tab.title()));
        auto icon_key = tab.favicon().cacheKey();
        auto cached = m_favicon_cache.find(&tab);
        if (cached == m_favicon_cache.end() || cached->first != icon_key) {
            QByteArray png;
            QBuffer buffer(&png);
            buffer.open(QIODevice::WriteOnly);
            if (!tab.favicon().isNull()) tab.favicon().pixmap(24, 24).save(&buffer, "PNG");
            auto value = png.isEmpty() ? String {} : ak_string_from_qstring("data:image/png;base64," + QString::fromLatin1(png.toBase64()));
            m_favicon_cache.insert(&tab, { icon_key, AK::move(value) });
        }
        entry.set("faviconKey"sv, String::number(icon_key));
        if (!delta || !m_sent_icons.contains(icon_key)) {
            entry.set("favicon"sv, m_favicon_cache.value(&tab).second);
            if (delta) m_sent_icons.insert(icon_key);
        }
        entry.set("loading"sv, tab.is_loading());
        entry.set("canGoBack"sv,
            tab.is_loaded() && tab.view().navigate_back_action().isEnabled());
        entry.set("canGoForward"sv,
            tab.is_loaded() && tab.view().navigate_forward_action().isEnabled());
        entry.set("zoom"sv, tab.is_loaded() ? tab.view().zoom_level() : 1.0);
        entry.set("pinned"sv, tab.is_pinned());
        if (auto* parent = tree_parent(tab)) entry.set("parentId"sv, tab_id(*parent));
        entry.set("attention"sv, tab.needs_attention());
        entry.set("audible"sv, tab.is_loaded() && tab.view().is_playing_audio());
        entry.set("muted"sv, tab.is_loaded() && tab.view().page_mute_state() == Web::HTML::MuteState::Muted);
        entry.set("private"sv, m_window.is_private() == WebView::IsPrivate::Yes);
        tabs.must_append(AK::move(entry));
    }
    auto state = settings_snapshot(true);
    if (m_window_dialog.is_open())
        state.set("dialog"sv, m_window_dialog.state());
    else if (auto* tab = m_window.current_tab(); tab && tab->shell_dialog() && tab->shell_dialog()->is_open())
        state.set("dialog"sv, tab->shell_dialog()->state());
    state.set("addressSuggestions"sv, m_address_suggestions);
    auto const& filters = Application::settings().custom_content_blocker_filters();
    if (filters != m_filter_source) {
        m_filter_source = filters;
        StringBuilder rules;
        for (auto line : filters.bytes_as_string_view().split_view('\n')) {
            if (line.starts_with("!#derpbird-dynamic "sv)) {
                rules.append(line.substring_view(19));
                rules.append('\n');
            }
        }
        m_dynamic_rules = MUST(rules.to_string());
    }
    state.set("dynamicRules"sv, m_dynamic_rules);
    {
        auto const& vsr = Application::the().video_super_resolution_status();
        JsonObject vsr_status;
        vsr_status.set("available"sv, vsr.available);
        vsr_status.set("active"sv, vsr.active);
        vsr_status.set("effectiveQuality"sv, vsr.effective_quality);
        vsr_status.set("inputWidth"sv, vsr.input_width);
        vsr_status.set("inputHeight"sv, vsr.input_height);
        vsr_status.set("outputWidth"sv, vsr.output_width);
        vsr_status.set("outputHeight"sv, vsr.output_height);
        vsr_status.set("costMs"sv, vsr.cost_ms);
        state.set("videoSuperResolution"sv, AK::move(vsr_status));
    }
    // Snapshots also occur while the picker is waiting for a click/selector.
    // Only invalidate an existing proposal, not the pending picker authority.
    if (m_filter_proposal.is_object()) {
        if (m_filter_tab && m_filter_tab->url().serialize() == m_filter_proposal.as_object().get_string("url"sv))
            state.set("filterProposal"sv, m_filter_proposal);
        else { m_filter_proposal = JsonValue {}; m_filter_tab = nullptr; }
    }
    if (m_credential_autofill.is_object()) {
        auto guard = QPointer(this);
        bool valid = is_autofill_valid(m_autofill_generation);
        if (!guard) return JsonValue { AK::move(state) };
        if (!valid || !m_autofill_view) {
            m_credential_autofill = JsonValue {};
        } else {
            double scale = m_autofill_view->devicePixelRatioF();
            auto position = m_shell->mapFromGlobal(m_autofill_view->mapToGlobal(QPoint(
                m_autofill_anchor.x() / scale, (m_autofill_anchor.y() + m_autofill_anchor.height()) / scale + 4)));
            m_credential_autofill.as_object().set("x"sv, position.x());
            m_credential_autofill.as_object().set("y"sv, position.y());
        }
    }
    state.set("credentialAutofill"sv, m_credential_autofill);
    auto proposal = m_credential_proposal.metadata();
    if (!proposal.is_object() || proposal.as_object().get_string("token"sv) != m_submitted_credential_token)
        proposal = JsonValue {};
    state.set("credentialProposal"sv, AK::move(proposal));
    auto* active = m_window.current_tab();
    JsonArray downloads;
    using Status = WebView::FileDownloader::DownloadStatus;
    for (auto const& file : RemoteDownloads::the().downloads_of_session(m_window.is_private())) {
        JsonObject entry;
        entry.set("id"sv, String::number(file.id));
        entry.set("name"sv, String::from_utf8_with_replacement_character(file.destination.basename(), String::WithBOMHandling::No));
        entry.set("path"sv, String::from_utf8_with_replacement_character(file.destination.string().view(), String::WithBOMHandling::No));
        if (auto thumbnail = m_download_thumbnails.value(file.id); !thumbnail.is_empty()) {
            entry.set("thumbnailKey"sv, String::number(file.id));
            if (!delta || !m_sent_thumbnails.contains(file.id)) {
                entry.set("thumbnail"sv, thumbnail);
                if (delta) m_sent_thumbnails.insert(file.id);
            }
        }
        if (file.created_time > UnixDateTime {})
            entry.set("startedAt"sv, file.created_time.milliseconds_since_epoch());
        if (file.finished_time != UnixDateTime {})
            entry.set("finishedAt"sv, file.finished_time.milliseconds_since_epoch());
        entry.set("received"sv, file.downloaded_size);
        if (file.total_size.has_value()) entry.set("total"sv, *file.total_size);
        entry.set("resumable"sv, file.can_resume);
        switch (file.status) {
        case Status::InProgress: entry.set("status"sv, "Downloading"sv); break;
        case Status::Completed: entry.set("status"sv, "Finished"sv); break;
        case Status::Paused: entry.set("status"sv, "Paused"sv); break;
        case Status::Failed: entry.set("status"sv, "Failed"sv); break;
        case Status::Canceled: entry.set("status"sv, "Canceled"sv); break;
        }
        downloads.must_append(AK::move(entry));
    }
    state.set("downloads"sv, AK::move(downloads));
    state.set("scriptCommands"sv, active && active->is_loaded() ? active->view().derpbird_script_commands() : JsonArray {});
    auto* logged_view = m_blocking_log_visible && active && active->is_loaded() ? &active->view() : nullptr;
    if (m_request_log_view.data() != logged_view) {
        if (m_request_log_view) m_request_log_view->set_request_logging(false);
        m_request_log_view = logged_view;
        if (m_request_log_view) m_request_log_view->set_request_logging(true);
    }
    if (m_blocking_log_visible && active && active->is_loaded()) {
        JsonObject log;
        auto entries = active->view().derpbird_blocking_log();
        log.set("tabId"sv, tab_id(*active));
        log.set("entries"sv, AK::move(entries));
        state.set("blockingLog"sv, AK::move(log));
    }
    if (active) {
        if (auto it = m_find_states.constFind(active); it != m_find_states.cend() && it->open) {
            JsonObject find;
            find.set("tabId"sv, tab_id(*active));
            find.set("open"sv, true);
            find.set("query"sv, ak_string_from_qstring(it->query));
            find.set("caseSensitive"sv, it->case_sensitive);
            find.set("currentMatchIndex"sv, it->current_match_index);
            if (it->total_match_count.has_value())
                find.set("totalMatchCount"sv, *it->total_match_count);
            state.set("findInPage"sv, AK::move(find));
        }
    }
    auto proxy_profile = "direct"_string;
    if (auto* tab = m_window.current_tab(); tab && tab->is_loaded()) {
        auto const& url = tab->view().displayed_url();
        auto serialized = url.serialize();
        if (!m_proxy_url.has_value() || *m_proxy_url != serialized) {
            m_proxy_url.clear();
            auto effective = DerpBirdProxy::profile_for(url);
            if (!effective.is_error()) {
                m_proxy_profile = effective.release_value();
                m_proxy_url = serialized;
            }
        }
        if (m_proxy_url.has_value()) proxy_profile = m_proxy_profile;
    }
    state.set("proxyProfile"sv, proxy_profile);
    JsonObject automation;
    automation.set("enabled"sv, DerpBirdAutomation::the().enabled());
    automation.set("clients"sv, DerpBirdAutomation::the().client_count());
    automation.set("endpoint"sv, ak_string_from_qstring(DerpBirdAutomation::the().endpoint()));
    state.set("automation"sv, AK::move(automation));
    state.set("windowInfo"sv, window_info_snapshot());
    state.set("version"sv, 1);
    state.set("revision"sv, ++m_revision);
    state.set("tabs"sv, AK::move(tabs));
    JsonArray splits;
    for (auto const& split : m_splits) {
        if (!split.first || !split.second || tab_workspace(*split.first) != m_workspace) continue;
        JsonObject item;
        item.set("id"sv, tab_id(*split.first));
        item.set("firstTabId"sv, tab_id(*split.first));
        item.set("secondTabId"sv, tab_id(*split.second));
        item.set("axis"sv, split.vertical ? "vertical"sv : "horizontal"sv);
        item.set("ratio"sv, split.ratio);
        splits.must_append(AK::move(item));
    }
    state.set("splits"sv, AK::move(splits));
    state.set("activeTabId"sv, m_window.current_tab() ? JsonValue(tab_id(*m_window.current_tab())) : JsonValue {});
    return state;
}

void DerpBirdChrome::queue_snapshot()
{
    if (m_snapshot_queued)
        return;
    m_snapshot_queued = true;
    QTimer::singleShot(0, this, [this] {
        m_snapshot_queued = false;
        bool shell_ready = m_shell->derpbird_page_open() && m_shell->url().serialize() == "about:derpbird"sv;
        auto state = snapshot(shell_ready && !m_delta_document.is_empty() && m_shell->derpbird_document() == m_delta_document);
        auto dialog = state.as_object().get_object("dialog"sv);
        auto id = dialog.has_value() ? dialog->get_string("id"sv).value_or(String {}) : String {};
        if (id != m_focused_dialog) {
            if (dialog.has_value()) {
                if (m_focused_dialog.is_empty())
                    m_dialog_previous_focus = QApplication::focusWidget();
                m_shell->setFocus(Qt::OtherFocusReason);
            } else {
                if (m_dialog_previous_focus && m_dialog_previous_focus->isVisible() && m_shell->hasFocus())
                    m_dialog_previous_focus->setFocus(Qt::OtherFocusReason);
                m_dialog_previous_focus = nullptr;
            }
            m_focused_dialog = AK::move(id);
        }
        if (m_focus_address_pending) {
            m_focus_address_pending = false;
            state.as_object().set("focusAddress"sv, true);
        }
        if (m_focus_find_pending) {
            m_focus_find_pending = false;
            state.as_object().set("focusFind"sv, true);
        }
        if (shell_ready) {
            JsonObject payload;
            payload.set("document"sv, m_shell->derpbird_document());
            payload.set("channel"sv, m_shell->derpbird_shell_channel());
            payload.set("name"sv, "derpbird.snapshot"sv);
            payload.set("data"sv, AK::move(state));
            HubConnection::the().notify_derpbird(m_shell->view_id(), "shell.message"_string, AK::move(payload));
        }
    });
}

bool DerpBirdChrome::is_autofill_valid(u64 generation) const
{
    if (!m_autofill_active || m_autofill_generation != generation) return false;
    auto target = m_autofill_tab;
    auto view = m_autofill_view;
    if (!target || !view || !view->derpbird_page_open() || m_window.current_tab() != target
        || !target->is_loaded() || view->crash_overlay_active())
        return false;
    auto document_id = m_autofill_document_id;
    auto origin = m_autofill_origin;
    return view->derpbird_document_is_current(document_id, origin);
}

void DerpBirdChrome::clear_autofill()
{
    ++m_autofill_generation;
    m_autofill_active = false;
    m_autofill_tab = nullptr;
    m_autofill_view = nullptr;
    m_autofill_document_id = {};
    m_autofill_origin = {};
    if (!m_credential_autofill.is_null()) { m_credential_autofill = JsonValue {}; queue_snapshot(); }
}

void DerpBirdChrome::cycle_workspace_tab(int direction)
{
    auto tabs = workspace_tabs_ordered(m_workspace);
    auto count = tabs.size();
    if (count <= 1) return;
    auto current = tabs.indexOf(m_window.current_tab());
    if (current < 0) current = 0;
    auto next = (current + (direction < 0 ? -1 : 1) + count) % count;
    auto index = m_window.tab_index(tabs[next]);
    if (index >= 0) m_window.activate_tab(index);
}

void DerpBirdChrome::activate_workspace_tab_shortcut(int slot)
{
    auto tabs = workspace_tabs_ordered(m_workspace);
    auto target = TabPolicy::shortcut_target_index(tabs.size(), slot);
    if (target < 0) return;
    auto index = m_window.tab_index(tabs[target]);
    if (index >= 0) m_window.activate_tab(index);
}

bool DerpBirdChrome::eventFilter(QObject* watched, QEvent* event)
{
    if (s_active_tab_drag.tab) {
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove || event->type() == QEvent::Drop) {
            if (auto* receiver = qobject_cast<QWidget*>(watched); receiver && handle_tab_drag(*static_cast<QDropEvent*>(event), *receiver))
                return true;
        } else if (event->type() == QEvent::DragLeave) {
            notify_external_tab_drag(nullptr);
        }
    }

    // The native tab bar still owns all workspaces. Keep its keyboard cycling
    // inside the set shown by the web shell, including when page content owns focus.
    if (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (effective_layout().preset == "compact"sv && key->modifiers() == Qt::ControlModifier && key->key() == Qt::Key_T) {
            key->accept();
            if (event->type() == QEvent::KeyPress) {
                m_shell->setFocus();
                m_shell->send_derpbird_shell_message("derpbird.new-tab"_string, JsonObject {});
            }
            return true;
        }
        if (key->modifiers().testFlag(Qt::ControlModifier) && !key->modifiers().testFlag(Qt::AltModifier)
            && (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab || key->key() == Qt::Key_PageUp || key->key() == Qt::Key_PageDown)) {
            key->accept();
            if (event->type() == QEvent::ShortcutOverride) return true;
            int direction = (key->key() == Qt::Key_PageUp || key->key() == Qt::Key_Backtab
                || (key->key() == Qt::Key_Tab && key->modifiers().testFlag(Qt::ShiftModifier))) ? -1 : 1;
            cycle_workspace_tab(direction);
            return true;
        }
    }

    if (watched == m_shell && event->type() == QEvent::MouseButtonPress) {
        // A pending tab tooltip must not cover the context menu or take its input.
        if (m_shell->on_leave_tooltip_area) m_shell->on_leave_tooltip_area();
        hide_tooltip();
    }
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::FocusIn) {
        for (auto it = m_observed_tabs.begin(); it != m_observed_tabs.end(); ++it) {
            if (it.value().view == watched && it.key() != m_window.current_tab() && split_for(it.key()) == split_for(m_window.current_tab()) && split_for(it.key())) {
                m_window.activate_tab(m_window.tab_index(it.key()));
                break;
            }
        }
    }
    if (m_autofill_view && watched == m_autofill_view && m_credential_autofill.is_object()) {
        if (event->type() == QEvent::Wheel || event->type() == QEvent::MouseButtonPress) clear_autofill();
        else if (event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            if (key->key() == Qt::Key_Escape) { clear_autofill(); return true; }
            if (key->key() == Qt::Key_Down) {
                m_shell->setFocus();
                m_shell->run_javascript("document.querySelector('.credential-autofill button[data-credential-id]')?.focus()"_string);
                return true;
            }
        }
    }
    if (watched == m_shell && event->type() == QEvent::FocusOut && m_shell->derpbird_page_open()) {
        // Release shell interaction state before the deferred system-focus update.
        // The shell owns DOM focus and popup policy; native code names no controls.
        m_shell->run_javascript("window.dispatchEvent(new Event('derpbird-shell-deactivate'))"_string);
    }
    return QWidget::eventFilter(watched, event);
}

void DerpBirdChrome::focus_address()
{
    clear_autofill();
    place_content();
    m_shell->setFocus();
    m_focus_address_pending = true;
    queue_snapshot();
}

ErrorOr<JsonValue> DerpBirdChrome::request(JsonValue const& data)
{
    if (!data.is_object())
        return Error::from_string_literal("Invalid request");
    auto const& object = data.as_object();
    auto type = object.get_string("type"sv);
    if (type == "devtools.bootstrap"sv) return JsonValue {};
    if (type == "snapshot"sv)
        return snapshot();
    if (type == "sources.page"sv || type == "sources.toggle"sv) {
        auto* tab = m_window.current_tab();
        if (!tab || !tab->is_loaded()) return Error::from_string_literal("No active page");
        auto& styles = *TRY(Application::the().derpbird_style_store());
        auto& scripts = *TRY(Application::the().derpbird_script_store());
        if (type == "sources.toggle"sv) {
            if (m_window.is_private() == WebView::IsPrivate::Yes || m_script_install)
                return Error::from_string_literal("Change sources in a regular window after installation finishes");
            if (object.get_string("tabId"sv) != tab_id(*tab) || object.get_string("url"sv) != tab->view().url().serialize())
                return Error::from_string_literal("The active page changed; reopen the list");
            auto kind = object.get_string("kind"sv);
            auto id = object.get_string("id"sv);
            auto enabled = object.get_bool("enabled"sv);
            auto revision = object.get_integer<u64>("revision"sv);
            if (!kind.has_value() || !kind->is_one_of("styles"sv, "scripts"sv) || !id.has_value() || !enabled.has_value() || !revision.has_value())
                return Error::from_string_literal("Invalid source toggle");
            bool style = *kind == "styles"sv;
            if (*revision != (style ? styles.revision() : scripts.revision()))
                return Error::from_string_literal("Sources changed in another window; refresh the list");
            auto items = style ? styles.items() : scripts.items();
            bool found = false;
            for (auto& raw : items.values()) {
                if (raw.as_object().get_string("id"sv) != *id) continue;
                raw.as_object().set("enabled"sv, *enabled);
                found = true;
                break;
            }
            if (!found) return Error::from_string_literal("Source no longer exists");
            if (style) {
                TRY(styles.replace(AK::move(items)));
                TRY(Application::the().set_derpbird_user_style_sections(styles.enabled_sections()));
            } else {
                TRY(scripts.replace(AK::move(items), *revision));
                TRY(Application::the().set_derpbird_user_scripts(JsonValue { scripts.items() }));
            }
        }
        return JsonValue { TRY(derpbird_page_sources(tab->view().url(), tab_id(*tab), m_window.is_private() == WebView::IsPrivate::Yes, styles, scripts)) };
    }
    if (type == "styles.list"sv || type == "styles.replace"sv) {
        auto& store = *TRY(Application::the().derpbird_style_store());
        if (type == "styles.replace"sv) {
            if (m_window.is_private() == WebView::IsPrivate::Yes)
                return Error::from_string_literal("Edit styles from a regular browser window");
            auto revision = object.get_integer<u64>("revision"sv);
            auto items = object.get_array("items"sv);
            if (!revision.has_value() || *revision != store.revision())
                return Error::from_string_literal("Styles changed in another window; reload before saving");
            if (!items.has_value())
                return Error::from_string_literal("Missing user styles");
            TRY(store.replace(*items));
            TRY(Application::the().set_derpbird_user_style_sections(store.enabled_sections()));
        }
        JsonObject result;
        result.set("revision"sv, store.revision());
        result.set("items"sv, store.items());
        return result;
    }
    if (type == "scripts.list"sv || type == "scripts.file-access"sv) {
        auto& store = *TRY(Application::the().derpbird_script_store());
        if (type == "scripts.file-access"sv) {
            if (m_window.is_private() == WebView::IsPrivate::Yes || m_script_install)
                return Error::from_string_literal("Change script permissions in a regular window after installation finishes");
            auto id = object.get_string("id"sv);
            auto granted = object.get_bool("granted"sv);
            auto revision = object.get_integer<u64>("revision"sv);
            if (!id.has_value() || !granted.has_value() || !revision.has_value())
                return Error::from_string_literal("Missing script permission or revision");
            TRY(store.set_file_access(*id, *granted, *revision));
            TRY(Application::the().set_derpbird_user_scripts(JsonValue { store.items() }));
        }
        JsonObject result;
        result.set("revision"sv, store.revision());
        result.set("items"sv, store.items());
        return result;
    }
    if (type != "command"sv)
        return Error::from_string_literal("Unknown request");
    auto payload = object.get("command"sv);
    if (!payload.has_value())
        return Error::from_string_literal("Missing command");
    TRY(command(*payload));
    if (payload->as_object().get_string("type"sv) != "shell.viewport"sv)
        queue_snapshot();
    return JsonValue {};
}

static ErrorOr<QRect> decode_rect(JsonValue const& value)
{
    if (!value.is_object())
        return Error::from_string_literal("Invalid rectangle");
    auto const& rect = value.as_object();
    auto x = rect.get_integer<int>("x"sv);
    auto y = rect.get_integer<int>("y"sv);
    auto width = rect.get_integer<int>("width"sv);
    auto height = rect.get_integer<int>("height"sv);
    if (!x.has_value() || !y.has_value() || !width.has_value() || !height.has_value() || *x < 0 || *y < 0 || *width < 0 || *height < 0 || *x > 65536 || *y > 65536 || *width > 65536 || *height > 65536)
        return Error::from_string_literal("Invalid rectangle bounds");
    return QRect(*x, *y, *width, *height);
}

ErrorOr<void> DerpBirdChrome::command(JsonValue const& value)
{
    if (!value.is_object())
        return Error::from_string_literal("Invalid command");
    auto const& data = value.as_object();
    auto type = data.get_string("type"sv).value_or(String {});
    if (type.is_one_of("dialog.answer"sv, "dialog.edit"sv, "dialog.auth-fill"sv)) {
        auto* tab = m_window.current_tab();
        auto* dialog = m_window_dialog.is_open() ? &m_window_dialog : (tab ? tab->shell_dialog() : nullptr);
        auto id = data.get_string("id"sv);
        auto accepted = data.get_bool("accepted"sv);
        if (!dialog || !id.has_value() || !dialog->matches(*id))
            return Error::from_string_literal("Dialog has closed");
        if (type == "dialog.auth-fill"sv) {
            if (!tab || !dialog->is_kind("http-auth"sv) || m_window.is_private() == WebView::IsPrivate::Yes)
                return Error::from_string_literal("Sign-in dialog unavailable");
            auto accounts = dialog->state().get_array("accounts"sv);
            auto account = data.get_string("account"sv);
            if (!accounts.has_value() || !account.has_value())
                return Error::from_string_literal("Missing saved login");
            for (auto const& item : accounts->values()) {
                auto entry = item.as_object();
                if (entry.get_string("id"sv) != *account || entry.get_string("origin"sv) != dialog->state().get_string("title"sv))
                    continue;
                entry.set("type"sv, "credentials.for-fill"sv);
                Application::the().derpbird_credentials_request(entry, false,
                    [self = QPointer(this), target = QPointer(tab), id = *id, entry](ErrorOr<JsonValue> result) {
                        if (!self || !target || self->m_window.current_tab() != target || !target->is_loaded())
                            return;
                        auto* current = target->page_dialog();
                        if (!current || !current->matches(id)) return;
                        if (!result.is_error() && result.value().is_object()) {
                            auto const& login = result.value().as_object();
                            auto username = login.get_string("username"sv);
                            auto password = login.get_string("password"sv);
                            if (username.has_value() && !username->contains(':') && password.has_value()
                                && login.get_string("origin"sv) == entry.get_string("origin"sv)
                                && login.get_string("id"sv) == entry.get_string("id"sv)
                                && login.get_string("revision"sv) == entry.get_string("revision"sv)) {
                                current->respond(true, qstring_from_ak_string(*username) + ':' + qstring_from_ak_string(*password), false);
                                return;
                            }
                        }
                        current->configure("message"sv, "Saved login unavailable. Enter your password."sv);
                        self->queue_snapshot();
                    });
                return {};
            }
            return Error::from_string_literal("Saved login unavailable");
        }
        if (type == "dialog.edit"sv) {
            auto text = data.get_string("value"sv);
            if (text.has_value()) dialog->edit(qstring_from_ak_string(*text));
            return {};
        }
        if (!accepted.has_value()) return Error::from_string_literal("Missing dialog answer");
        dialog->respond(*accepted, qstring_from_ak_string(data.get_string("value"sv).value_or(String {})), data.get_bool("block"sv).value_or(false));
        return {};
    }
    if (type == "automation.set-enabled"sv) {
        auto enabled = data.get_bool("enabled"sv);
        if (!enabled.has_value()) return Error::from_string_literal("Missing automation state");
        if (*enabled) TRY(DerpBirdAutomation::the().enable());
        else DerpBirdAutomation::the().disable();
        return {};
    }
    if (type == "blocking.log"sv) {
        auto visible = data.get_bool("visible"sv);
        if (!visible.has_value()) return Error::from_string_literal("Missing log visibility");
        m_blocking_log_visible = *visible;
        return {};
    }
    if (type == "shell.set-chrome-layout"sv) {
        auto layout = data.get_object("layout"sv);
        if (!layout.has_value()) return Error::from_string_literal("Invalid chrome layout");
        auto preset = layout->get_string("preset"sv);
        auto side = layout->get_string("side"sv);
        auto address = layout->get_string("address"sv);
        auto auto_hide = layout->get_bool("autoHide"sv);
        if (layout->has("autoHide"sv) && !auto_hide.has_value())
            return Error::from_string_literal("Invalid chrome layout");
        if (!preset.has_value() || !preset->is_one_of("classic"sv, "sidebar"sv, "bottom"sv, "compact"sv)
            || !side.has_value() || !side->is_one_of("left"sv, "right"sv)
            || !address.has_value() || !address->is_one_of("top"sv, "bottom"sv))
            return Error::from_string_literal("Invalid chrome layout");
        auto scope = data.get_string("scope"sv);
        if (scope.has_value() && !scope->is_one_of("window"sv, "global"sv))
            return Error::from_string_literal("Invalid layout scope");
        if (scope == "window"sv) {
            auto overrides = raw_window_layout_overrides().value_or(JsonObject {});
            overrides.set("preset"sv, *preset);
            overrides.set("side"sv, *side);
            overrides.set("address"sv, *address);
            if (auto_hide.has_value())
                overrides.set("autoHide"sv, *auto_hide);
            return save_window_layout_overrides(AK::move(overrides));
        }
        auto settings = Application::settings().tab_settings();
        settings.vertical_tabs_enabled = preset->is_one_of("sidebar"sv, "compact"sv);
        settings.everything_in_sidebar = *preset == "compact"sv;
        settings.vertical_tabs_position = *side == "right"sv ? WebView::VerticalTabsPosition::Right : WebView::VerticalTabsPosition::Left;
        settings.address_bar_on_bottom = *preset == "bottom"sv || (*preset != "classic"sv && *address == "bottom"sv);
        if (auto_hide.has_value())
            settings.auto_hide_chrome = *auto_hide;
        Application::settings().set_tab_settings(settings);
        if (!scope.has_value()) {
            // Legacy/unscoped layout commands also clear conflicting per-window layout overrides.
            if (auto overrides = raw_window_layout_overrides(); overrides.has_value()) {
                overrides->remove("preset"sv);
                overrides->remove("side"sv);
                overrides->remove("address"sv);
                if (auto_hide.has_value())
                    overrides->remove("autoHide"sv);
                (void)save_window_layout_overrides(AK::move(*overrides));
            }
        }
        return {};
    }
    if (type == "shell.reset-window-layout"sv) {
        return save_window_layout_overrides({});
    }
    if (type == "shell.set-layout"sv) {
        auto layout = data.get_string("layout"sv);
        if (!layout.has_value() || !layout->is_one_of("vertical"sv, "horizontal"sv))
            return Error::from_string_literal("Invalid tab layout");
        auto settings = Application::settings().tab_settings();
        settings.vertical_tabs_enabled = *layout == "vertical"sv;
        settings.everything_in_sidebar = false;
        settings.address_bar_on_bottom = false;
        Application::settings().set_tab_settings(settings);
        if (auto overrides = raw_window_layout_overrides(); overrides.has_value()) {
            overrides->remove("preset"sv);
            overrides->remove("address"sv);
            (void)save_window_layout_overrides(AK::move(*overrides));
        }
        return {};
    }
    if (type == "shell.set-sidebar-width"sv) {
        auto width = data.get_integer<int>("width"sv);
        if (!width.has_value() || *width < 120 || *width > 600) return Error::from_string_literal("Invalid sidebar width");
        auto scope = data.get_string("scope"sv);
        if (scope.has_value() && !scope->is_one_of("window"sv, "global"sv))
            return Error::from_string_literal("Invalid layout scope");
        if (scope == "global"sv) {
            auto settings = Application::settings().tab_settings();
            settings.vertical_tabs_expanded_width = static_cast<u16>(*width);
            Application::settings().set_tab_settings(settings);
            return {};
        }
        auto overrides = raw_window_layout_overrides().value_or(JsonObject {});
        overrides.set("sidebarWidth"sv, *width);
        return save_window_layout_overrides(AK::move(overrides));
    }
    if (type.is_one_of("shell.set-appearance"sv, "shell.set-always-close"sv)) {
        auto theme = data.get_string("theme"sv);
        auto always_close = data.get_bool("alwaysClose"sv);
        if (!always_close.has_value() || (type == "shell.set-appearance"sv && (!theme.has_value() || !theme->is_one_of("dark"sv, "light"sv))))
            return Error::from_string_literal("Invalid appearance setting");
        if (type == "shell.set-appearance"sv) {
            auto appearance = Application::settings().appearance();
            appearance.interface_theme = *theme == "light"sv ? WebView::ThemePreference::Light : WebView::ThemePreference::Dark;
            Application::settings().set_appearance(appearance);
        }
        m_always_close = *always_close;
        m_shell_preferences->setValue("alwaysClose", *always_close);
        m_preferences_timer.start(500);
        if (m_shell_preferences->status() != QSettings::NoError) return Error::from_string_literal("Cannot save appearance setting");
        Application::settings().set_tab_settings(Application::settings().tab_settings());
        return {};
    }
    if (type == "shell.set-wrap-tabs"sv) {
        auto value = data.get_bool("value"sv);
        if (!value.has_value()) return Error::from_string_literal("Invalid tab wrapping setting");
        m_wrap_tabs = *value;
        m_shell_preferences->setValue("wrapTabs", *value);
        m_preferences_timer.start(500);
        if (m_shell_preferences->status() != QSettings::NoError) return Error::from_string_literal("Cannot save tab wrapping setting");
        // Notify all browser windows through the existing preference observer.
        Application::settings().set_tab_settings(Application::settings().tab_settings());
        return {};
    }
    if (type == "shell.set-video-super-resolution"sv) {
        auto mode = data.get_string("mode"sv);
        if (!mode.has_value() || !mode->is_one_of("off"sv, "adaptive"sv, "low"sv, "medium"sv, "high"sv, "ultra"sv))
            return Error::from_string_literal("Invalid video super resolution mode");
        Application::settings().set_config_variable(WebView::ConfigVariableID::VideoSuperResolution, JsonValue { *mode });
        return {};
    }
    if (type.bytes_as_string_view().starts_with("workspace."sv)) return workspace_command(data, type);
    if (type == "shell.viewport"sv) {
        auto rect = data.get("rect"sv);
        auto overlays = data.get_array("overlays"sv);
        if (!rect.has_value() || !overlays.has_value() || overlays->size() > 16)
            return Error::from_string_literal("Invalid viewport");
        auto viewport = TRY(decode_rect(*rect));
        QVector<QRect> exclusions;
        for (auto const& overlay : overlays->values())
            exclusions.append(TRY(decode_rect(overlay)));
        ContentSurfaceState pending;
        auto capture_input = data.get_bool("captureInput"sv);
        if (data.has("captureInput"sv) && !capture_input.has_value()) return Error::from_string_literal("Invalid input capture");
        pending.accept(viewport, AK::move(exclusions), capture_input.value_or(false));
        if (data.get_bool("imageDeltas"sv).value_or(false)) m_delta_document = m_shell->derpbird_document();
        m_pending_surface_state = AK::move(pending);
        // Apply on the matching shell frame when one paints, or fall back quickly
        // if the viewport change has no visual repaint (e.g. ending a CSS transition).
        m_surface_state_timer.start(32);
        return {};
    }
    if (type == "download.action"sv) {
        auto& downloads = RemoteDownloads::the();
        auto action = data.get_string("action"sv).value_or(String {});
        if (action == "clear"sv) {
            downloads.prune_inactive_downloads(m_window.is_private());
            return {};
        }
        auto id = data.get_string("id"sv).value_or(String {}).to_number<u64>();
        if (!id.has_value()) return Error::from_string_literal("Invalid download ID");
        auto file = downloads.download(*id);
        if (!file.has_value() || file->is_private != m_window.is_private()) return Error::from_string_literal("Download no longer available");
        using Status = WebView::FileDownloader::DownloadStatus;
        if (action == "pause"sv && file->can_resume && file->status == Status::InProgress) downloads.pause_download(*id);
        else if (action == "resume"sv && file->can_resume && (file->status == Status::Paused || file->status == Status::Failed)) downloads.resume_download(*id);
        else if (action == "cancel"sv && WebView::FileDownloader::status_is_active(file->status)) downloads.cancel_download(*id);
        else if (action == "open"sv && file->status == Status::Completed) downloads.open(*id);
        else if (action == "reveal"sv && file->status == Status::Completed) downloads.show_in_folder(*id);
        else if (file->status == Status::Completed && (action == "drag"sv || action == "thumbnail"sv)) {
            auto bytes = file->destination.string().view();
            auto path = QString::fromUtf8(bytes.characters_without_null_termination(), bytes.length());
            if (!QFileInfo(path).isFile()) return {};
            if (action == "drag"sv) {
                auto* drag = new QDrag(&m_window);
                auto* mime = new QMimeData;
                mime->setUrls({ QUrl::fromLocalFile(path) });
                drag->setMimeData(mime);
                drag->exec(Qt::CopyAction);
                drag->deleteLater();
            } else if (!m_download_thumbnails.contains(*id)) {
                m_download_thumbnails.insert(*id, String {});
                auto* process = new QProcess(this);
                connect(process, &QProcess::finished, this, [self = QPointer<DerpBirdChrome>(this), process, id = *id](int code, QProcess::ExitStatus status) {
                    auto png = process->readAllStandardOutput();
                    if (self) {
                        if (status == QProcess::NormalExit && !code && !png.isEmpty() && self->m_download_thumbnails.contains(id)) {
                            self->m_download_thumbnails[id] = ak_string_from_qstring("data:image/png;base64," + QString::fromLatin1(png.toBase64()));
                            self->queue_snapshot();
                        } else {
                            self->m_download_thumbnails.remove(id);
                        }
                    }
                    process->deleteLater();
                });
                connect(process, &QProcess::errorOccurred, this, [self = QPointer<DerpBirdChrome>(this), process, id = *id](QProcess::ProcessError error) {
                    if (error == QProcess::FailedToStart) {
                        if (self) self->m_download_thumbnails.remove(id);
                        process->deleteLater();
                    }
                });
                QTimer::singleShot(10000, process, [process] { process->kill(); });
                process->start("ffmpeg", { "-nostdin", "-loglevel", "error", "-protocol_whitelist", "file", "-format_whitelist", "image2,png_pipe,jpeg_pipe,gif,webp_pipe,bmp_pipe,mov,matroska,avi", "-threads", "1", "-i", path, "-map", "0:v:0", "-frames:v", "1", "-vf", "scale=64:64:force_original_aspect_ratio=decrease", "-threads", "1", "-f", "image2pipe", "-c:v", "png", "pipe:1" });
            }
        } else return Error::from_string_literal("Unknown download action");
        return {};
    }
    if (type == "browser.open-page"sv) {
        auto name = data.get_string("page"sv);
        if (!name.has_value() || !name->is_one_of("history"sv, "downloads"sv, "bookmarks"sv, "settings"sv))
            return Error::from_string_literal("Unknown browser page");
        if (*name == "downloads"sv) { show_downloads(); return {}; }
        auto url = URL::Parser::basic_parse(TRY(String::formatted("about:{}", *name))).release_value();
        // Reuse a page only within this window's session, including private mode.
        for (int i = 0; i < m_window.tab_count(); ++i) {
            auto* candidate = m_window.tab_at(i);
            if (tab_workspace(*candidate) == m_workspace && candidate->url() == url) { m_window.activate_tab(i); return {}; }
        }
        m_window.new_tab_from_url(url, Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::at_index(new_tab_index()));
        return {};
    }
    if (type == "tab.create-input"sv || type == "tab.create"sv || type == "window.new"sv) {
        auto url = data.get_string("url"sv);
        auto is_private = data.get_bool("private"sv);
        if ((data.has("url"sv) && !url.has_value()) || !is_private.has_value())
            return Error::from_string_literal("Invalid new tab");
        if (type == "tab.create-input"sv && (!url.has_value() || url->is_empty()))
            return Error::from_string_literal("Missing address input");
        auto parsed = type == "tab.create-input"sv ? WebView::sanitize_url(*url, Application::settings().search_engine_settings().engine)
            : url.has_value() ? URL::Parser::basic_parse(*url) : Optional<URL::URL> { Application::settings().new_tab_page_url() };
        if (!parsed.has_value() || !is_public_navigation_url(*parsed))
            return Error::from_string_literal("Unsupported navigation URL");
        if (type == "tab.create-input"sv && !*is_private)
            record_address_engagement(*m_autocomplete, data, *url, *parsed);
        if (type == "window.new"sv || *is_private != (m_window.is_private() == WebView::IsPrivate::Yes)) {
            Application::the().new_window(
                { *parsed }, {}, BrowserWindow::IsPopupWindow::No,
                *is_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No, {}, ShowWindow::Yes, {},
                data.get_string("agentId"sv).has_value() ? qstring_from_ak_string(*data.get_string("agentId"sv)) : QString {});
        } else if (!url.has_value()) {
            m_window.open_new_tab();
        } else if (type == "tab.create-input"sv) {
            auto* previous = m_window.current_tab();
            bool empty_start_page = *parsed == WebView::Settings::default_new_tab_page_url();
            auto& created = m_window.create_new_tab(Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::at_index(new_tab_index()), empty_start_page);
            created.view().set_next_history_visit_transition(WebView::HistoryVisitTransition::Omnibox);
            created.navigate(*parsed);
            record_return_opener(created, previous, true);
        } else {
            m_window.new_tab_from_url(*parsed, Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::at_index(new_tab_index()));
        }
        return {};
    }
    if (type == "tab.reopen"sv) {
        Application::the().reopen_recently_closed_tab(&m_window);
        return {};
    }
    if (type == "window.client-frame"sv) {
        auto name = m_window.window_name();
        auto value = data.get_bool("value"sv);
        if (!name.has_value() || !value.has_value())
            return Error::from_string_literal("A named window and frame preference are required");
        m_shell_preferences->setValue(frame_key(*name), *value);
        m_shell_preferences->sync();
        if (m_shell_preferences->status() != QSettings::NoError)
            return Error::from_string_literal("Cannot save window frame preference");
        apply_client_frame();
        return {};
    }
    if (type == "window.move"sv) {
        if (auto* handle = m_window.windowHandle(); handle && wants_client_frame())
            handle->startSystemMove();
        return {};
    }
    if (type == "window.minimize"sv) {
        m_window.showMinimized();
        return {};
    }
    if (type == "window.maximize"sv) {
        m_window.isMaximized() ? m_window.showNormal() : m_window.showMaximized();
        return {};
    }
    if (type == "window.stop-sharing"sv) {
        for (auto* capture : findChildren<QProcess*>("displayCapture"))
            capture->closeWriteChannel();
        return {};
    }
    if (type == "window.close"sv) {
        QTimer::singleShot(0, &m_window, &QWidget::close);
        return {};
    }
    if (type == "app.quit"sv) {
        QTimer::singleShot(0, [] { Application::the().quit(); });
        return {};
    }
    if (type == "window.rename"sv) {
        Optional<String> next_name;
        if (auto value = data.get("name"sv); value.has_value() && !value->is_null()) {
            if (!value->is_string()) return Error::from_string_literal("Invalid window name");
            next_name = value->as_string();
        }
        return m_window.set_window_name(AK::move(next_name));
    }
    if (type == "window.set-primary"sv) {
        auto value = data.get_bool("value"sv);
        if (!value.has_value()) return Error::from_string_literal("Missing primary window state");
        if (m_window.is_private() == WebView::IsPrivate::Yes || !m_window.session_window_id().has_value())
            return Error::from_string_literal("This window cannot be set as primary");
        TRY(m_window.session().set_primary_window(*value ? m_window.session_window_id() : Optional<SessionWindowId> {}));
        Application::the().broadcast_windows_changed();
        return {};
    }
    if (type == "window.focus"sv) {
        auto window_id = data.get_string("windowId"sv);
        if (!window_id.has_value()) return Error::from_string_literal("Missing window ID");
        for (auto* widget : QApplication::topLevelWidgets()) {
            auto* candidate = as_if<BrowserWindow>(widget);
            if (!candidate || !candidate->derpbird_chrome()) continue;
            if (chrome_window_id(*candidate, candidate->derpbird_chrome()->m_automation_window_id) == *window_id) {
                candidate->show();
                candidate->raise();
                candidate->activateWindow();
                return {};
            }
        }
        return Error::from_string_literal("Window not found");
    }
    if (type == "window.reopen"sv) {
        auto window_id = data.get_string("windowId"sv);
        auto parsed = window_id.has_value() ? window_id->to_number<SessionWindowId>() : Optional<SessionWindowId> {};
        if (!parsed.has_value()) return Error::from_string_literal("Invalid window ID");
        if (!Application::the().reopen_closed_window_by_id(*parsed))
            return Error::from_string_literal("Closed window no longer exists");
        return {};
    }
    if (type == "window.forget"sv) {
        auto window_id = data.get_string("windowId"sv);
        auto parsed = window_id.has_value() ? window_id->to_number<SessionWindowId>() : Optional<SessionWindowId> {};
        if (!parsed.has_value()) return Error::from_string_literal("Invalid window ID");
        TRY(m_window.session().forget_closed_window(*parsed));
        Application::the().update_reopen_recently_closed_actions();
        Application::the().broadcast_windows_changed();
        return {};
    }
    auto id = data.get_string("tabId"sv);
    if (type == "blocking.dynamic-save"sv) {
        if (m_window.is_private() == WebView::IsPrivate::Yes) return Error::from_string_literal("Edit persistent rules from a regular window");
        auto text = data.get_string("rules"sv);
        if (!text.has_value() || text->bytes().size() > 64 * KiB) return Error::from_string_literal("Dynamic rules exceed 64 KiB");
        StringBuilder rules;
        size_t count = 0;
        for (auto line : text->bytes_as_string_view().split_view('\n')) {
            line = line.trim_whitespace();
            if (line.is_empty() || line.starts_with('!')) continue;
            auto columns = QString::fromUtf8(line.characters_without_null_termination(), line.length()).split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            if (++count > 1024 || columns.size() != 4
                || !QStringList { "*", "inline-script", "1p-script", "3p-script", "3p-frame", "image", "3p" }.contains(columns[2])
                || !QStringList { "block", "allow", "noop" }.contains(columns[3])
                || (columns[1] != "*" && columns[2] != "*")) return Error::from_string_literal("Invalid dynamic rule: source destination type action");
            for (int i = 0; i < 2; ++i) {
                if (columns[i].size() > 253 || !QRegularExpression("^[a-zA-Z0-9*._:\\[\\]%-]+$").match(columns[i]).hasMatch())
                    return Error::from_string_literal("Invalid dynamic rule hostname");
            }
            rules.append("!#derpbird-dynamic "sv);
            rules.append(ak_string_from_qstring(columns.join(' ')));
            rules.append('\n');
        }
        auto& settings = Application::settings();
        for (auto line : settings.custom_content_blocker_filters().bytes_as_string_view().split_view('\n')) {
            if (!line.starts_with("!#derpbird-dynamic "sv)) { rules.append(line); rules.append('\n'); }
        }
        settings.set_custom_content_blocker_filters(MUST(rules.to_string()));
        return {};
    }
    if (type == "browser.suggest"sv) {
        auto input = data.get_string("input"sv);
        auto query = data.get_integer<u64>("query"sv);
        if (!input.has_value() || input->bytes().size() > 4096 || !query.has_value()) return Error::from_string_literal("Invalid address query");
        m_suggestion_query = *query;
        if (input->is_empty()) { m_autocomplete->cancel_pending_query(); m_address_suggestions = JsonValue {}; }
        else {
            auto bookmarks = Application::bookmarks().suggestions_for(*input, 8);
            m_autocomplete->query_autocomplete_engine(*query, *input, 8, AK::move(bookmarks));
        }
        return {};
    }
    Tab* tab = nullptr;
    if (id.has_value()) {
        for (int i = 0; i < m_window.tab_count(); ++i)
            if (tab_id(*m_window.tab_at(i)) == *id)
                tab = m_window.tab_at(i);
    }
    if (!tab) {
        // Rapid Ctrl+W or double-clicking close can race with the asynchronous snapshot.
        if (type == "tab.close"sv) return {};
        return Error::from_string_literal("Unknown tab");
    }
    if (type == "blocking.refresh"sv || type == "blocking.clear"sv) {
        if (tab != m_window.current_tab()) return Error::from_string_literal("Log target changed");
        if (type == "blocking.clear"sv && tab->is_loaded()) tab->view().clear_blocking_log();
        return {};
    }
    if (type == "tab.inspect"sv) return inspect_tab(*tab);
    auto index = m_window.tab_index(tab);
    if (type == "script.command"sv) {
        auto command_id = data.get_string("id"sv);
        auto input = data.get_object("event"sv);
        if (tab != m_window.current_tab() || !tab->is_loaded() || !command_id.has_value() || !input.has_value())
            return Error::from_string_literal("Userscript command target changed");
        JsonObject event;
        for (auto flag : { "keyboard"sv, "ctrlKey"sv, "altKey"sv, "shiftKey"sv, "metaKey"sv }) {
            auto value = input->get_bool(flag);
            if (!value.has_value()) return Error::from_string_literal("Invalid command event");
            event.set(flag, *value);
        }
        auto key = input->get_string("key"sv);
        if (!key.has_value() || key->bytes().size()>64) return Error::from_string_literal("Invalid command key");
        event.set("key"sv, *key);
        return Application::the().invoke_derpbird_script_command(tab->view(), *command_id, event);
    }
    if (type == "blocking.pick"sv || type == "blocking.zap"sv) {
        tab->ensure_loaded();
        if (!tab->url().scheme().is_one_of("http"sv, "https"sv)) return Error::from_string_literal("Pick an element on an HTTP(S) page");
        bool zap = type == "blocking.zap"sv;
        m_filter_tab = tab;
        m_filter_proposal = JsonValue {};
        auto target = QPointer(tab);
        tab->view().on_derpbird_filter_selector = [self = QPointer(this), target](String url, String selector) {
            if (!self || !target || self->m_filter_tab != target || target->url().serialize() != url || selector.is_empty() || selector.bytes().size() > 4096) return;
            JsonObject proposal;
            proposal.set("tabId"sv, tab_id(*target));
            proposal.set("url"sv, url);
            proposal.set("rule"sv, MUST(String::formatted("{}##{}", target->url().serialized_host(), selector)));
            self->m_filter_proposal = AK::move(proposal);
            self->queue_snapshot();
        };
        tab->view().start_node_picker([self = QPointer(this), target, zap](auto event) {
            if (!self || !target || !target->is_loaded()) return;
            using Type = DevTools::DevToolsDelegate::NodePickerEvent::Type;
            if (event.type == Type::Canceled) {
                self->m_filter_proposal = JsonValue {}; self->m_filter_tab = nullptr; self->queue_snapshot();
                QTimer::singleShot(0, self, [target] { if (target && target->is_loaded()) target->view().stop_node_picker(); });
                return;
            }
            if (event.type == Type::Hovered && event.node_id.has_value()) { target->view().highlight_dom_node(*event.node_id, {}); return; }
            if (event.type != Type::Picked || !event.node_id.has_value()) return;
            auto node = *event.node_id;
            // Stop on the next event-loop turn: stopping destroys this callback.
            QTimer::singleShot(0, self, [self, target, node, zap] {
                if (!self || !target || !target->is_loaded()) return;
                target->view().stop_node_picker();
                if (zap) { target->view().remove_dom_node(node); target->view().clear_node_picker(); self->m_filter_tab = nullptr; }
                else { target->view().highlight_dom_node(node, {}); target->view().request_derpbird_filter_selector(node); }
            });
        });
        m_window.activate_tab(index);
        tab->view().setFocus();
        return {};
    }
    if (type == "blocking.picker-cancel"sv || type == "blocking.picker-save"sv) {
        if (!m_filter_tab || m_filter_tab != tab || !m_filter_proposal.is_object()
            || tab->url().serialize() != m_filter_proposal.as_object().get_string("url"sv))
            return Error::from_string_literal("Selected page changed");
        if (type == "blocking.picker-save"sv) {
            if (m_window.is_private() == WebView::IsPrivate::Yes) return Error::from_string_literal("Save filters from a regular window");
            auto rule = data.get_string("rule"sv);
            auto prefix = MUST(String::formatted("{}##", tab->url().serialized_host()));
            if (!rule.has_value() || !rule->bytes_as_string_view().starts_with(prefix.bytes_as_string_view()) || rule->bytes().size() > 8192 || rule->contains('\n') || rule->contains('\r'))
                return Error::from_string_literal("Invalid cosmetic rule");
            auto& settings = Application::settings();
            settings.set_custom_content_blocker_filters(MUST(String::formatted("{}\n{}", settings.custom_content_blocker_filters(), *rule)));
            tab->view().reload();
        }
        tab->view().clear_node_picker();
        m_filter_tab = nullptr;
        m_filter_proposal = JsonValue {};
        return {};
    }
    if (type == "tab.split"sv) {
        auto target_id = data.get_string("targetId"sv);
        auto edge = data.get_string("edge"sv);
        if (!target_id.has_value() || !edge.has_value() || !edge->is_one_of("left"sv, "right"sv, "top"sv, "bottom"sv)) return Error::from_string_literal("Invalid split target");
        Tab* target = nullptr;
        for (int i = 0; i < m_window.tab_count(); ++i) if (tab_id(*m_window.tab_at(i)) == *target_id) target = m_window.tab_at(i);
        if (!target || tab_workspace(*target) != tab_workspace(*tab) || target == tab || target->is_pinned() || tab->is_pinned()) return Error::from_string_literal("Split requires two different unpinned tabs");
        remove_split(tab); remove_split(target);
        // A split is a single tab-strip item; detach the dragged member from a tree group.
        TRY(detach_tree_tab(*tab));
        TRY(detach_tree_tab(*target));
        bool before = edge->is_one_of("left"sv, "top"sv);
        m_splits.append({ before ? tab : target, before ? target : tab, edge->is_one_of("top"sv, "bottom"sv), .5 });
        save_split(m_splits.last());
        normalize_tree_order();
        tab->ensure_loaded(); target->ensure_loaded();
        m_window.activate_tab(m_window.tab_index(tab)); place_content();
        return {};
    }
    if (type == "split.switch"sv || type == "split.resize"sv) {
        auto* split = split_for(tab);
        if (!split) return Error::from_string_literal("Tab is not split");
        if (type == "split.switch"sv) split->vertical = !split->vertical;
        else {
            auto value = data.get("ratio"sv);
            if (!value.has_value() || !value->is_number()) return Error::from_string_literal("Invalid split ratio");
            auto ratio = value->get_double_with_precision_loss().value();
            if (!std::isfinite(ratio) || ratio < .2 || ratio > .8) return Error::from_string_literal("Invalid split ratio");
            split->ratio = ratio;
        }
        save_split(*split); place_content(); return {};
    }
    if (type == "tab.activate"sv) {
        auto focus = data.get_string("focus"sv);
        if (focus.has_value() && *focus != "tab"sv)
            return Error::from_string_literal("Invalid tab focus target");
        m_window.activate_tab(index);
        // Arrow/Home/End navigation keeps subsequent keys on the tab strip.
        // Ordinary mouse/shortcut activation retains the native content focus.
        if (focus.has_value() && m_shell)
            m_shell->setFocus(Qt::OtherFocusReason);
        return {};
    }
    if (type == "tab.prewarm"sv) {
        prewarm_tab(tab);
        return {};
    }
    if (type == "tab.tree-move"sv) {
        auto target_id = data.get_string("targetId"sv);
        auto placement = data.get_string("placement"sv);
        if (!target_id.has_value() || !placement.has_value()) return Error::from_string_literal("Missing drop target");
        for (int i = 0; i < m_window.tab_count(); ++i) {
            if (tab_id(*m_window.tab_at(i)) == *target_id) {
                forget_return_opener(tab);
                return move_tree_tab(*tab, *m_window.tab_at(i), *placement);
            }
        }
        return Error::from_string_literal("Drop target no longer exists");
    }
    if (type == "tab.ungroup"sv) {
        forget_return_opener(tab);
        if (auto* parent = tree_parent(*tab)) return move_tree_tab(*tab, *parent, "after"sv);
        return detach_tree_tab(*tab);
    }
    if (type == "tab.new-child"sv) {
        if (tab->is_pinned()) return Error::from_string_literal("Unpin the tab before creating a group");
        auto& child = m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::at_index(new_tab_index()));
        record_return_opener(child, tab, true);
        TRY(place_new_child(child, *tab));
        m_child_batch_owner = nullptr;
        m_child_batch.clear();
        return {};
    }
    if (type == "tab.close-group"sv) {
        if (tree_parent(*tab)) return Error::from_string_literal("Close group is available on its parent tab");
        normalize_tree_order();
        auto workspace = tab_workspace(*tab);
        QVector<QPointer<Tab>> members;
        QSet<Tab*> member_set;
        for (int i = m_window.tab_count() - 1; i >= 0; --i) {
            auto* candidate = m_window.tab_at(i);
            if (tree_parent(*candidate) == tab) {
                members.append(candidate);
                member_set.insert(candidate);
            }
        }
        members.append(tab);
        member_set.insert(tab);
        QTimer::singleShot(0, &m_window, [self = QPointer(this), window = QPointer(&m_window), members, member_set, workspace, root = QPointer(tab)] {
            if (!self || !window) return;
            auto* current = window->current_tab();
            if (current && member_set.contains(current)) {
                auto tabs = self->workspace_tabs_ordered(workspace);
                int root_pos = root ? tabs.indexOf(root.data()) : -1;
                Tab* survivor = nullptr;
                for (int i = max(root_pos, 0); i < tabs.size(); ++i) {
                    if (!member_set.contains(tabs[i])) { survivor = tabs[i]; break; }
                }
                if (!survivor) {
                    for (int i = (root_pos >= 0 ? root_pos : tabs.size()) - 1; i >= 0; --i) {
                        if (!member_set.contains(tabs[i])) { survivor = tabs[i]; break; }
                    }
                }
                if (!survivor && window->tab_count() > members.size() && root)
                    survivor = self->create_workspace_replacement_tab(*root);
                if (survivor) self->activate_close_successor(*survivor);
            }
            for (auto member : members) {
                if (!window) break;
                if (!member) continue;
                auto index = window->tab_index(member);
                if (index >= 0) window->request_to_close_tab(index);
            }
        });
        return {};
    }
    if (type == "tab.close"sv) {
        if (m_window.tab_count() > 1) {
            m_window.request_to_close_tab(index);
            return {};
        }
        // Closing the final tab can delete the window. Reply before dispatching.
        QTimer::singleShot(
            0, &m_window, [window = QPointer(&m_window), target = QPointer(tab)] {
                if (window && target) {
                    auto index = window->tab_index(target);
                    if (index >= 0)
                        window->request_to_close_tab(index);
                }
            });
        return {};
    }
    if (type == "tab.duplicate"sv) {
        m_window.duplicate_tab(*tab);
        return {};
    }
    if (type == "tab.move-to-window"sv) {
        auto target_id = data.get_string("targetWindowId"sv);
        BrowserWindow* target = nullptr;
        if (target_id.has_value() && !target_id->is_empty()) {
            for (auto* widget : QApplication::topLevelWidgets()) {
                auto* candidate = as_if<BrowserWindow>(widget);
                if (!candidate || !candidate->derpbird_chrome()) continue;
                if (chrome_window_id(*candidate, candidate->derpbird_chrome()->m_automation_window_id) == *target_id) {
                    target = candidate;
                    break;
                }
            }
            if (!target) return Error::from_string_literal("Target window no longer exists");
        }
        QTimer::singleShot(0, &m_window, [self = QPointer(this), tab_ptr = QPointer(tab), target_ptr = QPointer(target)] {
            if (self && tab_ptr)
                (void)self->transfer_tab_to_window(*tab_ptr, target_ptr.data());
        });
        return {};
    }
    if (type == "tab.drag-out"sv) {
        QTimer::singleShot(0, &m_window, [self = QPointer(this), tab_ptr = QPointer(tab)] {
            if (self && tab_ptr)
                self->start_external_tab_drag(*tab_ptr);
        });
        return {};
    }
    if (type == "tab.close-others"sv || type == "tab.close-right"sv) {
        bool right_only = type == "tab.close-right"sv;
        QTimer::singleShot(0, &m_window, [self = QPointer(this), window = QPointer(&m_window), target = QPointer(tab), right_only] {
            if (!self || !window || !target) return;
            self->normalize_tree_order();
            auto target_index = window->tab_index(target);
            if (target_index < 0) return;
            auto* split = self->split_for(target);
            Tab* split_partner = (right_only && split && split->first == target) ? split->second.data() : nullptr;
            // Select the survivor first, avoiding lazy loads of tabs about to close.
            auto* current = window->current_tab();
            if (current && current != target && current != split_partner && current->property("derpbirdWorkspace") == target->property("derpbirdWorkspace") && !current->is_pinned()
                && (!right_only || window->tab_index(current) > target_index))
                window->activate_tab(target_index);
            for (int i = window->tab_count() - 1; window && target && i >= 0; --i) {
                if (right_only && i <= window->tab_index(target)) break;
                auto* candidate = window->tab_at(i);
                if (candidate != target && candidate != split_partner && !candidate->is_pinned() && candidate->property("derpbirdWorkspace") == target->property("derpbirdWorkspace"))
                    window->request_to_close_tab(i);
            }
        });
        return {};
    }
    if (type == "tab.pin"sv) {
        auto pinned = data.get_bool("value"sv);
        if (!pinned.has_value())
            return Error::from_string_literal("Invalid pin state");
        if (*pinned) remove_split(tab);
        *pinned ? m_window.pin_tab(*tab) : m_window.unpin_tab(*tab);
        return {};
    }
    if (type == "tab.move"sv) {
        auto position = data.get_integer<int>("index"sv);
        auto workspace_tabs = workspace_tabs_ordered(tab_workspace(*tab));
        if (!position.has_value() || *position < 0 || *position >= workspace_tabs.size())
            return Error::from_string_literal("Invalid tab position");
        auto* target = workspace_tabs[*position];
        if (!target || target == tab) return {};
        if (auto* split = split_for(tab); split && (split->first == target || split->second == target))
            return {};
        auto from = workspace_tabs.indexOf(tab);
        forget_return_opener(tab);
        return move_tree_tab(*tab, *target, from < *position ? "after"sv : "before"sv);
    }
    tab->ensure_loaded();
    if (type == "tab.navigate"sv || type == "tab.navigate-input"sv) {
        auto url = data.get_string("url"sv);
        if (!url.has_value())
            return Error::from_string_literal("Missing URL");
        auto parsed = type == "tab.navigate-input"sv ? WebView::sanitize_url(*url, Application::settings().search_engine_settings().engine) : URL::Parser::basic_parse(*url);
        if (!parsed.has_value() || !is_public_navigation_url(*parsed))
            return Error::from_string_literal("Unsupported navigation URL");
        if (type == "tab.navigate-input"sv)
            record_address_engagement(*m_autocomplete, data, *url, *parsed);
        tab->view().set_next_history_visit_transition(WebView::HistoryVisitTransition::Omnibox);
        tab->navigate(*parsed);
    } else if (type == "tab.back"sv)
        tab->view().traverse_the_history_by_delta(-1);
    else if (type == "tab.forward"sv)
        tab->view().traverse_the_history_by_delta(1);
    else if (type == "tab.reload"sv)
        tab->view().reload();
    else if (type == "tab.stop"sv)
        tab->view().stop_loading();
    else if (type == "tab.find"sv)
        show_find_in_page(*tab);
    else if (type == "tab.find-query"sv) {
        auto query = data.get_string("query"sv);
        if (!query.has_value() || query->bytes().size() > 16384)
            return Error::from_string_literal("Invalid find query");
        auto case_sensitive = data.get_bool("caseSensitive"sv).value_or(false);
        find_in_page_query(*tab, qstring_from_ak_string(*query), case_sensitive);
    } else if (type == "tab.find-next"sv)
        find_next(*tab);
    else if (type == "tab.find-previous"sv)
        find_previous(*tab);
    else if (type == "tab.find-end"sv)
        close_find_in_page(*tab);
    else if (type == "tab.bookmark"sv)
        tab->show_bookmark_popover();
    else if (type == "tab.site-settings"sv)
        tab->show_site_settings_popover();
    else if (type == "tab.zoom-in"sv)
        tab->view().zoom_in();
    else if (type == "tab.zoom-out"sv)
        tab->view().zoom_out();
    else if (type == "tab.zoom-reset"sv)
        tab->view().reset_zoom();
    else if (type == "tab.mute"sv) {
        auto muted = data.get_bool("value"sv);
        if (!muted.has_value())
            return Error::from_string_literal("Invalid mute state");
        if (*muted != (tab->view().page_mute_state() == Web::HTML::MuteState::Muted))
            tab->view().toggle_page_mute_state();
    } else
        return Error::from_string_literal("Unknown command");
    return {};
}

void DerpBirdChrome::update_display_metadata(double device_pixel_ratio, Optional<u64> display_id, double refresh_rate)
{
    m_shell->set_device_pixel_ratio(device_pixel_ratio);
    m_shell->set_display_metadata(display_id, refresh_rate, {});
}

void DerpBirdChrome::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (!m_shell)
        return;
    m_shell->set_device_pixel_ratio(devicePixelRatioF());
    m_shell->setGeometry(rect());
    place_content();
}

void DerpBirdChrome::keyPressEvent(QKeyEvent* event)
{
    auto const mods = event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier);
    auto const key = event->key();
#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
    auto const scan = event->nativeScanCode();
    bool const physical_f = scan == 41;
    bool const physical_g = scan == 42;
#else
    bool const physical_f = false;
    bool const physical_g = false;
#endif
    bool const is_find = event->matches(QKeySequence::StandardKey::Find)
        || (mods == Qt::ControlModifier && (key == Qt::Key_F || physical_f));
    bool const is_find_previous = event->matches(QKeySequence::StandardKey::FindPrevious)
        || (mods == Qt::ShiftModifier && key == Qt::Key_F3)
        || (mods == (Qt::ControlModifier | Qt::ShiftModifier) && (key == Qt::Key_G || physical_g));
    bool const is_find_next = event->matches(QKeySequence::StandardKey::FindNext)
        || (mods == Qt::NoModifier && key == Qt::Key_F3)
        || (mods == Qt::ControlModifier && (key == Qt::Key_G || physical_g));
    if (auto* active = m_window.current_tab()) {
        if (is_find && !event->isAutoRepeat()) {
            show_find_in_page(*active);
            event->accept();
            return;
        }
        if (is_find_previous) {
            find_previous(*active);
            event->accept();
            return;
        }
        if (is_find_next) {
            find_next(*active);
            event->accept();
            return;
        }
        if (mods == Qt::NoModifier && key == Qt::Key_Escape) {
            if (auto it = m_find_states.find(active); it != m_find_states.end() && it->open) {
                close_find_in_page(*active);
                event->accept();
                return;
            }
        }
    }
    QWidget::keyPressEvent(event);
}

DerpBirdChrome::Split* DerpBirdChrome::split_for(Tab* tab)
{
    if (!tab) return nullptr;
    for (auto& split : m_splits) if (split.first && split.second && (split.first == tab || split.second == tab)) return &split;
    return nullptr;
}

void DerpBirdChrome::save_split(Split const& split)
{
    if (m_window.is_private() == WebView::IsPrivate::Yes || !split.first || !split.second || !split.first->session_tab_id().has_value() || !split.second->session_tab_id().has_value()) return;
    auto key = QString("splits/%1").arg(*split.first->session_tab_id());
    m_shell_preferences->setValue(key, QStringList { QString::number(*split.second->session_tab_id()), split.vertical ? "vertical" : "horizontal", QString::number(split.ratio) });
}

void DerpBirdChrome::remove_split(Tab* tab)
{
    for (int i = m_splits.size() - 1; i >= 0; --i) {
        auto const& split = m_splits[i];
        if (split.first != tab && split.second != tab && split.first && split.second) continue;
        if (split.first && split.first->session_tab_id().has_value() && m_window.is_private() == WebView::IsPrivate::No)
            m_shell_preferences->remove(QString("splits/%1").arg(*split.first->session_tab_id()));
        m_splits.removeAt(i);
        m_tree_restore_timer.start(0);
    }
}

void DerpBirdChrome::restore_splits()
{
    if (m_window.is_private() == WebView::IsPrivate::Yes) return;
    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* first = m_window.tab_at(i);
        if (!first->session_tab_id().has_value() || first->is_pinned() || split_for(first)) continue;
        auto saved = m_shell_preferences->value(QString("splits/%1").arg(*first->session_tab_id())).toStringList();
        if (saved.size() != 3 || (saved[1] != "vertical" && saved[1] != "horizontal")) continue;
        bool ok = false; auto ratio = saved[2].toDouble(&ok);
        if (!ok || !std::isfinite(ratio) || ratio < .2 || ratio > .8) continue;
        for (int j = 0; j < m_window.tab_count(); ++j) {
            auto* second = m_window.tab_at(j);
            if (second != first && second->session_tab_id().has_value() && QString::number(*second->session_tab_id()) == saved[0] && !second->is_pinned() && !split_for(second)) {
                m_splits.append({ first, second, saved[1] == "vertical", ratio }); place_content(); break;
            }
        }
    }
}

static bool is_shell_new_tab_page(Tab const* tab)
{
    if (!tab) return false;
    auto url = tab->is_loaded() ? tab->view().displayed_url() : tab->url();
    return url == WebView::Settings::default_new_tab_page_url()
        || (tab->is_loaded() && tab->url_is_hidden() && (url.scheme().is_empty() || url == URL::about_blank()));
}

void DerpBirdChrome::schedule_prewarm()
{
    if (m_prewarm_timer)
        m_prewarm_timer->start();
    if (m_preload_timer)
        m_preload_timer->start();
}

void DerpBirdChrome::prewarm_tab(Tab* tab, bool force)
{
    if (!tab || !m_content || !tab->is_loaded()) return;
    auto* active = m_window.current_tab();
    if (tab == active) return;
    if (auto* split = split_for(active); split && (tab == split->first || tab == split->second)) return;
    if (is_shell_new_tab_page(tab)) return;
    auto placement = m_surface_state.placement(rect());
    if (!placement.visible() || placement.viewport.isEmpty()) return;
    QRect target_rect(QPoint(), placement.viewport.size());
    if (tab->geometry() != target_rect || !tab->has_had_real_size()) {
        tab->setGeometry(target_rect);
        tab->did_get_real_size();
        tab->view().push_viewport_size();
    }
    if (!force) {
        auto dpr = tab->view().device_pixel_ratio();
        int expected_w = qRound(target_rect.width() * dpr);
        int expected_h = qRound(target_rect.height() * dpr);
        auto frame_size = tab->view().rendered_frame_size();
        bool size_matches = frame_size.has_value()
            && std::abs(frame_size->width() - expected_w) <= 2
            && std::abs(frame_size->height() - expected_h) <= 2;
        if (tab->view().has_ready_frame_for_presentation() && size_matches)
            return;
    }
    tab->view().prewarm_frame();
}

void DerpBirdChrome::prewarm_next_tabs()
{
    if (m_restore_pending) return;
    auto* active = m_window.current_tab();
    if (!active || split_for(active)) return;
    if (auto* next = peek_successor_for_close(*active))
        prewarm_tab(next);
}

void DerpBirdChrome::preload_next_tab()
{
    if (m_restore_pending || !m_content || !m_window.isVisible() || m_window.isMinimized())
        return;
    auto* active = m_window.current_tab();
    if (!active || split_for(active))
        return;
    auto* next = peek_successor_for_close(*active);
    if (!next || next == active || next->is_loaded())
        return;
    if (next == m_skip_preload_tab && active == m_skip_preload_active)
        return;
    if (is_shell_new_tab_page(next))
        return;
    auto placement = m_surface_state.placement(rect());
    if (placement.visible() && !placement.viewport.isEmpty()) {
        next->setGeometry(QRect(QPoint(), placement.viewport.size()));
        next->did_get_real_size();
    }
    next->ensure_loaded();
}

bool DerpBirdChrome::hold_closing_tab_for_transition(Tab& closing, Tab* successor)
{
    if (!m_content || !successor || &closing == successor)
        return false;
    if (!closing.is_loaded() || !closing.isVisible() || !closing.view().has_ready_frame_for_presentation())
        return false;
    if (split_for(&closing) || split_for(successor) || is_shell_new_tab_page(successor))
        return false;
    if (m_transition_hold_tab)
        finish_tab_transition(false);
    if (closing.view().page_mute_state() != Web::HTML::MuteState::Muted)
        closing.view().toggle_page_mute_state();
    closing.view().set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
    closing.setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_transition_hold_tab = &closing;
    m_transition_target_tab = successor;
    m_transition_hold_is_closing = true;
    if (m_transition_hold_timer)
        m_transition_hold_timer->start();
    return true;
}

void DerpBirdChrome::maybe_finish_tab_transition()
{
    if (!m_transition_hold_tab)
        return;
    if (!m_transition_target_tab || m_transition_target_tab != m_window.current_tab()) {
        finish_tab_transition(true);
        return;
    }
    if (m_transition_target_tab->is_loaded() && m_transition_target_tab->view().has_ready_frame_for_presentation())
        finish_tab_transition(true);
}

void DerpBirdChrome::finish_tab_transition(bool defer_delete)
{
    if (m_transition_hold_timer)
        m_transition_hold_timer->stop();
    auto held = m_transition_hold_tab;
    bool closing = m_transition_hold_is_closing;
    m_transition_hold_tab = nullptr;
    m_transition_target_tab = nullptr;
    m_transition_hold_is_closing = false;
    if (held) {
        held->setAttribute(Qt::WA_TransparentForMouseEvents, false);
        if (closing) {
            held->hide();
            if (defer_delete) {
                QTimer::singleShot(32, held, [held] {
                    if (held) held->deleteLater();
                });
            } else {
                held->deleteLater();
            }
        }
    }
    if (!m_placing_content)
        place_content();
}

void DerpBirdChrome::apply_pending_surface_state()
{
    m_surface_state_timer.stop();
    // Apply the input region with the frame that shows the corresponding controls.
    bool changed = false;
    if (m_pending_surface_state.has_value()) {
        auto before = m_surface_state.placement(rect());
        auto after = m_pending_surface_state->placement(rect());
        changed = before.viewport != after.viewport || before.visible_region != after.visible_region
            || m_surface_state.captures_input() != m_pending_surface_state->captures_input();
        m_surface_state = m_pending_surface_state.release_value();
    }
    if (changed || (m_content && m_content->isHidden() && m_surface_state.placement(rect()).visible()
            && (split_for(m_window.current_tab()) || !is_shell_new_tab_page(m_window.current_tab()))))
        place_content();
}

void DerpBirdChrome::place_content()
{
    if (!m_content || m_placing_content) return;
    QScopedValueRollback placing(m_placing_content, true);
    auto placement = m_surface_state.placement(rect());
    auto* active = m_window.current_tab();
    auto* split = split_for(active);
    // The shell paints the empty new tab. The native web canvas can already
    // be white before the shell receives its first snapshot for this tab.
    bool shell_new_tab = !split && is_shell_new_tab_page(active);
    if (!placement.visible() || shell_new_tab) {
        if (m_transition_hold_tab)
            finish_tab_transition(false);
        m_last_visible_tab = nullptr;
        m_shell->set_compositing_above(nullptr);
        m_content->hide();
        if (shell_new_tab && active != m_placed_active) {
            m_placed_active = active;
            schedule_prewarm();
        }
        return;
    }
    if (m_content->geometry() != placement.viewport) m_content->setGeometry(placement.viewport);
    m_content->setAttribute(Qt::WA_TransparentForMouseEvents, m_surface_state.captures_input());
    if (m_content->mask() != placement.visible_region) m_content->setMask(placement.visible_region);
    QPointer<Tab> first = split ? split->first.data() : active;
    QPointer<Tab> second = split ? split->second : nullptr;
    QRect first_rect(QPoint(), placement.viewport.size()), second_rect;
    if (split) {
        if (m_transition_hold_tab)
            finish_tab_transition(false);
        int available = std::max(0, (split->vertical ? first_rect.height() : first_rect.width()) - 6);
        int size = static_cast<int>(std::floor(available * split->ratio));
        second_rect = first_rect;
        if (split->vertical) { first_rect.setHeight(size); second_rect.setTop(size + 6); }
        else { first_rect.setWidth(size); second_rect.setLeft(size + 6); }
    }
    // These pages have explicit geometry, even before the window is shown.
    // Otherwise TabWidget's startup sizing copies the active half's size into
    // the other restored half while its first child layout is still pending.
    if (first) first->did_get_real_size();
    if (second) second->did_get_real_size();
    if (first) first->ensure_loaded();
    if (second) second->ensure_loaded();

    // If switching between open tabs and the target tab has no ready frame yet,
    // keep the previous tab's frame on top briefly instead of flashing empty background.
    if (!split && !m_transition_hold_tab && first && m_last_visible_tab && m_last_visible_tab != first
        && m_window.tab_index(m_last_visible_tab) >= 0
        && m_last_visible_tab->is_loaded() && m_last_visible_tab->view().has_ready_frame_for_presentation()
        && (!first->is_loaded() || !first->view().has_ready_frame_for_presentation())) {
        m_last_visible_tab->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        m_transition_hold_tab = m_last_visible_tab;
        m_transition_target_tab = first;
        m_transition_hold_is_closing = false;
        if (m_transition_hold_timer)
            m_transition_hold_timer->start();
    }

    // Check whether an active transition hold can finish immediately (target is already ready or changed).
    bool hold_active = false;
    if (m_transition_hold_tab) {
        bool target_matches = !split && first && first == m_transition_target_tab;
        bool target_ready = target_matches && first->is_loaded() && first->view().has_ready_frame_for_presentation();
        if (!target_matches) {
            finish_tab_transition(true);
        } else if (!target_ready) {
            hold_active = true;
        }
    }

    // Show and present visible tabs first so their Wayland subsurfaces commit before hiding old tabs.
    auto show_tab = [&](Tab* tab, QRect const& geometry) {
        if (!tab) return;
        if (tab->is_loaded()) tab->view().set_system_visibility_state(Web::HTML::VisibilityState::Visible);
        if (tab->geometry() != geometry) tab->setGeometry(geometry);
        tab->show();
    };
    auto docked_devtools_view = [&](Tab* tab) -> WebContentView* {
        if (!tab) return nullptr;
        auto tools = m_devtools.value(tab);
        return (tools && tools->is_docked()) ? tools->ui_view() : nullptr;
    };
    WebContentView* top_view = nullptr;
    auto stack_view = [&](WebContentView* view) {
        if (!view) return;
        view->set_compositing_above(top_view);
        top_view = view;
    };
    show_tab(first, first_rect);
    show_tab(second, second_rect);
    if (first && first->is_loaded()) stack_view(&first->view());
    stack_view(docked_devtools_view(first));
    if (second && second->is_loaded()) stack_view(&second->view());
    stack_view(docked_devtools_view(second));

    if (hold_active && m_transition_hold_tab) {
        if (m_transition_hold_tab->geometry() != first_rect)
            m_transition_hold_tab->setGeometry(first_rect);
        m_transition_hold_tab->show();
        m_transition_hold_tab->raise();
        if (m_transition_hold_tab->is_loaded()) {
            m_transition_hold_tab->view().set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
            stack_view(&m_transition_hold_tab->view());
        }
    } else if (m_transition_hold_tab) {
        // Target tab is already shown and presented; release the held tab cleanly in the same parent commit.
        finish_tab_transition(true);
    }

    for (int i = 0; i < m_window.tab_count(); ++i) {
        auto* tab = m_window.tab_at(i);
        if (!tab || tab == first || tab == second || (hold_active && tab == m_transition_hold_tab)) continue;
        if (tab->is_loaded()) tab->view().set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
        tab->hide();
    }

    m_shell->set_compositing_above(top_view);
    bool changed = m_content->isHidden() || active != m_placed_active || first != m_placed_first
        || second != m_placed_second || m_surface_state.captures_input() != m_placed_capture;
    m_content->show();
    if (changed) {
        m_placed_active = active;
        m_placed_first = first;
        m_placed_second = second;
        m_placed_capture = m_surface_state.captures_input();
        if (m_placed_capture) m_shell->raise();
        else m_content->raise();
        schedule_prewarm();
    }
    m_last_visible_tab = !split ? first : nullptr;
}

} // namespace Ladybird

namespace Ladybird {
QString DerpBirdChrome::workspace_key() const
{
    return QString("workspaces/%1").arg(m_window.session_window_id().value_or(0));
}
void DerpBirdChrome::load_workspaces()
{
    m_workspaces.append({ "default", "Default", "research", "sage", {} });
    if (!m_window.session_window_id().has_value() || m_window.is_private() == WebView::IsPrivate::Yes) return;
    auto rows = QJsonDocument::fromJson(m_shell_preferences->value(workspace_key()).toByteArray()).array();
    for (auto row : rows) {
        auto w = row.toObject();
        auto id = w["id"].toString(), name = w["name"].toString(), icon = w["icon"].toString(), color = w["color"].toString();
        if (id.isEmpty() || id.size() > 128 || name.trimmed().isEmpty() || name.size() > 32 || m_workspaces.size() >= 64
            || !QStringList { "research", "home", "code", "leaf" }.contains(icon) || !QStringList { "sage", "peach", "lilac", "blue" }.contains(color)) continue;
        auto found = std::find_if(m_workspaces.begin(), m_workspaces.end(), [&](auto const& item) { return item.id == id; });
        if (found != m_workspaces.end()) *found = { id, name, icon, color, {} };
        else m_workspaces.append({ id, name, icon, color, {} });
    }
}
void DerpBirdChrome::save_workspaces()
{
    if (!m_window.session_window_id().has_value() || m_window.is_private() == WebView::IsPrivate::Yes) return;
    QJsonArray rows;
    for (auto const& w : m_workspaces) rows.append(QJsonObject { { "id", w.id }, { "name", w.name }, { "icon", w.icon }, { "color", w.color } });
    m_shell_preferences->setValue(workspace_key(), QJsonDocument(rows).toJson(QJsonDocument::Compact));
    m_preferences_timer.start(500);
}
QString DerpBirdChrome::tab_workspace(Tab const& tab) const
{
    return tab.property("derpbirdWorkspace").toString();
}
void DerpBirdChrome::assign_workspace(Tab& tab, QString const& id)
{
    tab.setProperty("derpbirdWorkspace", id);
    if (m_window.is_private() == WebView::IsPrivate::No && tab.session_tab_id().has_value()) {
        m_shell_preferences->setValue(QString("workspaceTabs/%1").arg(*tab.session_tab_id()), id);
        m_preferences_timer.start(500);
    }
}
void DerpBirdChrome::workspace_tab_changed(bool from_tab_open)
{
    auto* tab = m_window.current_tab();
    if (!tab) return;
    // The first restored tab becomes current before observe_tab loads its saved workspace.
    if (tab_workspace(*tab).isEmpty()) return;
    bool is_close_successor = (m_pending_close_successor == tab);
    m_pending_close_successor = nullptr;
    if (!from_tab_open && !m_internal_tab_switch && !is_close_successor) {
        // Chrome/Firefox rule: manually switching tabs ends opener-return chains
        // and resets the active child-opening batch.
        m_return_openers.clear();
        m_child_batch_owner = nullptr;
        m_child_batch.clear();
    } else if ((m_internal_tab_switch || is_close_successor) && m_child_batch_owner != tab) {
        m_child_batch_owner = nullptr;
        m_child_batch.clear();
    }
    if (tab_workspace(*tab) != m_workspace) {
        auto previous = std::find_if(m_workspaces.begin(), m_workspaces.end(), [&](auto const& w) { return w.id == m_workspace; });
        if (previous != m_workspaces.end() && previous->last_tab && m_window.tab_index(previous->last_tab) < 0) {
            previous->last_tab = nullptr;
            for (int i = 0; i < m_window.tab_count(); ++i) {
                if (tab_workspace(*m_window.tab_at(i)) == m_workspace) { m_window.activate_tab(i); return; }
            }
            m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::at_index(end_of_workspace_index(m_workspace)));
            return;
        }
    }
    m_workspace = tab_workspace(*tab);
    for (auto& w : m_workspaces) if (w.id == m_workspace) w.last_tab = tab;
    m_address_suggestions = JsonValue {};
    ++m_suggestion_query;
}
ErrorOr<void> DerpBirdChrome::workspace_command(JsonObject const& data, StringView type)
{
    if (type.is_one_of("workspace.switch"sv, "workspace.move-tab"sv)) {
        auto id = data.get_string("id"sv);
        if (!id.has_value()) return Error::from_string_literal("Missing workspace");
        auto found = std::find_if(m_workspaces.begin(), m_workspaces.end(), [&](auto const& w) { return ak_string_from_qstring(w.id) == *id; });
        if (found == m_workspaces.end()) return Error::from_string_literal("Unknown workspace");
        if (found->id == m_workspace) return {};
        if (type == "workspace.move-tab"sv) {
            auto source_id = data.get_string("tabId"sv);
            Tab* source = nullptr;
            Tab* replacement = nullptr;
            for (int i = 0; i < m_window.tab_count(); ++i) {
                auto* tab = m_window.tab_at(i);
                if (tab_workspace(*tab) != m_workspace) continue;
                if (source_id == tab_id(*tab)) source = tab;
                else if (!replacement) replacement = tab;
            }
            if (!source) return Error::from_string_literal("Unknown workspace tab");
            TRY(detach_tree_tab(*source));
            if (source == m_window.current_tab()) {
                if (replacement) m_window.activate_tab(m_window.tab_index(replacement));
                else m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::end());
            }
            assign_workspace(*source, found->id);
            if (!found->last_tab) found->last_tab = source;
            queue_snapshot();
            return {};
        }
        m_workspace = found->id;
        auto* target = found->last_tab.data();
        if (!target) for (int i = 0; i < m_window.tab_count(); ++i) if (tab_workspace(*m_window.tab_at(i)) == m_workspace) { target = m_window.tab_at(i); break; }
        if (target) m_window.activate_tab(m_window.tab_index(target));
        else m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::end());
        queue_snapshot();
        return {};
    }
    if (type != "workspace.create"sv && type != "workspace.update"sv) return Error::from_string_literal("Unknown workspace command");
    auto name = data.get_string("name"sv), icon = data.get_string("icon"sv), color = data.get_string("color"sv);
    if (!name.has_value() || !icon.has_value() || !color.has_value() || !icon->is_one_of("research"sv, "home"sv, "code"sv, "leaf"sv) || !color->is_one_of("sage"sv, "peach"sv, "lilac"sv, "blue"sv))
        return Error::from_string_literal("Invalid workspace");
    auto title = qstring_from_ak_string(*name).trimmed();
    if (title.isEmpty() || title.size() > 32) return Error::from_string_literal("Invalid workspace name");
    if (type == "workspace.create"sv) {
        if (m_workspaces.size() >= 64) return Error::from_string_literal("Workspace limit reached");
        m_workspace = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_workspaces.append({ m_workspace, title, qstring_from_ak_string(*icon), qstring_from_ak_string(*color), {} });
        save_workspaces();
        m_window.new_tab_from_url(Application::settings().new_tab_page_url(), Web::HTML::ActivateTab::Yes, BrowserWindow::TabLocation::end());
    } else {
        auto id = data.get_string("id"sv);
        auto found = std::find_if(m_workspaces.begin(), m_workspaces.end(), [&](auto const& w) { return id.has_value() && ak_string_from_qstring(w.id) == *id; });
        if (found == m_workspaces.end()) return Error::from_string_literal("Unknown workspace");
        found->name = title; found->icon = qstring_from_ak_string(*icon); found->color = qstring_from_ak_string(*color);
        save_workspaces();
    }
    if (m_window.is_private() == WebView::IsPrivate::No && m_shell_preferences->status() != QSettings::NoError) return Error::from_string_literal("Cannot save workspaces");
    queue_snapshot();
    return {};
}
}
