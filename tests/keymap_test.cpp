// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Exhaustive keyboard-encoding tests. Every assertion is checked against the
// xterm convention (verified with `showkey -a` / infocmp on a real xterm):
// the modifier param is 1 + shift + 2*alt + 4*ctrl, cursor keys use SS3 in
// application mode, Alt prefixes ESC, Ctrl maps letters/symbols to C0.

#include <cstdio>
#include <string>
#include <string_view>

#include "toe/input/keymap.hpp"

using namespace toe;

namespace {

int failures = 0;

std::string enc(const KeyEvent &ev, bool app_cursor = false) {
    KeyContext ctx{app_cursor};
    KeyBuf buf;
    auto s = encode_key(ev, ctx, buf);
    return std::string(s.data(), s.size());
}

// Human-readable form: ESC shown as "\e".
std::string show(std::string_view s) {
    std::string o;
    for (char c : s) {
        if (c == 27) o += "\\e";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (static_cast<unsigned char>(c) < 32)
            o += "^" + std::string(1, static_cast<char>('@' + c));
        else o += c;
    }
    return o;
}

KeyEvent special(SpecialKey k, bool shift = false, bool alt = false, bool ctrl = false) {
    KeyEvent e;
    e.key = k;
    e.mods = {ctrl, alt, shift};
    return e;
}
KeyEvent text(std::string s, bool shift = false, bool alt = false, bool ctrl = false) {
    KeyEvent e;
    e.key = TextInput{std::move(s)};
    e.mods = {ctrl, alt, shift};
    return e;
}

void check(const std::string &got, std::string_view want, const char *name) {
    if (got == want) {
        std::printf("ok   %s = %s\n", name, show(got).c_str());
    } else {
        std::printf("FAIL %s: got [%s] want [%s]\n", name, show(got).c_str(),
                    show(std::string{want}).c_str());
        ++failures;
    }
}

std::string enc_kitty(const KeyEvent &ev, std::uint8_t flags) {
    KeyContext ctx{false, flags};
    KeyBuf buf;
    auto s = encode_key(ev, ctx, buf);
    return std::string(s.data(), s.size());
}

} // namespace

int main() {
    // --- plain text ---
    check(enc(text("a")), "a", "plain 'a'");
    check(enc(text("A", true)), "A", "'A' (shift already applied to text)");

    // --- Ctrl + letters -> C0 ---
    check(enc(text("a", false, false, true)), std::string(1, '\x01'), "Ctrl-a = ^A");
    check(enc(text("c", false, false, true)), std::string(1, '\x03'), "Ctrl-c = ^C");
    check(enc(text(" ", false, false, true)), std::string(1, '\0'), "Ctrl-Space = NUL");
    check(enc(text("[", false, false, true)), std::string(1, '\x1b'), "Ctrl-[ = ESC");
    check(enc(text("\\", false, false, true)), std::string(1, '\x1c'), "Ctrl-\\ = FS");
    check(enc(text("]", false, false, true)), std::string(1, '\x1d'), "Ctrl-] = GS");
    check(enc(text("?", false, false, true)), std::string(1, '\x7f'), "Ctrl-? = DEL");

    // --- Alt/Meta prefixes ESC ---
    check(enc(text("x", false, true, false)), "\x1bx", "Alt-x = ESC x");
    check(enc(text("a", false, true, true)), std::string("\x1b") + '\x01', "Ctrl-Alt-a = ESC ^A");

    // --- arrows: plain, and every modifier ---
    check(enc(special(SpecialKey::Up)), "\x1b[A", "Up");
    check(enc(special(SpecialKey::Up, /*shift*/ true)), "\x1b[1;2A", "Shift-Up = 1;2A");
    check(enc(special(SpecialKey::Up, false, /*alt*/ true)), "\x1b[1;3A", "Alt-Up = 1;3A");
    check(enc(special(SpecialKey::Up, false, false, /*ctrl*/ true)), "\x1b[1;5A", "Ctrl-Up = 1;5A");
    check(enc(special(SpecialKey::Left, false, false, true)), "\x1b[1;5D", "Ctrl-Left = 1;5D");
    check(enc(special(SpecialKey::Right, true, false, true)), "\x1b[1;6C",
          "Ctrl-Shift-Right = 1;6C");
    check(enc(special(SpecialKey::Up, true, true, true)), "\x1b[1;8A",
          "Ctrl-Alt-Shift-Up = 1;8A");

    // --- application cursor keys (DECCKM): SS3 when unmodified, CSI when mod ---
    check(enc(special(SpecialKey::Up), /*app*/ true), "\x1bOA", "Up (app mode) = ESC O A");
    check(enc(special(SpecialKey::Up, false, false, true), true), "\x1b[1;5A",
          "Ctrl-Up (app mode) still CSI");

    // --- Home / End ---
    check(enc(special(SpecialKey::Home)), "\x1b[H", "Home");
    check(enc(special(SpecialKey::End, false, false, true)), "\x1b[1;5F", "Ctrl-End = 1;5F");

    // --- tilde cluster ---
    check(enc(special(SpecialKey::Delete)), "\x1b[3~", "Delete");
    check(enc(special(SpecialKey::Delete, true)), "\x1b[3;2~", "Shift-Delete = 3;2~");
    check(enc(special(SpecialKey::PageUp)), "\x1b[5~", "PageUp");
    check(enc(special(SpecialKey::Insert)), "\x1b[2~", "Insert");

    // --- function keys ---
    check(enc(special(SpecialKey::F1)), "\x1bOP", "F1 = ESC O P");
    check(enc(special(SpecialKey::F4)), "\x1bOS", "F4 = ESC O S");
    check(enc(special(SpecialKey::F1, false, false, true)), "\x1b[1;5P", "Ctrl-F1 = 1;5P");
    check(enc(special(SpecialKey::F5)), "\x1b[15~", "F5 = 15~");
    check(enc(special(SpecialKey::F12)), "\x1b[24~", "F12 = 24~");
    check(enc(special(SpecialKey::F5, true)), "\x1b[15;2~", "Shift-F5 = 15;2~");

    // --- editing keys ---
    check(enc(special(SpecialKey::Enter)), "\r", "Enter = CR");
    check(enc(special(SpecialKey::Backspace)), "\x7f", "Backspace = DEL");
    check(enc(special(SpecialKey::Backspace, false, false, true)), "\x08", "Ctrl-Backspace = BS");
    check(enc(special(SpecialKey::Tab)), "\t", "Tab = HT");
    check(enc(special(SpecialKey::Tab, true)), "\x1b[Z", "Shift-Tab = CBT");
    check(enc(special(SpecialKey::Escape)), "\x1b", "Escape");
    check(enc(special(SpecialKey::Enter, false, true)), "\x1b\r", "Alt-Enter = ESC CR");

    // --- Kitty keyboard protocol (Disambiguate flag = 1) -------------------
    constexpr std::uint8_t kDisamb = 1;
    // Legacy vs kitty: Escape is bare ESC legacy, but CSI 27 u under kitty.
    check(enc_kitty(special(SpecialKey::Escape), kDisamb), "\x1b[27u", "kitty Escape = CSI 27 u");
    // Enter, Tab and Backspace stay legacy (so `reset` works after a crash) ...
    check(enc_kitty(special(SpecialKey::Tab), kDisamb), "\t", "kitty Tab stays HT");
    check(enc_kitty(special(SpecialKey::Enter), kDisamb), "\r", "kitty Enter stays CR");
    check(enc_kitty(special(SpecialKey::Backspace), kDisamb), "\x7f", "kitty Backspace stays DEL");
    // ... unless modified, or every key is reported
    check(enc_kitty(special(SpecialKey::Enter, false, true), kDisamb), "\x1b[13;3u", "kitty Alt+Enter = CSI 13;3 u");
    check(enc_kitty(special(SpecialKey::Tab, true), kDisamb), "\x1b[9;2u", "kitty Shift+Tab = CSI 9;2 u");
    check(enc_kitty(special(SpecialKey::Backspace, false, false, true), kDisamb), "\x1b[127;5u",
          "kitty Ctrl+Backspace = CSI 127;5 u");
    check(enc_kitty(special(SpecialKey::Enter), 0x08), "\x1b[13u", "kitty report-all Enter = CSI 13 u");
    // Modified arrows carry the modifier param: Ctrl+Up = CSI 1;5 A.
    check(enc_kitty(special(SpecialKey::Up, false, false, true), kDisamb), "\x1b[1;5A",
          "kitty Ctrl+Up = CSI 1;5 A");
    check(enc_kitty(special(SpecialKey::Up), kDisamb), "\x1b[A", "kitty Up = CSI A");
    check(enc_kitty(special(SpecialKey::F3), kDisamb), "\x1b[13~", "kitty F3 = CSI 13 ~ (never CSI R)");
    // Ctrl+letter disambiguates to CSI <cp> ; <mods> u (Ctrl-A = 97;5u).
    check(enc_kitty(text("\x01", false, false, true), kDisamb), "\x1b[97;5u",
          "kitty Ctrl-A = CSI 97;5 u");
    check(enc_kitty(text("a", true, false, true), kDisamb), "\x1b[97;6u", "kitty Ctrl+Shift+a = CSI 97;6 u");
    check(enc_kitty(text("a", false, true), kDisamb), "\x1b[97;3u", "kitty Alt+a = CSI 97;3 u");
    check(enc_kitty(text("a"), kDisamb), "a", "kitty plain 'a' stays text");
    check(enc_kitty(text("A", true), kDisamb), "A", "kitty shift+a stays text");
    // With no flags active, encoding stays legacy.
    check(enc(special(SpecialKey::Escape)), "\x1b", "legacy Escape stays bare ESC");

    // Report-event-types (flag 2): a release event carries :3; a press with only
    // flag 2 still needs the modifier slot so the event subparam has an anchor.
    {
        KeyEvent e = special(SpecialKey::Up);
        e.kind = KeyEvent::Kind::release;
        KeyContext ctx{false, 0x03}; // disambiguate + report-events
        KeyBuf b; auto s = encode_key(e, ctx, b);
        check(std::string(s.data(), s.size()), "\x1b[1;1:3A", "kitty release event = CSI 1;1:3 A");
        e.kind = KeyEvent::Kind::repeat;
        check(enc_kitty(e, 0x03), "\x1b[1;1:2A", "kitty repeat event = CSI 1;1:2 A");
        e.kind = KeyEvent::Kind::press;
        check(enc_kitty(e, 0x03), "\x1b[A", "kitty press reports no event type");
        KeyEvent c = text("c", false, false, true);
        c.kind = KeyEvent::Kind::release;
        check(enc_kitty(c, 0x03), "\x1b[99;5:3u", "kitty Ctrl+c release = CSI 99;5:3 u");
        KeyEvent a = text("a");
        a.kind = KeyEvent::Kind::release;
        check(enc_kitty(a, 0x03), "", "a text key's release is not reported unless every key is");
        KeyEvent ent = special(SpecialKey::Enter);
        ent.kind = KeyEvent::Kind::release;
        check(enc_kitty(ent, 0x03), "", "Enter reports no release without report-all");
        check(enc_kitty(ent, 0x0b), "\x1b[13;1:3u", "... and does with it");
    }
    // A release event WITHOUT report-events produces nothing (legacy press-only).
    {
        KeyEvent e = special(SpecialKey::Up);
        e.kind = KeyEvent::Kind::release;
        check(enc_kitty(e, 0x01), "", "kitty release suppressed without report-events");
    }
    // Report-all-keys (flag 8): even a plain letter routes through CSI-u.
    check(enc_kitty(text("a"), 0x08), "\x1b[97u", "kitty report-all: 'a' = CSI 97 u");
    check(enc_kitty(text("A", true), 0x08), "\x1b[97;2u", "kitty report-all: shift+a = CSI 97;2 u");
    // ... and with associated text (flag 16): the spec's own examples
    check(enc_kitty(text("a"), 0x18), "\x1b[97;;97u", "kitty text: 'a' = CSI 97;;97 u");
    check(enc_kitty(text("A", true), 0x18), "\x1b[97;2;65u", "kitty text: shift+a = CSI 97;2;65 u (spec)");
    check(enc_kitty(text("\xc3\xa5"), 0x18), "\x1b[229;;229u", "kitty text: \xc3\xa5 = CSI 229;;229 u");
    check(enc_kitty(text("\x01", false, false, true), 0x18), "\x1b[97;5u", "kitty text: ctrl+a has no text");
    {
        KeyEvent ime = text("\xe6\x97\xa5\xe6\x9c\xac");   // an IME commit: no key
        check(enc_kitty(ime, 0x18), "\x1b[0;;26085:26412u", "kitty text: an IME commit = CSI 0;;cp:cp u");
        check(enc_kitty(ime, 0x08), "\xe6\x97\xa5\xe6\x9c\xac", "report-all without text: the commit as text");
        KeyEvent up = text("a");
        up.kind = KeyEvent::Kind::release;
        check(enc_kitty(up, 0x1a), "\x1b[97;1:3u", "kitty text: a release carries no text");
    }
    // Alternate keys (flag 4): shifted key with shift, base layout when it differs
    {
        KeyEvent e = text("1", true, false, true);   // ctrl+shift+1 on US: the host knows '!'
        e.code = '1';
        e.shifted = '!';
        check(enc_kitty(e, 0x05), "\x1b[49:33;6u", "kitty alternates: ctrl+shift+1 = CSI 49:33;6 u");
        check(enc_kitty(e, 0x01), "\x1b[49;6u", "no alternates without flag 4");
        KeyEvent cyr = text("\xd1\x81", false, false, true);   // ctrl+\xd1\x81 on a Cyrillic layout, the C key
        cyr.code = 0x441;
        cyr.base_layout = 'c';
        check(enc_kitty(cyr, 0x05), "\x1b[1089::99;5u", "kitty alternates: base layout key alone = key::base");
        check(enc_kitty(text("A", true, false, true), 0x05), "\x1b[97:65;6u", "ctrl+shift+a: shifted A from the text");
    }
    // Super, hyper, meta and the locks
    {
        KeyEvent e = text("a", false, false, true);
        e.mods.super = true;
        check(enc_kitty(e, kDisamb), "\x1b[97;13u", "kitty ctrl+super+a = CSI 97;13 u");
        KeyEvent caps = text("a", false, false, true);
        caps.mods.caps_lock = true;
        check(enc_kitty(caps, kDisamb), "\x1b[97;5u", "locks never ride on text keys under disambiguate");
        check(enc_kitty(caps, 0x08), "\x1b[97;69u", "... and do under report-all (64 + ctrl 4 + 1)");
        KeyEvent up = special(SpecialKey::Up);
        up.mods.num_lock = true;
        check(enc_kitty(up, kDisamb), "\x1b[1;129A", "a functional key reports num lock");
        check(enc(up), "\x1b[A", "legacy never encodes locks");
    }
    // Every functional key has its number
    check(enc_kitty(special(SpecialKey::F13), kDisamb), "\x1b[57376u", "F13 = CSI 57376 u");
    check(enc_kitty(special(SpecialKey::F35), kDisamb), "\x1b[57398u", "F35 = CSI 57398 u");
    check(enc_kitty(special(SpecialKey::KpEnter), kDisamb), "\x1b[57414u", "KP_Enter = CSI 57414 u");
    check(enc_kitty(special(SpecialKey::KpUp), kDisamb), "\x1b[57419u", "KP_Up = CSI 57419 u");
    check(enc_kitty(special(SpecialKey::KpDelete), kDisamb), "\x1b[57426u", "KP_Delete = CSI 57426 u");
    check(enc_kitty(special(SpecialKey::KpBegin), kDisamb), "\x1b[E", "KP_Begin = CSI E");
    check(enc_kitty(special(SpecialKey::Kp5), kDisamb), "5", "KP_5 unmodified still types");
    check(enc_kitty(special(SpecialKey::Kp5, false, false, true), kDisamb), "\x1b[57404;5u", "ctrl+KP_5 = CSI 57404;5 u");
    check(enc_kitty(special(SpecialKey::KpAdd), 0x18), "\x1b[57413;;43u", "KP_Add, report-all + text");
    check(enc_kitty(special(SpecialKey::MediaPlayPause), kDisamb), "\x1b[57430u", "Play/Pause = CSI 57430 u");
    check(enc_kitty(special(SpecialKey::MuteVolume), kDisamb), "\x1b[57440u", "Mute = CSI 57440 u");
    check(enc_kitty(special(SpecialKey::CapsLock), kDisamb), "", "Caps Lock is silent unless every key is reported");
    check(enc_kitty(special(SpecialKey::PrintScreen), kDisamb), "\x1b[57361u", "Print Screen = CSI 57361 u");
    check(enc_kitty(special(SpecialKey::Menu), kDisamb), "\x1b[57363u", "Menu = CSI 57363 u");
    // Modifier keys under report-all carry their own effect
    {
        KeyEvent sh = special(SpecialKey::LeftShift);
        check(enc_kitty(sh, 0x08), "\x1b[57441;2u", "LeftShift press = CSI 57441;2 u (its own bit set)");
        sh.kind = KeyEvent::Kind::release;
        sh.mods.shift = true;
        check(enc_kitty(sh, 0x0a), "\x1b[57441;1:3u", "LeftShift release = CSI 57441;1:3 u (bit cleared)");
        check(enc_kitty(special(SpecialKey::RightControl), 0x08), "\x1b[57448;5u", "RightControl = CSI 57448;5 u");
        check(enc_kitty(special(SpecialKey::LeftShift), kDisamb), "", "modifier keys are silent without report-all");
    }
    // Legacy: keypad keys as their main-block twins, the rest kitty's way
    check(enc(special(SpecialKey::Kp7)), "7", "legacy KP_7 = 7");
    check(enc(special(SpecialKey::KpUp)), "\x1b[A", "legacy KP_Up = Up");
    check(enc(special(SpecialKey::KpUp), true), "\x1bOA", "legacy KP_Up (app mode) = SS3 A");
    check(enc(special(SpecialKey::KpEnter)), "\r", "legacy KP_Enter = CR");
    check(enc(special(SpecialKey::Menu)), "\x1b[29~", "legacy Menu = CSI 29 ~");
    check(enc(special(SpecialKey::F13)), "\x1b[57376u", "legacy F13 = CSI 57376 u (kitty's choice)");
    check(enc(special(SpecialKey::LeftShift)), "", "legacy modifier keys say nothing");
    check(enc(special(SpecialKey::Tab, true, true)), "\x1b\x1b[Z", "legacy Alt+Shift+Tab = ESC CSI Z");

    // Text longer than KeyBuf (an IME commit, a typed burst) must not write
    // past the buffer: it encodes to nothing, and the host sends it raw.
    // This used to overflow the stack (found by ASan in hand).
    {
        const std::string long_text(200, 'x');
        check(enc(text(long_text)), "", "text longer than KeyBuf encodes to nothing (no overflow)");
        KeyEvent alt = text(long_text);
        alt.mods.alt = true;
        check(enc(alt), "", "alt + long text: no overflow either");
        check(enc(text(std::string(KeyBuf{}.size(), 'y'))), std::string(KeyBuf{}.size(), 'y'), "text exactly KeyBuf-sized still encodes");
        check(enc_kitty(text(long_text), 0x18), long_text.substr(0, 0), "report-all + text: too long for a report, too long to send");
    }

    if (failures == 0) {
        std::printf("all keymap tests passed\n");
        return 0;
    }
    std::printf("%d keymap test(s) failed\n", failures);
    return 1;
}
