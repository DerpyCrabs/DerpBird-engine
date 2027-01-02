#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <LibCore/Forward.h>
#include <LibWebCommon/Clipboard/SystemClipboard.h>
#include <LibWebCommon/Page/InputEvent.h>

struct wl_compositor;
struct wl_cursor_theme;
struct wl_data_device;
struct wl_data_device_manager;
struct wl_data_offer;
struct wl_data_source;
struct wl_display;
struct wl_keyboard;
struct wl_pointer;
struct wl_seat;
struct wl_shm;
struct wl_surface;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace Ladybird {

class RuneInput {
    AK_MAKE_NONCOPYABLE(RuneInput);
    AK_MAKE_NONMOVABLE(RuneInput);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr u32 MOD_SHIFT = 1u;
    static constexpr u32 MOD_CTRL = 2u;
    static constexpr u32 MOD_ALT = 4u;
    static constexpr u32 MOD_META = 8u;

    static constexpr u32 BUTTON_LEFT = 0u;
    static constexpr u32 BUTTON_MIDDLE = 1u;
    static constexpr u32 BUTTON_RIGHT = 2u;
    static constexpr u32 BUTTON_OTHER = 3u;
    static constexpr u32 BUTTON_BACK = 8u;
    static constexpr u32 BUTTON_FORWARD = 9u;

    RuneInput();
    ~RuneInput();

    ErrorOr<void> open(wl_display*, wl_surface*);
    void close();

    void copy(String const&);
    u64 clipboard_epoch() const { return m_selection_generation; }
    bool copy_password(String const&, u64 epoch);
    void copy_item(Web::Clipboard::SystemClipboardItem const&);
    void paste(Function<void(String)>);
    void paste_item(Function<void(Web::Clipboard::SystemClipboardItem)>);
    bool start_file_drag(ByteString const& absolute_path);
    bool start_tab_drag();
    enum class TabDrag { Motion, Leave, Drop };
    Function<bool(TabDrag, float, float)> on_tab_drag;
    void set_cursor(u32 shape);

    wl_pointer* pointer() const { return m_pointer; }
    float pointer_x() const { return m_pointer_x; }
    float pointer_y() const { return m_pointer_y; }
    u32 modifiers() const { return m_mods; }
    void hide_pointer(bool hidden)
    {
        if (m_pointer_hidden == hidden)
            return;
        m_pointer_hidden = hidden;
        apply_cursor();
    }
    wl_seat* seat() const { return m_seat; }
    u32 serial() const { return m_serial; }

    Function<void(u32 evdev, u32 sym, bool down, bool repeat, u32 mods, String text)> on_key;
    Function<void(float x, float y, u32 mods)> on_move;
    Function<void(float x, float y, u32 button, bool down, u32 mods)> on_button;
    struct WheelEvent {
        float dx { 0 };
        float dy { 0 };
        Web::WheelDeltaPrecision precision { Web::WheelDeltaPrecision::Discrete };
        Web::ScrollGesturePhase phase { Web::ScrollGesturePhase::None };

        void apply_to(Web::MouseEvent&) const;
    };
    Function<void(float x, float y, WheelEvent, u32 mods)> on_wheel;
    Function<void()> on_leave;
    Function<void(bool active)> on_focus;
    Function<void()> on_drag_finished;
    Function<u64(float x, float y)> drop_target;
    Function<void(u64 target, float x, float y, String uri_list)> on_drop;

private:
    struct ClipboardEntry {
        String name;
        ByteBuffer bytes;
        bool sensitive { false };
    };

    struct SendTransfer;
    struct ReceiveTransfer;
    struct ItemReceiveTransfer;
    struct DropReceiveTransfer;

    struct WheelFrame {
        float pixels[2] { 0.0f, 0.0f };
        float steps[2] { 0.0f, 0.0f };
        float high_res[2] { 0.0f, 0.0f };
        Optional<u32> source;
        u32 stopped_axes { 0 };

        void reset();
        bool take(bool shift, float& dx, float& dy);
    };

    void handle_seat_capabilities(u32 caps);
    void release_pointer();
    void reset_drag_state();
    bool start_drag(char const* mime, ByteBuffer payload);
    void release_drag_offer();
    void update_drag_acceptance(bool force_send);
    void handle_drag_drop();
    void release_keyboard();
    void load_keymap(u32 format, int fd, u32 size);
    void emit_key(u32 evdev, bool down, bool repeat);
    void stop_repeat();
    void flush_wheel();
    void apply_cursor();
    void commit_pending_copy();
    void finish_file_drag(bool notify);
    void forget_password();
    ClipboardEntry const* find_clipboard_entry_for_send(char const* mime_type) const;
    ByteString best_plain_text_mime() const;
    Web::Clipboard::SystemClipboardItem build_local_clipboard_item() const;
    void start_send(int fd, ReadonlyBytes payload, bool sensitive = false);
    void finish_send(SendTransfer*);
    void finish_receive(ReceiveTransfer*, bool ok);
    void start_next_item_receive(ItemReceiveTransfer*);
    void complete_item_receive_step(ItemReceiveTransfer*, bool ok);
    void finish_item_receive(ItemReceiveTransfer*);
    void finish_drop_receive(DropReceiveTransfer*, bool ok);

    u32 resolve_shortcut_sym(u32 keycode, u32 sym, u32 mods) const;
    static u32 map_linux_button(u32 linux_button);

    wl_display* m_display { nullptr };
    wl_surface* m_surface { nullptr };
    wl_compositor* m_compositor { nullptr };
    wl_shm* m_shm { nullptr };
    wl_seat* m_seat { nullptr };
    wl_pointer* m_pointer { nullptr };
    wl_keyboard* m_keyboard { nullptr };
    wl_data_device_manager* m_data_device_manager { nullptr };
    wl_data_device* m_data_device { nullptr };
    wl_data_source* m_data_source { nullptr };
    wl_data_source* m_drag_source { nullptr };
    wl_data_offer* m_drag_offer { nullptr };
    wl_data_offer* m_incoming_offer { nullptr };
    wl_data_offer* m_selection_offer { nullptr };

    wl_cursor_theme* m_cursor_theme { nullptr };
    wl_surface* m_cursor_surface { nullptr };
    bool m_pointer_hidden { false };
    u32 m_cursor_shape { 0u };
    u32 m_pointer_serial { 0u };
    bool m_pointer_entered { false };
    bool m_primary_button_pressed { false };
    u32 m_primary_press_serial { 0u };
    float m_pointer_x { 0.0f };
    float m_pointer_y { 0.0f };
    WheelFrame m_wheel {};
    u32 m_scrolling_axes { 0 };

    xkb_context* m_xkb_context { nullptr };
    xkb_keymap* m_xkb_keymap { nullptr };
    xkb_state* m_xkb_state { nullptr };
    bool m_keyboard_entered { false };
    u32 m_mods { 0u };
    u32 m_serial { 0u };

    i32 m_repeat_rate { 0 };
    i32 m_repeat_delay { 0 };
    u32 m_repeat_evdev { 0u };
    bool m_repeat_active { false };
    RefPtr<Core::Timer> m_repeat_timer;
    RefPtr<Core::Timer> m_password_expiry;

    Vector<ByteString> m_incoming_mimes;
    u32 m_incoming_source_actions { 0u };
    bool m_incoming_has_source_actions { false };
    u32 m_incoming_action { 0u };
    Vector<ByteString> m_selection_mimes;
    u64 m_selection_generation { 0u };
    Vector<ClipboardEntry> m_clipboard_entries;
    bool m_copy_pending { false };
    ByteBuffer m_drag_uri_list;
    u32 m_drag_serial { 0u };
    float m_drag_x { 0.0f };
    float m_drag_y { 0.0f };
    u64 m_drag_target { 0u };
    bool m_drag_surface_matches { false };
    bool m_drag_accepted { false };
    u32 m_drag_source_actions { 0u };
    bool m_drag_has_source_actions { false };
    u32 m_drag_action { 0u };
    Vector<ByteString> m_drag_mimes;
    ByteString m_drag_uri_list_mime;
    Vector<OwnPtr<SendTransfer>> m_active_sends;
    Vector<OwnPtr<ReceiveTransfer>> m_active_receives;
    Vector<OwnPtr<ItemReceiveTransfer>> m_active_item_receives;
    Vector<OwnPtr<DropReceiveTransfer>> m_active_drop_receives;
};

}
