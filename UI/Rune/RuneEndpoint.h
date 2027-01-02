#pragma once

#include <Hub/HubClientEndpoint.h>

namespace Ladybird {

static constexpr bool RUNE_DEBUG = false;

class RuneEndpoint : public HubClientEndpoint::Stub {
protected:
    virtual void app_update_tabs_display() override { dbgln_if(RUNE_DEBUG, "Hub: app_update_tabs_display"); }
    virtual void app_display_update_check_result(WebView::UpdateCheckResult::Kind, Optional<String>, Optional<URL::URL>, WebView::InstallMethod, WebView::UpdateCheckTrigger) override { dbgln_if(RUNE_DEBUG, "Hub: app_display_update_check_result"); }
    virtual void view_request_dictionary_lookup(u64, WebView::DictionaryLookup, Gfx::IntPoint) override { dbgln_if(RUNE_DEBUG, "Hub: view_request_dictionary_lookup"); }
    virtual void view_update_zoom(u64) override { dbgln_if(RUNE_DEBUG, "Hub: view_update_zoom"); }
    virtual void view_navigation_load_start(u64, URL::URL) override { dbgln_if(RUNE_DEBUG, "Hub: view_navigation_load_start"); }
    virtual void view_navigation_load_finish(u64, URL::URL) override { dbgln_if(RUNE_DEBUG, "Hub: view_navigation_load_finish"); }
    virtual void page_host_set_remote_layer(u64, Compositing::RemoteLayerHostHandle) override { dbgln_if(RUNE_DEBUG, "Hub: page_host_set_remote_layer"); }
    virtual void page_host_did_hold_synchronized_resize_frame(u64, u64) override { dbgln_if(RUNE_DEBUG, "Hub: page_host_did_hold_synchronized_resize_frame"); }
    virtual void page_host_did_commit_synchronized_resize(u64, u64) override { dbgln_if(RUNE_DEBUG, "Hub: page_host_did_commit_synchronized_resize"); }
    virtual void view_single_word_host_resolved(u64, u64, URL::URL) override { dbgln_if(RUNE_DEBUG, "Hub: view_single_word_host_resolved"); }
    virtual void view_load_start(u64) override { dbgln_if(RUNE_DEBUG, "Hub: view_load_start"); }
    virtual void view_title_change(u64, Utf16String) override { dbgln_if(RUNE_DEBUG, "Hub: view_title_change"); }
    virtual void view_loading_state_change(u64, bool) override { dbgln_if(RUNE_DEBUG, "Hub: view_loading_state_change"); }
    virtual void view_input_method_state_change(u64) override { dbgln_if(RUNE_DEBUG, "Hub: view_input_method_state_change"); }
    virtual void view_content_blocking_change(u64, WebView::ContentBlockingSnapshot) override { dbgln_if(RUNE_DEBUG, "Hub: view_content_blocking_change"); }
    virtual void view_reposition_window(u64, Gfx::IntPoint) override { dbgln_if(RUNE_DEBUG, "Hub: view_reposition_window"); }
    virtual void view_page_background_color_change(u64, Gfx::Color) override { dbgln_if(RUNE_DEBUG, "Hub: view_page_background_color_change"); }
    virtual void view_performance_stats(u64, WebView::TabPerformanceStats) override { dbgln_if(RUNE_DEBUG, "Hub: view_performance_stats"); }
    virtual void view_compositor_layers_change(u64, Compositing::CompositorLayersDescription) override { dbgln_if(RUNE_DEBUG, "Hub: view_compositor_layers_change"); }
};

}
