/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneAtkTree.h"
#include "RuneAtkText.h"

#include <AK/ByteString.h>
#include <AK/HashTable.h>
#include <AK/Math.h>
#include <AK/Utf16View.h>
#include <AK/Vector.h>

#include <math.h>

namespace Ladybird {

struct RuneAtkNodeState {
    AK_ALLOC_WITH_KMALLOC;

    ByteString cached_name;
    ByteString cached_description;
    ByteString cached_locale;
    ByteString cached_keybinding;

    Vector<i64> exposed_children;
    u64 children_generation { 0 };
    bool has_children_cache { false };

    bool has_snapshot { false };
    AtkRole last_role { ATK_ROLE_INVALID };
    ByteString last_name;
    bool last_disabled { false };
    bool last_selected { false };
    WebView::AccessibilityNodeData::CheckedState last_checked { WebView::AccessibilityNodeData::CheckedState::NotApplicable };
    WebView::AccessibilityNodeData::ExpandedState last_expanded { WebView::AccessibilityNodeData::ExpandedState::NotApplicable };
    WebView::AccessibilityNodeData::PressedState last_pressed { WebView::AccessibilityNodeData::PressedState::NotApplicable };
};

struct RuneAtkObject {
    AtkObject parent;
    RuneAtkTree* tree;
    i64 node_id;
    bool is_root;
    bool is_text_capable;
    RuneAtkNodeState* state;
};

struct RuneAtkObjectClass {
    AtkObjectClass parent_class;
};

namespace {

static gpointer s_rune_atk_object_parent_class = nullptr;

static GType rune_atk_object_get_type();
static GType rune_atk_text_object_get_type();

static bool is_rune_atk_object(AtkObject* obj)
{
    return obj && g_type_check_instance_is_a(reinterpret_cast<GTypeInstance*>(obj), rune_atk_object_get_type());
}

static RuneAtkObject* to_rune_atk_object(gpointer obj)
{
    return reinterpret_cast<RuneAtkObject*>(obj);
}

static bool is_ignored_role(Utf16View role, String const& name)
{
    return role == "generic"sv && name.is_empty();
}

static bool is_exposed(WebView::AccessibilityNodeData const* data)
{
    return data && !is_ignored_role(data->role.view(), data->name) && data->role.view() != "text leaf"sv;
}

static bool is_text_control(WebView::AccessibilityNodeData const& data)
{
    auto role = data.role.view();
    return role == "textbox"sv || role == "searchbox"sv || data.is_password
        || (role == "combobox"sv && data.is_editable);
}

static bool is_leaf_like_container_role(Utf16View role)
{
    return role == "link"sv
        || role == "button"sv
        || role == "heading"sv
        || role == "img"sv
        || role == "image"sv
        || role == "menuitem"sv
        || role == "tab"sv
        || role == "checkbox"sv
        || role == "radio"sv
        || role == "listitem"sv;
}

static bool is_pressable_role(Utf16View role)
{
    return role == "button"sv
        || role == "link"sv
        || role == "checkbox"sv
        || role == "radio"sv
        || role == "menuitem"sv
        || role == "tab"sv
        || role == "switch"sv
        || role == "menuitemcheckbox"sv
        || role == "menuitemradio"sv;
}

static bool is_focusable_role(Utf16View role)
{
    return role == "button"sv
        || role == "link"sv
        || role == "textbox"sv
        || role == "searchbox"sv
        || role == "checkbox"sv
        || role == "radio"sv
        || role == "combobox"sv
        || role == "slider"sv
        || role == "spinbutton"sv
        || role == "menuitem"sv
        || role == "menuitemcheckbox"sv
        || role == "menuitemradio"sv
        || role == "tab"sv
        || role == "treeitem"sv
        || role == "option"sv
        || role == "switch"sv;
}

static void gather_unignored_children(WebView::AccessibilityTreeManager const& manager, i64 node_id, Vector<i64>& out)
{
    auto const* data = manager.node(node_id);
    if (!data)
        return;

    for (auto child_id : data->child_ids) {
        auto const* child_data = manager.node(child_id);
        if (!child_data)
            continue;
        if (is_ignored_role(child_data->role.view(), child_data->name))
            gather_unignored_children(manager, child_id, out);
        else
            out.append(child_id);
    }
}

static void collect_exposed_children(WebView::AccessibilityTreeManager const& manager, i64 node_id, Vector<i64>& out)
{
    Vector<i64> raw;
    gather_unignored_children(manager, node_id, raw);
    for (auto child_id : raw) {
        auto const* child_data = manager.node(child_id);
        if (!child_data)
            continue;
        if (child_data->role.view() == "text leaf"sv)
            continue;
        out.append(child_id);
    }
}

static bool is_text_capable(WebView::AccessibilityTreeManager const& manager, WebView::AccessibilityNodeData const& data)
{
    auto role = data.role.view();
    if (role == "list"sv)
        return false;
    if (role == "text leaf"sv)
        return true;
    if (is_text_control(data))
        return true;
    if (is_leaf_like_container_role(role))
        return true;
    if (role == "paragraph"sv)
        return true;

    Vector<i64> unignored;
    gather_unignored_children(manager, data.id, unignored);

    bool has_exposed_children = false;
    bool has_real_direct_text = false;
    for (auto child_id : unignored) {
        auto const* child = manager.node(child_id);
        if (!child)
            continue;
        if (child->role.view() == "text leaf"sv) {
            if (!child->name.bytes_as_string_view().is_whitespace())
                has_real_direct_text = true;
        } else {
            has_exposed_children = true;
        }
    }

    if (!data.name.is_empty() && !has_exposed_children)
        return true;
    return has_real_direct_text;
}

static i64 find_exposed_parent_id(WebView::AccessibilityTreeManager const& manager, i64 node_id)
{
    auto const* data = manager.node(node_id);
    if (!data)
        return -1;

    i64 parent_id = data->parent_id;
    while (parent_id != -1) {
        auto const* parent_data = manager.node(parent_id);
        if (!parent_data)
            return -1;
        if (is_exposed(parent_data) || parent_id == manager.root_id())
            return parent_id;
        parent_id = parent_data->parent_id;
    }
    return -1;
}

static i64 find_nearest_exposed_id(WebView::AccessibilityTreeManager const& manager, i64 node_id)
{
    i64 current = node_id;
    while (current != -1) {
        auto const* data = manager.node(current);
        if (!data)
            return -1;
        if (current == manager.root_id() || is_exposed(data))
            return current;
        current = data->parent_id;
    }
    return -1;
}

static WebView::AccessibilityNodeData const* node_data_for(RuneAtkObject const* self)
{
    if (!self || !self->tree)
        return nullptr;
    if (self->is_root)
        return self->tree->manager().root();
    return self->tree->manager().node(self->node_id);
}

static void ensure_children_cache(RuneAtkObject* self)
{
    if (!self || !self->state)
        return;
    if (!self->tree) {
        self->state->exposed_children.clear();
        self->state->has_children_cache = false;
        return;
    }

    auto gen = self->tree->manager().generation();
    if (self->state->has_children_cache && self->state->children_generation == gen)
        return;

    self->state->exposed_children.clear_with_capacity();
    if (auto const* data = node_data_for(self))
        collect_exposed_children(self->tree->manager(), data->id, self->state->exposed_children);
    self->state->children_generation = gen;
    self->state->has_children_cache = true;
}

static AtkRole map_role(WebView::AccessibilityNodeData const* data, bool is_root)
{
    if (!data)
        return is_root ? ATK_ROLE_DOCUMENT_WEB : ATK_ROLE_INVALID;

    if (data->is_password)
        return ATK_ROLE_PASSWORD_TEXT;

    auto role = data->role.view();
    if (role == "document"sv)
        return ATK_ROLE_DOCUMENT_WEB;
    if (role == "button"sv)
        return data->pressed_state != WebView::AccessibilityNodeData::PressedState::NotApplicable
            ? ATK_ROLE_TOGGLE_BUTTON
            : ATK_ROLE_PUSH_BUTTON;
    if (role == "link"sv)
        return ATK_ROLE_LINK;
    if (role == "heading"sv)
        return ATK_ROLE_HEADING;
    if (role == "textbox"sv || role == "searchbox"sv)
        return ATK_ROLE_ENTRY;
    if (role == "checkbox"sv)
        return ATK_ROLE_CHECK_BOX;
    if (role == "radio"sv)
        return ATK_ROLE_RADIO_BUTTON;
    if (role == "combobox"sv)
        return ATK_ROLE_COMBO_BOX;
    if (role == "list"sv)
        return ATK_ROLE_LIST;
    if (role == "listbox"sv)
        return ATK_ROLE_LIST_BOX;
    if (role == "listitem"sv || role == "option"sv)
        return ATK_ROLE_LIST_ITEM;
    if (role == "table"sv || role == "grid"sv)
        return ATK_ROLE_TABLE;
    if (role == "treegrid"sv)
        return ATK_ROLE_TREE_TABLE;
    if (role == "row"sv)
        return ATK_ROLE_TABLE_ROW;
    if (role == "cell"sv || role == "gridcell"sv)
        return ATK_ROLE_TABLE_CELL;
    if (role == "columnheader"sv)
        return ATK_ROLE_COLUMN_HEADER;
    if (role == "rowheader"sv)
        return ATK_ROLE_ROW_HEADER;
    if (role == "img"sv || role == "image"sv)
        return ATK_ROLE_IMAGE;
    if (role == "navigation"sv || role == "main"sv || role == "banner"sv
        || role == "complementary"sv || role == "search"sv || role == "region"sv)
        return ATK_ROLE_LANDMARK;
    if (role == "contentinfo"sv)
        return ATK_ROLE_FOOTER;
    if (role == "form"sv)
        return ATK_ROLE_FORM;
    if (role == "dialog"sv || role == "alertdialog"sv)
        return ATK_ROLE_DIALOG;
    if (role == "progressbar"sv)
        return ATK_ROLE_PROGRESS_BAR;
    if (role == "slider"sv)
        return ATK_ROLE_SLIDER;
    if (role == "tab"sv)
        return ATK_ROLE_PAGE_TAB;
    if (role == "tablist"sv)
        return ATK_ROLE_PAGE_TAB_LIST;
    if (role == "tabpanel"sv)
        return ATK_ROLE_PANEL;
    if (role == "menu"sv)
        return ATK_ROLE_MENU;
    if (role == "menuitem"sv)
        return ATK_ROLE_MENU_ITEM;
    if (role == "menubar"sv)
        return ATK_ROLE_MENU_BAR;
    if (role == "separator"sv)
        return ATK_ROLE_SEPARATOR;
    if (role == "alert"sv)
        return ATK_ROLE_ALERT;
    if (role == "status"sv)
        return ATK_ROLE_STATUSBAR;
    if (role == "log"sv)
        return ATK_ROLE_LOG;
    if (role == "iframe"sv)
        return ATK_ROLE_INTERNAL_FRAME;
    if (role == "text leaf"sv)
        return ATK_ROLE_STATIC;
    if (role == "article"sv)
        return ATK_ROLE_ARTICLE;
    if (role == "group"sv)
        return ATK_ROLE_GROUPING;
    if (role == "paragraph"sv)
        return ATK_ROLE_PARAGRAPH;
    if (role == "spinbutton"sv)
        return ATK_ROLE_SPIN_BUTTON;
    if (role == "switch"sv)
        return ATK_ROLE_SWITCH;
    if (role == "tree"sv)
        return ATK_ROLE_TREE;
    if (role == "treeitem"sv)
        return ATK_ROLE_TREE_ITEM;
    if (role == "menuitemcheckbox"sv)
        return ATK_ROLE_CHECK_MENU_ITEM;
    if (role == "menuitemradio"sv)
        return ATK_ROLE_RADIO_MENU_ITEM;
    if (role == "blockquote"sv)
        return ATK_ROLE_BLOCK_QUOTE;

    return ATK_ROLE_SECTION;
}

static Gfx::IntRect window_bounds_for(RuneAtkObject const* self)
{
    if (!self || !self->tree)
        return {};
    auto viewport = self->tree->viewport_logical();
    auto const* data = node_data_for(self);
    if (!data)
        return self->is_root ? viewport : Gfx::IntRect {};

    auto css = self->tree->manager().bounds_in_viewport(*data);
    if (css.is_empty() && self->is_root)
        return viewport;

    double zoom = self->tree->zoom();
    int x = viewport.x() + static_cast<int>(lround(css.x() * zoom));
    int y = viewport.y() + static_cast<int>(lround(css.y() * zoom));
    int w = static_cast<int>(lround(css.width() * zoom));
    int h = static_cast<int>(lround(css.height() * zoom));
    return { x, y, w, h };
}

static AtkAttributeSet* append_attribute(AtkAttributeSet* set, char const* name, StringView value)
{
    auto* attr = g_new(AtkAttribute, 1);
    attr->name = g_strdup(name);
    attr->value = g_strndup(value.characters_without_null_termination(), value.length());
    return g_slist_prepend(set, attr);
}

// AtkObject virtual methods

static gchar const* rune_atk_get_name(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    auto const* data = node_data_for(self);
    if (!data) {
        if (self->is_root && accessible->name)
            return accessible->name;
        return "";
    }
    self->state->cached_name = data->name.to_byte_string();
    return self->state->cached_name.characters();
}

static gchar const* rune_atk_get_description(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    auto const* data = node_data_for(self);
    if (!data || data->details->description.is_empty())
        return nullptr;
    self->state->cached_description = data->details->description.to_byte_string();
    return self->state->cached_description.characters();
}

static AtkObject* rune_atk_get_parent(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    if (!self->tree)
        return nullptr;
    if (self->is_root)
        return ATK_OBJECT_CLASS(s_rune_atk_object_parent_class)->get_parent(accessible);

    auto const* data = node_data_for(self);
    if (!data)
        return nullptr;

    i64 parent_id = find_exposed_parent_id(self->tree->manager(), data->id);
    if (parent_id == -1)
        return self->tree->root();

    auto* parent_obj = self->tree->object_for_node(parent_id);
    return parent_obj ? ATK_OBJECT(parent_obj) : self->tree->root();
}

static gint rune_atk_get_n_children(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    if (!self->tree)
        return 0;
    ensure_children_cache(self);
    return static_cast<gint>(self->state->exposed_children.size());
}

static AtkObject* rune_atk_ref_child(AtkObject* accessible, gint index)
{
    auto* self = to_rune_atk_object(accessible);
    if (!self->tree || index < 0)
        return nullptr;
    ensure_children_cache(self);
    if (static_cast<size_t>(index) >= self->state->exposed_children.size())
        return nullptr;
    auto* child = self->tree->object_for_node(self->state->exposed_children[static_cast<size_t>(index)]);
    if (!child)
        return nullptr;
    return ATK_OBJECT(g_object_ref(child));
}

static gint rune_atk_get_index_in_parent(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    if (!self->tree)
        return -1;
    if (self->is_root) {
        auto* frame = atk_object_get_parent(accessible);
        if (!frame)
            return -1;
        for (int i = 0; i < atk_object_get_n_accessible_children(frame); ++i) {
            auto* child = atk_object_ref_accessible_child(frame, i);
            bool match = child == accessible;
            g_clear_object(&child);
            if (match)
                return i;
        }
        return -1;
    }

    auto* parent = rune_atk_get_parent(accessible);
    if (!parent || !is_rune_atk_object(parent))
        return -1;

    auto* parent_self = to_rune_atk_object(parent);
    ensure_children_cache(parent_self);
    auto const& children = parent_self->state->exposed_children;
    for (size_t i = 0; i < children.size(); ++i) {
        if (children[i] == self->node_id)
            return static_cast<gint>(i);
    }
    return -1;
}

static AtkRole rune_atk_get_role(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    if (!self->tree)
        return ATK_ROLE_INVALID;
    return map_role(node_data_for(self), self->is_root);
}

static AtkStateSet* rune_atk_ref_state_set(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    auto* set = atk_state_set_new();

    if (!self->tree) {
        atk_state_set_add_state(set, ATK_STATE_DEFUNCT);
        return set;
    }

    auto const* data = node_data_for(self);
    if (!data && !self->is_root) {
        atk_state_set_add_state(set, ATK_STATE_DEFUNCT);
        return set;
    }

    bool visible = !self->tree->viewport_logical().is_empty();

    if (!data) {
        atk_state_set_add_state(set, ATK_STATE_ENABLED);
        atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
        if (visible) {
            atk_state_set_add_state(set, ATK_STATE_VISIBLE);
            atk_state_set_add_state(set, ATK_STATE_SHOWING);
        }
        atk_state_set_add_state(set, ATK_STATE_FOCUSABLE);
        if (self->tree->is_focused() && self->tree->focused_object() == self)
            atk_state_set_add_state(set, ATK_STATE_FOCUSED);
        return set;
    }

    auto role = data->role.view();

    if (!data->is_disabled) {
        atk_state_set_add_state(set, ATK_STATE_ENABLED);
        atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
    }

    if (visible) {
        atk_state_set_add_state(set, ATK_STATE_VISIBLE);
        atk_state_set_add_state(set, ATK_STATE_SHOWING);
    }

    if (self->is_root || is_focusable_role(role) || data->is_editable || data->is_focused)
        atk_state_set_add_state(set, ATK_STATE_FOCUSABLE);

    if (self->tree->is_focused() && self->tree->focused_object() == self)
        atk_state_set_add_state(set, ATK_STATE_FOCUSED);

    if (data->is_editable)
        atk_state_set_add_state(set, ATK_STATE_EDITABLE);
    if (data->is_read_only || role == "text leaf"sv)
        atk_state_set_add_state(set, ATK_STATE_READ_ONLY);
    if (data->is_multi_line)
        atk_state_set_add_state(set, ATK_STATE_MULTI_LINE);
    else if (is_text_control(*data))
        atk_state_set_add_state(set, ATK_STATE_SINGLE_LINE);
    if (data->is_multi_selectable)
        atk_state_set_add_state(set, ATK_STATE_MULTISELECTABLE);
    if (data->is_required)
        atk_state_set_add_state(set, ATK_STATE_REQUIRED);
    if (data->is_invalid)
        atk_state_set_add_state(set, ATK_STATE_INVALID_ENTRY);
    if (data->is_visited)
        atk_state_set_add_state(set, ATK_STATE_VISITED);

    if (data->is_selected) {
        atk_state_set_add_state(set, ATK_STATE_SELECTED);
        atk_state_set_add_state(set, ATK_STATE_SELECTABLE);
    } else if (role == "option"sv || role == "tab"sv || role == "treeitem"sv) {
        atk_state_set_add_state(set, ATK_STATE_SELECTABLE);
    }

    switch (data->checked_state) {
    case WebView::AccessibilityNodeData::CheckedState::Unchecked:
        atk_state_set_add_state(set, ATK_STATE_CHECKABLE);
        break;
    case WebView::AccessibilityNodeData::CheckedState::Checked:
        atk_state_set_add_state(set, ATK_STATE_CHECKABLE);
        atk_state_set_add_state(set, ATK_STATE_CHECKED);
        break;
    case WebView::AccessibilityNodeData::CheckedState::Mixed:
        atk_state_set_add_state(set, ATK_STATE_CHECKABLE);
        atk_state_set_add_state(set, ATK_STATE_INDETERMINATE);
        break;
    case WebView::AccessibilityNodeData::CheckedState::NotApplicable:
        break;
    }

    switch (data->expanded_state) {
    case WebView::AccessibilityNodeData::ExpandedState::Collapsed:
        atk_state_set_add_state(set, ATK_STATE_EXPANDABLE);
        atk_state_set_add_state(set, ATK_STATE_COLLAPSED);
        break;
    case WebView::AccessibilityNodeData::ExpandedState::Expanded:
        atk_state_set_add_state(set, ATK_STATE_EXPANDABLE);
        atk_state_set_add_state(set, ATK_STATE_EXPANDED);
        break;
    case WebView::AccessibilityNodeData::ExpandedState::NotApplicable:
        break;
    }

    switch (data->pressed_state) {
    case WebView::AccessibilityNodeData::PressedState::Pressed:
        atk_state_set_add_state(set, ATK_STATE_PRESSED);
        break;
    case WebView::AccessibilityNodeData::PressedState::Mixed:
        atk_state_set_add_state(set, ATK_STATE_PRESSED);
        atk_state_set_add_state(set, ATK_STATE_INDETERMINATE);
        break;
    case WebView::AccessibilityNodeData::PressedState::NotPressed:
    case WebView::AccessibilityNodeData::PressedState::NotApplicable:
        break;
    }

    return set;
}

static AtkAttributeSet* rune_atk_get_attributes(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    auto const* data = node_data_for(self);
    if (!data)
        return nullptr;

    AtkAttributeSet* set = nullptr;
    if (data->heading_level > 0) {
        auto level = ByteString::number(data->heading_level);
        set = append_attribute(set, "level", level.view());
    } else if (data->hierarchical_level > 0) {
        auto level = ByteString::number(data->hierarchical_level);
        set = append_attribute(set, "level", level.view());
    }
    if (!data->role.is_empty()) {
        if (auto role_utf8 = data->role.view().to_utf8(); !role_utf8.is_error())
            set = append_attribute(set, "xml-roles", role_utf8.value().bytes_as_string_view());
    }
    if (!data->display.is_empty()) {
        if (auto display_utf8 = data->display.view().to_utf8(); !display_utf8.is_error())
            set = append_attribute(set, "display", display_utf8.value().bytes_as_string_view());
    }
    if (!data->details->live.is_empty())
        set = append_attribute(set, "live", data->details->live.bytes_as_string_view());

    return set;
}

static gchar const* rune_atk_get_object_locale(AtkObject* accessible)
{
    auto* self = to_rune_atk_object(accessible);
    auto const* data = node_data_for(self);
    if (!data || data->details->language.is_empty())
        return ATK_OBJECT_CLASS(s_rune_atk_object_parent_class)->get_object_locale(accessible);
    self->state->cached_locale = data->details->language.to_byte_string();
    return self->state->cached_locale.characters();
}

// AtkComponent interface

static void rune_atk_component_get_extents(AtkComponent* component, gint* x, gint* y, gint* width, gint* height, AtkCoordType coord_type)
{
    auto* self = to_rune_atk_object(component);
    auto rect = window_bounds_for(self);

    if (coord_type == ATK_XY_PARENT) {
        if (auto* parent = rune_atk_get_parent(ATK_OBJECT(component)); parent && is_rune_atk_object(parent)) {
            auto parent_rect = window_bounds_for(to_rune_atk_object(parent));
            rect.translate_by(-parent_rect.x(), -parent_rect.y());
        }
    }

    if (x)
        *x = rect.x();
    if (y)
        *y = rect.y();
    if (width)
        *width = rect.width();
    if (height)
        *height = rect.height();
}

static gboolean rune_atk_component_contains(AtkComponent* component, gint x, gint y, AtkCoordType coord_type)
{
    gint ex = 0, ey = 0, ew = 0, eh = 0;
    rune_atk_component_get_extents(component, &ex, &ey, &ew, &eh, coord_type);
    return x >= ex && y >= ey && x < ex + ew && y < ey + eh;
}

static AtkObject* rune_atk_component_ref_accessible_at_point(AtkComponent* component, gint x, gint y, AtkCoordType coord_type)
{
    auto* self = to_rune_atk_object(component);
    if (!self->tree)
        return nullptr;

    gint wx = x;
    gint wy = y;
    if (coord_type == ATK_XY_PARENT) {
        if (auto* parent = rune_atk_get_parent(ATK_OBJECT(component)); parent && is_rune_atk_object(parent)) {
            auto parent_rect = window_bounds_for(to_rune_atk_object(parent));
            wx += parent_rect.x();
            wy += parent_rect.y();
        }
    }

    auto const* self_data = node_data_for(self);
    if (!self_data)
        return nullptr;

    auto viewport = self->tree->viewport_logical();
    double zoom = self->tree->zoom();
    int css_x = static_cast<int>(lround((wx - viewport.x()) / zoom));
    int css_y = static_cast<int>(lround((wy - viewport.y()) / zoom));

    auto const& manager = self->tree->manager();
    if (auto const* hit = manager.hit_test({ css_x, css_y })) {
        i64 current = find_nearest_exposed_id(manager, hit->id);
        while (current != -1 && current != self_data->id) {
            i64 parent_id = find_exposed_parent_id(manager, current);
            if (parent_id == self_data->id) {
                if (auto* child = self->tree->object_for_node(current))
                    return ATK_OBJECT(g_object_ref(child));
                break;
            }
            current = parent_id;
        }
    }

    ensure_children_cache(self);
    auto const& children = self->state->exposed_children;
    for (size_t i = children.size(); i > 0; --i) {
        auto* child = self->tree->object_for_node(children[i - 1]);
        if (!child)
            continue;
        auto rect = window_bounds_for(child);
        if (wx >= rect.x() && wy >= rect.y() && wx < rect.x() + rect.width() && wy < rect.y() + rect.height())
            return ATK_OBJECT(g_object_ref(child));
    }
    return nullptr;
}

static gboolean rune_atk_component_grab_focus(AtkComponent* component)
{
    auto* self = to_rune_atk_object(component);
    if (!self->tree || !node_data_for(self))
        return FALSE;
    rune_atk_action(ATK_OBJECT(component), "focus"_string, {});
    return TRUE;
}

static AtkLayer rune_atk_component_get_layer(AtkComponent*)
{
    return ATK_LAYER_WIDGET;
}

static gboolean rune_atk_component_scroll_to(AtkComponent* component, AtkScrollType)
{
    auto* self = to_rune_atk_object(component);
    if (!self->tree || !node_data_for(self))
        return FALSE;
    rune_atk_action(ATK_OBJECT(component), "scroll_into_view"_string, {});
    return TRUE;
}

static void rune_atk_component_iface_init(gpointer iface_ptr, gpointer)
{
    auto* iface = static_cast<AtkComponentIface*>(iface_ptr);
    iface->get_extents = rune_atk_component_get_extents;
    iface->contains = rune_atk_component_contains;
    iface->ref_accessible_at_point = rune_atk_component_ref_accessible_at_point;
    iface->grab_focus = rune_atk_component_grab_focus;
    iface->get_layer = rune_atk_component_get_layer;
    iface->scroll_to = rune_atk_component_scroll_to;
}

// AtkAction interface

static gint rune_atk_action_get_n_actions(AtkAction* action)
{
    auto* self = to_rune_atk_object(action);
    auto const* data = node_data_for(self);
    if (!data)
        return 0;
    return is_pressable_role(data->role.view()) ? 2 : 1;
}

static gchar const* rune_atk_action_get_name(AtkAction* action, gint i)
{
    auto* self = to_rune_atk_object(action);
    auto const* data = node_data_for(self);
    if (!data || i < 0)
        return nullptr;

    if (is_pressable_role(data->role.view())) {
        if (i == 0)
            return "press";
        if (i == 1)
            return "focus";
        return nullptr;
    }
    return i == 0 ? "focus" : nullptr;
}

static gchar const* rune_atk_action_get_description(AtkAction* action, gint i)
{
    auto const* name = rune_atk_action_get_name(action, i);
    if (!name)
        return nullptr;
    if (StringView { name, strlen(name) } == "press"sv)
        return "Press";
    return "Focus";
}

static gchar const* rune_atk_action_get_keybinding(AtkAction* action, gint i)
{
    auto* self = to_rune_atk_object(action);
    auto const* data = node_data_for(self);
    if (!data || i != 0 || !is_pressable_role(data->role.view()) || data->details->keybinding.is_empty())
        return nullptr;
    self->state->cached_keybinding = data->details->keybinding.to_byte_string();
    return self->state->cached_keybinding.characters();
}

static gboolean rune_atk_action_do_action(AtkAction* action, gint i)
{
    auto const* name = rune_atk_action_get_name(action, i);
    if (!name)
        return FALSE;
    auto action_name = StringView { name, strlen(name) } == "press"sv ? "press"_string : "focus"_string;
    rune_atk_action(ATK_OBJECT(action), move(action_name), {});
    return TRUE;
}

static void rune_atk_action_iface_init(gpointer iface_ptr, gpointer)
{
    auto* iface = static_cast<AtkActionIface*>(iface_ptr);
    iface->get_n_actions = rune_atk_action_get_n_actions;
    iface->get_name = rune_atk_action_get_name;
    iface->get_description = rune_atk_action_get_description;
    iface->get_keybinding = rune_atk_action_get_keybinding;
    iface->do_action = rune_atk_action_do_action;
}

// GObject lifecycle & GType registration

static void rune_atk_object_init(GTypeInstance* instance, gpointer)
{
    auto* self = to_rune_atk_object(instance);
    self->tree = nullptr;
    self->node_id = -1;
    self->is_root = false;
    self->is_text_capable = false;
    self->state = new RuneAtkNodeState;
}

static void rune_atk_object_finalize(GObject* object)
{
    auto* self = to_rune_atk_object(object);
    delete self->state;
    self->state = nullptr;
    G_OBJECT_CLASS(s_rune_atk_object_parent_class)->finalize(object);
}

static void rune_atk_object_class_init(gpointer klass, gpointer)
{
    s_rune_atk_object_parent_class = g_type_class_peek_parent(klass);

    auto* gobject_class = G_OBJECT_CLASS(klass);
    gobject_class->finalize = rune_atk_object_finalize;

    auto* atk_class = ATK_OBJECT_CLASS(klass);
    atk_class->get_name = rune_atk_get_name;
    atk_class->get_description = rune_atk_get_description;
    atk_class->get_parent = rune_atk_get_parent;
    atk_class->get_n_children = rune_atk_get_n_children;
    atk_class->ref_child = rune_atk_ref_child;
    atk_class->get_index_in_parent = rune_atk_get_index_in_parent;
    atk_class->get_role = rune_atk_get_role;
    atk_class->ref_state_set = rune_atk_ref_state_set;
    atk_class->get_attributes = rune_atk_get_attributes;
    atk_class->get_object_locale = rune_atk_get_object_locale;
}

static GType rune_atk_object_get_type()
{
    static gsize type_id = 0;
    if (g_once_init_enter(&type_id)) {
        GType type = g_type_register_static_simple(
            ATK_TYPE_OBJECT,
            g_intern_static_string("RuneAtkObject"),
            sizeof(RuneAtkObjectClass),
            rune_atk_object_class_init,
            sizeof(RuneAtkObject),
            rune_atk_object_init,
            static_cast<GTypeFlags>(0));

        static GInterfaceInfo const component_info = {
            rune_atk_component_iface_init,
            nullptr,
            nullptr,
        };
        g_type_add_interface_static(type, ATK_TYPE_COMPONENT, &component_info);

        static GInterfaceInfo const action_info = {
            rune_atk_action_iface_init,
            nullptr,
            nullptr,
        };
        g_type_add_interface_static(type, ATK_TYPE_ACTION, &action_info);

        g_once_init_leave(&type_id, type);
    }
    return type_id;
}

static GType rune_atk_text_object_get_type()
{
    static gsize type_id = 0;
    if (g_once_init_enter(&type_id)) {
        GType type = g_type_register_static_simple(
            rune_atk_object_get_type(),
            g_intern_static_string("RuneAtkTextObject"),
            sizeof(RuneAtkObjectClass),
            nullptr,
            sizeof(RuneAtkObject),
            nullptr,
            static_cast<GTypeFlags>(0));

        rune_atk_add_text_interface(type);

        g_once_init_leave(&type_id, type);
    }
    return type_id;
}

static void record_snapshot(RuneAtkObject* obj, WebView::AccessibilityNodeData const* data)
{
    auto& s = *obj->state;
    s.has_snapshot = true;
    s.last_role = map_role(data, obj->is_root);
    s.last_name = data ? data->name.to_byte_string() : ByteString {};
    s.last_disabled = data ? data->is_disabled : false;
    s.last_selected = data ? data->is_selected : false;
    s.last_checked = data ? data->checked_state : WebView::AccessibilityNodeData::CheckedState::NotApplicable;
    s.last_expanded = data ? data->expanded_state : WebView::AccessibilityNodeData::ExpandedState::NotApplicable;
    s.last_pressed = data ? data->pressed_state : WebView::AccessibilityNodeData::PressedState::NotApplicable;
}

}

WebView::AccessibilityNodeData const* rune_atk_node(AtkObject* obj)
{
    if (!is_rune_atk_object(obj))
        return nullptr;
    return node_data_for(to_rune_atk_object(obj));
}

WebView::AccessibilityTreeManager const* rune_atk_manager(AtkObject* obj)
{
    if (!is_rune_atk_object(obj))
        return nullptr;
    auto* self = to_rune_atk_object(obj);
    return self->tree ? &self->tree->manager() : nullptr;
}

void rune_atk_action(AtkObject* obj, String action, WebView::AccessibilityActionValue value)
{
    if (!is_rune_atk_object(obj))
        return;
    auto* self = to_rune_atk_object(obj);
    if (!self->tree)
        return;
    auto const* data = node_data_for(self);
    if (!data)
        return;
    self->tree->perform_action(data->id, move(action), move(value));
}

RuneAtkTree::RuneAtkTree(WebView::AccessibilityTreeManager& manager, Function<void(i64, String, WebView::AccessibilityActionValue)> action)
    : m_manager(manager)
    , m_action(move(action))
{
    m_root = to_rune_atk_object(g_object_new(rune_atk_object_get_type(), nullptr));
    m_root->tree = this;
    m_root->is_root = true;
    m_root->node_id = m_manager.root_id();
    atk_object_initialize(ATK_OBJECT(m_root), nullptr);
    record_snapshot(m_root, m_manager.root());
}

RuneAtkTree::~RuneAtkTree()
{
    Vector<RuneAtkObject*> to_retire;
    to_retire.ensure_capacity(m_objects.size());
    for (auto& [_, obj] : m_objects)
        to_retire.append(obj);
    m_objects.clear();

    for (auto* obj : to_retire)
        retire_object(obj);

    if (m_root) {
        if (m_last_focused == m_root) {
            m_last_focused = nullptr;
            atk_object_notify_state_change(ATK_OBJECT(m_root), ATK_STATE_FOCUSED, FALSE);
        }
        m_root->tree = nullptr;
        m_root->node_id = -1;
        atk_object_notify_state_change(ATK_OBJECT(m_root), ATK_STATE_DEFUNCT, TRUE);
        g_object_unref(m_root);
        m_root = nullptr;
    }
    m_last_focused = nullptr;
}

AtkObject* RuneAtkTree::root() const
{
    return m_root ? ATK_OBJECT(m_root) : nullptr;
}

RuneAtkObject* RuneAtkTree::existing_object_for_node(i64 node_id) const
{
    if (m_root && m_manager.root_id() != -1 && node_id == m_manager.root_id())
        return m_root;
    if (auto it = m_objects.find(node_id); it != m_objects.end())
        return it->value;
    return nullptr;
}

RuneAtkObject* RuneAtkTree::object_for_node(i64 node_id)
{
    if (m_root && m_manager.root_id() != -1 && node_id == m_manager.root_id())
        return m_root;

    if (auto it = m_objects.find(node_id); it != m_objects.end())
        return it->value;

    auto const* data = m_manager.node(node_id);
    if (!is_exposed(data))
        return nullptr;

    bool text_capable = is_text_capable(m_manager, *data);
    GType type = text_capable ? rune_atk_text_object_get_type() : rune_atk_object_get_type();
    auto* obj = to_rune_atk_object(g_object_new(type, nullptr));
    obj->tree = this;
    obj->node_id = node_id;
    obj->is_root = false;
    obj->is_text_capable = text_capable;
    atk_object_initialize(ATK_OBJECT(obj), nullptr);
    record_snapshot(obj, data);

    m_objects.set(node_id, obj);
    return obj;
}

void RuneAtkTree::perform_action(i64 node_id, String action, WebView::AccessibilityActionValue value)
{
    if (m_action)
        m_action(node_id, move(action), move(value));
}

void RuneAtkTree::set_geometry(Gfx::IntRect viewport_logical, double zoom)
{
    m_viewport_logical = viewport_logical;
    m_zoom = (zoom > 0.0 && isfinite(zoom)) ? zoom : 1.0;

    bool visible = !m_viewport_logical.is_empty();
    if (visible != m_was_visible) {
        m_was_visible = visible;
        if (m_root) {
            atk_object_notify_state_change(ATK_OBJECT(m_root), ATK_STATE_VISIBLE, visible ? TRUE : FALSE);
            atk_object_notify_state_change(ATK_OBJECT(m_root), ATK_STATE_SHOWING, visible ? TRUE : FALSE);
        }
    }
}

void RuneAtkTree::set_focused(bool focused)
{
    if (m_focused == focused)
        return;
    m_focused = focused;
    sync_focus();
}

void RuneAtkTree::retire_object(RuneAtkObject* obj)
{
    if (!obj)
        return;
    if (m_last_focused == obj) {
        m_last_focused = nullptr;
        atk_object_notify_state_change(ATK_OBJECT(obj), ATK_STATE_FOCUSED, FALSE);
    }
    obj->tree = nullptr;
    obj->node_id = -1;
    obj->state->exposed_children.clear();
    obj->state->has_children_cache = false;
    atk_object_notify_state_change(ATK_OBJECT(obj), ATK_STATE_DEFUNCT, TRUE);
    g_object_unref(obj);
}

void RuneAtkTree::update_object_notifications(RuneAtkObject* obj, WebView::AccessibilityNodeData const* data, HashMap<i64, RuneAtkObject*> const& retired_objects)
{
    if (!obj || !obj->state)
        return;

    auto& s = *obj->state;
    auto* atk = ATK_OBJECT(obj);

    // Diff children if the client had previously queried this object's children.
    if (s.has_children_cache && s.children_generation != m_manager.generation()) {
        Vector<i64> old_children = s.exposed_children;
        Vector<i64> new_children;
        if (data)
            collect_exposed_children(m_manager, data->id, new_children);

        bool any_retired_child = false;
        for (auto id : old_children) {
            if (retired_objects.contains(id)) {
                any_retired_child = true;
                break;
            }
        }

        // Advance children_generation before emitting signals so re-entrant AT-SPI
        // queries observe the incrementally updated s.exposed_children rather than
        // rebuilding the cache mid-emission and shifting indices.
        s.children_generation = m_manager.generation();

        if (old_children != new_children || any_retired_child) {
            HashTable<i64> new_set;
            new_set.ensure_capacity(new_children.size());
            for (auto id : new_children)
                new_set.set(id);

            HashTable<i64> old_set;
            old_set.ensure_capacity(old_children.size());
            for (auto id : old_children)
                old_set.set(id);

            // Emit removals in reverse index order while retired objects are still alive,
            // removing each child from s.exposed_children in lockstep.
            for (size_t i = old_children.size(); i > 0; --i) {
                i64 child_id = old_children[i - 1];
                if (!new_set.contains(child_id) || retired_objects.contains(child_id)) {
                    RuneAtkObject* child_obj = nullptr;
                    if (auto it = retired_objects.find(child_id); it != retired_objects.end())
                        child_obj = it->value;
                    else
                        child_obj = existing_object_for_node(child_id);
                    if (i - 1 < s.exposed_children.size() && s.exposed_children[i - 1] == child_id)
                        s.exposed_children.remove(i - 1);
                    if (child_obj)
                        g_object_ref(child_obj);
                    g_signal_emit_by_name(atk, "children-changed::remove", static_cast<guint>(i - 1), child_obj);
                    if (child_obj)
                        g_object_unref(child_obj);
                }
            }

            s.exposed_children = new_children;

            for (size_t i = 0; i < new_children.size(); ++i) {
                i64 child_id = new_children[i];
                if (!old_set.contains(child_id) || retired_objects.contains(child_id)) {
                    auto* child_obj = object_for_node(child_id);
                    if (child_obj)
                        g_object_ref(child_obj);
                    g_signal_emit_by_name(atk, "children-changed::add", static_cast<guint>(i), child_obj);
                    if (child_obj)
                        g_object_unref(child_obj);
                }
            }
        } else {
            s.exposed_children = move(new_children);
        }
    }

    if (!s.has_snapshot) {
        record_snapshot(obj, data);
        return;
    }

    AtkRole new_role = map_role(data, obj->is_root);
    if (new_role != s.last_role) {
        s.last_role = new_role;
        g_object_notify(G_OBJECT(atk), "accessible-role");
    }

    ByteString new_name = data ? data->name.to_byte_string() : ByteString {};
    if (new_name != s.last_name) {
        s.last_name = move(new_name);
        g_object_notify(G_OBJECT(atk), "accessible-name");
    }

    bool new_disabled = data ? data->is_disabled : false;
    if (new_disabled != s.last_disabled) {
        s.last_disabled = new_disabled;
        gboolean enabled = new_disabled ? FALSE : TRUE;
        atk_object_notify_state_change(atk, ATK_STATE_ENABLED, enabled);
        atk_object_notify_state_change(atk, ATK_STATE_SENSITIVE, enabled);
    }

    bool new_selected = data ? data->is_selected : false;
    if (new_selected != s.last_selected) {
        s.last_selected = new_selected;
        atk_object_notify_state_change(atk, ATK_STATE_SELECTED, new_selected ? TRUE : FALSE);
    }

    auto new_checked = data ? data->checked_state : WebView::AccessibilityNodeData::CheckedState::NotApplicable;
    if (new_checked != s.last_checked) {
        auto old_checked = s.last_checked;
        s.last_checked = new_checked;
        if ((old_checked == WebView::AccessibilityNodeData::CheckedState::Checked) != (new_checked == WebView::AccessibilityNodeData::CheckedState::Checked))
            atk_object_notify_state_change(atk, ATK_STATE_CHECKED, new_checked == WebView::AccessibilityNodeData::CheckedState::Checked ? TRUE : FALSE);
        if ((old_checked == WebView::AccessibilityNodeData::CheckedState::Mixed) != (new_checked == WebView::AccessibilityNodeData::CheckedState::Mixed))
            atk_object_notify_state_change(atk, ATK_STATE_INDETERMINATE, new_checked == WebView::AccessibilityNodeData::CheckedState::Mixed ? TRUE : FALSE);
    }

    auto new_expanded = data ? data->expanded_state : WebView::AccessibilityNodeData::ExpandedState::NotApplicable;
    if (new_expanded != s.last_expanded) {
        auto old_expanded = s.last_expanded;
        s.last_expanded = new_expanded;
        if ((old_expanded == WebView::AccessibilityNodeData::ExpandedState::Expanded) != (new_expanded == WebView::AccessibilityNodeData::ExpandedState::Expanded))
            atk_object_notify_state_change(atk, ATK_STATE_EXPANDED, new_expanded == WebView::AccessibilityNodeData::ExpandedState::Expanded ? TRUE : FALSE);
        if ((old_expanded == WebView::AccessibilityNodeData::ExpandedState::Collapsed) != (new_expanded == WebView::AccessibilityNodeData::ExpandedState::Collapsed))
            atk_object_notify_state_change(atk, ATK_STATE_COLLAPSED, new_expanded == WebView::AccessibilityNodeData::ExpandedState::Collapsed ? TRUE : FALSE);
    }

    auto new_pressed = data ? data->pressed_state : WebView::AccessibilityNodeData::PressedState::NotApplicable;
    if (new_pressed != s.last_pressed) {
        auto old_pressed = s.last_pressed;
        s.last_pressed = new_pressed;
        bool was_pressed = old_pressed == WebView::AccessibilityNodeData::PressedState::Pressed || old_pressed == WebView::AccessibilityNodeData::PressedState::Mixed;
        bool now_pressed = new_pressed == WebView::AccessibilityNodeData::PressedState::Pressed || new_pressed == WebView::AccessibilityNodeData::PressedState::Mixed;
        if (was_pressed != now_pressed)
            atk_object_notify_state_change(atk, ATK_STATE_PRESSED, now_pressed ? TRUE : FALSE);
    }
}

void RuneAtkTree::update()
{
    auto gen = m_manager.generation();
    if (!m_has_synced_generation || gen != m_last_generation) {
        m_has_synced_generation = true;
        m_last_generation = gen;

        auto const* root_data = m_manager.root();
        i64 new_root_id = root_data ? root_data->id : -1;
        if (m_root)
            m_root->node_id = new_root_id;

        Vector<i64> retired_ids;
        Vector<RuneAtkObject*> live_objects;
        live_objects.ensure_capacity(m_objects.size() + 1);
        if (m_root)
            live_objects.append(m_root);

        for (auto& [id, obj] : m_objects) {
            auto const* data = m_manager.node(id);
            if (!data || !is_exposed(data) || id == new_root_id || is_text_capable(m_manager, *data) != obj->is_text_capable)
                retired_ids.append(id);
            else
                live_objects.append(obj);
        }

        // Detach retired objects from m_objects before notifying so replacements get fresh GTypes,
        // while keeping the old objects alive until children-changed::remove completes.
        HashMap<i64, RuneAtkObject*> retired_objects;
        retired_objects.ensure_capacity(retired_ids.size());
        for (auto id : retired_ids) {
            if (auto obj = m_objects.take(id); obj.has_value())
                retired_objects.set(id, *obj);
        }

        for (auto* obj : live_objects)
            update_object_notifications(obj, node_data_for(obj), retired_objects);

        for (auto& [_, obj] : retired_objects)
            retire_object(obj);
    }

    sync_focus();
}

void RuneAtkTree::sync_focus()
{
    RuneAtkObject* target = nullptr;
    if (m_focused && m_root) {
        if (auto focused_id = m_manager.focused_node_id(); focused_id.has_value()) {
            i64 exposed_id = find_nearest_exposed_id(m_manager, *focused_id);
            if (exposed_id != -1)
                target = object_for_node(exposed_id);
        }
        if (!target)
            target = m_root;
    }

    if (target == m_last_focused)
        return;

    RuneAtkObject* old_focused = m_last_focused;
    m_last_focused = target;

    if (old_focused)
        atk_object_notify_state_change(ATK_OBJECT(old_focused), ATK_STATE_FOCUSED, FALSE);
    if (m_last_focused)
        atk_object_notify_state_change(ATK_OBJECT(m_last_focused), ATK_STATE_FOCUSED, TRUE);
}

}
