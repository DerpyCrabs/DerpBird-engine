/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibCore/Notifier.h>
#include <LibCore/Timer.h>
#include <LibGfx/Rect.h>

struct wl_callback;
struct wl_compositor;
struct wl_display;
struct wl_output;
struct wl_registry;
struct wl_seat;
struct wl_surface;
struct xdg_activation_token_v1;
struct xdg_activation_v1;
struct xdg_surface;
struct xdg_toplevel;
struct xdg_wm_base;

namespace Ladybird {

class WaylandRegistry;

class RuneWindow : public Weakable<RuneWindow> {
    AK_MAKE_NONCOPYABLE(RuneWindow);
    AK_MAKE_NONMOVABLE(RuneWindow);

public:
    AK_ALLOC_WITH_KMALLOC;
    enum class ResizeEdge : u32 {
        None = 0,
        Top = 1,
        Bottom = 2,
        Left = 4,
        TopLeft = 5,
        BottomLeft = 6,
        Right = 8,
        TopRight = 9,
        BottomRight = 10,
    };

    RuneWindow();
    ~RuneWindow();

    ErrorOr<void> connect_display();
    ErrorOr<void> open(int initial_width = 0, int initial_height = 0, bool initially_maximized = false);
    void close();

    wl_display* display() const { return m_display; }
    wl_surface* surface() const { return m_surface; }
    wl_compositor* compositor() const { return m_compositor; }
    xdg_toplevel* toplevel() const { return m_xdg_toplevel; }

    int width() const { return m_width; }
    int height() const { return m_height; }
    struct Screen {
        Gfx::IntRect pixels {};
        int scale { 1 };
        double refresh_rate { 60 };
        u64 display_id { 0 };
    };
    Vector<Screen> screens() const;
    Optional<u64> display_id() const;
    Function<void()> on_screens_changed;
    float scale() const { return m_scale; }
    bool is_configured() const { return m_configured; }
    bool is_focused() const { return m_focused; }
    bool is_suspended() const { return m_suspended; }
    void note_page_frame();
    bool is_fullscreen() const { return m_fullscreen; }
    bool is_maximized() const { return m_maximized; }
    bool is_resizing() const { return m_resizing; }

    void set_title(String const&);
    void set_app_id(String const&);
    void set_icon_name(WaylandRegistry&, char const*);
    void resize(int width, int height);
    void set_min_size(int width, int height);
    void set_max_size(int width, int height);
    void set_fullscreen(bool);
    void set_maximized(bool);
    void minimize();
    ResizeEdge resize_edges_for(float x, float y, int margin) const;
    static Optional<u32> cursor_for_resize_edges(ResizeEdge);
    void start_move(wl_seat*, u32 serial);
    void start_resize(wl_seat*, u32 serial, ResizeEdge);
    void activate_with_token(char const*);
    void activate_window(RuneWindow& target, wl_seat*, u32 serial);
    void flush();
    void dispatch_pending_events();
    void schedule_dispatch_pending();
    ErrorOr<void> wait_for_configure(AK::Duration timeout = AK::Duration::from_seconds(2));
    bool handle_display_disconnect();

    Function<void(int width, int height, float scale)> on_configure;
    Function<void()> on_close;
    Function<void()> on_display_lost;
    Function<void(bool)> on_focus;
    Function<void(bool)> on_suspended;

private:
    struct OutputEntry {
        u32 name { 0 };
        u32 version { 0 };
        wl_output* proxy { nullptr };
        i32 scale { 1 };
        Gfx::IntRect mode {};
        bool rotated { false };
        double refresh_rate { 60 };
    };

    struct PendingActivation;

    struct PendingConfigure {
        int width { 0 };
        int height { 0 };
        bool maximized { false };
        bool fullscreen { false };
        bool resizing { false };
        bool activated { false };
        bool suspended { false };
        u32 tiled_edges { 0 };
    };

    void dispatch_events();
    void display_lost();
    void update_scale();

    void handle_registry_global(wl_registry*, u32 name, char const* interface, u32 version);
    void handle_registry_global_remove(u32 name);
    void handle_surface_enter(wl_output*);
    void handle_surface_leave(wl_output*);
    void handle_surface_preferred_scale(i32 factor);
    void handle_output_scale(wl_output*, i32 factor);
    void handle_xdg_surface_configure(u32 serial);
    void watch_frame_delivery();
    void stop_watching_frame_delivery();
    void set_suspended(bool);
    void handle_xdg_toplevel_configure(int width, int height, bool maximized, bool fullscreen, bool resizing, bool activated);
    void handle_xdg_toplevel_configure_bounds(int width, int height);
    void handle_xdg_toplevel_close();
    void handle_activation_token_done(PendingActivation*, char const* token);

    wl_display* m_display { nullptr };
    wl_registry* m_registry { nullptr };
    wl_compositor* m_compositor { nullptr };
    wl_surface* m_surface { nullptr };
    xdg_wm_base* m_xdg_wm_base { nullptr };
    xdg_activation_v1* m_xdg_activation { nullptr };
    u32 m_xdg_activation_name { 0 };
    xdg_surface* m_xdg_surface { nullptr };
    xdg_toplevel* m_xdg_toplevel { nullptr };
    RefPtr<Core::Notifier> m_notifier;
    RefPtr<Core::Timer> m_visibility_timeout;
    wl_callback* m_visibility_frame { nullptr };
    MonotonicTime m_last_visibility_check {};
    bool m_has_suspend_state { false };
    Vector<OwnPtr<PendingActivation>> m_pending_activations;

    Vector<OutputEntry> m_outputs;
    Vector<wl_output*> m_entered_outputs;

    String m_title;
    String m_app_id;
    int m_default_width { 1280 };
    int m_default_height { 800 };
    int m_min_width { 0 };
    int m_min_height { 0 };
    int m_max_width { 0 };
    int m_max_height { 0 };
    int m_bounds_width { 0 };
    int m_bounds_height { 0 };

    int m_width { 0 };
    int m_height { 0 };
    float m_scale { 1.0f };
    bool m_has_preferred_scale { false };
    i32 m_preferred_scale { 1 };

    bool m_configured { false };
    bool m_focused { false };
    bool m_suspended { false };
    bool m_fullscreen { false };
    bool m_maximized { false };
    bool m_resizing { false };
    bool m_dispatch_pending_scheduled { false };
    u32 m_tiled_edges { 0 };
    PendingConfigure m_pending;


};

}
