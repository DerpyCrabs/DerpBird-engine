#include "RuneAccessibility.h"
#include "RuneAtkTree.h"
#include "RuneGlibBridge.h"
extern "C" {
#include "derpbird_ui.h"
}
#include <AK/ByteString.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/Weakable.h>
#include <LibWebView/AccessibilityTreeManager.h>
#include <atk/atk.h>
#include <atk-bridge.h>
#include <gio/gio.h>
#include <string.h>

namespace Ladybird {
namespace {

// Application and frame nodes own references to their visible children.
// The web documents themselves are managed by RuneAtkTree.
struct RuneContainer {
    AtkObject parent;
    GPtrArray* children;
    bool active;
};
using RuneContainerClass = AtkObjectClass;
G_DEFINE_TYPE(RuneContainer, rune_container, ATK_TYPE_OBJECT)

static void rune_container_init(RuneContainer* self)
{
    self->children = g_ptr_array_new_with_free_func(g_object_unref);
}

static void rune_container_class_init(RuneContainerClass* klass)
{
    G_OBJECT_CLASS(klass)->finalize = [](GObject* object) {
        g_ptr_array_unref(reinterpret_cast<RuneContainer*>(object)->children);
        G_OBJECT_CLASS(rune_container_parent_class)->finalize(object);
    };
    klass->get_n_children = [](AtkObject* object) -> gint {
        return reinterpret_cast<RuneContainer*>(object)->children->len;
    };
    klass->ref_child = [](AtkObject* object, int index) -> AtkObject* {
        auto* children = reinterpret_cast<RuneContainer*>(object)->children;
        if (index < 0 || static_cast<guint>(index) >= children->len)
            return nullptr;
        return ATK_OBJECT(g_object_ref(children->pdata[index]));
    };
    klass->get_index_in_parent = [](AtkObject* object) -> gint {
        auto* parent = reinterpret_cast<RuneContainer*>(atk_object_get_parent(object));
        guint index;
        if (parent && g_ptr_array_find(parent->children, object, &index))
            return index;
        return -1;
    };
    klass->ref_state_set = [](AtkObject* object) {
        auto* states = atk_state_set_new();
        for (auto state : { ATK_STATE_VISIBLE, ATK_STATE_SHOWING, ATK_STATE_ENABLED, ATK_STATE_SENSITIVE })
            atk_state_set_add_state(states, state);
        if (reinterpret_cast<RuneContainer*>(object)->active)
            atk_state_set_add_state(states, ATK_STATE_ACTIVE);
        return states;
    };
}

static AtkObject* application;

static AtkObject* container(AtkRole role, char const* name)
{
    auto* node = ATK_OBJECT(g_object_new(rune_container_get_type(), nullptr));
    atk_object_initialize(node, nullptr);
    atk_object_set_role(node, role);
    atk_object_set_name(node, name);
    return node;
}

static void attach(AtkObject* parent, AtkObject* child)
{
    auto* children = reinterpret_cast<RuneContainer*>(parent)->children;
    g_ptr_array_add(children, g_object_ref(child));
    atk_object_set_parent(child, parent);
    g_signal_emit_by_name(parent, "children-changed::add", children->len - 1, child, nullptr);
}

static void detach(AtkObject* child)
{
    auto* parent = atk_object_get_parent(child);
    if (!parent)
        return;
    auto* children = reinterpret_cast<RuneContainer*>(parent)->children;
    guint index;
    if (g_ptr_array_find(children, child, &index)) {
        g_signal_emit_by_name(parent, "children-changed::remove", index, child, nullptr);
        atk_object_set_parent(child, nullptr);
        g_ptr_array_remove_index(children, index);
    }
}

struct Document {
    AK_ALLOC_WITH_KMALLOC;
    Document(HubServerEndpoint::Proxy& hub, u64 id)
        : tree(manager, [&hub, id](i64 node, String action, WebView::AccessibilityActionValue value) {
            hub.async_view_perform_accessibility_action(id, node, move(action), move(value));
        })
    {
    }
    ~Document() { detach(tree.root()); }
    WebView::AccessibilityTreeManager manager;
    RuneAtkTree tree;
    bool pending { true };
};

// Adapt the Rune semantic snapshot, not the pixels or the page DOM. Preserve
// target identity across layout changes so AT-SPI clients can keep references.
struct Controls {
    explicit Controls(Function<void(u64, bool)> dispatch)
        : tree(manager, [this, dispatch = move(dispatch)](i64 node, String action, WebView::AccessibilityActionValue) {
            auto target = targets.get(node);
            if (target.has_value() && (action == "press"sv || action == "focus"sv))
                dispatch(*target, action == "focus"sv);
        })
    {
    }

    static Utf16FlyString map_role(StringView role)
    {
        if (role == "window"sv || role == "scroll-view"sv)
            return "group"_utf16_fly_string;
        if (role == "text-input"sv || role == "multiline-text-input"sv)
            return "textbox"_utf16_fly_string;
        if (role == "tab-list"sv)
            return "tablist"_utf16_fly_string;
        if (role == "list-item"sv)
            return "listitem"_utf16_fly_string;
        if (role == "check-box"sv)
            return "checkbox"_utf16_fly_string;
        if (role == "combo-box"sv)
            return "combobox"_utf16_fly_string;
        if (role == "list-box"sv)
            return "listbox"_utf16_fly_string;
        return Utf16FlyString::from_utf8(role);
    }

    void append(JsonObject const& item, i64 parent, Vector<WebView::AccessibilityNodeData>& nodes, HashMap<u64, i64>& next)
    {
        auto target = item.get_u64("target"sv).value_or(0);
        auto role = item.get_string("role"sv).value_or(String {});
        WebView::AccessibilityNodeData node;
        if (auto existing = ids.get(target); existing.has_value())
            node.id = *existing;
        else
            node.id = ++last_id;
        next.set(target, node.id);
        node.parent_id = parent;
        node.role = map_role(role);
        node.name = item.get_string("name"sv).value_or(item.get_string("placeholder"sv).value_or(String {}));
        if (auto description = item.get_string("description"sv); description.has_value())
            node.details.ensure().description = *description;
        if (auto rect = item.get_array("bounds"sv); rect.has_value() && rect->size() == 4) {
            auto coordinate = [&](size_t i) { return static_cast<int>(round(rect->at(i).get_double_with_precision_loss().value_or(0))); };
            node.bounds = { coordinate(0), coordinate(1), coordinate(2), coordinate(3) };
        }
        if (role == "check-box"sv)
            node.checked_state = WebView::AccessibilityNodeData::CheckedState::Unchecked;
        if (auto states = item.get_array("states"sv); states.has_value()) {
            for (auto const& state : states->values()) {
                auto const& name = state.as_string();
                if (name == "disabled"sv)
                    node.is_disabled = true;
                else if (name == "focused"sv)
                    node.is_focused = true;
                else if (name == "checked"sv)
                    node.checked_state = WebView::AccessibilityNodeData::CheckedState::Checked;
                else if (name == "secure"sv)
                    node.is_password = true;
                else if (name == "selected"sv)
                    node.is_selected = true;
                else if (name == "expanded"sv)
                    node.expanded_state = WebView::AccessibilityNodeData::ExpandedState::Expanded;
            }
        }
        if (node.role.view() == "textbox"sv) {
            node.is_editable = true;
            node.is_multi_line = role == "multiline-text-input"sv;
            if (!node.is_password)
                node.details.ensure().value = item.get_string("value"sv).value_or(String {});
            if (auto range = item.get_array("selection"sv); range.has_value() && range->size() == 4) {
                int anchor = range->at(1).get_i32().value_or(0);
                node.caret_offset = range->at(3).get_i32().value_or(0);
                node.selection_start = min(anchor, node.caret_offset);
                node.selection_end = max(anchor, node.caret_offset);
            }
        }
        if (!node.is_disabled && item.has("actions"sv))
            targets.set(node.id, target);
        auto index = nodes.size();
        nodes.append(move(node));
        if (auto children = item.get_array("children"sv); children.has_value()) {
            for (auto const& child : children->values()) {
                auto child_index = nodes.size();
                append(child.as_object(), nodes[index].id, nodes, next);
                nodes[index].child_ids.append(nodes[child_index].id);
            }
        }
    }

    void update(uint8_t* ui, bool focused)
    {
        size_t size = 0;
        auto* data = derpbird_ui_accessibility(ui, &size);
        if (!data || !size)
            return;
        if (last_snapshot.length() == size && memcmp(last_snapshot.characters(), data, size) == 0) {
            tree.set_focused(focused);
            return;
        }
        auto json = JsonValue::from_string(StringView { data, size });
        if (json.is_error() || !json.value().is_object())
            return;
        last_snapshot = ByteString { reinterpret_cast<char const*>(data), size };
        Vector<WebView::AccessibilityNodeData> nodes;
        HashMap<u64, i64> next;
        targets.clear();
        append(json.value().as_object(), -1, nodes, next);
        if (nodes.is_empty())
            return;
        ids = move(next);
        tree.set_geometry(nodes.first().bounds, 1);
        manager.update_tree(move(nodes));
        tree.set_focused(focused);
        tree.update();
    }

    ByteString last_snapshot;
    i64 last_id { 0 };
    HashMap<u64, i64> ids;
    HashMap<i64, u64> targets;
    WebView::AccessibilityTreeManager manager;
    RuneAtkTree tree;
};

struct Frame {
    explicit Frame(Function<void(u64, bool)> dispatch)
        : controls(move(dispatch))
    {
        attach(node, controls.tree.root());
    }
    AK_ALLOC_WITH_KMALLOC;
    AtkObject* node { container(ATK_ROLE_FRAME, "DerpBird") };
    Controls controls;
    HashMap<u64, NonnullOwnPtr<Document>> documents;
    ~Frame()
    {
        documents.clear();
        detach(controls.tree.root());
        detach(node);
        g_object_unref(node);
    }
};

}

struct RuneAccessibility::Impl : Weakable<Impl> {
    AK_ALLOC_WITH_KMALLOC;
    Impl(RuneAccessibility& owner, HubServerEndpoint::Proxy& hub)
        : owner(owner)
        , hub(hub)
    {
    }
    ~Impl()
    {
        glib.disarm();
        if (status) {
            g_signal_handlers_disconnect_by_data(status, this);
            g_object_unref(status);
        }
        frames.clear();
        if (application) {
            atk_bridge_adaptor_cleanup();
            g_clear_object(&application);
        }
    }

    void enable()
    {
        if (application)
            return;
        application = container(ATK_ROLE_APPLICATION, "DerpBird");
        static auto* util = ATK_UTIL_CLASS(g_type_class_ref(ATK_TYPE_UTIL));
        util->get_root = [] { return application; };
        util->get_toolkit_name = [] { return "Rune"; };
        util->get_toolkit_version = [] { return "1"; };
        auto rc = atk_bridge_adaptor_init(nullptr, nullptr);
        if (rc != 0) {
            frames.clear();
            g_clear_object(&application);
            return;
        }
        if (owner.on_enabled)
            owner.on_enabled();
    }

    void check_status()
    {
        for (auto key : { "IsEnabled", "ScreenReaderEnabled" }) {
            auto* value = g_dbus_proxy_get_cached_property(status, key);
            if (!value)
                continue;
            bool active = g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value);
            g_variant_unref(value);
            if (active)
                enable();
        }
    }

    void start()
    {
        if (!getenv("DBUS_SESSION_BUS_ADDRESS") || !strcmp(getenv("DBUS_SESSION_BUS_ADDRESS"), "disabled:"))
            return;
        glib.ensure_context();
        g_dbus_proxy_new_for_bus(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE, nullptr,
            "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Status", nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                auto* weak = static_cast<WeakPtr<Impl>*>(data);
                auto* self = weak->ptr();
                delete weak;
                auto* proxy = g_dbus_proxy_new_for_bus_finish(result, nullptr);
                if (!self || !proxy) {
                    g_clear_object(&proxy);
                    return;
                }
                self->status = proxy;
                g_signal_connect(proxy, "g-properties-changed", G_CALLBACK(+[](GDBusProxy*, GVariant*, char**, gpointer context) {
                    static_cast<Impl*>(context)->check_status();
                }), self);
                self->check_status();
            }, new WeakPtr<Impl>(make_weak_ptr()));
        glib.pump();
    }

    Document* find(u64 id)
    {
        for (auto& frame : frames) {
            auto it = frame.value->documents.find(id);
            if (it != frame.value->documents.end())
                return it->value.ptr();
        }
        return nullptr;
    }
    RuneAccessibility& owner;
    HubServerEndpoint::Proxy& hub;
    GDBusProxy* status { nullptr };
    RuneGlibBridge glib { RuneGlibBridge::Mode::Default };
    HashMap<u64, NonnullOwnPtr<Frame>> frames;
};

RuneAccessibility::RuneAccessibility(HubServerEndpoint::Proxy& hub)
    : m_impl(make<Impl>(*this, hub))
{
}
RuneAccessibility::~RuneAccessibility() = default;
void RuneAccessibility::start() { m_impl->start(); }
bool RuneAccessibility::enabled() const { return application; }
void RuneAccessibility::remove_window(u64 window) { m_impl->frames.remove(window); }

void RuneAccessibility::update(u64 window, String const& title, bool active, ReadonlySpan<Pane> panes, uint8_t* ui)
{
    if (!enabled())
        return;
    auto& frame = *m_impl->frames.ensure(window, [&] {
        auto frame = make<Frame>([this, window](u64 target, bool focus) {
            if (on_control)
                on_control(window, target, focus);
        });
        attach(application, frame->node);
        return frame;
    });
    if (title != atk_object_get_name(frame.node))
        atk_object_set_name(frame.node, title.to_byte_string().characters());
    auto& was_active = reinterpret_cast<RuneContainer*>(frame.node)->active;
    if (active != was_active) {
        was_active = active;
        atk_object_notify_state_change(frame.node, ATK_STATE_ACTIVE, active);
    }
    frame.documents.remove_all_matching([&](u64 id, auto const&) {
        for (auto& pane : panes) {
            if (pane.id == id)
                return false;
        }
        return true;
    });
    bool page_focused = false;
    for (auto& pane : panes) {
        page_focused |= pane.focused;
        auto& doc = *frame.documents.ensure(pane.id, [&] {
            auto doc = make<Document>(m_impl->hub, pane.id);
            attach(frame.node, doc->tree.root());
            m_impl->hub.async_view_request_accessibility_tree(pane.id);
            return doc;
        });
        doc.tree.set_geometry(pane.rect, pane.zoom);
        doc.tree.set_focused(active && pane.focused);
    }
    frame.controls.update(ui, active && !page_focused);
}

void RuneAccessibility::receive(u64 id, u64 sequence, WebView::EncodedAccessibilityTree const& encoded)
{
    auto* doc = m_impl->find(id);
    if (!doc)
        return;
    auto nodes = encoded.decode();
    if (nodes.is_error())
        return;
    doc->pending = false;
    doc->manager.update_tree(nodes.release_value(), sequence);
    doc->tree.update();
}

void RuneAccessibility::change(u64 id, u64 base, u64 sequence, WebView::EncodedAccessibilityTreeDelta const& encoded)
{
    auto* doc = m_impl->find(id);
    if (!doc || doc->pending)
        return;
    auto delta = encoded.decode();
    if (delta.is_error() || !doc->manager.apply_delta(delta.value(), base, sequence).has_value()) {
        doc->pending = true;
        m_impl->hub.async_view_request_accessibility_tree(id);
        return;
    }
    doc->tree.update();
}

void RuneAccessibility::focus(u64 id, i64 node)
{
    auto* doc = m_impl->find(id);
    if (!doc || doc->manager.is_empty())
        return;
    doc->manager.set_focused_node(node);
    doc->tree.update();
}
}
