/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <LibGfx/Rect.h>

struct wl_display;
struct wl_seat;
struct wl_surface;
struct zwp_text_input_v3;

namespace Ladybird {

class RuneIME : public Weakable<RuneIME> {
    AK_MAKE_NONCOPYABLE(RuneIME);
    AK_MAKE_NONMOVABLE(RuneIME);

public:
    AK_ALLOC_WITH_KMALLOC;

    RuneIME() = default;
    ~RuneIME();

    void open(wl_display*, wl_seat*, wl_surface*);
    void close();

    // target: 0 = disable, 1 = Chrome, 2 = DevTools, >2 = web (id + 3).
    void set_state(u64 target, bool sensitive, Gfx::IntRect caret, String before = {}, String after = {});

    // cursor_begin / cursor_end are UTF-8 byte indices into text, or -1 when hidden/cleared.
    Function<void(u64, String, i32, i32)> on_preedit;
    // replacement_start / replacement_length are UTF-16 code-unit offsets relative to the cursor.
    Function<void(u64, String, i32, i32)> on_commit;

private:
    void clear_pending();
    void sync();

    void handle_enter(wl_surface*);
    void handle_leave(wl_surface*);
    void handle_preedit_string(char const* text, i32 cursor_begin, i32 cursor_end);
    void handle_commit_string(char const* text);
    void handle_delete_surrounding_text(u32 before_length, u32 after_length);
    void handle_done(u32 serial);

    wl_display* m_display { nullptr };
    wl_surface* m_surface { nullptr };
    zwp_text_input_v3* m_input { nullptr };

    u64 m_desired_target { 0 };
    bool m_desired_sensitive { false };
    Gfx::IntRect m_desired_caret;
    String m_desired_before;
    String m_desired_after;
    bool m_dirty { false };

    bool m_entered { false };
    bool m_active { false };
    u64 m_active_target { 0 };
    bool m_active_sensitive { false };
    String m_sent_before;
    String m_sent_after;
    u32 m_serial { 0 };
    u32 m_activation_serial { 0 };
    bool m_composing { false };
    bool m_in_ime_callback { false };
    bool m_ime_change_pending { false };
    bool m_change_from_ime { false };

    bool m_has_pending_preedit { false };
    String m_pending_preedit;
    i32 m_pending_cursor_begin { 0 };
    i32 m_pending_cursor_end { 0 };
    bool m_has_pending_commit { false };
    String m_pending_commit;
    u32 m_pending_delete_before { 0 };
    u32 m_pending_delete_after { 0 };
};

}
