#pragma once

#include <AK/Function.h>
#include <AK/OwnPtr.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>

#include <Hub/HubServerEndpoint.h>

namespace Ladybird {

class RuneAccessibility {
public:
    explicit RuneAccessibility(HubServerEndpoint::Proxy&);
    ~RuneAccessibility();
    void start();
    Function<void()> on_enabled;
    Function<void(u64, u64, bool)> on_control;
    bool enabled() const;
    struct Pane {
        u64 id;
        Gfx::IntRect rect;
        double zoom;
        bool focused;
    };
    void update(u64 window, String const& title, bool active, ReadonlySpan<Pane>, uint8_t* ui);
    void remove_window(u64);
    void receive(u64, u64 sequence, WebView::EncodedAccessibilityTree const&);
    void change(u64, u64 base, u64 sequence, WebView::EncodedAccessibilityTreeDelta const&);
    void focus(u64, i64 node);

private:
    struct Impl;
    OwnPtr<Impl> m_impl;
};

}
