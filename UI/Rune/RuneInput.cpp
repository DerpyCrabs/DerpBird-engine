#include "RuneInput.h"
#include <AK/Memory.h>
#include <AK/Random.h>
extern "C" {
#include "derpbird_ui.h"
}

#include <AK/Optional.h>
#include <AK/Time.h>
#include <AK/Utf8View.h>
#include <LibCore/Notifier.h>
#include <LibCore/Timer.h>
#include <LibWebCommon/MimeSniff/MimeType.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
#include <wayland-client.h>
#pragma GCC diagnostic pop

namespace Ladybird {

namespace {

constexpr size_t MAX_CLIPBOARD_BYTES = 16 * 1024 * 1024;
constexpr size_t MAX_CLIPBOARD_TOTAL_BYTES = 32 * 1024 * 1024;
constexpr size_t MAX_DROP_URI_LIST_BYTES = 1024 * 1024;
constexpr size_t MAX_CLIPBOARD_REPRESENTATIONS = 16;
constexpr size_t MAX_OFFERED_MIMES = 64;
constexpr size_t MAX_MIME_LENGTH = 256;
constexpr size_t MAX_ACTIVE_TRANSFERS = 16;
constexpr int CLIPBOARD_TIMEOUT_MS = 5000;
constexpr int DROP_TIMEOUT_MS = 5000;

constexpr char const* MIME_UTF8 = "text/plain;charset=utf-8";
constexpr char const* MIME_PLAIN = "text/plain";
constexpr char const* MIME_LEGACY = "UTF8_STRING";
constexpr char const* MIME_HTML = "text/html";
constexpr char const* MIME_HTML_UTF8 = "text/html;charset=utf-8";
constexpr char const* MIME_PNG = "image/png";
constexpr char const* MIME_URI_LIST = "text/uri-list";
static ByteString const& tab_mime()
{
    static auto const mime = ByteString::formatted("application/x-derpbird-tab-{}", AK::generate_random_uuid());
    return mime;
}

bool is_uri_path_unreserved(u8 byte)
{
    return (byte >= 'A' && byte <= 'Z')
        || (byte >= 'a' && byte <= 'z')
        || (byte >= '0' && byte <= '9')
        || byte == '-' || byte == '.' || byte == '_' || byte == '~'
        || byte == '/';
}

ErrorOr<ByteBuffer> build_file_uri_list(ByteString const& absolute_path)
{
    if (absolute_path.is_empty() || absolute_path[0] != '/')
        return Error::from_errno(EINVAL);

    auto bytes = absolute_path.bytes();
    for (u8 b : bytes) {
        if (b == 0)
            return Error::from_errno(EINVAL);
    }

    constexpr char hex[] = "0123456789ABCDEF";
    ByteBuffer out;
    TRY(out.try_ensure_capacity(7 + bytes.size() + 2));
    TRY(out.try_append("file://"sv.bytes()));
    for (u8 b : bytes) {
        if (is_uri_path_unreserved(b)) {
            TRY(out.try_append(b));
        } else {
            u8 encoded[3] { '%', static_cast<u8>(hex[(b >> 4) & 0x0Fu]), static_cast<u8>(hex[b & 0x0Fu]) };
            TRY(out.try_append(encoded, sizeof(encoded)));
        }
    }
    TRY(out.try_append("\r\n"sv.bytes()));
    return out;
}

ByteString find_uri_list_mime(Vector<ByteString> const& mimes)
{
    for (auto const& mime : mimes) {
        if (mime == MIME_URI_LIST)
            return mime;
    }
    for (auto const& mime : mimes) {
        auto parsed = Web::MimeSniff::MimeType::parse(mime.view());
        if (parsed.has_value() && parsed->essence() == "text/uri-list"sv)
            return mime;
    }
    return {};
}

bool is_valid_uri_list(ReadonlyBytes bytes, String& out_uri_list)
{
    if (bytes.is_empty())
        return false;
    for (u8 b : bytes) {
        if (b == 0)
            return false;
    }
    auto parsed = String::from_utf8(StringView { bytes });
    if (parsed.is_error())
        return false;

    bool has_uri = false;
    auto view = parsed.value().bytes_as_string_view();
    size_t start = 0;
    while (start < view.length()) {
        size_t end = view.find('\n', start).value_or(view.length());
        auto line = view.substring_view(start, end - start);
        if (line.ends_with('\r'))
            line = line.substring_view(0, line.length() - 1);
        auto trimmed = line.trim_whitespace();
        if (!trimmed.is_empty() && !trimmed.starts_with('#')) {
            has_uri = true;
            break;
        }
        start = end < view.length() ? end + 1 : view.length();
    }
    if (!has_uri)
        return false;

    out_uri_list = parsed.release_value();
    return true;
}

enum class ReceiveSlotKind : u8 {
    PlainText,
    Html,
    Png,
};

struct ReceiveCandidate {
    ByteString mime;
    int rank { 0 };
    bool validate_utf8 { false };
};

struct ReceiveSlot {
    ReceiveSlotKind kind;
    Vector<ReceiveCandidate> candidates;
    size_t candidate_index { 0 };
    Optional<ByteString> fallback_invalid_utf8;
    bool saw_empty_ok { false };
};

String slot_mime_name(ReceiveSlotKind kind)
{
    switch (kind) {
    case ReceiveSlotKind::PlainText:
        return "text/plain"_string;
    case ReceiveSlotKind::Html:
        return "text/html"_string;
    case ReceiveSlotKind::Png:
        return "image/png"_string;
    }
    return "text/plain"_string;
}

int plain_text_mime_rank(char const* mime)
{
    if (!mime || !*mime)
        return 0;
    if (std::strcmp(mime, MIME_UTF8) == 0)
        return 5;
    if (std::strcmp(mime, MIME_LEGACY) == 0)
        return 3;

    auto parsed = Web::MimeSniff::MimeType::parse(StringView { mime, std::strlen(mime) });
    if (!parsed.has_value() || parsed->essence() != "text/plain"sv)
        return 0;

    if (auto charset = parsed->parameters().get("charset"sv); charset.has_value()) {
        if (charset->equals_ignoring_ascii_case("utf-8"sv))
            return 4;
        return 1;
    }
    return 2;
}

int html_mime_rank(char const* mime)
{
    if (!mime || !*mime)
        return 0;
    if (std::strcmp(mime, MIME_HTML_UTF8) == 0)
        return 4;

    auto parsed = Web::MimeSniff::MimeType::parse(StringView { mime, std::strlen(mime) });
    if (!parsed.has_value() || parsed->essence() != "text/html"sv)
        return 0;

    if (auto charset = parsed->parameters().get("charset"sv); charset.has_value()) {
        if (charset->equals_ignoring_ascii_case("utf-8"sv))
            return 3;
        return 1;
    }
    return 2;
}

int png_mime_rank(char const* mime)
{
    if (!mime || !*mime)
        return 0;
    if (std::strcmp(mime, MIME_PNG) == 0)
        return 2;

    auto parsed = Web::MimeSniff::MimeType::parse(StringView { mime, std::strlen(mime) });
    if (parsed.has_value() && parsed->essence() == "image/png"sv)
        return 1;
    return 0;
}

void append_sorted_candidate(Vector<ReceiveCandidate>& candidates, ByteString const& mime, int rank, bool validate_utf8)
{
    size_t insert_at = candidates.size();
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (rank > candidates[i].rank) {
            insert_at = i;
            break;
        }
    }
    candidates.insert(insert_at, ReceiveCandidate { mime, rank, validate_utf8 });
}

bool set_nonblocking(int fd)
{
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// A Wayland clipboard reader may disappear after POLLOUT. Suppress SIGPIPE only
// on the calling thread while preserving any pre-existing block mask.
ssize_t pipe_write_nosigpipe(int fd, u8 const* data, size_t size)
{
    sigset_t mask;
    sigset_t prior;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &mask, &prior) != 0)
        return -1;

    ssize_t written = ::write(fd, data, size);
    int saved_errno = errno;

    if (!sigismember(&prior, SIGPIPE)) {
        if (written < 0 && saved_errno == EPIPE) {
            timespec zero { 0, 0 };
            while (sigtimedwait(&mask, nullptr, &zero) < 0 && errno == EINTR) { }
        }
        pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
    }

    errno = saved_errno;
    return written;
}

char const* cursor_name_primary(u32 shape)
{
    switch (shape) {
    case 1u: return "hand2";
    case 2u: return "xterm";
    case 3u: return "grab";
    case 4u: return "sb_v_double_arrow";
    case 5u: return "sb_h_double_arrow";
    case 6u: return "zoom-in";
    case 7u: return "grabbing";
    case 8u: return "nwse-resize";
    case 9u: return "nesw-resize";
    default: return "left_ptr";
    }
}

char const* cursor_name_alt(u32 shape)
{
    switch (shape) {
    case 1u: return "pointer";
    case 2u: return "text";
    case 3u: return "hand1";
    case 4u: return "ns-resize";
    case 5u: return "ew-resize";
    case 6u: return "plus";
    case 7u: return "closedhand";
    case 8u: return "size_fdiag";
    case 9u: return "size_bdiag";
    default: return "default";
    }
}

int configured_cursor_size()
{
    if (auto const* env = std::getenv("XCURSOR_SIZE"); env && *env) {
        char* end = nullptr;
        long parsed = std::strtol(env, &end, 10);
        if (end != env && parsed >= 8 && parsed <= 128)
            return static_cast<int>(parsed);
    }
    return 24;
}

float wheel_pixels(float distance, float discrete, float detents)
{
    constexpr float pixels_per_notch = 120.0f;
    if (detents != 0.0f)
        return detents * pixels_per_notch;
    if (discrete != 0.0f)
        return discrete * pixels_per_notch;
    return distance;
}

struct RegistryGlobals {
    wl_compositor* compositor { nullptr };
    wl_shm* shm { nullptr };
    wl_seat* seat { nullptr };
    wl_data_device_manager* data_device_manager { nullptr };
};

void on_registry_global(void* data, wl_registry* registry, u32 name, char const* interface, u32 version)
{
    auto& globals = *static_cast<RegistryGlobals*>(data);
    if (version == 0)
        return;

    if (!globals.compositor && std::strcmp(interface, wl_compositor_interface.name) == 0) {
        u32 bind_ver = version < 6u ? version : 6u;
        globals.compositor = static_cast<wl_compositor*>(wl_registry_bind(registry, name, &wl_compositor_interface, bind_ver));
    } else if (!globals.shm && std::strcmp(interface, wl_shm_interface.name) == 0) {
        globals.shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1u));
    } else if (!globals.seat && std::strcmp(interface, wl_seat_interface.name) == 0) {
        u32 bind_ver = version < 8u ? version : 8u;
        globals.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, bind_ver));
    } else if (!globals.data_device_manager && std::strcmp(interface, wl_data_device_manager_interface.name) == 0) {
        u32 bind_ver = version < 3u ? version : 3u;
        globals.data_device_manager = static_cast<wl_data_device_manager*>(wl_registry_bind(registry, name, &wl_data_device_manager_interface, bind_ver));
    }
}

void on_registry_global_remove(void*, wl_registry*, u32) { }

constexpr wl_registry_listener s_registry_listener {
    .global = on_registry_global,
    .global_remove = on_registry_global_remove,
};

}

struct RuneInput::SendTransfer {
    AK_ALLOC_WITH_KMALLOC;

    int fd { -1 };
    ByteBuffer bytes;
    size_t offset { 0 };
    bool sensitive { false };
    RefPtr<Core::Notifier> notifier;
    RefPtr<Core::Timer> timer;

    ~SendTransfer()
    {
        if (timer)
            timer->stop();
        if (notifier)
            notifier->set_enabled(false);
        if (fd >= 0)
            ::close(fd);
        if (sensitive && !bytes.is_empty())
            secure_zero(bytes.data(), bytes.size());
    }
};

struct RuneInput::ReceiveTransfer {
    AK_ALLOC_WITH_KMALLOC;

    int fd { -1 };
    Vector<u8> bytes;
    Function<void(String)> callback;
    RefPtr<Core::Notifier> notifier;
    RefPtr<Core::Timer> timer;

    ~ReceiveTransfer()
    {
        if (timer)
            timer->stop();
        if (notifier)
            notifier->set_enabled(false);
        if (fd >= 0)
            ::close(fd);
    }
};

struct RuneInput::ItemReceiveTransfer {
    AK_ALLOC_WITH_KMALLOC;

    u64 offer_generation { 0u };
    AK::MonotonicTime deadline;
    Vector<ReceiveSlot> slots;
    size_t slot_index { 0 };
    size_t total_bytes { 0 };
    int fd { -1 };
    Vector<u8> bytes;
    Web::Clipboard::SystemClipboardItem result;
    Function<void(Web::Clipboard::SystemClipboardItem)> callback;
    RefPtr<Core::Notifier> notifier;
    RefPtr<Core::Timer> timer;

    ~ItemReceiveTransfer()
    {
        if (timer)
            timer->stop();
        if (notifier)
            notifier->set_enabled(false);
        if (fd >= 0)
            ::close(fd);
    }
};

struct RuneInput::DropReceiveTransfer {
    AK_ALLOC_WITH_KMALLOC;

    wl_data_offer* offer { nullptr };
    u64 target { 0u };
    float x { 0.0f };
    float y { 0.0f };
    int fd { -1 };
    Vector<u8> bytes;
    RefPtr<Core::Notifier> notifier;
    RefPtr<Core::Timer> timer;

    ~DropReceiveTransfer()
    {
        if (timer)
            timer->stop();
        if (notifier)
            notifier->set_enabled(false);
        if (fd >= 0)
            ::close(fd);
        if (offer)
            wl_data_offer_destroy(offer);
    }
};

void RuneInput::WheelFrame::reset()
{
    *this = {};
}

void RuneInput::WheelEvent::apply_to(Web::MouseEvent& event) const
{
    // Same axis-unit to pixel conversion as Qt's Wayland backend, before
    // scaling by page zoom. Physical wheels remain 120 pixels per notch.
    auto gain = precision == Web::WheelDeltaPrecision::Precise ? 4.0 : 1.0;
    event.wheel_delta_x = dx * gain;
    event.wheel_delta_y = dy * gain;
    event.wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_x, precision);
    event.wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_y, precision);
    event.wheel_delta_precision = precision;
    event.scroll_gesture_phase = phase;
}

bool RuneInput::WheelFrame::take(bool shift, float& dx, float& dy)
{
    float x = wheel_pixels(pixels[1], steps[1], high_res[1]);
    float y = wheel_pixels(pixels[0], steps[0], high_res[0]);
    reset();
    if (x == 0.0f && y == 0.0f)
        return false;
    if (shift && x == 0.0f) {
        dx = y;
        dy = 0.0f;
    } else {
        dx = x;
        dy = y;
    }
    return true;
}

RuneInput::RuneInput() = default;

RuneInput::~RuneInput()
{
    // Seat capability changes notify the owner. During destruction its UI
    // and other callback targets may already have been released.
    on_leave = nullptr;
    on_focus = nullptr;
    on_drag_finished = nullptr;
    on_tab_drag = nullptr;
    drop_target = nullptr;
    on_drop = nullptr;
    m_active_receives.clear();
    m_active_item_receives.clear();
    close();
}

u32 RuneInput::map_linux_button(u32 linux_button)
{
    switch (linux_button) {
    case BTN_LEFT: return BUTTON_LEFT;
    case BTN_MIDDLE: return BUTTON_MIDDLE;
    case BTN_RIGHT: return BUTTON_RIGHT;
    case BTN_SIDE: return BUTTON_BACK;
    case BTN_EXTRA: return BUTTON_FORWARD;
    default: return BUTTON_OTHER;
    }
}

// Keep Latin shortcuts from the active keymap (including remapped layouts like Dvorak/Colemak).
// For non-Latin keysyms under Ctrl/Alt, ask XKB for the corresponding Latin keysym
// from another configured layout group in the user's own keymap instead of hardcoding QWERTY.
u32 RuneInput::resolve_shortcut_sym(u32 keycode, u32 sym, u32 mods) const
{
    if (!m_xkb_keymap || !(mods & (MOD_CTRL | MOD_ALT)) || (mods & MOD_META))
        return sym;
    if (sym < 0x100u || (sym >= 0xfe00u && sym < 0x01000000u))
        return sym;

    auto is_ascii_shortcut = [](xkb_keysym_t candidate) {
        return candidate >= 0x20u && candidate < 0x7fu;
    };
    auto try_level = [&](xkb_layout_index_t layout, xkb_level_index_t level) -> Optional<u32> {
        xkb_keysym_t const* syms = nullptr;
        int count = xkb_keymap_key_get_syms_by_level(m_xkb_keymap, keycode, layout, level, &syms);
        if (count == 1 && syms && is_ascii_shortcut(syms[0]))
            return syms[0];
        return {};
    };

    xkb_level_index_t preferred_level = (mods & MOD_SHIFT) ? 1u : 0u;
    xkb_layout_index_t layouts = xkb_keymap_num_layouts(m_xkb_keymap);
    for (xkb_layout_index_t layout = 0; layout < layouts; ++layout) {
        if (auto resolved = try_level(layout, preferred_level); resolved.has_value())
            return *resolved;
        if (preferred_level != 0u) {
            if (auto resolved = try_level(layout, 0u); resolved.has_value())
                return *resolved;
        }
    }
    return sym;
}

ErrorOr<void> RuneInput::open(wl_display* display, wl_surface* surface)
{
    close();
    if (!display || !surface)
        return Error::from_errno(EINVAL);

    auto* queue = wl_display_create_queue(display);
    if (!queue)
        return Error::from_errno(ENOMEM);

    auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
    if (!wrapper) {
        wl_event_queue_destroy(queue);
        return Error::from_errno(ENOMEM);
    }
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);

    auto* registry = wl_display_get_registry(wrapper);
    if (!registry) {
        wl_proxy_wrapper_destroy(wrapper);
        wl_event_queue_destroy(queue);
        return Error::from_errno(ENOMEM);
    }

    RegistryGlobals globals {};
    wl_registry_add_listener(registry, &s_registry_listener, &globals);
    int rc = wl_display_roundtrip_queue(display, queue);

    for (void* proxy : { static_cast<void*>(globals.compositor), static_cast<void*>(globals.shm),
             static_cast<void*>(globals.seat), static_cast<void*>(globals.data_device_manager) }) {
        if (proxy)
            wl_proxy_set_queue(static_cast<wl_proxy*>(proxy), nullptr);
    }

    wl_registry_destroy(registry);
    wl_proxy_wrapper_destroy(wrapper);
    wl_event_queue_destroy(queue);

    m_display = display;
    m_surface = surface;
    m_compositor = globals.compositor;
    m_shm = globals.shm;
    m_seat = globals.seat;
    m_data_device_manager = globals.data_device_manager;

    if (rc < 0 || !m_seat) {
        close();
        return Error::from_string_literal("Wayland compositor did not advertise wl_seat");
    }

    static wl_seat_listener const seat_listener {
        .capabilities = [](void* data, wl_seat*, u32 caps) {
            static_cast<RuneInput*>(data)->handle_seat_capabilities(caps);
        },
        .name = [](void*, wl_seat*, char const*) { },
    };
    wl_seat_add_listener(m_seat, &seat_listener, this);

    if (m_data_device_manager) {
        m_data_device = wl_data_device_manager_get_data_device(m_data_device_manager, m_seat);
        if (m_data_device) {
            static wl_data_offer_listener const offer_listener {
                .offer = [](void* data, wl_data_offer* offer, char const* mime_type) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!mime_type || !*mime_type)
                        return;
                    if (offer != self.m_incoming_offer && offer != self.m_drag_offer)
                        return;
                    auto& mimes = (offer == self.m_incoming_offer) ? self.m_incoming_mimes : self.m_drag_mimes;
                    if (mimes.size() >= MAX_OFFERED_MIMES)
                        return;
                    size_t len = ::strnlen(mime_type, MAX_MIME_LENGTH + 1);
                    if (len == 0 || len > MAX_MIME_LENGTH)
                        return;
                    ByteString offered { mime_type, len };
                    if (!mimes.contains_slow(offered)) {
                        mimes.append(move(offered));
                        if (offer == self.m_drag_offer && self.m_drag_uri_list_mime.is_empty()) {
                            self.m_drag_uri_list_mime = find_uri_list_mime(self.m_drag_mimes);
                            if (!self.m_drag_uri_list_mime.is_empty())
                                self.update_drag_acceptance(false);
                        }
                    }
                },
                .source_actions = [](void* data, wl_data_offer* offer, u32 source_actions) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (offer == self.m_incoming_offer) {
                        self.m_incoming_source_actions = source_actions;
                        self.m_incoming_has_source_actions = true;
                    } else if (offer == self.m_drag_offer) {
                        self.m_drag_source_actions = source_actions;
                        self.m_drag_has_source_actions = true;
                        self.update_drag_acceptance(false);
                    }
                },
                .action = [](void* data, wl_data_offer* offer, u32 dnd_action) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (offer == self.m_incoming_offer)
                        self.m_incoming_action = dnd_action;
                    else if (offer == self.m_drag_offer)
                        self.m_drag_action = dnd_action;
                },
            };
            static wl_data_device_listener const data_device_listener {
                .data_offer = [](void* data, wl_data_device*, wl_data_offer* offer) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (self.m_incoming_offer)
                        wl_data_offer_destroy(self.m_incoming_offer);
                    self.m_incoming_offer = offer;
                    self.m_incoming_mimes.clear();
                    self.m_incoming_source_actions = 0u;
                    self.m_incoming_has_source_actions = false;
                    self.m_incoming_action = 0u;
                    if (offer)
                        wl_data_offer_add_listener(offer, &offer_listener, &self);
                },
                .enter = [](void* data, wl_data_device*, u32 serial, wl_surface* surface, wl_fixed_t sx, wl_fixed_t sy, wl_data_offer* offer) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!offer) {
                        self.release_drag_offer();
                        return;
                    }
                    Vector<ByteString> mimes;
                    u32 source_actions = 0u;
                    bool has_source_actions = false;
                    u32 action = 0u;
                    bool from_incoming = (offer == self.m_incoming_offer);
                    if (from_incoming) {
                        self.m_incoming_offer = nullptr;
                        mimes = move(self.m_incoming_mimes);
                        self.m_incoming_mimes.clear();
                        source_actions = self.m_incoming_source_actions;
                        has_source_actions = self.m_incoming_has_source_actions;
                        action = self.m_incoming_action;
                        self.m_incoming_source_actions = 0u;
                        self.m_incoming_has_source_actions = false;
                        self.m_incoming_action = 0u;
                    }
                    // The source surface is often the first drag target. Destroying
                    // its current offer on enter cancels the entire drag on wlroots.
                    if (offer != self.m_drag_offer) {
                        self.release_drag_offer();
                        self.m_drag_offer = offer;
                        if (from_incoming) {
                            self.m_drag_mimes = move(mimes);
                            self.m_drag_source_actions = source_actions;
                            self.m_drag_has_source_actions = has_source_actions;
                            self.m_drag_action = action;
                        }
                        self.m_drag_uri_list_mime = find_uri_list_mime(self.m_drag_mimes);
                    }
                    self.m_drag_serial = serial;
                    self.m_drag_x = static_cast<float>(wl_fixed_to_double(sx));
                    self.m_drag_y = static_cast<float>(wl_fixed_to_double(sy));
                    self.m_drag_surface_matches = (surface == self.m_surface);
                    self.update_drag_acceptance(true);
                },
                .leave = [](void* data, wl_data_device*) {
                    auto& self = *static_cast<RuneInput*>(data);
                    bool had_offer = self.m_drag_offer != nullptr;
                    self.release_drag_offer();
                    if (had_offer && self.m_display)
                        wl_display_flush(self.m_display);
                },
                .motion = [](void* data, wl_data_device*, u32, wl_fixed_t sx, wl_fixed_t sy) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_drag_offer || !self.m_drag_surface_matches)
                        return;
                    self.m_drag_x = static_cast<float>(wl_fixed_to_double(sx));
                    self.m_drag_y = static_cast<float>(wl_fixed_to_double(sy));
                    self.update_drag_acceptance(false);
                },
                .drop = [](void* data, wl_data_device*) { static_cast<RuneInput*>(data)->handle_drag_drop(); },
                .selection = [](void* data, wl_data_device*, wl_data_offer* offer) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (self.m_selection_offer)
                        wl_data_offer_destroy(self.m_selection_offer);
                    self.m_selection_offer = offer;
                    self.m_selection_mimes.clear();
                    ++self.m_selection_generation;
                    if (offer && offer == self.m_incoming_offer) {
                        self.m_incoming_offer = nullptr;
                        self.m_selection_mimes = move(self.m_incoming_mimes);
                        self.m_incoming_mimes.clear();
                        self.m_incoming_source_actions = 0u;
                        self.m_incoming_has_source_actions = false;
                        self.m_incoming_action = 0u;
                    }
                },
            };
            wl_data_device_add_listener(m_data_device, &data_device_listener, this);
        }
    }

    wl_display_flush(m_display);
    return {};
}

void RuneInput::close()
{
    forget_password();
    stop_repeat();
    m_repeat_timer = nullptr;

    bool had_active_drag = m_drag_source != nullptr;

    Vector<Function<void(String)>> pending_paste_callbacks;
    pending_paste_callbacks.ensure_capacity(m_active_receives.size());
    for (auto& receive : m_active_receives) {
        if (receive && receive->callback)
            pending_paste_callbacks.unchecked_append(move(receive->callback));
    }
    Vector<Function<void(Web::Clipboard::SystemClipboardItem)>> pending_item_paste_callbacks;
    pending_item_paste_callbacks.ensure_capacity(m_active_item_receives.size());
    for (auto& receive : m_active_item_receives) {
        if (receive && receive->callback)
            pending_item_paste_callbacks.unchecked_append(move(receive->callback));
    }

    m_active_sends.clear();
    m_active_receives.clear();
    m_active_item_receives.clear();
    m_active_drop_receives.clear();
    for (auto& entry : m_clipboard_entries) {
        if (entry.sensitive && !entry.bytes.is_empty())
            secure_zero(entry.bytes.data(), entry.bytes.size());
    }
    m_clipboard_entries.clear();
    m_copy_pending = false;
    m_drag_uri_list.clear();
    m_incoming_mimes.clear();
    m_incoming_source_actions = 0u;
    m_incoming_has_source_actions = false;
    m_incoming_action = 0u;
    m_selection_mimes.clear();
    ++m_selection_generation;

    if (m_drag_source) {
        wl_data_source_destroy(m_drag_source);
        m_drag_source = nullptr;
    }
    if (m_data_source) {
        wl_data_source_destroy(m_data_source);
        m_data_source = nullptr;
    }
    release_drag_offer();
    if (m_selection_offer) {
        wl_data_offer_destroy(m_selection_offer);
        m_selection_offer = nullptr;
    }
    if (m_incoming_offer) {
        wl_data_offer_destroy(m_incoming_offer);
        m_incoming_offer = nullptr;
    }
    if (m_data_device) {
        if (wl_data_device_get_version(m_data_device) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
            wl_data_device_release(m_data_device);
        else
            wl_data_device_destroy(m_data_device);
        m_data_device = nullptr;
    }
    if (m_data_device_manager) {
        wl_data_device_manager_destroy(m_data_device_manager);
        m_data_device_manager = nullptr;
    }

    release_pointer();
    release_keyboard();

    if (m_cursor_surface) {
        wl_surface_destroy(m_cursor_surface);
        m_cursor_surface = nullptr;
    }
    if (m_cursor_theme) {
        wl_cursor_theme_destroy(m_cursor_theme);
        m_cursor_theme = nullptr;
    }
    if (m_seat) {
        if (wl_seat_get_version(m_seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
            wl_seat_release(m_seat);
        else
            wl_seat_destroy(m_seat);
        m_seat = nullptr;
    }
    if (m_shm) {
        wl_shm_destroy(m_shm);
        m_shm = nullptr;
    }
    if (m_compositor) {
        wl_compositor_destroy(m_compositor);
        m_compositor = nullptr;
    }

    if (m_xkb_context) {
        xkb_context_unref(m_xkb_context);
        m_xkb_context = nullptr;
    }

    m_display = nullptr;
    m_surface = nullptr;
    m_serial = 0u;
    m_mods = 0u;
    m_pointer_serial = 0u;
    m_pointer_entered = false;
    m_primary_button_pressed = false;
    m_primary_press_serial = 0u;
    m_keyboard_entered = false;
    m_wheel.reset();
    m_scrolling_axes = 0;

    if (had_active_drag && on_drag_finished)
        on_drag_finished();

    for (auto& callback : pending_paste_callbacks)
        callback(String {});
    for (auto& callback : pending_item_paste_callbacks)
        callback(Web::Clipboard::SystemClipboardItem {});
}

void RuneInput::handle_seat_capabilities(u32 caps)
{
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !m_pointer) {
        m_pointer = wl_seat_get_pointer(m_seat);
        if (m_pointer) {
            static wl_pointer_listener const pointer_listener {
                .enter = [](void* data, wl_pointer*, u32 serial, wl_surface* surface, wl_fixed_t sx, wl_fixed_t sy) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (surface != self.m_surface)
                        return;
                    self.m_pointer_entered = true;
                    self.m_pointer_serial = serial;
                    self.apply_cursor();
                    self.m_pointer_x = static_cast<float>(wl_fixed_to_double(sx));
                    self.m_pointer_y = static_cast<float>(wl_fixed_to_double(sy));
                    if (self.on_move)
                        self.on_move(self.m_pointer_x, self.m_pointer_y, self.m_mods);
                },
                .leave = [](void* data, wl_pointer*, u32, wl_surface* surface) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (surface != self.m_surface && !self.m_pointer_entered)
                        return;
                    self.m_wheel.stopped_axes = 3;
                    self.flush_wheel();
                    self.m_pointer_entered = false;
                    self.m_pointer_serial = 0u;
                    self.m_primary_button_pressed = false;
                    self.m_primary_press_serial = 0u;
                    if (self.on_leave)
                        self.on_leave();
                },
                .motion = [](void* data, wl_pointer*, u32, wl_fixed_t sx, wl_fixed_t sy) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_pointer_entered)
                        return;
                    self.m_pointer_x = static_cast<float>(wl_fixed_to_double(sx));
                    self.m_pointer_y = static_cast<float>(wl_fixed_to_double(sy));
                    if (self.on_move)
                        self.on_move(self.m_pointer_x, self.m_pointer_y, self.m_mods);
                },
                .button = [](void* data, wl_pointer*, u32 serial, u32, u32 button, u32 state) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_pointer_entered)
                        return;
                    self.m_serial = serial;
                    u32 mapped_button = map_linux_button(button);
                    bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
                    if (mapped_button == BUTTON_LEFT) {
                        self.m_primary_button_pressed = pressed;
                        self.m_primary_press_serial = pressed ? serial : 0u;
                    }
                    self.commit_pending_copy();
                    if (self.on_button)
                        self.on_button(self.m_pointer_x, self.m_pointer_y, mapped_button, pressed, self.m_mods);
                },
                .axis = [](void* data, wl_pointer* pointer, u32, u32 axis, wl_fixed_t value) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_pointer_entered || axis >= 2u)
                        return;
                    self.m_wheel.pixels[axis] += static_cast<float>(wl_fixed_to_double(value));
                    if (wl_pointer_get_version(pointer) < WL_POINTER_FRAME_SINCE_VERSION)
                        self.flush_wheel();
                },
                .frame = [](void* data, wl_pointer*) {
                    static_cast<RuneInput*>(data)->flush_wheel();
                },
                .axis_source = [](void* data, wl_pointer*, u32 source) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (self.m_pointer_entered)
                        self.m_wheel.source = source;
                },
                .axis_stop = [](void* data, wl_pointer*, u32, u32 axis) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (self.m_pointer_entered && axis < 2)
                        self.m_wheel.stopped_axes |= 1u << axis;
                },
                .axis_discrete = [](void* data, wl_pointer*, u32 axis, i32 discrete) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_pointer_entered || axis >= 2u)
                        return;
                    self.m_wheel.steps[axis] += static_cast<float>(discrete);
                },
                .axis_value120 = [](void* data, wl_pointer*, u32 axis, i32 value120) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_pointer_entered || axis >= 2u)
                        return;
                    self.m_wheel.high_res[axis] += static_cast<float>(value120) / 120.0f;
                },
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
                .axis_relative_direction = [](void*, wl_pointer*, u32, u32) { },
#endif
#ifdef WL_POINTER_WARP_SINCE_VERSION
                .warp = [](void*, wl_pointer*, wl_fixed_t, wl_fixed_t) { },
#endif
            };
            wl_pointer_add_listener(m_pointer, &pointer_listener, this);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && m_pointer) {
        release_pointer();
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !m_keyboard) {
        m_keyboard = wl_seat_get_keyboard(m_seat);
        if (m_keyboard) {
            static wl_keyboard_listener const keyboard_listener {
                .keymap = [](void* data, wl_keyboard*, u32 format, i32 fd, u32 size) {
                    static_cast<RuneInput*>(data)->load_keymap(format, fd, size);
                },
                .enter = [](void* data, wl_keyboard*, u32 serial, wl_surface* surface, wl_array*) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (surface != self.m_surface)
                        return;
                    self.m_keyboard_entered = true;
                    self.m_serial = serial;
                    self.commit_pending_copy();
                    if (self.on_focus)
                        self.on_focus(true);
                },
                .leave = [](void* data, wl_keyboard*, u32, wl_surface* surface) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (surface != self.m_surface && !self.m_keyboard_entered)
                        return;
                    self.m_keyboard_entered = false;
                    self.stop_repeat();
                    self.m_mods = 0u;
                    if (self.m_selection_offer) {
                        wl_data_offer_destroy(self.m_selection_offer);
                        self.m_selection_offer = nullptr;
                        self.m_selection_mimes.clear();
                        ++self.m_selection_generation;
                    }
                    if (self.on_focus)
                        self.on_focus(false);
                },
                .key = [](void* data, wl_keyboard*, u32 serial, u32, u32 key, u32 state) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_keyboard_entered)
                        return;
                    self.m_serial = serial;
                    self.commit_pending_copy();
                    self.emit_key(key, state == WL_KEYBOARD_KEY_STATE_PRESSED, false);
                },
                .modifiers = [](void* data, wl_keyboard*, u32, u32 depressed, u32 latched, u32 locked, u32 group) {
                    auto& self = *static_cast<RuneInput*>(data);
                    if (!self.m_xkb_state) {
                        self.m_mods = 0u;
                        return;
                    }
                    xkb_state_update_mask(self.m_xkb_state, depressed, latched, locked, 0u, 0u, group);
                    u32 mods = 0u;
                    if (xkb_state_mod_name_is_active(self.m_xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0)
                        mods |= MOD_SHIFT;
                    if (xkb_state_mod_name_is_active(self.m_xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0)
                        mods |= MOD_CTRL;
                    if (xkb_state_mod_name_is_active(self.m_xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0)
                        mods |= MOD_ALT;
                    if (xkb_state_mod_name_is_active(self.m_xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0)
                        mods |= MOD_META;
                    self.m_mods = mods;
                },
                .repeat_info = [](void* data, wl_keyboard*, i32 rate, i32 delay) {
                    auto& self = *static_cast<RuneInput*>(data);
                    self.m_repeat_rate = rate;
                    self.m_repeat_delay = delay;
                    if (rate <= 0 || delay < 0)
                        self.stop_repeat();
                },
            };
            wl_keyboard_add_listener(m_keyboard, &keyboard_listener, this);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && m_keyboard) {
        release_keyboard();
    }
}

void RuneInput::reset_drag_state()
{
    m_drag_serial = 0u;
    m_drag_x = 0.0f;
    m_drag_y = 0.0f;
    m_drag_target = 0u;
    m_drag_surface_matches = false;
    m_drag_accepted = false;
    m_drag_source_actions = 0u;
    m_drag_has_source_actions = false;
    m_drag_action = 0u;
    m_drag_mimes.clear();
    m_drag_uri_list_mime = {};
}

void RuneInput::release_drag_offer()
{
    if (m_drag_accepted && m_drag_mimes.contains_slow(tab_mime()) && on_tab_drag)
        on_tab_drag(TabDrag::Leave, m_drag_x, m_drag_y);
    if (m_drag_offer) {
        wl_data_offer_destroy(m_drag_offer);
        m_drag_offer = nullptr;
    }
    reset_drag_state();
}

void RuneInput::update_drag_acceptance(bool force_send)
{
    if (!m_drag_offer || !m_display)
        return;

    bool tab = m_drag_mimes.contains_slow(tab_mime());
    if (m_drag_source != nullptr && !tab) {
        m_drag_target = 0u;
        m_drag_accepted = false;
        return;
    }

    u32 offer_version = wl_data_offer_get_version(m_drag_offer);
    bool copy_allowed = offer_version < WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION
        || !m_drag_has_source_actions
        || (m_drag_source_actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) != 0u;

    u64 target = 0u;
    if (tab && m_drag_surface_matches && on_tab_drag)
        target = on_tab_drag(TabDrag::Motion, m_drag_x, m_drag_y);
    else if (!tab && m_drag_surface_matches && copy_allowed && !m_drag_uri_list_mime.is_empty() && drop_target)
        target = drop_target(m_drag_x, m_drag_y);

    bool accept = target != 0u;
    bool state_changed = force_send || (accept != m_drag_accepted);
    m_drag_target = target;
    m_drag_accepted = accept;

    if (!state_changed)
        return;

    auto& mime = tab ? tab_mime() : m_drag_uri_list_mime;
    wl_data_offer_accept(m_drag_offer, m_drag_serial, accept ? mime.characters() : nullptr);
    if (offer_version >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        u32 actions = !accept ? WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE : tab ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        wl_data_offer_set_actions(m_drag_offer, actions, actions);
    }
    wl_display_flush(m_display);
}

void RuneInput::handle_drag_drop()
{
    if (!m_drag_offer)
        return;

    auto reject_and_release = [&] {
        release_drag_offer();
        if (m_display)
            wl_display_flush(m_display);
    };

    if (m_drag_accepted && m_drag_mimes.contains_slow(tab_mime()) && on_tab_drag) {
        if (on_tab_drag(TabDrag::Drop, m_drag_x, m_drag_y)) {
            m_drag_accepted = false;
            if (wl_data_offer_get_version(m_drag_offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
                wl_data_offer_finish(m_drag_offer);
        }
        release_drag_offer();
        wl_display_flush(m_display);
        return;
    }
    if (!m_display || m_drag_source != nullptr || !m_drag_surface_matches || !m_drag_accepted
        || m_drag_uri_list_mime.is_empty() || !drop_target || !on_drop) {
        reject_and_release();
        return;
    }

    u32 offer_version = wl_data_offer_get_version(m_drag_offer);
    if (offer_version >= WL_DATA_OFFER_FINISH_SINCE_VERSION
        && m_drag_action != WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) {
        reject_and_release();
        return;
    }

    u64 captured_target = drop_target(m_drag_x, m_drag_y);
    if (captured_target == 0u || captured_target != m_drag_target || m_active_drop_receives.size() >= MAX_ACTIVE_TRANSFERS) {
        reject_and_release();
        return;
    }

    int fds[2] { -1, -1 };
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        reject_and_release();
        return;
    }
    if (!set_nonblocking(fds[0])) {
        ::close(fds[0]);
        ::close(fds[1]);
        reject_and_release();
        return;
    }

    wl_data_offer* offer = m_drag_offer;
    ByteString mime = move(m_drag_uri_list_mime);
    float x = m_drag_x;
    float y = m_drag_y;
    m_drag_offer = nullptr;
    reset_drag_state();

    wl_data_offer_receive(offer, mime.characters(), fds[1]);
    ::close(fds[1]);
    wl_display_flush(m_display);

    auto transfer = make<DropReceiveTransfer>();
    transfer->offer = offer;
    transfer->target = captured_target;
    transfer->x = x;
    transfer->y = y;
    transfer->fd = fds[0];
    auto* raw = transfer.ptr();

    transfer->notifier = Core::Notifier::construct(fds[0], Core::Notifier::Type::Read);
    transfer->notifier->on_activation = [this, raw] {
        u8 buf[8192];
        for (;;) {
            ssize_t n = ::read(raw->fd, buf, sizeof(buf));
            if (n == 0) {
                finish_drop_receive(raw, true);
                return;
            }
            if (n < 0) {
                if (errno == EAGAIN)
                    return;
                if (errno == EINTR)
                    continue;
                finish_drop_receive(raw, false);
                return;
            }
            auto count = static_cast<size_t>(n);
            if (count > MAX_DROP_URI_LIST_BYTES - raw->bytes.size()) {
                finish_drop_receive(raw, false);
                return;
            }
            if (raw->bytes.try_append(buf, count).is_error()) {
                finish_drop_receive(raw, false);
                return;
            }
        }
    };
    transfer->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(DROP_TIMEOUT_MS), [this, raw] {
        finish_drop_receive(raw, false);
    });
    transfer->timer->start();
    m_active_drop_receives.append(move(transfer));
}

void RuneInput::finish_drop_receive(DropReceiveTransfer* raw, bool ok)
{
    OwnPtr<DropReceiveTransfer> owned;
    for (size_t i = 0; i < m_active_drop_receives.size(); ++i) {
        if (m_active_drop_receives[i].ptr() == raw) {
            owned = m_active_drop_receives.take(i);
            break;
        }
    }
    if (!owned)
        return;

    auto old_timer = move(owned->timer);
    if (old_timer)
        old_timer->stop();
    auto old_notifier = move(owned->notifier);
    if (old_notifier)
        old_notifier->set_enabled(false);

    String uri_list;
    bool valid = ok && is_valid_uri_list(owned->bytes.span(), uri_list);

    if (owned->offer) {
        if (valid && wl_data_offer_get_version(owned->offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
            wl_data_offer_finish(owned->offer);
        wl_data_offer_destroy(owned->offer);
        owned->offer = nullptr;
        if (m_display)
            wl_display_flush(m_display);
    }

    u64 captured_target = owned->target;
    float x = owned->x;
    float y = owned->y;
    owned = nullptr;

    if (valid && on_drop)
        on_drop(captured_target, x, y, move(uri_list));
}

void RuneInput::release_pointer()
{
    if (!m_pointer)
        return;
    bool was_entered = m_pointer_entered;
    m_pointer_entered = false;
    m_pointer_serial = 0u;
    m_primary_button_pressed = false;
    m_primary_press_serial = 0u;
    m_wheel.reset();
    if (wl_pointer_get_version(m_pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release(m_pointer);
    else
        wl_pointer_destroy(m_pointer);
    m_pointer = nullptr;
    if (was_entered && on_leave)
        on_leave();
}

void RuneInput::release_keyboard()
{
    stop_repeat();
    if (m_xkb_state) {
        xkb_state_unref(m_xkb_state);
        m_xkb_state = nullptr;
    }
    if (m_xkb_keymap) {
        xkb_keymap_unref(m_xkb_keymap);
        m_xkb_keymap = nullptr;
    }
    m_repeat_rate = 0;
    m_repeat_delay = 0;
    m_mods = 0u;

    if (!m_keyboard)
        return;
    bool was_entered = m_keyboard_entered;
    m_keyboard_entered = false;
    if (wl_keyboard_get_version(m_keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(m_keyboard);
    else
        wl_keyboard_destroy(m_keyboard);
    m_keyboard = nullptr;
    if (was_entered && on_focus)
        on_focus(false);
}

void RuneInput::load_keymap(u32 format, int fd, u32 size)
{
    stop_repeat();
    if (m_xkb_state) {
        xkb_state_unref(m_xkb_state);
        m_xkb_state = nullptr;
    }
    if (m_xkb_keymap) {
        xkb_keymap_unref(m_xkb_keymap);
        m_xkb_keymap = nullptr;
    }

    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size < 2u) {
        ::close(fd);
        return;
    }

    void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (mapped == MAP_FAILED)
        return;

    if (!m_xkb_context)
        m_xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (m_xkb_context) {
        auto const* text = static_cast<char const*>(mapped);
        size_t len = ::strnlen(text, size);
        m_xkb_keymap = xkb_keymap_new_from_buffer(m_xkb_context, text, len, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (m_xkb_keymap) {
            m_xkb_state = xkb_state_new(m_xkb_keymap);
            if (!m_xkb_state) {
                xkb_keymap_unref(m_xkb_keymap);
                m_xkb_keymap = nullptr;
            }
        }
    }

    ::munmap(mapped, size);
}

void RuneInput::emit_key(u32 evdev, bool down, bool repeat)
{
    if (!m_xkb_state || !m_xkb_keymap || evdev > UINT32_MAX - 8u)
        return;

    xkb_keycode_t keycode = evdev + 8u;
    u32 raw_sym = xkb_state_key_get_one_sym(m_xkb_state, keycode);
    u32 sym = resolve_shortcut_sym(keycode, raw_sym, m_mods);

    String text;
    if (down && !(m_mods & (MOD_CTRL | MOD_ALT | MOD_META))) {
        char buf[64];
        int len = xkb_state_key_get_utf8(m_xkb_state, keycode, buf, sizeof(buf));
        if (len > 0 && static_cast<size_t>(len) < sizeof(buf)) {
            auto first = static_cast<u8>(buf[0]);
            bool printable = first >= 0x20u && first != 0x7fu;
            if (printable) {
                if (auto parsed = String::from_utf8(StringView { buf, static_cast<size_t>(len) }); !parsed.is_error())
                    text = parsed.release_value();
            }
        }
    }

    if (!down) {
        if (m_repeat_active && m_repeat_evdev == evdev)
            stop_repeat();
    } else if (!repeat) {
        stop_repeat();
        if (m_repeat_rate > 0 && m_repeat_delay >= 0 && xkb_keymap_key_repeats(m_xkb_keymap, keycode)) {
            m_repeat_evdev = evdev;
            m_repeat_active = true;
            if (!m_repeat_timer) {
                m_repeat_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(m_repeat_delay), [this] {
                    if (!m_repeat_active || !m_keyboard_entered || m_repeat_rate <= 0) {
                        stop_repeat();
                        return;
                    }
                    u32 code = m_repeat_evdev;
                    i64 interval_ns = 1'000'000'000LL / m_repeat_rate;
                    if (interval_ns < 1'000'000LL)
                        interval_ns = 1'000'000LL;
                    m_repeat_timer->start(AK::Duration::from_nanoseconds(interval_ns));
                    emit_key(code, true, true);
                });
            }
            m_repeat_timer->start(AK::Duration::from_milliseconds(m_repeat_delay));
        }
    }

    if (on_key)
        on_key(evdev, sym, down, repeat, m_mods, move(text));
}

void RuneInput::stop_repeat()
{
    m_repeat_active = false;
    m_repeat_evdev = 0u;
    if (m_repeat_timer)
        m_repeat_timer->stop();
}

void RuneInput::flush_wheel()
{
    auto source = m_wheel.source.value_or(m_scrolling_axes ? WL_POINTER_AXIS_SOURCE_FINGER : WL_POINTER_AXIS_SOURCE_WHEEL);
    bool finger = source == WL_POINTER_AXIS_SOURCE_FINGER;
    auto stopped = m_wheel.stopped_axes;
    if (finger) {
        for (u32 axis = 0; axis < 2; ++axis) {
            if (m_wheel.pixels[axis] != 0)
                m_scrolling_axes |= 1u << axis;
        }
    }
    WheelEvent event;
    if (finger || source == WL_POINTER_AXIS_SOURCE_CONTINUOUS)
        event.precision = Web::WheelDeltaPrecision::Precise;
    if (finger)
        event.phase = Web::ScrollGesturePhase::Ongoing;
    auto moved = m_wheel.take((m_mods & MOD_SHIFT) != 0u, event.dx, event.dy);
    // Each axis can stop independently, including in the final movement frame.
    bool was_scrolling = m_scrolling_axes != 0;
    m_scrolling_axes &= ~stopped;
    if (!finger && moved)
        m_scrolling_axes = 0;
    if (moved && on_wheel)
        on_wheel(m_pointer_x, m_pointer_y, event, m_mods);
    if (was_scrolling && !m_scrolling_axes && on_wheel)
        on_wheel(m_pointer_x, m_pointer_y, { 0, 0, Web::WheelDeltaPrecision::Precise, Web::ScrollGesturePhase::Ended }, m_mods);
}

void RuneInput::set_cursor(u32 shape)
{
    if (m_cursor_shape == shape)
        return;
    m_cursor_shape = shape;
    if (!m_pointer_hidden && m_pointer && m_pointer_entered)
        apply_cursor();
}

void RuneInput::apply_cursor()
{
    if (m_pointer_hidden && m_pointer && m_pointer_entered) {
        wl_pointer_set_cursor(m_pointer, m_pointer_serial, nullptr, 0, 0);
        wl_display_flush(m_display);
        return;
    }
    if (!m_pointer || !m_pointer_entered || !m_compositor || !m_shm || !m_display)
        return;

    if (!m_cursor_theme) {
        char const* theme_name = std::getenv("XCURSOR_THEME");
        m_cursor_theme = wl_cursor_theme_load((theme_name && *theme_name) ? theme_name : nullptr, configured_cursor_size(), m_shm);
        if (!m_cursor_theme)
            return;
    }

    wl_cursor* cursor = wl_cursor_theme_get_cursor(m_cursor_theme, cursor_name_primary(m_cursor_shape));
    if (!cursor || cursor->image_count == 0)
        cursor = wl_cursor_theme_get_cursor(m_cursor_theme, cursor_name_alt(m_cursor_shape));
    if (!cursor || cursor->image_count == 0)
        cursor = wl_cursor_theme_get_cursor(m_cursor_theme, "left_ptr");
    if (!cursor || cursor->image_count == 0)
        return;

    wl_cursor_image* image = cursor->images[0];
    wl_buffer* buffer = wl_cursor_image_get_buffer(image);
    if (!buffer)
        return;

    if (!m_cursor_surface) {
        m_cursor_surface = wl_compositor_create_surface(m_compositor);
        if (!m_cursor_surface)
            return;
    }

    wl_pointer_set_cursor(m_pointer, m_pointer_serial, m_cursor_surface, static_cast<i32>(image->hotspot_x), static_cast<i32>(image->hotspot_y));
    wl_surface_attach(m_cursor_surface, buffer, 0, 0);
    wl_surface_damage(m_cursor_surface, 0, 0, static_cast<i32>(image->width), static_cast<i32>(image->height));
    wl_surface_commit(m_cursor_surface);
    wl_display_flush(m_display);
}

void RuneInput::forget_password()
{
    if (!m_password_expiry)
        return;
    m_password_expiry->stop();
    m_password_expiry = nullptr;
    for (auto& entry : m_clipboard_entries)
        secure_zero(entry.bytes.data(), entry.bytes.size());
    m_clipboard_entries.clear();
}

bool RuneInput::copy_password(String const& text, u64 epoch)
{
    if (epoch != m_selection_generation || !m_data_device || !m_serial || text.is_empty() || text.bytes().size() > MAX_CLIPBOARD_BYTES)
        return false;
    auto bytes = ByteBuffer::copy(text.bytes());
    if (bytes.is_error())
        return false;
    forget_password();
    ++m_selection_generation;
    m_clipboard_entries.clear();
    m_clipboard_entries.append({ "text/plain"_string, bytes.release_value(), true });
    m_clipboard_entries.append({ "application/x-kde-passwordManagerHint"_string, MUST(ByteBuffer::copy("secret"sv.bytes())), false });
    m_password_expiry = Core::Timer::create_single_shot(AK::Duration::from_seconds(30), [this] {
        // Retire only our source. An intervening copy may already belong to another client.
        if (m_data_source) {
            wl_data_source_destroy(m_data_source);
            m_data_source = nullptr;
            wl_display_flush(m_display);
        }
        ++m_selection_generation;
        forget_password();
    });
    m_copy_pending = true;
    commit_pending_copy();
    if (m_copy_pending) {
        m_copy_pending = false;
        forget_password();
        return false;
    }
    m_password_expiry->start();
    return true;
}

void RuneInput::copy(String const& text)
{
    auto bytes = text.bytes();
    if (bytes.size() > MAX_CLIPBOARD_BYTES)
        return;

    auto copied = ByteBuffer::copy(bytes);
    if (copied.is_error())
        return;

    forget_password();
    ++m_selection_generation;
    m_clipboard_entries.clear();
    m_clipboard_entries.append({ "text/plain"_string, copied.release_value() });
    m_copy_pending = true;
    commit_pending_copy();
}

void RuneInput::copy_item(Web::Clipboard::SystemClipboardItem const& item)
{
    Vector<ClipboardEntry> next_entries;
    size_t total_bytes = 0;

    for (auto const& entry : item.system_clipboard_representations) {
        if (next_entries.size() >= MAX_CLIPBOARD_REPRESENTATIONS)
            break;

        auto const* data = entry.data.get_pointer<ByteString>();
        if (!data)
            continue;

        auto parsed = Web::MimeSniff::MimeType::parse(entry.name);
        if (!parsed.has_value() || parsed->essence() == "text/uri-list"sv)
            continue;

        auto span = data->bytes();
        if (span.size() > MAX_CLIPBOARD_BYTES || span.size() > MAX_CLIPBOARD_TOTAL_BYTES - total_bytes)
            continue;

        String canonical_name = parsed->essence().is_one_of("text/plain"sv, "text/html"sv, "image/png"sv)
            ? parsed->essence()
            : entry.name;

        bool duplicate = false;
        for (auto const& existing : next_entries) {
            if (existing.name == canonical_name) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;

        auto copied = ByteBuffer::copy(span);
        if (copied.is_error())
            return;

        total_bytes += span.size();
        next_entries.append({ move(canonical_name), copied.release_value() });
    }

    if (next_entries.is_empty())
        return;

    forget_password();
    ++m_selection_generation;
    m_clipboard_entries = move(next_entries);
    m_copy_pending = true;
    commit_pending_copy();
}

RuneInput::ClipboardEntry const* RuneInput::find_clipboard_entry_for_send(char const* mime_type) const
{
    if (!mime_type || !*mime_type)
        return nullptr;

    StringView requested { mime_type, std::strlen(mime_type) };
    for (auto const& entry : m_clipboard_entries) {
        if (entry.name.bytes_as_string_view() == requested)
            return &entry;
    }

    if (plain_text_mime_rank(mime_type) > 0) {
        for (auto const& entry : m_clipboard_entries) {
            if (entry.name == "text/plain"sv)
                return &entry;
        }
        return nullptr;
    }

    if (auto parsed = Web::MimeSniff::MimeType::parse(requested); parsed.has_value()) {
        auto const& essence = parsed->essence();
        for (auto const& entry : m_clipboard_entries) {
            if (entry.name == essence)
                return &entry;
        }
    }

    return nullptr;
}

ByteString RuneInput::best_plain_text_mime() const
{
    ByteString best;
    int best_rank = 0;
    for (auto const& mime : m_selection_mimes) {
        int rank = plain_text_mime_rank(mime.characters());
        if (rank > best_rank) {
            best_rank = rank;
            best = mime;
        }
    }
    return best;
}

Web::Clipboard::SystemClipboardItem RuneInput::build_local_clipboard_item() const
{
    Web::Clipboard::SystemClipboardItem item;
    if (!m_data_source)
        return item;
    for (auto const& entry : m_clipboard_entries)
        item.system_clipboard_representations.empend(entry.name, ByteString { entry.bytes.span() });
    return item;
}

void RuneInput::commit_pending_copy()
{
    if (!m_copy_pending || !m_data_device || !m_data_device_manager || !m_display || m_serial == 0u)
        return;
    if (m_clipboard_entries.is_empty()) {
        m_copy_pending = false;
        return;
    }

    if (m_data_source) {
        wl_data_source_destroy(m_data_source);
        m_data_source = nullptr;
    }

    m_data_source = wl_data_device_manager_create_data_source(m_data_device_manager);
    if (!m_data_source)
        return;

    static wl_data_source_listener const source_listener {
        .target = [](void*, wl_data_source*, char const*) { },
        .send = [](void* data, wl_data_source* source, char const* mime_type, i32 fd) {
            auto& self = *static_cast<RuneInput*>(data);
            if (source != self.m_data_source || !mime_type) {
                ::close(fd);
                return;
            }
            auto const* entry = self.find_clipboard_entry_for_send(mime_type);
            if (!entry || entry->bytes.is_empty()) {
                ::close(fd);
                return;
            }
            self.start_send(fd, entry->bytes.span(), entry->sensitive);
        },
        .cancelled = [](void* data, wl_data_source* source) {
            auto& self = *static_cast<RuneInput*>(data);
            if (source == self.m_data_source) {
                self.forget_password();
                ++self.m_selection_generation;
                wl_data_source_destroy(self.m_data_source);
                self.m_data_source = nullptr;
            }
        },
        .dnd_drop_performed = [](void*, wl_data_source*) { },
        .dnd_finished = [](void*, wl_data_source*) { },
        .action = [](void*, wl_data_source*, u32) { },
    };
    wl_data_source_add_listener(m_data_source, &source_listener, this);

    Vector<ByteString> offered;
    auto offer_unique = [&](ByteString const& mime) {
        if (mime.is_empty() || offered.contains_slow(mime))
            return;
        offered.append(mime);
        wl_data_source_offer(m_data_source, mime.characters());
    };

    for (auto const& entry : m_clipboard_entries) {
        if (entry.name == "text/plain"sv) {
            offer_unique(MIME_UTF8);
            offer_unique(MIME_PLAIN);
            offer_unique(MIME_LEGACY);
        } else if (entry.name == "text/html"sv) {
            offer_unique(MIME_HTML);
            offer_unique(MIME_HTML_UTF8);
        } else {
            offer_unique(entry.name.to_byte_string());
        }
    }

    wl_data_device_set_selection(m_data_device, m_data_source, m_serial);
    wl_display_flush(m_display);
    m_copy_pending = false;
}

bool RuneInput::start_file_drag(ByteString const& absolute_path)
{
    auto uri_list = build_file_uri_list(absolute_path);
    if (uri_list.is_error())
        return false;
    return start_drag(MIME_URI_LIST, uri_list.release_value());
}

bool RuneInput::start_tab_drag()
{
    return start_drag(tab_mime().characters(), {});
}

bool RuneInput::start_drag(char const* mime, ByteBuffer payload)
{
    if (!m_display || !m_surface || !m_data_device_manager || !m_data_device || !m_pointer)
        return false;
    if (m_drag_source || !m_pointer_entered || !m_primary_button_pressed || m_primary_press_serial == 0u)
        return false;

    auto* drag_source = wl_data_device_manager_create_data_source(m_data_device_manager);
    if (!drag_source)
        return false;

    static wl_data_source_listener const drag_source_listener {
        .target = [](void*, wl_data_source*, char const*) { },
        .send = [](void* data, wl_data_source* source, char const* mime_type, i32 fd) {
            auto& self = *static_cast<RuneInput*>(data);
            if (source != self.m_drag_source || !mime_type || std::strcmp(mime_type, MIME_URI_LIST) != 0 || self.m_drag_uri_list.is_empty()) {
                ::close(fd);
                return;
            }
            self.start_send(fd, self.m_drag_uri_list.span());
        },
        .cancelled = [](void* data, wl_data_source* source) {
            auto& self = *static_cast<RuneInput*>(data);
            if (source == self.m_drag_source)
                self.finish_file_drag(true);
        },
        .dnd_drop_performed = [](void*, wl_data_source*) { },
        .dnd_finished = [](void* data, wl_data_source* source) {
            auto& self = *static_cast<RuneInput*>(data);
            if (source == self.m_drag_source)
                self.finish_file_drag(true);
        },
        .action = [](void*, wl_data_source*, u32) { },
    };

    m_drag_source = drag_source;
    m_drag_uri_list = move(payload);

    wl_data_source_add_listener(m_drag_source, &drag_source_listener, this);
    wl_data_source_offer(m_drag_source, mime);
    if (wl_data_source_get_version(m_drag_source) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
        wl_data_source_set_actions(m_drag_source, m_drag_uri_list.is_empty() ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);

    u32 serial = m_primary_press_serial;
    m_primary_button_pressed = false;
    m_primary_press_serial = 0u;

    wl_data_device_start_drag(m_data_device, m_drag_source, m_surface, nullptr, serial);
    wl_display_flush(m_display);
    return true;
}

void RuneInput::finish_file_drag(bool notify)
{
    if (!m_drag_source)
        return;

    wl_data_source_destroy(m_drag_source);
    m_drag_source = nullptr;
    m_drag_uri_list.clear();
    m_primary_button_pressed = false;
    m_primary_press_serial = 0u;
    if (m_display)
        wl_display_flush(m_display);
    if (notify && on_drag_finished)
        on_drag_finished();
}

void RuneInput::start_send(int fd, ReadonlyBytes payload_bytes, bool sensitive)
{
    if (m_active_sends.size() >= MAX_ACTIVE_TRANSFERS) {
        ::close(fd);
        return;
    }

    if (!set_nonblocking(fd)) {
        ::close(fd);
        return;
    }

    auto payload = ByteBuffer::copy(payload_bytes);
    if (payload.is_error()) {
        ::close(fd);
        return;
    }

    auto transfer = make<SendTransfer>();
    transfer->fd = fd;
    transfer->bytes = payload.release_value();
    transfer->sensitive = sensitive;
    auto* raw = transfer.ptr();

    transfer->notifier = Core::Notifier::construct(fd, Core::Notifier::Type::Write);
    transfer->notifier->on_activation = [this, raw] {
        while (raw->offset < raw->bytes.size()) {
            ssize_t n = pipe_write_nosigpipe(raw->fd, raw->bytes.data() + raw->offset, raw->bytes.size() - raw->offset);
            if (n > 0) {
                raw->offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                return;
            finish_send(raw);
            return;
        }
        finish_send(raw);
    };
    transfer->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(CLIPBOARD_TIMEOUT_MS), [this, raw] {
        finish_send(raw);
    });
    transfer->timer->start();
    m_active_sends.append(move(transfer));
}

void RuneInput::finish_send(SendTransfer* raw)
{
    m_active_sends.remove_first_matching([raw](auto const& item) { return item.ptr() == raw; });
}

void RuneInput::paste(Function<void(String)> callback)
{
    if (!callback)
        return;

    auto selection_mime = best_plain_text_mime();
    if (!m_selection_offer || selection_mime.is_empty() || !m_display) {
        if (m_data_source) {
            for (auto const& entry : m_clipboard_entries) {
                if (entry.name == "text/plain"sv && !entry.bytes.is_empty()) {
                    if (auto text = String::from_utf8(StringView { entry.bytes.span() }); !text.is_error()) {
                        callback(text.release_value());
                        return;
                    }
                    break;
                }
            }
        }
        callback(String {});
        return;
    }

    if (m_active_receives.size() >= MAX_ACTIVE_TRANSFERS) {
        callback(String {});
        return;
    }

    int fds[2] { -1, -1 };
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        callback(String {});
        return;
    }
    if (!set_nonblocking(fds[0])) {
        ::close(fds[0]);
        ::close(fds[1]);
        callback(String {});
        return;
    }

    wl_data_offer_receive(m_selection_offer, selection_mime.characters(), fds[1]);
    ::close(fds[1]);
    wl_display_flush(m_display);

    auto transfer = make<ReceiveTransfer>();
    transfer->fd = fds[0];
    transfer->callback = move(callback);
    auto* raw = transfer.ptr();

    transfer->notifier = Core::Notifier::construct(fds[0], Core::Notifier::Type::Read);
    transfer->notifier->on_activation = [this, raw] {
        u8 buf[8192];
        for (;;) {
            ssize_t n = ::read(raw->fd, buf, sizeof(buf));
            if (n == 0) {
                finish_receive(raw, true);
                return;
            }
            if (n < 0) {
                if (errno == EAGAIN)
                    return;
                if (errno == EINTR)
                    continue;
                finish_receive(raw, false);
                return;
            }
            auto count = static_cast<size_t>(n);
            if (count > MAX_CLIPBOARD_BYTES - raw->bytes.size()) {
                finish_receive(raw, false);
                return;
            }
            if (raw->bytes.try_append(buf, count).is_error()) {
                finish_receive(raw, false);
                return;
            }
        }
    };
    transfer->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(CLIPBOARD_TIMEOUT_MS), [this, raw] {
        finish_receive(raw, false);
    });
    transfer->timer->start();
    m_active_receives.append(move(transfer));
}

void RuneInput::finish_receive(ReceiveTransfer* raw, bool ok)
{
    OwnPtr<ReceiveTransfer> owned;
    for (size_t i = 0; i < m_active_receives.size(); ++i) {
        if (m_active_receives[i].ptr() == raw) {
            owned = m_active_receives.take(i);
            break;
        }
    }
    if (!owned)
        return;

    String result;
    if (ok && !owned->bytes.is_empty()) {
        if (auto parsed = String::from_utf8(StringView { owned->bytes.span() }); !parsed.is_error())
            result = parsed.release_value();
    }

    auto cb = move(owned->callback);
    owned = nullptr;
    if (cb)
        cb(move(result));
}

void RuneInput::paste_item(Function<void(Web::Clipboard::SystemClipboardItem)> callback)
{
    if (!callback)
        return;

    if (!m_selection_offer || m_selection_mimes.is_empty() || !m_display) {
        callback(build_local_clipboard_item());
        return;
    }

    if (m_active_item_receives.size() >= MAX_ACTIVE_TRANSFERS) {
        callback({});
        return;
    }

    Vector<ReceiveCandidate> plain_candidates;
    Vector<ReceiveCandidate> html_candidates;
    Vector<ReceiveCandidate> png_candidates;

    for (auto const& mime : m_selection_mimes) {
        if (mime == "text/uri-list"sv)
            continue;
        if (int rank = plain_text_mime_rank(mime.characters()); rank > 0) {
            append_sorted_candidate(plain_candidates, mime, rank, rank >= 3);
        } else if (int rank = html_mime_rank(mime.characters()); rank > 0) {
            append_sorted_candidate(html_candidates, mime, rank, rank >= 3);
        } else if (int rank = png_mime_rank(mime.characters()); rank > 0) {
            append_sorted_candidate(png_candidates, mime, rank, false);
        }
    }

    Vector<ReceiveSlot> slots;
    if (!plain_candidates.is_empty())
        slots.append(ReceiveSlot { ReceiveSlotKind::PlainText, move(plain_candidates), 0, {}, false });
    if (!html_candidates.is_empty())
        slots.append(ReceiveSlot { ReceiveSlotKind::Html, move(html_candidates), 0, {}, false });
    if (!png_candidates.is_empty())
        slots.append(ReceiveSlot { ReceiveSlotKind::Png, move(png_candidates), 0, {}, false });

    if (slots.is_empty()) {
        callback({});
        return;
    }

    auto transfer = make<ItemReceiveTransfer>();
    transfer->offer_generation = m_selection_generation;
    transfer->deadline = AK::MonotonicTime::now() + AK::Duration::from_milliseconds(CLIPBOARD_TIMEOUT_MS);
    transfer->slots = move(slots);
    transfer->callback = move(callback);
    auto* raw = transfer.ptr();
    m_active_item_receives.append(move(transfer));
    start_next_item_receive(raw);
}

void RuneInput::start_next_item_receive(ItemReceiveTransfer* raw)
{
    auto old_timer = move(raw->timer);
    if (old_timer)
        old_timer->stop();
    auto old_notifier = move(raw->notifier);
    if (old_notifier)
        old_notifier->set_enabled(false);
    if (raw->fd >= 0) {
        ::close(raw->fd);
        raw->fd = -1;
    }
    raw->bytes.clear();

    while (raw->slot_index < raw->slots.size()) {
        auto& slot = raw->slots[raw->slot_index];
        if (slot.candidate_index >= slot.candidates.size()) {
            if (slot.fallback_invalid_utf8.has_value()) {
                auto fallback = slot.fallback_invalid_utf8.release_value();
                if (fallback.length() <= MAX_CLIPBOARD_TOTAL_BYTES - raw->total_bytes) {
                    raw->total_bytes += fallback.length();
                    raw->result.system_clipboard_representations.empend(slot_mime_name(slot.kind), move(fallback));
                }
            } else if (slot.kind == ReceiveSlotKind::PlainText && slot.saw_empty_ok) {
                raw->result.system_clipboard_representations.empend("text/plain"_string, ByteString {});
            }
            ++raw->slot_index;
            continue;
        }

        if (raw->offer_generation != m_selection_generation || !m_selection_offer || !m_display)
            break;

        auto now = AK::MonotonicTime::now();
        if (now >= raw->deadline || raw->total_bytes >= MAX_CLIPBOARD_TOTAL_BYTES)
            break;

        auto const& candidate = slot.candidates[slot.candidate_index];
        int fds[2] { -1, -1 };
        if (::pipe2(fds, O_CLOEXEC) != 0) {
            ++slot.candidate_index;
            continue;
        }
        if (!set_nonblocking(fds[0])) {
            ::close(fds[0]);
            ::close(fds[1]);
            ++slot.candidate_index;
            continue;
        }

        wl_data_offer_receive(m_selection_offer, candidate.mime.characters(), fds[1]);
        ::close(fds[1]);
        wl_display_flush(m_display);

        raw->fd = fds[0];
        raw->notifier = Core::Notifier::construct(fds[0], Core::Notifier::Type::Read);
        raw->notifier->on_activation = [this, raw] {
            u8 buf[8192];
            for (;;) {
                ssize_t n = ::read(raw->fd, buf, sizeof(buf));
                if (n == 0) {
                    complete_item_receive_step(raw, true);
                    return;
                }
                if (n < 0) {
                    if (errno == EAGAIN)
                        return;
                    if (errno == EINTR)
                        continue;
                    complete_item_receive_step(raw, false);
                    return;
                }
                auto count = static_cast<size_t>(n);
                size_t remaining_total = MAX_CLIPBOARD_TOTAL_BYTES - raw->total_bytes;
                size_t max_rep = remaining_total < MAX_CLIPBOARD_BYTES ? remaining_total : MAX_CLIPBOARD_BYTES;
                if (count > max_rep - raw->bytes.size()) {
                    complete_item_receive_step(raw, false);
                    return;
                }
                if (raw->bytes.try_append(buf, count).is_error()) {
                    complete_item_receive_step(raw, false);
                    return;
                }
            }
        };

        auto remaining_ms = (raw->deadline - now).to_milliseconds();
        if (remaining_ms < 1)
            remaining_ms = 1;
        raw->timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(remaining_ms), [this, raw] {
            finish_item_receive(raw);
        });
        raw->timer->start();
        return;
    }

    finish_item_receive(raw);
}

void RuneInput::complete_item_receive_step(ItemReceiveTransfer* raw, bool ok)
{
    if (raw->slot_index >= raw->slots.size()) {
        finish_item_receive(raw);
        return;
    }

    auto& slot = raw->slots[raw->slot_index];
    if (slot.candidate_index >= slot.candidates.size()) {
        start_next_item_receive(raw);
        return;
    }

    auto const& candidate = slot.candidates[slot.candidate_index];
    bool accepted = false;
    if (ok) {
        if (raw->bytes.is_empty()) {
            slot.saw_empty_ok = true;
        } else {
            ByteString payload { raw->bytes.span() };
            if (candidate.validate_utf8 && !Utf8View { payload.view() }.validate(AllowLonelySurrogates::No)) {
                if (!slot.fallback_invalid_utf8.has_value())
                    slot.fallback_invalid_utf8 = move(payload);
            } else {
                raw->total_bytes += payload.length();
                raw->result.system_clipboard_representations.empend(slot_mime_name(slot.kind), move(payload));
                accepted = true;
            }
        }
    }

    if (accepted)
        ++raw->slot_index;
    else
        ++slot.candidate_index;

    start_next_item_receive(raw);
}

void RuneInput::finish_item_receive(ItemReceiveTransfer* raw)
{
    OwnPtr<ItemReceiveTransfer> owned;
    for (size_t i = 0; i < m_active_item_receives.size(); ++i) {
        if (m_active_item_receives[i].ptr() == raw) {
            owned = m_active_item_receives.take(i);
            break;
        }
    }
    if (!owned)
        return;

    auto old_timer = move(owned->timer);
    if (old_timer)
        old_timer->stop();
    auto old_notifier = move(owned->notifier);
    if (old_notifier)
        old_notifier->set_enabled(false);

    auto result = move(owned->result);
    auto cb = move(owned->callback);
    owned = nullptr;
    if (cb)
        cb(move(result));
}

}
