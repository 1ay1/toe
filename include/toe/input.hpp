// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Input event value types, shared by the platform layer (which produces them)
// and the terminal (which consumes them). Kept free of both Wayland/X11 and
// PTY concerns so it can sit at the bottom of the dependency graph.
//
// A key press is *either* text or a special key — never both, never neither.
// Encoding that as a sum type makes the degenerate states of a
// struct-with-two-fields unrepresentable.

#ifndef TOE_INPUT_HPP
#define TOE_INPUT_HPP

#include <string>
#include <variant>
#include <cstdint>

namespace toe {

enum class SpecialKey {
    // Editing / navigation
    Enter, Backspace, Tab, Escape, Up, Down, Left, Right,
    Home, End, PageUp, PageDown, Delete, Insert,
    // Function keys
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    // Keypad (numeric enter is distinct so apps in keypad mode can tell)
    KpEnter,
    // Everything else the kitty keyboard protocol names, in its table's
    // order: each is CSI <number> u from CapsLock (57358) on, with the gaps
    // kitty leaves (F1-F12's private numbers) skipped. Legacy mode sends the
    // keypad's text keys as their characters, its navigation keys as the
    // main block's, the rest as CSI u (kitty's choice: usable everywhere).
    CapsLock, ScrollLock, NumLock, PrintScreen, Pause, Menu,
    F13, F14, F15, F16, F17, F18, F19, F20, F21, F22, F23, F24,
    F25, F26, F27, F28, F29, F30, F31, F32, F33, F34, F35,
    Kp0, Kp1, Kp2, Kp3, Kp4, Kp5, Kp6, Kp7, Kp8, Kp9,
    KpDecimal, KpDivide, KpMultiply, KpSubtract, KpAdd, KpEqual, KpSeparator,
    KpLeft, KpRight, KpUp, KpDown, KpPageUp, KpPageDown, KpHome, KpEnd, KpInsert, KpDelete, KpBegin,
    MediaPlay, MediaPause, MediaPlayPause, MediaReverse, MediaStop, MediaFastForward, MediaRewind,
    MediaTrackNext, MediaTrackPrevious, MediaRecord, LowerVolume, RaiseVolume, MuteVolume,
    LeftShift, LeftControl, LeftAlt, LeftSuper, LeftHyper, LeftMeta,
    RightShift, RightControl, RightAlt, RightSuper, RightHyper, RightMeta,
    IsoLevel3Shift, IsoLevel5Shift,
};

struct TextInput {
    std::string utf8; // one or more UTF-8 codepoints of ordinary input
};

struct Modifiers {
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    // The kitty protocol's other modifiers. super is Cmd on the Mac and the
    // Windows/Logo key elsewhere; hyper and meta exist only under XKB rules
    // that make them. The locks are their STATE (on/off), not a held key.
    bool super = false;
    bool hyper = false;
    bool meta = false;
    bool caps_lock = false;
    bool num_lock = false;
};

struct KeyEvent {
    // The kind of key transition. Only meaningful to hosts/apps that opt into
    // the Kitty keyboard protocol's "report event types" flag; press is the
    // universal default every legacy path assumes.
    enum class Kind : std::uint8_t { press = 1, repeat = 2, release = 3 };

    std::variant<TextInput, SpecialKey> key;
    Modifiers mods{};
    Kind kind{Kind::press};
    // What the host knows of the physical key, for the kitty protocol (0 =
    // unknown; toe then works it out from the text). `code`: the key's
    // character on the active layout, UNshifted (the 'a' of shift+a, the '1'
    // of shift+1 on US). `shifted`: the same key's shifted character, when
    // shift is held. `base_layout`: the key's character on a US PC-101
    // layout (the 'c' of ctrl+С on a Cyrillic layout).
    char32_t code = 0;
    char32_t shifted = 0;
    char32_t base_layout = 0;
};

} // namespace toe

#endif // TOE_INPUT_HPP
