// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Escape sequences as units: where one ends, how a CSI splits into its
// parts, and which ones are questions -- without interpreting them.
//
// The parser (parser.hpp) turns bytes into typed actions for a Screen. A
// program that RELAYS a stream -- a multiplexer passing a child's output to
// the real terminal, a filter that drops queries -- needs something
// smaller: the boundaries, so it can look at one whole sequence at a time
// and pass the bytes on unchanged. That is this header. It allocates
// nothing and is constexpr throughout.
//
// Framing follows ECMA-48 / DEC, as the parser does: CSI ends at a final
// byte 0x40-0x7E; OSC ends at BEL or ST; DCS / APC / PM / SOS end at ST; an
// ESC-intermediate sequence ends at its final byte 0x30-0x7E; anything else
// is ESC plus one byte. ST is ESC \, the 8-bit 0x9C where it isn't inside a
// UTF-8 character (Ü is C3 9C), or C2 9C (ST written as UTF-8); CAN and SUB
// cancel a string. sequence_length() is incremental: a prefix of a
// sequence is "incomplete" (0), never a wrong length, so a stream split
// across reads is cut at the same places as the stream read whole.
//
// Malformed input is never held forever: a control byte or an over-long
// parameter run ends a CSI / ESC sequence where it stands (what follows
// is passed on as is -- the terminal sorts it out), and a string sequence
// that grows past kMaxString is cut there.

#ifndef TOE_VT_SEQUENCE_HPP
#define TOE_VT_SEQUENCE_HPP

#include <charconv>
#include <cstddef>
#include <string_view>

namespace toe::vt {

// ── where a sequence ends ─────────────────────────────────────────────────

/// A string sequence (OSC 52, a kitty image) longer than this is cut: no
/// stream may make a relay hold unbounded bytes.
inline constexpr std::size_t kMaxString = std::size_t{16} << 20;
/// Parameter bytes a CSI may carry before it's called malformed.
inline constexpr std::size_t kMaxCsi = 512;
/// Intermediate bytes an ESC sequence may carry before it's called malformed.
inline constexpr std::size_t kMaxEsc = 64;

/// True for the byte after ESC that opens a string sequence: OSC, DCS,
/// APC, PM, SOS.
[[nodiscard]] constexpr bool opens_string(char k) noexcept {
    return k == ']' || k == 'P' || k == '_' || k == '^' || k == 'X';
}

/// Length of the escape sequence at `s[0]` (which must be ESC), or 0 when
/// it isn't complete yet -- read more and ask again.
[[nodiscard]] constexpr std::size_t sequence_length(std::string_view s) noexcept {
    if (s.size() < 2) return 0;
    const char k = s[1];
    // ESC ESC: the first was abandoned; the second starts the real one (a
    // terminal reads it so -- taking both would let what follows through
    // unexamined)
    if (k == '\x1b') return 1;
    if (k == '[') {
        for (std::size_t i = 2; i < s.size(); ++i) {
            const auto c = static_cast<unsigned char>(s[i]);
            if (c >= 0x40 && c <= 0x7e) return i + 1;
            if (c < 0x20 || c > 0x7e || i >= kMaxCsi) return i;  // malformed: it ends here
        }
        return 0;
    }
    if (opens_string(k)) {
        unsigned utf8 = 0;        // continuation bytes the current UTF-8 character still has
        unsigned char lead = 0;
        for (std::size_t i = 2; i < s.size(); ++i) {
            const auto c = static_cast<unsigned char>(s[i]);
            if (k == ']' && c == '\a') return i + 1;
            if (c == 0x1b) {
                if (i + 1 >= s.size()) return 0;
                return s[i + 1] == '\\' ? i + 2 : i;  // an ESC that isn't ST abandons the string
            }
            if (c == 0x18 || c == 0x1a) return i;  // CAN / SUB: cancelled (passed on, the terminal acts on it)
            if (c == 0x9c && (utf8 == 0 || (utf8 == 1 && lead == 0xc2))) return i + 1;  // 8-bit ST
            if (c >= 0xc2 && c <= 0xf4) {
                utf8 = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
                lead = c;
            } else if ((c & 0xc0) == 0x80 && utf8 > 0) {
                --utf8;
            } else {
                utf8 = 0;
            }
        }
        return s.size() > kMaxString ? s.size() : 0;
    }
    if (static_cast<unsigned char>(k) >= 0x20 && static_cast<unsigned char>(k) <= 0x2f) {  // ESC ( B, ESC # 8
        for (std::size_t i = 2; i < s.size(); ++i) {
            const auto c = static_cast<unsigned char>(s[i]);
            if (c >= 0x30 && c <= 0x7e) return i + 1;
            if (c < 0x20 || c > 0x7e || i >= kMaxEsc) return i;
        }
        return 0;
    }
    return 2;
}

/// How many bytes at the end of `s` begin a UTF-8 character that isn't
/// complete yet (0-3): hold them for the next read, so a character is never
/// split between two writes.
[[nodiscard]] constexpr std::size_t incomplete_utf8_tail(std::string_view s) noexcept {
    const std::size_t n = s.size();
    for (std::size_t back = 1; back <= 3 && back <= n; ++back) {
        const auto b = static_cast<unsigned char>(s[n - back]);
        if ((b & 0xC0) == 0x80) continue;  // a continuation byte: look further back
        const std::size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        return need > back ? back : 0;
    }
    return 0;
}

// ── what a CSI says ───────────────────────────────────────────────────────

/// A whole CSI sequence, split: `CSI [marker] params [intermediates] final`.
/// The views point into the sequence it came from.
struct Csi {
    char marker = 0;                 // a private marker: < = > ?   (0: none)
    std::string_view params;         // "1;2", "4:3", "" -- bytes 0x30-0x3F
    std::string_view intermediates;  // "$", " ", "!" -- bytes 0x20-0x2F
    char final = 0;                  // 'm', 'H', 'u', ...
};

/// True when `seq` is a whole, well-formed CSI (it ends in a final byte).
[[nodiscard]] constexpr bool is_csi(std::string_view seq) noexcept {
    if (seq.size() < 3 || seq[0] != '\x1b' || seq[1] != '[') return false;
    const auto f = static_cast<unsigned char>(seq.back());
    return f >= 0x40 && f <= 0x7e;
}

/// Split a whole CSI (is_csi(seq) must hold).
[[nodiscard]] constexpr Csi split_csi(std::string_view seq) noexcept {
    Csi c;
    std::string_view b = seq.substr(2);
    c.final = b.back();
    b.remove_suffix(1);
    if (!b.empty() && b[0] >= 0x3c && b[0] <= 0x3f) {
        c.marker = b[0];
        b.remove_prefix(1);
    }
    std::size_t pe = 0;
    while (pe < b.size() && b[pe] >= 0x30 && b[pe] <= 0x3f) ++pe;
    c.params = b.substr(0, pe);
    c.intermediates = b.substr(pe);
    return c;
}

/// The `n`th parameter (0-based) of a `;`-separated list, or `dflt` when
/// it's absent or empty. A sub-parameter list ("4:3") reads as its first.
[[nodiscard]] constexpr int param(std::string_view params, std::size_t n, int dflt = 0) noexcept {
    std::size_t at = 0;
    for (std::size_t i = 0; i < n; ++i) {
        at = params.find(';', at);
        if (at == std::string_view::npos) return dflt;
        ++at;
    }
    const std::size_t end = params.find_first_of(";:", at);
    const std::string_view p = params.substr(at, end == std::string_view::npos ? params.npos : end - at);
    if (p.empty()) return dflt;
    int v = 0;
    const auto r = std::from_chars(p.data(), p.data() + p.size(), v);
    return r.ec == std::errc{} ? v : dflt;
}

// ── questions ─────────────────────────────────────────────────────────────

/// True when the whole sequence `seq` asks the terminal something it
/// answers on the program's input: device attributes and status (DA, DSR,
/// CPR), mode and setting reports (DECRQM, DECRQSS, XTQMODKEYS, the kitty
/// keyboard query), XTVERSION, XTGETTCAP, window reports, graphics
/// geometry, colour and clipboard reads (OSC 4 / 10-19 / 52 with `?`),
/// DECREQTPARM, DECRQCRA.
///
/// A multiplexer drops these on the way to the real terminal: its own
/// emulator answers them, and N attached terminals answering too would put
/// N replies in the program's input.
[[nodiscard]] constexpr bool is_query(std::string_view seq) noexcept {
    if (seq.size() < 3 || seq[0] != '\x1b') return false;
    if (seq[1] == '[') {
        if (!is_csi(seq)) return false;
        const Csi c = split_csi(seq);
        const std::string_view I = c.intermediates;
        switch (c.final) {
            case 'c': return I.empty();                                         // DA1 / DA2 / DA3
            case 'n': return I.empty() && c.marker != '>';                      // DSR / CPR
            case 'p': return I == "$";                                          // DECRQM
            case 'q': return I.empty() && c.marker == '>';                      // XTVERSION
            case 'u': return I.empty() && c.marker == '?' && c.params.empty();  // kitty keyboard query
            case 't': {  // window reports (XTWINOPS 11, 13-21); 1-10 change the window, 22/23 the title stack
                const int op = param(c.params, 0);
                return I.empty() && c.marker == 0 && (op == 11 || (op >= 13 && op <= 21));
            }
            case 'm': return I.empty() && c.marker == '?';                      // XTQMODKEYS
            case 'S': return I.empty() && c.marker == '?';                      // XTSMGRAPHICS
            case 'x': return I.empty();                                         // DECREQTPARM
            case 'y': return I == "*";                                          // DECRQCRA
            default: return false;
        }
    }
    if (seq[1] == ']') {
        // only a properly ended OSC asks anything
        std::string_view body = seq.substr(2);
        if (body.ends_with('\a')) body.remove_suffix(1);
        else if (body.ends_with("\x1b\\") || body.ends_with("\xc2\x9c")) body.remove_suffix(2);
        else if (body.ends_with('\x9c')) body.remove_suffix(1);
        else return false;
        const int code = param(body.substr(0, body.find(';')), 0, -1);
        return (code == 4 || (code >= 10 && code <= 19) || code == 52) && body.find('?') != std::string_view::npos;
    }
    if (seq[1] == 'P') return seq.starts_with("\x1bP$q") || seq.starts_with("\x1bP+q");  // DECRQSS, XTGETTCAP
    return false;
}

}  // namespace toe::vt

#endif  // TOE_VT_SEQUENCE_HPP
