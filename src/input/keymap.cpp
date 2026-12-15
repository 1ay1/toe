// SPDX-License-Identifier: LGPL-2.0-or-later

#include "toe/input/keymap.hpp"

namespace toe {

namespace {

// The kitty modifier bits: shift 1, alt 2, ctrl 4, super 8, hyper 16, meta
// 32, caps_lock 64, num_lock 128. The legacy encodings carry the first six
// (xterm's 1 + shift + 2*alt + 4*ctrl, kitty's super/hyper/meta above them);
// the locks only ever reach a kitty-form report.
constexpr int mod_bits(Modifiers m, bool locks) noexcept {
    int b = 0;
    if (m.shift) b |= 1;
    if (m.alt) b |= 2;
    if (m.ctrl) b |= 4;
    if (m.super) b |= 8;
    if (m.hyper) b |= 16;
    if (m.meta) b |= 32;
    if (locks && m.caps_lock) b |= 64;
    if (locks && m.num_lock) b |= 128;
    return b;
}

// The xterm modifier parameter: 1 + the bits. A value of 1 means "no
// modifiers" and is omitted from the sequence.
constexpr int modifier_param(Modifiers m) noexcept { return 1 + mod_bits(m, false); }

// A minimal byte writer over a fixed buffer. Bounded: KeyBuf is sized for the
// longest escape sequence, but a TextInput's length is the HOST's choice (an
// IME commit, a typed burst), so plain text can exceed it. Writes past the end
// are dropped and `overflow` is set; encode_key returns an empty span then,
// and a host should send long text as-is (it needs no encoding).
struct Writer {
    KeyBuf &buf;
    std::size_t n = 0;
    bool overflow = false;
    void put(char c) noexcept {
        if (n < buf.size()) buf[n++] = c;
        else overflow = true;
    }
    void puts(const char *s) noexcept {
        while (*s) put(*s++);
    }
    // Write a non-negative integer of any width (kitty codepoints reach 7 digits).
    void num(long v) noexcept {
        if (v < 0) v = 0;
        char tmp[12];
        int i = 0;
        do { tmp[i++] = static_cast<char>('0' + v % 10); v /= 10; } while (v > 0);
        while (i > 0) put(tmp[--i]);
    }
    std::span<const char> done() const noexcept {
        if (overflow) return {};
        return {buf.data(), n};
    }
};

// A CSI/SS3 special key with a trailing letter final (arrows, Home/End, F1-F4).
// Emits: ESC [ <letter>  |  ESC [ 1 ; <mod> <letter>  |  (app) ESC O <letter>.
std::span<const char> letter_key(char final, int mod, bool ss3, KeyBuf &buf) noexcept {
    Writer w{buf};
    w.put('\x1b');
    if (mod != 1) {
        // Modified keys always use CSI form with the 1;<mod> prefix.
        w.put('[');
        w.put('1');
        w.put(';');
        w.num(mod);
        w.put(final);
    } else if (ss3) {
        w.put('O');
        w.put(final);
    } else {
        w.put('[');
        w.put(final);
    }
    return w.done();
}

// A CSI-tilde key (Insert/Delete/PageUp/PageDown/F5-F12): ESC [ <n> ~  or
// ESC [ <n> ; <mod> ~.
std::span<const char> tilde_key(int n, int mod, KeyBuf &buf) noexcept {
    Writer w{buf};
    w.put('\x1b');
    w.put('[');
    w.num(n);
    if (mod != 1) {
        w.put(';');
        w.num(mod);
    }
    w.put('~');
    return w.done();
}

// Encode a single-character TextInput, applying Ctrl (-> C0 control) and Alt
// (-> ESC prefix) the way a VT terminal does.
std::span<const char> text_key(std::string_view utf8, Modifiers m, KeyBuf &buf) noexcept {
    Writer w{buf};

    // Alt/Meta prefixes the whole thing with ESC.
    if (m.alt) w.put('\x1b');

    if (m.ctrl && utf8.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(utf8[0]);
        // Ctrl maps a key to its C0 control: mask off bits 6/7.
        //   Ctrl-@ -> NUL(0), Ctrl-A..Z -> 1..26, Ctrl-[ -> 27, Ctrl-\ -> 28,
        //   Ctrl-] -> 29, Ctrl-^ -> 30, Ctrl-_ -> 31, Ctrl-Space -> NUL.
        char ctl;
        if (c == ' ' || c == '@') {
            ctl = 0;
        } else if (c >= 'a' && c <= 'z') {
            ctl = static_cast<char>(c - 'a' + 1);
        } else if (c >= 'A' && c <= 'Z') {
            ctl = static_cast<char>(c - 'A' + 1);
        } else if (c >= '[' && c <= '_') {
            ctl = static_cast<char>(c - '[' + 27); // [ \ ] ^ _ -> 27..31
        } else if (c == '/') {
            ctl = 31; // common Ctrl-/ == Ctrl-_
        } else if (c == '?') {
            ctl = 0x7f; // Ctrl-? == DEL
        } else {
            // No control mapping: send the character unmodified.
            for (char ch : utf8) w.put(ch);
            return w.done();
        }
        w.put(ctl);
        return w.done();
    }

    // Ordinary text (possibly Alt-prefixed above).
    for (char ch : utf8) w.put(ch);
    return w.done();
}

// --- UTF-8, for key codes and associated text -------------------------------

// Decode one codepoint at s[i], advancing i; U+FFFD for a malformed byte.
char32_t next_cp(std::string_view s, std::size_t &i) noexcept {
    const auto c = static_cast<unsigned char>(s[i++]);
    if (c < 0x80) return c;
    int n;
    char32_t cp;
    if ((c >> 5) == 0x6) { n = 1; cp = c & 0x1Fu; }
    else if ((c >> 4) == 0xE) { n = 2; cp = c & 0x0Fu; }
    else if ((c >> 3) == 0x1E) { n = 3; cp = c & 0x07u; }
    else return 0xFFFD;
    for (int k = 0; k < n; ++k) {
        if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3Fu);
    }
    return cp;
}

std::size_t count_cps(std::string_view s) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size();) { (void)next_cp(s, i); ++n; }
    return n;
}

// Control codes (C0, DEL, C1) never travel as associated text.
bool has_controls(std::string_view s) noexcept {
    for (std::size_t i = 0; i < s.size();) {
        const char32_t c = next_cp(s, i);
        if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return true;
    }
    return false;
}

// --- Kitty keyboard protocol -------------------------------------------------
//
//   CSI key[:shifted[:base]] ; mods[:event] ; text u
//
// https://sw.kovidgoyal.net/kitty/keyboard-protocol/ -- the enhancement flags:
// 1 disambiguate, 2 report event types, 4 report alternate keys, 8 report all
// keys as escape codes, 16 report associated text.

struct Report {
    long key = 0;
    char final = 'u';
    char32_t shifted = 0, base = 0;   // alternates (flag 4)
    int mods = 0;                     // bits, not yet + 1
    int event = 0;                    // 1 press, 2 repeat, 3 release; 0 = not reported
    std::string_view text;            // associated text (flag 16), UTF-8
};

std::span<const char> serialize(const Report &r, KeyBuf &buf) noexcept {
    Writer w{buf};
    w.put('\x1b');
    w.put('[');
    const bool alts = r.shifted != 0 || r.base != 0;
    const bool second = r.mods != 0 || r.event > 1;   // a press is the default: never written
    const bool third = !r.text.empty();
    // `CSI 1 ; mods X`: the 1 goes when nothing follows it
    if (r.key != 1 || alts || second || third) w.num(r.key);
    if (alts) {
        w.put(':');
        if (r.shifted != 0) w.num(static_cast<long>(r.shifted));
        if (r.base != 0) {
            w.put(':');
            w.num(static_cast<long>(r.base));
        }
    }
    if (second || third) {
        w.put(';');
        if (second) {
            w.num(r.mods + 1);
            if (r.event > 1) {
                w.put(':');
                w.num(r.event);
            }
        }
    }
    if (third) {
        w.put(';');
        bool first = true;
        for (std::size_t i = 0; i < r.text.size();) {
            if (!first) w.put(':');
            first = false;
            w.num(static_cast<long>(next_cp(r.text, i)));
        }
    }
    w.put(r.final);
    if (w.overflow && third) {   // text too long to report: the key without it
        Report bare = r;
        bare.text = {};
        return serialize(bare, buf);
    }
    return w.done();
}

// The kitty number and final of a functional key.
struct Fn {
    long num;
    char final;
};

template <class E> constexpr int idx(E a, E b) noexcept { return static_cast<int>(a) - static_cast<int>(b); }

constexpr bool in(SpecialKey k, SpecialKey lo, SpecialKey hi) noexcept {
    return static_cast<int>(k) >= static_cast<int>(lo) && static_cast<int>(k) <= static_cast<int>(hi);
}

Fn kitty_fn(SpecialKey k) noexcept {
    using S = SpecialKey;
    switch (k) {
    case S::Up: return {1, 'A'};
    case S::Down: return {1, 'B'};
    case S::Right: return {1, 'C'};
    case S::Left: return {1, 'D'};
    case S::Home: return {1, 'H'};
    case S::End: return {1, 'F'};
    case S::KpBegin: return {1, 'E'};
    case S::F1: return {1, 'P'};
    case S::F2: return {1, 'Q'};
    case S::F3: return {13, '~'};
    case S::F4: return {1, 'S'};
    case S::F5: return {15, '~'};
    case S::F6: return {17, '~'};
    case S::F7: return {18, '~'};
    case S::F8: return {19, '~'};
    case S::F9: return {20, '~'};
    case S::F10: return {21, '~'};
    case S::F11: return {23, '~'};
    case S::F12: return {24, '~'};
    case S::Insert: return {2, '~'};
    case S::Delete: return {3, '~'};
    case S::PageUp: return {5, '~'};
    case S::PageDown: return {6, '~'};
    case S::Enter: return {13, 'u'};
    case S::Tab: return {9, 'u'};
    case S::Backspace: return {127, 'u'};
    case S::Escape: return {27, 'u'};
    case S::KpEnter: return {57414, 'u'};
    default: break;
    }
    if (in(k, S::CapsLock, S::Menu)) return {57358 + idx(k, S::CapsLock), 'u'};
    if (in(k, S::F13, S::F35)) return {57376 + idx(k, S::F13), 'u'};
    if (in(k, S::Kp0, S::KpAdd)) return {57399 + idx(k, S::Kp0), 'u'};
    if (in(k, S::KpEqual, S::KpDelete)) return {57415 + idx(k, S::KpEqual), 'u'};
    if (in(k, S::MediaPlay, S::MuteVolume)) return {57428 + idx(k, S::MediaPlay), 'u'};
    if (in(k, S::LeftShift, S::IsoLevel5Shift)) return {57441 + idx(k, S::LeftShift), 'u'};
    return {0, 'u'};
}

// The keypad keys that type a character (num lock on): the character.
char keypad_char(SpecialKey k) noexcept {
    using S = SpecialKey;
    if (in(k, S::Kp0, S::Kp9)) return static_cast<char>('0' + idx(k, S::Kp0));
    switch (k) {
    case S::KpDecimal: return '.';
    case S::KpDivide: return '/';
    case S::KpMultiply: return '*';
    case S::KpSubtract: return '-';
    case S::KpAdd: return '+';
    case S::KpEqual: return '=';
    case S::KpSeparator: return ',';
    default: return 0;
    }
}

// Modifier and lock keys: reported only when every key is (flag 8).
bool modifier_key(SpecialKey k) noexcept {
    using S = SpecialKey;
    return in(k, S::LeftShift, S::IsoLevel5Shift) || k == S::CapsLock || k == S::NumLock || k == S::ScrollLock;
}

// The modifier state a modifier key's own event reports: its bit includes
// this press, or excludes this release (kitty: "including the effect of the
// current event"; with both sides held, a host passes the state it knows).
Modifiers with_own_effect(SpecialKey k, Modifiers m, bool release) noexcept {
    using S = SpecialKey;
    const bool on = !release;
    switch (k) {
    case S::LeftShift: case S::RightShift: m.shift = on; break;
    case S::LeftControl: case S::RightControl: m.ctrl = on; break;
    case S::LeftAlt: case S::RightAlt: m.alt = on; break;
    case S::LeftSuper: case S::RightSuper: m.super = on; break;
    case S::LeftHyper: case S::RightHyper: m.hyper = on; break;
    case S::LeftMeta: case S::RightMeta: m.meta = on; break;
    default: break;
    }
    return m;
}

bool other_mods(Modifiers m) noexcept { return m.alt || m.ctrl || m.super || m.hyper || m.meta; }

// --- legacy (no enhancement flags) -------------------------------------------

std::span<const char> legacy_special(SpecialKey sk, Modifiers m, bool app_cursor, KeyBuf &buf) noexcept {
    using S = SpecialKey;
    const int mod = modifier_param(m);
    const bool ss3 = app_cursor;
    if (const char c = keypad_char(sk); c != 0) return text_key(std::string_view{&c, 1}, m, buf);
    switch (sk) {
    // --- simple controls (modifiers generally ignored / passed as text) ---
    case S::Enter:
    case S::KpEnter: {
        Writer w{buf};
        if (m.alt) w.put('\x1b');
        w.put('\r');
        return w.done();
    }
    case S::Backspace: {
        Writer w{buf};
        if (m.alt) w.put('\x1b');
        w.put(m.ctrl ? '\x08' : '\x7f'); // Ctrl-Backspace -> BS, else DEL
        return w.done();
    }
    case S::Tab: {
        Writer w{buf};
        if (m.shift) {
            if (m.alt) w.put('\x1b');
            w.puts("\x1b[Z"); // Shift-Tab -> CBT (back-tab)
        } else {
            if (m.alt) w.put('\x1b');
            w.put('\t');
        }
        return w.done();
    }
    case S::Escape: {
        Writer w{buf};
        if (m.alt) w.put('\x1b');
        w.put('\x1b');
        return w.done();
    }

    // --- cursor cluster: letter-final, SS3 in app mode (the keypad's too) ---
    case S::Up: case S::KpUp: return letter_key('A', mod, ss3, buf);
    case S::Down: case S::KpDown: return letter_key('B', mod, ss3, buf);
    case S::Right: case S::KpRight: return letter_key('C', mod, ss3, buf);
    case S::Left: case S::KpLeft: return letter_key('D', mod, ss3, buf);
    case S::Home: case S::KpHome: return letter_key('H', mod, ss3, buf);
    case S::End: case S::KpEnd: return letter_key('F', mod, ss3, buf);
    case S::KpBegin: return letter_key('E', mod, ss3, buf);

    // --- tilde cluster ---
    case S::Insert: case S::KpInsert: return tilde_key(2, mod, buf);
    case S::Delete: case S::KpDelete: return tilde_key(3, mod, buf);
    case S::PageUp: case S::KpPageUp: return tilde_key(5, mod, buf);
    case S::PageDown: case S::KpPageDown: return tilde_key(6, mod, buf);
    case S::Menu: return tilde_key(29, mod, buf);

    // --- function keys: F1-F4 are SS3-style letters, F5-F12 are tilde ---
    case S::F1: return letter_key('P', mod, true, buf); // ESC O P / ESC [1;m P
    case S::F2: return letter_key('Q', mod, true, buf);
    case S::F3: return letter_key('R', mod, true, buf);
    case S::F4: return letter_key('S', mod, true, buf);
    case S::F5: return tilde_key(15, mod, buf);
    case S::F6: return tilde_key(17, mod, buf);
    case S::F7: return tilde_key(18, mod, buf);
    case S::F8: return tilde_key(19, mod, buf);
    case S::F9: return tilde_key(20, mod, buf);
    case S::F10: return tilde_key(21, mod, buf);
    case S::F11: return tilde_key(23, mod, buf);
    case S::F12: return tilde_key(24, mod, buf);
    default: break;
    }
    // Modifier and lock keys say nothing in legacy mode; the keys legacy has
    // no encoding for (F13-F35, Print Screen, Pause, media) go as CSI u, as
    // kitty sends them, so they are usable even by programs that never ask.
    if (modifier_key(sk)) return {};
    Report r;
    const Fn f = kitty_fn(sk);
    r.key = f.num;
    r.final = f.final;
    r.mods = mod_bits(m, false);
    return serialize(r, buf);
}

// --- one key ------------------------------------------------------------------

std::span<const char> encode_text(const KeyEvent &ev, const TextInput &t, const KeyContext &ctx,
                                  KeyBuf &buf) noexcept {
    const std::uint8_t f = ctx.kitty_flags;
    const bool disamb = (f & 0x01) != 0, events = (f & 0x02) != 0, alternates = (f & 0x04) != 0,
               all = (f & 0x08) != 0, associated = (f & 0x10) != 0;
    const bool release = ev.kind == KeyEvent::Kind::release;
    const Modifiers m = ev.mods;
    const std::string_view s = t.utf8;
    if (s.empty()) return {};
    const bool one = count_cps(s) == 1;

    if (!all) {
        // Text is text: plain keys, shift, and anything that isn't one key
        // (an IME commit) go as their bytes; ctrl/alt as legacy unless
        // disambiguating. None of these has a release to report.
        if (!other_mods(m) || !disamb || !one) {
            if (release) return {};
            Modifiers legacy = m;
            legacy.shift = false;   // the text already carries it
            return text_key(s, legacy, buf);
        }
    } else if (!one && ev.code == 0) {
        // A pure text event (an IME commit): kitty's key 0 with the text, or
        // the text itself when it can't ride along.
        if (release) return {};
        if (associated && !has_controls(s)) {
            Report r;
            r.text = s;
            // serialize drops text that doesn't fit; a bare CSI 0 u is no use
            if (auto out = serialize(r, buf); std::string_view{out.data(), out.size()} != "\x1b[0u") return out;
        }
        return text_key(s, {}, buf);
    }

    // The key: what the host says, else the text's own character unshifted.
    std::size_t i = 0;
    char32_t c = next_cp(s, i);
    char32_t code = ev.code, shifted = ev.shifted;
    if (code == 0) {
        if (m.ctrl && c >= 0x01 && c <= 0x1A) c = 'a' + (c - 1);   // the host sent the control byte
        else if (c == 0) c = ' ';
        else if (c >= 'A' && c <= 'Z') {
            if (shifted == 0) shifted = c;
            c = c - 'A' + 'a';
        }
        code = c;
    }
    Report r;
    r.key = static_cast<long>(code);
    r.mods = mod_bits(m, all);   // locks ride only on keys reported in full
    r.event = events ? static_cast<int>(ev.kind) : 0;
    if (alternates) {
        if (m.shift && shifted != 0 && shifted != code) r.shifted = shifted;
        if (ev.base_layout != 0 && ev.base_layout != code) r.base = ev.base_layout;
    }
    // the text the key typed: never on a release, never a control, never
    // when ctrl/alt/super turned the key into something else
    if (all && associated && !release && !other_mods(m) && !has_controls(s)) r.text = s;
    return serialize(r, buf);
}

std::span<const char> encode_special(const KeyEvent &ev, SpecialKey sk, const KeyContext &ctx,
                                     KeyBuf &buf) noexcept {
    using S = SpecialKey;
    const std::uint8_t f = ctx.kitty_flags;
    const bool disamb = (f & 0x01) != 0, events = (f & 0x02) != 0, all = (f & 0x08) != 0,
               associated = (f & 0x10) != 0;
    const bool release = ev.kind == KeyEvent::Kind::release;
    Modifiers m = ev.mods;
    const int event = events ? static_cast<int>(ev.kind) : 0;

    if (modifier_key(sk)) {
        if (!all) return {};
        m = with_own_effect(sk, m, release);
        Report r;
        r.key = kitty_fn(sk).num;
        r.mods = mod_bits(m, true);
        r.event = event;
        return serialize(r, buf);
    }

    const char kp = keypad_char(sk);
    if (!all) {
        // No enhancement that changes functional keys: legacy, press only.
        if ((f & 0x03) == 0) return release ? std::span<const char>{} : legacy_special(sk, m, ctx.app_cursor_keys, buf);
        // A keypad key that types, unmodified, still types.
        if (kp != 0 && !(disamb && other_mods(m))) {
            if (release) return {};
            return legacy_special(sk, m, ctx.app_cursor_keys, buf);
        }
        const bool bare = !m.shift && !other_mods(m);
        // Enter, Tab and Backspace stay what they always were, and report no
        // release, so `reset` still works after a program left the flags on.
        if (sk == S::Enter || sk == S::Tab || sk == S::Backspace) {
            if (release) return {};
            if (bare) return legacy_special(sk, m, ctx.app_cursor_keys, buf);
        }
        if (bare && !release && sk == S::Escape && !disamb) return legacy_special(sk, m, false, buf);
        if (sk == S::Tab && m.shift && !other_mods(m) && !disamb) return legacy_special(sk, m, false, buf);
    }
    const Fn fn = kitty_fn(sk);
    Report r;
    r.key = fn.num;
    r.final = fn.final;
    r.mods = mod_bits(m, true);
    r.event = event;
    if (all && associated && !release && kp != 0 && !other_mods(m)) r.text = std::string_view{&kp, 1};
    return serialize(r, buf);
}

} // namespace

std::span<const char> encode_key(const KeyEvent &ev, const KeyContext &ctx, KeyBuf &buf) noexcept {
    // Event type: only reported under report-events (flag 2). A release with
    // it off produces nothing (legacy terminals see press-only), and a repeat
    // is a press.
    if (ev.kind == KeyEvent::Kind::release && (ctx.kitty_flags & 0x02) == 0) return {};
    if (const auto *t = std::get_if<TextInput>(&ev.key)) return encode_text(ev, *t, ctx, buf);
    return encode_special(ev, std::get<SpecialKey>(ev.key), ctx, buf);
}

} // namespace toe
