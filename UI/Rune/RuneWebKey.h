#pragma once

#include "RuneInput.h"
#include <AK/StringView.h>
#include <AK/Utf8View.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/UIEvents/KeyCode.h>
#include <LibWebCommon/UIEvents/PhysicalKey.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

namespace Ladybird {

namespace detail {

inline bool is_keypad_evdev(u32 code)
{
    switch (code) {
    case KEY_KPASTERISK:
    case KEY_KP7:
    case KEY_KP8:
    case KEY_KP9:
    case KEY_KPMINUS:
    case KEY_KP4:
    case KEY_KP5:
    case KEY_KP6:
    case KEY_KPPLUS:
    case KEY_KP1:
    case KEY_KP2:
    case KEY_KP3:
    case KEY_KP0:
    case KEY_KPDOT:
    case KEY_KPJPCOMMA:
    case KEY_KPENTER:
    case KEY_KPSLASH:
    case KEY_KPEQUAL:
    case KEY_KPPLUSMINUS:
    case KEY_KPCOMMA:
    case KEY_KPLEFTPAREN:
    case KEY_KPRIGHTPAREN:
        return true;
    default:
        return false;
    }
}

inline bool is_keypad_keysym(u32 sym)
{
    if (sym == XKB_KEY_KP_BackTab || sym == XKB_KEY_KP_Equal)
        return true;
    return (sym >= XKB_KEY_KP_Space && sym <= XKB_KEY_KP_Delete)
        || (sym >= XKB_KEY_KP_Multiply && sym <= XKB_KEY_KP_9);
}

inline bool is_printable_code_point(u32 code_point)
{
    return code_point >= 0x20u && code_point != 0x7fu && !(code_point >= 0x80u && code_point <= 0x9fu);
}

inline u32 first_printable_code_point(StringView text)
{
    if (text.is_empty())
        return 0u;
    Utf8View utf8 { text };
    if (!utf8.validate(AllowLonelySurrogates::No))
        return 0u;
    auto it = utf8.begin();
    if (it == utf8.end())
        return 0u;
    auto code_point = *it;
    return is_printable_code_point(code_point) ? code_point : 0u;
}

inline Web::UIEvents::KeyCode key_code_from_xkb_keysym(u32 code, u32 sym)
{
    using namespace Web::UIEvents;
    switch (sym) {
    case XKB_KEY_BackSpace:
        return Key_Backspace;
    case XKB_KEY_Tab:
    case XKB_KEY_KP_Tab:
    case XKB_KEY_ISO_Left_Tab:
    case XKB_KEY_KP_BackTab:
        return Key_Tab;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_Linefeed:
        return Key_Return;
    case XKB_KEY_space:
    case XKB_KEY_KP_Space:
        return Key_Space;
    case XKB_KEY_Escape:
        return Key_Escape;
    case XKB_KEY_Delete:
    case XKB_KEY_KP_Delete:
        return Key_Delete;
    case XKB_KEY_Insert:
    case XKB_KEY_KP_Insert:
        return Key_Insert;
    case XKB_KEY_Home:
    case XKB_KEY_KP_Home:
        return Key_Home;
    case XKB_KEY_End:
    case XKB_KEY_KP_End:
        return Key_End;
    case XKB_KEY_Page_Up:
    case XKB_KEY_KP_Page_Up:
        return Key_PageUp;
    case XKB_KEY_Page_Down:
    case XKB_KEY_KP_Page_Down:
        return Key_PageDown;
    case XKB_KEY_Left:
    case XKB_KEY_KP_Left:
        return Key_Left;
    case XKB_KEY_Up:
    case XKB_KEY_KP_Up:
        return Key_Up;
    case XKB_KEY_Right:
    case XKB_KEY_KP_Right:
        return Key_Right;
    case XKB_KEY_Down:
    case XKB_KEY_KP_Down:
        return Key_Down;
    case XKB_KEY_Shift_L:
        return Key_LeftShift;
    case XKB_KEY_Shift_R:
        return Key_RightShift;
    case XKB_KEY_Control_L:
        return Key_LeftControl;
    case XKB_KEY_Control_R:
        return Key_RightControl;
    case XKB_KEY_Alt_L:
        return Key_LeftAlt;
    case XKB_KEY_Alt_R:
        return Key_RightAlt;
    case XKB_KEY_ISO_Level3_Shift:
        return Key_AltGr;
    case XKB_KEY_Super_L:
        return Key_LeftSuper;
    case XKB_KEY_Super_R:
        return Key_RightSuper;
    case XKB_KEY_Meta_L:
        return code == KEY_LEFTALT ? Key_LeftAlt : Key_LeftSuper;
    case XKB_KEY_Meta_R:
        return code == KEY_RIGHTALT ? Key_RightAlt : Key_RightSuper;
    case XKB_KEY_Caps_Lock:
        return Key_CapsLock;
    case XKB_KEY_Num_Lock:
        return Key_NumLock;
    case XKB_KEY_Scroll_Lock:
        return Key_ScrollLock;
    case XKB_KEY_Print:
        return Key_PrintScreen;
    case XKB_KEY_Sys_Req:
        return Key_SysRq;
    case XKB_KEY_Pause:
    case XKB_KEY_Break:
        return Key_PauseBreak;
    case XKB_KEY_Menu:
        return Key_Menu;
    case XKB_KEY_F1:
        return Key_F1;
    case XKB_KEY_F2:
        return Key_F2;
    case XKB_KEY_F3:
        return Key_F3;
    case XKB_KEY_F4:
        return Key_F4;
    case XKB_KEY_F5:
        return Key_F5;
    case XKB_KEY_F6:
        return Key_F6;
    case XKB_KEY_F7:
        return Key_F7;
    case XKB_KEY_F8:
        return Key_F8;
    case XKB_KEY_F9:
        return Key_F9;
    case XKB_KEY_F10:
        return Key_F10;
    case XKB_KEY_F11:
        return Key_F11;
    case XKB_KEY_F12:
        return Key_F12;
    case XKB_KEY_F13:
        return Key_F13;
    case XKB_KEY_F14:
        return Key_F14;
    case XKB_KEY_F15:
        return Key_F15;
    case XKB_KEY_F16:
        return Key_F16;
    case XKB_KEY_F17:
        return Key_F17;
    case XKB_KEY_F18:
        return Key_F18;
    case XKB_KEY_F19:
        return Key_F19;
    case XKB_KEY_KP_0:
        return Key_0;
    case XKB_KEY_KP_1:
        return Key_1;
    case XKB_KEY_KP_2:
        return Key_2;
    case XKB_KEY_KP_3:
        return Key_3;
    case XKB_KEY_KP_4:
        return Key_4;
    case XKB_KEY_KP_5:
        return Key_5;
    case XKB_KEY_KP_6:
        return Key_6;
    case XKB_KEY_KP_7:
        return Key_7;
    case XKB_KEY_KP_8:
        return Key_8;
    case XKB_KEY_KP_9:
        return Key_9;
    case XKB_KEY_KP_Add:
        return Key_Plus;
    case XKB_KEY_KP_Subtract:
        return Key_Minus;
    case XKB_KEY_KP_Multiply:
        return Key_Asterisk;
    case XKB_KEY_KP_Divide:
        return Key_Slash;
    case XKB_KEY_KP_Decimal:
        return Key_Period;
    case XKB_KEY_KP_Separator:
        return Key_Comma;
    case XKB_KEY_KP_Equal:
        return Key_Equal;
    case XKB_KEY_XF86Copy:
        return Key_Copy;
    case XKB_KEY_XF86Cut:
        return Key_Cut;
    case XKB_KEY_XF86Paste:
        return Key_Paste;
    case XKB_KEY_XF86Back:
        return Key_BrowserBack;
    case XKB_KEY_XF86Forward:
        return Key_BrowserForward;
    case XKB_KEY_XF86Refresh:
    case XKB_KEY_XF86Reload:
        return Key_BrowserRefresh;
    case XKB_KEY_XF86Stop:
        return Key_BrowserStop;
    case XKB_KEY_XF86Search:
        return Key_BrowserSearch;
    case XKB_KEY_XF86Favorites:
        return Key_BrowserFavorites;
    case XKB_KEY_XF86HomePage:
        return Key_BrowserHome;
    case XKB_KEY_XF86AudioLowerVolume:
        return Key_VolumeDown;
    case XKB_KEY_XF86AudioRaiseVolume:
        return Key_VolumeUp;
    case XKB_KEY_XF86AudioMute:
        return Key_Mute;
    case XKB_KEY_XF86AudioPlay:
    case XKB_KEY_XF86AudioPause:
        return Key_PlayPause;
    case XKB_KEY_XF86AudioStop:
        return Key_Stop;
    case XKB_KEY_XF86AudioPrev:
        return Key_PreviousTrack;
    case XKB_KEY_XF86AudioNext:
        return Key_NextTrack;
    case XKB_KEY_XF86AudioMedia:
        return Key_MediaSelect;
    case XKB_KEY_XF86Mail:
        return Key_Email;
    case XKB_KEY_XF86Calculator:
        return Key_Calculator;
    case XKB_KEY_XF86MyComputer:
    case XKB_KEY_XF86Explorer:
        return Key_MyComputer;
    case XKB_KEY_XF86PowerOff:
        return Key_Power;
    case XKB_KEY_XF86Sleep:
        return Key_Sleep;
    case XKB_KEY_XF86WakeUp:
        return Key_Wake;
    default:
        return Key_Invalid;
    }
}

// Fallback for non-layout-dependent keys when XKB provides no keysym.
inline Web::UIEvents::KeyCode key_code_from_special_evdev(u32 code)
{
    using namespace Web::UIEvents;
    switch (code) {
    case KEY_BACKSPACE:
        return Key_Backspace;
    case KEY_TAB:
        return Key_Tab;
    case KEY_ENTER:
    case KEY_KPENTER:
        return Key_Return;
    case KEY_SPACE:
        return Key_Space;
    case KEY_ESC:
        return Key_Escape;
    case KEY_DELETE:
        return Key_Delete;
    case KEY_INSERT:
        return Key_Insert;
    case KEY_HOME:
        return Key_Home;
    case KEY_END:
        return Key_End;
    case KEY_PAGEUP:
        return Key_PageUp;
    case KEY_PAGEDOWN:
        return Key_PageDown;
    case KEY_LEFT:
        return Key_Left;
    case KEY_UP:
        return Key_Up;
    case KEY_RIGHT:
        return Key_Right;
    case KEY_DOWN:
        return Key_Down;
    case KEY_LEFTSHIFT:
        return Key_LeftShift;
    case KEY_RIGHTSHIFT:
        return Key_RightShift;
    case KEY_LEFTCTRL:
        return Key_LeftControl;
    case KEY_RIGHTCTRL:
        return Key_RightControl;
    case KEY_LEFTALT:
        return Key_LeftAlt;
    case KEY_RIGHTALT:
        return Key_RightAlt;
    case KEY_LEFTMETA:
        return Key_LeftSuper;
    case KEY_RIGHTMETA:
        return Key_RightSuper;
    case KEY_CAPSLOCK:
        return Key_CapsLock;
    case KEY_NUMLOCK:
        return Key_NumLock;
    case KEY_SCROLLLOCK:
        return Key_ScrollLock;
    case KEY_SYSRQ:
        return Key_SysRq;
    case KEY_PAUSE:
        return Key_PauseBreak;
    case KEY_COMPOSE:
        return Key_Menu;
    case KEY_F1:
        return Key_F1;
    case KEY_F2:
        return Key_F2;
    case KEY_F3:
        return Key_F3;
    case KEY_F4:
        return Key_F4;
    case KEY_F5:
        return Key_F5;
    case KEY_F6:
        return Key_F6;
    case KEY_F7:
        return Key_F7;
    case KEY_F8:
        return Key_F8;
    case KEY_F9:
        return Key_F9;
    case KEY_F10:
        return Key_F10;
    case KEY_F11:
        return Key_F11;
    case KEY_F12:
        return Key_F12;
    case KEY_F13:
        return Key_F13;
    case KEY_F14:
        return Key_F14;
    case KEY_F15:
        return Key_F15;
    case KEY_F16:
        return Key_F16;
    case KEY_F17:
        return Key_F17;
    case KEY_F18:
        return Key_F18;
    case KEY_F19:
        return Key_F19;
    case KEY_KP0:
        return Key_0;
    case KEY_KP1:
        return Key_1;
    case KEY_KP2:
        return Key_2;
    case KEY_KP3:
        return Key_3;
    case KEY_KP4:
        return Key_4;
    case KEY_KP5:
        return Key_5;
    case KEY_KP6:
        return Key_6;
    case KEY_KP7:
        return Key_7;
    case KEY_KP8:
        return Key_8;
    case KEY_KP9:
        return Key_9;
    case KEY_KPPLUS:
        return Key_Plus;
    case KEY_KPMINUS:
        return Key_Minus;
    case KEY_KPASTERISK:
        return Key_Asterisk;
    case KEY_KPSLASH:
        return Key_Slash;
    case KEY_KPDOT:
        return Key_Period;
    case KEY_KPCOMMA:
    case KEY_KPJPCOMMA:
        return Key_Comma;
    case KEY_KPEQUAL:
        return Key_Equal;
    case KEY_KPLEFTPAREN:
        return Key_LeftParen;
    case KEY_KPRIGHTPAREN:
        return Key_RightParen;
    default:
        return Key_Invalid;
    }
}

inline bool is_character_key_code(Web::UIEvents::KeyCode key)
{
    using namespace Web::UIEvents;
    if ((key >= Key_0 && key <= Key_9) || (key >= Key_A && key <= Key_Z))
        return true;
    switch (key) {
    case Key_RightParen:
    case Key_ExclamationPoint:
    case Key_AtSign:
    case Key_Hashtag:
    case Key_Dollar:
    case Key_Percent:
    case Key_Circumflex:
    case Key_Ampersand:
    case Key_Asterisk:
    case Key_LeftParen:
    case Key_Plus:
    case Key_Minus:
    case Key_Slash:
    case Key_Comma:
    case Key_Period:
    case Key_Colon:
    case Key_DoubleQuote:
    case Key_Apostrophe:
    case Key_Semicolon:
    case Key_LessThan:
    case Key_Equal:
    case Key_GreaterThan:
    case Key_QuestionMark:
    case Key_LeftBracket:
    case Key_RightBracket:
    case Key_Backslash:
    case Key_Underscore:
    case Key_LeftBrace:
    case Key_RightBrace:
    case Key_Pipe:
    case Key_Tilde:
    case Key_Backtick:
        return true;
    default:
        return false;
    }
}

inline Web::UIEvents::KeyModifier rune_web_modifiers(u32 mods, bool keypad)
{
    using namespace Web::UIEvents;
    auto modifiers = KeyModifier::Mod_None;
    if (mods & RuneInput::MOD_ALT)
        modifiers |= KeyModifier::Mod_Alt;
    if (mods & RuneInput::MOD_CTRL)
        modifiers |= KeyModifier::Mod_Ctrl;
    if (mods & RuneInput::MOD_SHIFT)
        modifiers |= KeyModifier::Mod_Shift;
    if (mods & RuneInput::MOD_META)
        modifiers |= KeyModifier::Mod_Super;
    if (keypad)
        modifiers |= KeyModifier::Mod_Keypad;
    return modifiers;
}

}

inline Web::KeyEvent rune_web_key(u32 code, u32 sym, bool down, bool repeat, u32 mods, StringView text)
{
    using namespace Web::UIEvents;

    bool keypad = detail::is_keypad_evdev(code) || detail::is_keypad_keysym(sym);
    auto modifiers = detail::rune_web_modifiers(mods, keypad);
    auto physical = physical_key_from_scan_code(code);
    u32 sym_cp = sym != XKB_KEY_NoSymbol ? xkb_keysym_to_utf32(sym) : 0u;

    auto key = detail::key_code_from_xkb_keysym(code, sym);
    if (key == Key_Invalid && sym != XKB_KEY_NoSymbol)
        key = code_point_to_key_code(sym_cp);
    if (key == Key_Invalid && sym == XKB_KEY_NoSymbol)
        key = detail::key_code_from_special_evdev(code);

    u32 code_point = 0u;
    bool should_insert_text = false;

    if (sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_KP_BackTab) {
        key = Key_Tab;
        modifiers |= KeyModifier::Mod_Shift;
        code_point = '\t';
        should_insert_text = false;
    } else if (key == Key_Return) {
        code_point = '\n';
        should_insert_text = false;
    } else if (key == Key_Tab) {
        code_point = '\t';
        should_insert_text = false;
    } else if (key == Key_Backspace) {
        code_point = '\b';
        should_insert_text = false;
    } else if (key == Key_Escape) {
        code_point = 0x1bu;
        should_insert_text = false;
    } else if (key == Key_Delete) {
        code_point = 0u;
        should_insert_text = false;
    } else {
        u32 text_cp = detail::first_printable_code_point(text);
        if (text_cp != 0u) {
            code_point = text_cp;
            should_insert_text = down;
        } else if (detail::is_printable_code_point(sym_cp)) {
            code_point = sym_cp;
        }
    }

    // Without the active keymap, the unmodified layout key is only known when no modifiers are held.
    auto unmodified = (mods == 0u && !keypad && detail::is_character_key_code(key)) ? key : Key_Invalid;

    return Web::KeyEvent {
        .type = down ? Web::KeyEvent::Type::KeyDown : Web::KeyEvent::Type::KeyUp,
        .key = key,
        .modifiers = modifiers,
        .code_point = code_point,
        .repeat = repeat,
        .should_insert_text = should_insert_text,
        .physical_key = physical,
        .unmodified_key = unmodified,
    };
}

}
