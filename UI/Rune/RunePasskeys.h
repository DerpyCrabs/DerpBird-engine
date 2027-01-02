#pragma once

#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/Random.h>
#include <AK/Utf16String.h>
#include <LibUnicode/Normalize.h>
#include <LibWebView/PasskeyPrompts.h>

namespace Ladybird {

// Only the local chrome receives this state. Neither the automation snapshot
// nor a dialog.answer command from a page can see or answer a ceremony.
class RunePasskeys {
    enum class Step { Choice, Touch, Pin, Message };
    struct Prompt {
        Step step;
        u64 answer;
        String token { AK::generate_random_uuid() };
        JsonObject dialog {};
        ByteBuffer qr {};
        u32 side { 0 };
        u32 count { 0 };
        size_t minimum { 0 };
        bool confirm { false };
        bool conditional { false };
        bool show_code { false };
    };

public:
    ~RunePasskeys()
    {
        on_change = {};
        m_image_owner = 0;
        auto pending = move(m_pending);
        for (auto& [view, prompt] : pending) {
            switch (prompt.step) {
            case Step::Choice:
                if (answer_choice)
                    answer_choice(view, prompt.answer, {});
                break;
            case Step::Touch:
                if (cancel_touch)
                    cancel_touch(view, prompt.answer);
                break;
            case Step::Pin:
                if (answer_pin)
                    answer_pin(view, prompt.answer, {});
                break;
            case Step::Message:
                break;
            }
        }
    }

    Function<void(u64, u64, Optional<u32>)> answer_choice;
    Function<void(u64, u64, Optional<String>)> answer_pin;
    Function<void(u64, u64)> cancel_touch;
    Function<void()> on_change;
    Function<bool(u64, u32, ReadonlyBytes)> upload;
    Function<void(u64)> remove_image;

    bool active(u64 id) const { return m_pending.contains(id); }
    bool conditional(u64 id) const
    {
        auto it = m_pending.find(id);
        return it != m_pending.end() && it->value.conditional;
    }

    void choice(u64 id, u64 answer, WebView::PasskeyChoiceKind kind, String const& site, Vector<Utf16String> const& options)
    {
        using enum WebView::PasskeyChoiceKind;
        bool creating = kind == Authenticator || kind == OtherWaysToCreate;
        Prompt prompt { Step::Choice, answer };
        prompt.conditional = kind == AccountForFormControl && !options.is_empty();
        prompt.count = options.size();
        auto& dlg = prompt.dialog;
        dlg.set("kind"sv, options.is_empty() ? "passkey-message"sv : prompt.conditional ? "passkey-inline"sv : "passkey-choice"sv);
        dlg.set("title"sv, title(site, creating));
        if (options.is_empty())
            dlg.set("message"sv, "No passkey is available in DerpBird. Sign in another way and then create a passkey here."sv);
        else if (kind == PasskeysNotRead)
            dlg.set("message"sv, "DerpBird couldn’t read your passkeys. Your keyring may be locked."sv);
        else if (kind == OtherWaysToSignIn || kind == OtherWaysToCreate)
            dlg.set("message"sv, "We couldn’t verify your identity. Choose how to continue."sv);
        else
            dlg.set("message"sv, creating ? "Choose where to save your passkey."sv : "Choose a passkey to sign in."sv);
        JsonArray accounts;
        for (auto const& option : options) {
            JsonObject row;
            row.set("id"sv, String::number(accounts.size()));
            row.set("username"sv, option.to_utf8_but_should_be_ported_to_utf16());
            accounts.must_append(move(row));
        }
        dlg.set("accounts"sv, move(accounts));
        present(id, move(prompt));
    }

    void touch(u64 id, u64 answer, WebView::SecurityKeyPromptKind kind, String const& site, ByteBuffer code)
    {
        Prompt prompt { Step::Touch, answer };
        prompt.dialog.set("kind"sv, "passkey-touch"sv);
        prompt.dialog.set("title"sv, title(site, kind == WebView::SecurityKeyPromptKind::CreatePasskey));
        for (u32 n = 21; n <= 177; n += 4) {
            if (code.size() != n * n)
                continue;
            prompt.side = n;
            prompt.qr = move(code);
            prompt.show_code = true;
            break;
        }
        prompt.dialog.set("message"sv, prompt.show_code ? phone_instruction : key_instruction);
        present(id, move(prompt));
    }

    void phone(u64 id, WebView::PhonePromptState state)
    {
        auto it = m_pending.find(id);
        if (it == m_pending.end() || !it->value.side)
            return;
        auto& prompt = it->value;
        using enum WebView::PhonePromptState;
        prompt.show_code = state == ShowsQRCode;
        StringView status;
        switch (state) {
        case ShowsQRCode: status = phone_instruction; break;
        case BluetoothIsOff: status = "Turn on Bluetooth to use your phone, or touch your security key."sv; break;
        case BluetoothIsNotAllowed: status = "Allow DerpBird to use Bluetooth in system settings, or touch your security key."sv; break;
        case NoBluetooth: status = "This computer has no Bluetooth. Connect and touch your security key."sv; break;
        case Connecting: status = "Connecting to your phone…"sv; break;
        case WaitingForUser: status = "Continue on your phone."sv; break;
        }
        prompt.dialog.set("message"sv, status);
        if (on_change)
            on_change();
    }

    void pin(u64 id, u64 answer, WebView::PinPromptReason reason, String const& site)
    {
        using enum WebView::PinPromptReason;
        Prompt prompt { Step::Pin, answer };
        auto hardware = reason == SecurityKeyRequired || reason == SecurityKeyWrong;
        prompt.minimum = hardware ? 4 : WebView::shortest_browser_pin;
        prompt.confirm = reason == NewBrowserPin;
        auto& dlg = prompt.dialog;
        dlg.set("pinMinimum"sv, prompt.minimum);
        dlg.set("kind"sv, prompt.confirm ? "passkey-new-pin"sv : "passkey-pin"sv);
        dlg.set("title"sv, prompt.confirm ? "Choose a passkey PIN"sv : hardware ? "Enter your security key PIN"sv : "Enter your passkey PIN"sv);
        dlg.set("action"sv, "Continue"sv);
        if (prompt.confirm)
            dlg.set("message"sv, MUST(String::formatted("Use at least {} characters. You’ll need this PIN for passkeys saved in DerpBird. If you forget it, you’ll lose access to them.", prompt.minimum)));
        else
            dlg.set("message"sv, MUST(String::formatted("Verify your identity for {}.", site)));
        if (reason == SecurityKeyWrong || reason == BrowserPinWrong)
            dlg.set("warning"sv, "Incorrect PIN. Try again."sv);
        present(id, move(prompt));
    }

    void message(u64 id, WebView::PasskeyMessage reason, String const& site)
    {
        using enum WebView::PasskeyMessage;
        Prompt prompt { Step::Message, 0 };
        auto& dlg = prompt.dialog;
        dlg.set("kind"sv, "passkey-message"sv);
        StringView text;
        switch (reason) {
        case SecurityKeyHasNoPasskey: text = "This security key has no passkey for this site. Try another way to sign in."sv; break;
        case SecurityKeyAlreadyHasPasskey: text = "This security key already has a passkey for your account."sv; break;
        case SecurityKeyPinBlocked: text = "Reconnect your security key and try again. After too many incorrect PINs you may need to reset the key."sv; break;
        case SecurityKeyNotSupported: text = "Your security key doesn’t support this request."sv; break;
        case PhoneHasNoPasskey: text = "Your phone has no passkey for this site. Try another way to sign in."sv; break;
        case PhoneAlreadyHasPasskey: text = "This phone already has a passkey for your account."sv; break;
        case PhoneNotSupported: text = "Your phone doesn’t support this request."sv; break;
        }
        dlg.set("title"sv, MUST(String::formatted("Passkeys for {}", site)));
        dlg.set("message"sv, text);
        present(id, move(prompt));
    }

    void append_local(JsonObject& state, u64 view)
    {
        auto it = m_pending.find(view);
        bool show = it != m_pending.end() && !state.has("dialog"sv);
        auto* prompt = show ? &it->value : nullptr;
        if (m_image_owner && (!prompt || !prompt->show_code || m_image_owner != view))
            clear_image();
        if (!prompt)
            return;
        auto dialog = prompt->dialog;
        if (prompt->show_code) {
            if (!m_image_owner && upload_code(*prompt))
                m_image_owner = view;
            if (m_image_owner) {
                dialog.set("qrImage"sv, image_key);
                dialog.set("qrSize"sv, image_width(prompt->side));
            } else {
                dialog.set("message"sv, key_instruction);
            }
        }
        state.set("dialog"sv, move(dialog));
    }

    bool answer(u64 view, JsonObject const& data)
    {
        auto it = m_pending.find(view);
        if (it == m_pending.end() || data.get_string("type"sv) != "dialog.answer"sv || data.get_string("id"sv) != it->value.token)
            return false;
        auto& prompt = it->value;
        if (!data.get_bool("accepted"sv).value_or(false)) {
            dismiss(view, true);
            return true;
        }
        auto value = data.get_string("value"sv).value_or(String {});
        if (prompt.step == Step::Choice) {
            auto index = value.bytes_as_string_view().to_number<u32>();
            if (!index.has_value() || *index >= prompt.count)
                return true;
            auto id = prompt.answer;
            erase(view);
            if (answer_choice)
                answer_choice(view, id, index);
        } else if (prompt.step == Step::Pin) {
            auto normalized = Unicode::normalize(value.bytes_as_string_view(), Unicode::NormalizationForm::NFC);
            if (normalized.code_points().length() < prompt.minimum || (prompt.confirm && data.get_string("confirm"sv) != value)) {
                prompt.dialog.set("warning"sv, normalized.code_points().length() < prompt.minimum ? "The PIN is too short."sv : "The PINs don’t match."sv);
                if (on_change)
                    on_change();
                return true;
            }
            auto id = prompt.answer;
            erase(view);
            if (answer_pin)
                answer_pin(view, id, move(value));
        } else {
            return true;
        }
        if (on_change)
            on_change();
        return true;
    }

    void dismiss(u64 view, bool cancel = false)
    {
        if (!active(view) || (!cancel && m_pending.find(view)->value.step == Step::Message))
            return;
        erase(view, cancel || m_pending.find(view)->value.step != Step::Touch);
        if (on_change)
            on_change();
    }

    void erase(u64 view, bool cancel = false)
    {
        if (m_image_owner == view)
            clear_image();
        auto previous = m_pending.take(view);
        if (!previous.has_value() || !cancel)
            return;
        switch (previous->step) {
        case Step::Choice:
            if (answer_choice)
                answer_choice(view, previous->answer, {});
            break;
        case Step::Touch:
            if (cancel_touch)
                cancel_touch(view, previous->answer);
            break;
        case Step::Pin:
            if (answer_pin)
                answer_pin(view, previous->answer, {});
            break;
        case Step::Message:
            break;
        }
    }

    void clear_image()
    {
        if (m_image_owner && remove_image)
            remove_image(image_key);
        m_image_owner = 0;
    }

private:
    static constexpr auto phone_instruction = "Scan with your phone’s camera, or connect and touch your security key."sv;
    static constexpr auto key_instruction = "Connect your security key and touch it to continue."sv;
    static constexpr u64 image_key = 0x504153534b455951ULL;
    static u32 image_width(u32 side) { return (side + 8) * (208 / (side + 8)); }

    static String title(String const& site, bool creating)
    {
        return MUST(String::formatted("{} {}", creating ? "Create a passkey for"sv : "Sign in to"sv, site));
    }

    void present(u64 view, Prompt prompt)
    {
        erase(view);
        prompt.dialog.set("id"sv, prompt.token);
        m_pending.set(view, move(prompt));
        if (on_change)
            on_change();
    }

    bool upload_code(Prompt const& prompt)
    {
        if (!upload)
            return false;
        // Preserve the supplied module grid with a four-module quiet zone.
        u32 width = image_width(prompt.side);
        auto scale = width / (prompt.side + 8);
        auto rgba = MUST(ByteBuffer::create_uninitialized(width * width * 4));
        rgba.bytes().fill(255);
        for (u32 y = 0; y < width; ++y) {
            for (u32 x = 0; x < width; ++x) {
                auto i = x / scale;
                auto j = y / scale;
                if (i < 4 || i >= prompt.side + 4 || j < 4 || j >= prompt.side + 4)
                    continue;
                if (prompt.qr[(j - 4) * prompt.side + i - 4])
                    memset(rgba.data() + (y * width + x) * 4, 0, 3);
            }
        }
        return upload(image_key, width, rgba.bytes());
    }

    HashMap<u64, Prompt> m_pending;
    u64 m_image_owner { 0 };
};

}
