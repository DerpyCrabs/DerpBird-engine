#pragma once
#include <memory>

#include <AK/JsonValue.h>
#include <AK/WeakPtr.h>
#include <LibWebView/ViewImplementation.h>
#include <QAction>
#include <UI/Qt/RemoteDownloads.h>
#include <LibWebView/Settings.h>
#include <LibWebView/Autocomplete.h>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <QFileSystemWatcher>
#include <QPointer>
#include <QRect>
#include <QSettings>
#include <QVector>
#include <QWidget>
#include <UI/Qt/ContentSurfaceState.h>
#include <UI/Qt/DerpBirdSecretClipboard.h>
#include <UI/Qt/DerpBirdDialog.h>
#include <UI/Qt/DerpBirdCredentialProposal.h>

namespace Ladybird {

class DerpBirdImport;
class DerpBirdActivityOverlay;
class DerpBirdDevTools;
class BrowserWindow;
class DerpBirdCredentialFill;
class DerpBirdScriptInstall;
class DerpBirdSourceDownload;
class Tab;
class WebContentView;

class DerpBirdFilePicker;
class DerpBirdChrome final : public QWidget
    , public WebView::SettingsObserver
    , private RemoteDownloadsObserver {
public:
    bool wants_client_frame() const;
    void apply_client_frame();
    explicit DerpBirdChrome(BrowserWindow&);
    ~DerpBirdChrome() override;
    void observe_tab(Tab&, bool restore_workspace = true);
    void unobserve_tab(Tab&);
    void queue_snapshot();
    void offer_credentials(Tab&, String origin, String username, String password);
    DerpBirdDialog& window_dialog() { return m_window_dialog; }
    void focus_address();
    void show_downloads();
    void show_find_in_page(Tab&);
    void find_next(Tab&);
    void find_previous(Tab&);
    void close_find_in_page(Tab&);

    void cycle_workspace_tab(int direction);
    void activate_workspace_tab_shortcut(int slot);
    ErrorOr<void> inspect_tab(Tab&, Optional<Web::UniqueNodeID> = {});
    void update_display_metadata(double device_pixel_ratio, Optional<u64> display_id, double refresh_rate);
    void remember_closed_tab(Tab&);
    void restore_closed_tab(Tab&, qlonglong);
    void did_replace_tab(Tab& old_tab, Tab& new_tab);
    int new_tab_index() const;
    int end_of_workspace_index(QString const& workspace = {}) const;
    Tab* successor_for_close(Tab&);
    Tab* peek_successor_for_close(Tab&);
    bool hold_closing_tab_for_transition(Tab& closing, Tab* successor);
    Tab* create_workspace_replacement_tab(Tab& closing);
    void activate_close_successor(Tab& successor);
    Tab* tree_parent(Tab&) const;
    void record_return_opener(Tab& tab, Tab* opener, bool activated_on_open);
    void place_duplicated_tab(Tab& duplicate, Tab& source, bool activated_on_open);
    void group_tab_from_view(Tab& child, Optional<u64> source_view_id, bool activated_on_open = false);
    ErrorOr<void> detach_tree_tab(Tab&);
    ErrorOr<void> place_new_child(Tab&, Tab& opener);
    ErrorOr<void> move_tree_tab(Tab&, Tab& target, StringView placement);
    bool reordering_tree() const { return m_reordering_tree; }


private:
    void download_added(RemoteDownloads::Download const& d) override { download_updated(d); }
    void download_updated(RemoteDownloads::Download const&) override;
    void download_removed(u64, WebView::IsPrivate) override;
    DerpBirdFilePicker* m_file_picker { nullptr };
    DerpBirdDialog m_window_dialog;
    String m_focused_dialog;
    QPointer<QWidget> m_dialog_previous_focus;
    QString m_automation_window_id;
    QHash<QString, QPointer<DerpBirdActivityOverlay>> m_activity_overlays;
    struct Workspace { QString id; QString name; QString icon; QString color; QPointer<Tab> last_tab; };
    QVector<Workspace> m_workspaces;
    QString m_workspace { "default" };
    QString workspace_key() const;
    void load_workspaces();
    void save_workspaces();
    void assign_workspace(Tab&, QString const&);
    QString tab_workspace(Tab const&) const;
    void workspace_tab_changed(bool from_tab_open = false);
    QVector<Tab*> workspace_tabs_ordered(QString const& workspace);
    bool has_tree_children(Tab const&) const;
    ErrorOr<void> place_as_first_child(Tab& child, Tab& parent);
    ErrorOr<void> workspace_command(JsonObject const&, StringView);
    QPointer<DerpBirdImport> m_import;
    bool m_password_import { false };
    ErrorOr<void> set_tree_parent(Tab&, Tab*);
    void normalize_tree_order();
    bool m_reordering_tree { false };
    bool m_internal_tab_switch { false };
    mutable QPointer<Tab> m_pending_new_tab_opener;
    QPointer<Tab> m_pending_close_successor;
    struct OpenerLink {
        QPointer<Tab> opener;
        bool activated_on_open { false };
    };
    QHash<Tab*, OpenerLink> m_return_openers;
    QPointer<Tab> m_child_batch_owner;
    QVector<QPointer<Tab>> m_child_batch;
    void forget_return_opener(Tab*);
    struct ClosedPlacement {
        qlonglong id { 0 };
        qlonglong parent { 0 };
        QPointer<Tab> prev_sibling;
        QString workspace;
        QVector<QPointer<Tab>> children;
    };
    QVector<ClosedPlacement> m_closed_placements;
    QHash<qlonglong, QPointer<Tab>> m_tree_tabs;
    void tab_settings_changed() override;
    void config_variable_changed(WebView::ConfigVariableID) override;
    void resizeEvent(QResizeEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    bool eventFilter(QObject*, QEvent*) override;
    std::unique_ptr<QSettings> m_shell_preferences;
    std::unique_ptr<WebView::Autocomplete> m_autocomplete;
    JsonValue m_address_suggestions;
    u64 m_suggestion_query { 0 };
    bool m_always_close { true };
    bool m_wrap_tabs { false };
    QTimer m_preferences_timer;
    QTimer m_download_timer;
    QTimer m_tree_restore_timer;
    bool m_restore_pending { false };
    QHash<u64, WebView::FileDownloader::DownloadStatus> m_download_status;
    String m_filter_source;
    String m_dynamic_rules;
    Optional<String> m_proxy_url;
    String m_proxy_profile;
    String m_delta_document;
    String m_image_document;
    QSet<qint64> m_sent_icons;
    QSet<u64> m_sent_thumbnails;
    QPointer<Tab> m_placed_active;
    QPointer<Tab> m_placed_first;
    QPointer<Tab> m_placed_second;
    bool m_placed_capture { false };
    QHash<Tab*, QPair<qint64, String>> m_favicon_cache;
    JsonValue m_credential_autofill;
    u64 m_autofill_generation { 0 };
    bool m_autofill_active { false };
    QPointer<Tab> m_autofill_tab;
    QPointer<WebContentView> m_autofill_view;
    String m_autofill_document_id;
    String m_autofill_origin;
    QRect m_autofill_anchor;
    bool is_autofill_valid(u64 generation) const;
    void clear_autofill();
    JsonValue m_filter_proposal;
    QPointer<Tab> m_filter_tab;
    JsonObject settings_snapshot(bool use_window_overrides = false) const;
    JsonValue snapshot(bool delta = false);
    ErrorOr<JsonValue> request(JsonValue const&);
    ErrorOr<void> command(JsonValue const&);
    void place_content();
    void apply_pending_surface_state();
    void schedule_prewarm();
    void prewarm_next_tabs();
    void preload_next_tab();
    void prewarm_tab(Tab* tab, bool force = false);
    void maybe_finish_tab_transition();
    void finish_tab_transition(bool defer_delete = false);
    QPointer<Tab> m_last_visible_tab;
    QPointer<Tab> m_transition_hold_tab;
    QPointer<Tab> m_transition_target_tab;
    QPointer<Tab> m_skip_preload_tab;
    QPointer<Tab> m_skip_preload_active;
    bool m_transition_hold_is_closing { false };
    QTimer* m_transition_hold_timer { nullptr };
    QTimer* m_prewarm_timer { nullptr };
    QTimer* m_preload_timer { nullptr };
    struct Split { QPointer<Tab> first; QPointer<Tab> second; bool vertical { false }; double ratio { .5 }; };
    QVector<Split> m_splits;
    Split* split_for(Tab*);
    void remove_split(Tab*);
    void save_split(Split const&);
    void restore_splits();
    bool m_placing_content { false };
    void release_observation(Tab*);
    struct EffectiveLayout {
        String preset;
        String side;
        String address;
        bool auto_hide { false };
        int sidebar_width { 196 };
        bool has_overrides { false };
    };
    EffectiveLayout effective_layout() const;
    Optional<JsonObject> raw_window_layout_overrides() const;
    ErrorOr<void> save_window_layout_overrides(Optional<JsonObject>);
    JsonObject window_info_snapshot() const;
    ErrorOr<void> transfer_tab_to_window(Tab& tab, BrowserWindow* target);
    void start_external_tab_drag(Tab& tab);
    void notify_external_tab_drag(Tab*, QPoint position = {}, bool dropped = false);
    bool handle_tab_drag(QDropEvent&, QWidget& receiver);
    void dragEnterEvent(QDragEnterEvent*) override;
    void dragMoveEvent(QDragMoveEvent*) override;
    void dragLeaveEvent(QDragLeaveEvent*) override;
    void dropEvent(QDropEvent*) override;
    Optional<JsonObject> m_private_layout_overrides;
    QSet<bool> m_source_scans;
    QHash<bool, QStringList> m_source_watch_paths;
    QFileSystemWatcher* m_source_watcher { nullptr };
    bool m_blocking_log_visible { false };
    QPointer<WebContentView> m_request_log_view;
    QHash<Tab*, QPointer<DerpBirdDevTools>> m_devtools;
    BrowserWindow& m_window;
    WebContentView* m_shell { nullptr };
    QWidget* m_content { nullptr };
    ContentSurfaceState m_surface_state;
    Optional<ContentSurfaceState> m_pending_surface_state;
    QTimer m_surface_state_timer;
    DerpBirdSecretClipboard m_secret_clipboard;
    DerpBirdCredentialProposal m_credential_proposal;
    String m_submitted_credential_token;
    QPointer<DerpBirdCredentialFill> m_credential_fill;
    QPointer<DerpBirdScriptInstall> m_script_install;
    QPointer<DerpBirdSourceDownload> m_source_download;
    String m_source_download_token;
    struct Observation {
        QObject* scope { nullptr };
        QPointer<WebContentView> view {};
        Optional<u64> navigation_listener {};
    };
    QHash<Tab*, Observation> m_observed_tabs;
    u64 m_revision { 0 };
    bool m_focus_address_pending { false };
    bool m_focus_find_pending { false };
    struct FindState {
        bool open { false };
        QString query;
        bool case_sensitive { false };
        size_t current_match_index { 0 };
        Optional<size_t> total_match_count {};
        u64 selected_text_request_id { 0 };
    };
    QHash<Tab*, FindState> m_find_states;
    void find_in_page_query(Tab&, QString const&, bool case_sensitive);
    QHash<u64, String> m_download_thumbnails;
    bool m_snapshot_queued { false };
};

} // namespace Ladybird
