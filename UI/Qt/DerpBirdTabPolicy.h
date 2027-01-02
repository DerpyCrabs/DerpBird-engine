#pragma once

#include <algorithm>
#include <span>

namespace Ladybird::TabPolicy {

struct TabNode {
    int id { 0 };
    int tree_parent { 0 };
    int split_partner { 0 };
    int script_parent { 0 };
    int return_opener { 0 };
    bool activated_on_open { false };
    bool pinned { false };
};

// Choose the next active tab within the current workspace (ordered visually)
// when the active tab at `closing_index` closes. Returns -1 when no tab
// remains in the workspace.
inline int successor_index_for_close(std::span<TabNode const> workspace_tabs, int closing_index, std::span<int const> active_batch_children = {})
{
    auto count = static_cast<int>(workspace_tabs.size());
    if (closing_index < 0 || closing_index >= count || count <= 1)
        return -1;

    auto find_index = [&](int id) -> int {
        if (!id)
            return -1;
        for (int i = 0; i < count; ++i) {
            if (i != closing_index && workspace_tabs[i].id == id)
                return i;
        }
        return -1;
    };

    auto const& closing = workspace_tabs[closing_index];

    // 1. Closing half of a split view always leaves its partner active.
    if (auto index = find_index(closing.split_partner); index >= 0)
        return index;

    // 2. Userscript GM_openInTab({ setParent: true }) explicit return target.
    if (auto index = find_index(closing.script_parent); index >= 0)
        return index;

    // 3. If the closing tab opened background tabs in the current uninterrupted
    //    batch, advance into the first visual one (reading queue).
    if (!active_batch_children.empty()) {
        for (int i = 0; i < count; ++i) {
            if (i != closing_index && std::find(active_batch_children.begin(), active_batch_children.end(), workspace_tabs[i].id) != active_batch_children.end())
                return i;
        }
    }

    // 4. Foreground return-to-opener (Chrome/Firefox rule): when a tab was opened
    //    in the foreground from `return_opener` and the user did not switch away
    //    manually, closing it returns immediately to its opener even when that
    //    opener already has older children.
    if (closing.activated_on_open) {
        if (auto index = find_index(closing.return_opener); index >= 0)
            return index;
    }

    // 5. Closing a parent tab selects its first visual child (anywhere in workspace).
    if (closing.id) {
        for (int i = 0; i < count; ++i) {
            if (i != closing_index && workspace_tabs[i].tree_parent == closing.id)
                return i;
        }
    }

    // 6. Closing a child inside a group stays inside the group in visual order:
    //    next visual sibling -> previous visual sibling -> parent tab.
    if (closing.tree_parent) {
        for (int i = closing_index + 1; i < count; ++i) {
            if (workspace_tabs[i].tree_parent == closing.tree_parent)
                return i;
        }
        for (int i = closing_index - 1; i >= 0; --i) {
            if (workspace_tabs[i].tree_parent == closing.tree_parent)
                return i;
        }
        if (auto index = find_index(closing.tree_parent); index >= 0)
            return index;
    }

    // 7. Standard browser fallback: right/down visual neighbor, then left/up.
    if (closing_index + 1 < count)
        return closing_index + 1;
    if (closing_index - 1 >= 0)
        return closing_index - 1;
    return -1;
}

// Compute the workspace-local target index for Ctrl+1..8 (slot 0..7) and
// Ctrl+9 (slot == -1 -> last tab). Returns -1 when out of range (Chrome/Firefox
// ignore Ctrl+4..8 when fewer tabs exist rather than clamping to the last tab).
inline int shortcut_target_index(int workspace_tab_count, int slot)
{
    if (workspace_tab_count <= 0)
        return -1;
    if (slot < 0)
        return workspace_tab_count - 1;
    if (slot < workspace_tab_count)
        return slot;
    return -1;
}

} // namespace Ladybird::TabPolicy
