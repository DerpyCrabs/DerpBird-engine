/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/kmalloc.h>
#include <LibGfx/Rect.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <LibWebView/AccessibilityTreeManager.h>

#include <atk/atk.h>

namespace Ladybird {

struct RuneAtkObject;

WebView::AccessibilityNodeData const* rune_atk_node(AtkObject*);
WebView::AccessibilityTreeManager const* rune_atk_manager(AtkObject*);
void rune_atk_action(AtkObject*, String, WebView::AccessibilityActionValue);

class RuneAtkTree {
    AK_MAKE_NONCOPYABLE(RuneAtkTree);
    AK_MAKE_NONMOVABLE(RuneAtkTree);

public:
    AK_ALLOC_WITH_KMALLOC;

    RuneAtkTree(WebView::AccessibilityTreeManager&, Function<void(i64, String, WebView::AccessibilityActionValue)> action);
    ~RuneAtkTree();

    AtkObject* root() const;
    void update();
    void set_geometry(Gfx::IntRect viewport_logical, double zoom);
    void set_focused(bool);

    WebView::AccessibilityTreeManager const& manager() const { return m_manager; }
    Gfx::IntRect viewport_logical() const { return m_viewport_logical; }
    double zoom() const { return m_zoom; }
    bool is_focused() const { return m_focused; }
    RuneAtkObject* focused_object() const { return m_last_focused; }

    RuneAtkObject* object_for_node(i64 node_id);
    RuneAtkObject* existing_object_for_node(i64 node_id) const;
    void perform_action(i64 node_id, String action, WebView::AccessibilityActionValue value);

private:
    void sync_focus();
    void retire_object(RuneAtkObject*);
    void update_object_notifications(RuneAtkObject*, WebView::AccessibilityNodeData const*, HashMap<i64, RuneAtkObject*> const& retired_objects);

    WebView::AccessibilityTreeManager& m_manager;
    Function<void(i64, String, WebView::AccessibilityActionValue)> m_action;

    RuneAtkObject* m_root { nullptr };
    RuneAtkObject* m_last_focused { nullptr };
    HashMap<i64, RuneAtkObject*> m_objects;

    Gfx::IntRect m_viewport_logical;
    double m_zoom { 1.0 };
    bool m_focused { false };
    bool m_was_visible { false };
    u64 m_last_generation { 0 };
    bool m_has_synced_generation { false };
};

}
