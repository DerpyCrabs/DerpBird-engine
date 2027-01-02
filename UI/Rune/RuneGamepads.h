#pragma once

#include <AK/Noncopyable.h>
#include <AK/OwnPtr.h>
#include <AK/Types.h>
#include <Hub/HubServerEndpoint.h>
#include <LibGamepad/SDLGamepadSource.h>
#include <LibWebView/GamepadSource.h>

namespace Ladybird {

// Reads gamepads via SDL in the UI process, as the Hub links no platform input library.
class RuneGamepads final {
    AK_MAKE_NONCOPYABLE(RuneGamepads);
    AK_MAKE_NONMOVABLE(RuneGamepads);

public:
    explicit RuneGamepads(HubServerEndpoint::Proxy& hub)
        : m_hub(hub)
    {
    }

    void gamepad_start(bool ignore_system_gamepads)
    {
        if (m_gamepad_source)
            return;
        m_gamepad_source = make<Gamepad::SDLGamepadSource>(
            ignore_system_gamepads ? Gamepad::IgnoreSystemGamepads::Yes : Gamepad::IgnoreSystemGamepads::No);
        m_gamepad_source->on_gamepad_connected = [this](auto description, auto state) {
            m_hub.async_gamepad_connected(description, state);
        };
        m_gamepad_source->on_gamepad_disconnected = [this](auto handle) {
            m_hub.async_gamepad_disconnected(handle);
        };
        m_gamepad_source->on_gamepad_states_changed = [this](auto states) {
            if (!states.is_empty())
                m_hub.async_gamepad_states_changed(states);
        };
        m_gamepad_source->start();
    }

    void gamepad_set_polling(bool polling)
    {
        if (m_gamepad_source)
            m_gamepad_source->set_polling(polling);
    }

    void gamepad_rumble(u32 handle, u16 low_frequency_magnitude, u16 high_frequency_magnitude, u32 duration_ms)
    {
        if (m_gamepad_source)
            m_gamepad_source->rumble(handle, low_frequency_magnitude, high_frequency_magnitude, duration_ms);
    }

    void gamepad_rumble_triggers(u32 handle, u16 left_magnitude, u16 right_magnitude, u32 duration_ms)
    {
        if (m_gamepad_source)
            m_gamepad_source->rumble_triggers(handle, left_magnitude, right_magnitude, duration_ms);
    }

private:
    HubServerEndpoint::Proxy& m_hub;
    OwnPtr<WebView::GamepadSource> m_gamepad_source;
};

}
