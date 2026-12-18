// SPDX-License-Identifier: LGPL-2.0-or-later
//
// The parser against hostile and broken input: everything a child can send
// that isn't a well-formed sequence. One block per rule, each with the case
// that used to go wrong:
//
//   P0  a UTF-8 character interrupted by a control, ESC, CAN or SUB is U+FFFD
//       BEFORE the interruption acts -- never joined to bytes after it;
//       ill-formed input is replaced per maximal subpart (Unicode 3.9, as
//       WHATWG and Rust decode it)
//   P1  OSC / DCS / APC payloads are bounded; past the limit the string is
//       read to its end and dropped, its memory freed, and what follows parses
//   P2  8-bit ST (0x9C) ends every string kind -- but not where 0x9C is a UTF-8
//       continuation (\u00dc is C3 9C); C2 9C (ST as UTF-8) ends it too
//   --  the "anywhere" transitions: CAN / SUB cancel any sequence or string;
//       ESC + not-'\' abandons a string and the byte is read again; DEL inside
//       a CSI is ignored; C0s inside an ignored CSI still act
//   --  every fast path equals the byte-at-a-time machine for every input,
//       with strings, at every chunking (a random-stream property test)

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "toe/vt/parser.hpp"
#include "toe/vt/sequence.hpp"

using namespace toe::vt;

namespace {

int failures = 0;

std::string hex(std::string_view s) {
    std::string o;
    char b[4];
    for (const unsigned char c : s) {
        if (c >= 0x21 && c <= 0x7e && c != '\\' && c != ']' && c != ',') o += static_cast<char>(c);
        else { std::snprintf(b, sizeof b, "\\%02x", c); o += b; }
    }
    return o;
}

// Every action as text; a run of text prints as one P(..) per code point, so
// the fast paths' batching never shows.
struct Tracer {
    std::string out;
    void put_cp(char32_t cp) { out += "P(" + std::to_string(static_cast<unsigned>(cp)) + ")"; }
    void operator()(const Action &a) {
        std::visit([&](auto &&x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Print>) put_cp(x.cp);
            else if constexpr (std::is_same_v<T, PrintRun>) for (const char c : x.text) put_cp(static_cast<unsigned char>(c));
            else if constexpr (std::is_same_v<T, Execute>) out += "X(" + std::to_string(x.byte) + ")";
            else if constexpr (std::is_same_v<T, CsiDispatch>) {
                out += "CSI[";
                if (x.private_marker) out += x.marker;
                for (std::size_t i = 0; i < x.params.size(); ++i) {
                    if (i) out += x.sub[i] ? ':' : ';';
                    out += std::to_string(x.params[i]);
                }
                out += hex(x.intermediates);
                out += x.final;
                out += "]";
            } else if constexpr (std::is_same_v<T, EscDispatch>) out += "ESC[" + hex(x.intermediates) + x.final + "]";
            else if constexpr (std::is_same_v<T, OscDispatch>) out += std::string(x.bel ? "OSC7[" : "OSC[") + hex(x.data) + "]";
            else if constexpr (std::is_same_v<T, DcsDispatch>) out += "DCS[" + hex(x.prefix) + "," + hex(x.data) + "]";
            else if constexpr (std::is_same_v<T, ApcDispatch>) out += "APC[" + hex(x.data) + "]";
        }, a);
    }
};

// Feed `in` cut at `cuts` (sorted offsets); a fresh parser.
std::string trace_cut(std::string_view in, const std::vector<std::size_t> &cuts, Parser *pp = nullptr) {
    Parser own;
    Parser &p = pp ? *pp : own;
    Tracer t;
    std::size_t at = 0;
    for (const std::size_t c : cuts) {
        p.feed(std::span<const char>{in.data() + at, c - at}, t);
        at = c;
    }
    p.feed(std::span<const char>{in.data() + at, in.size() - at}, t);
    return t.out;
}
std::string trace(std::string_view in) { return trace_cut(in, {}); }
std::string bytewise(std::string_view in) {
    std::vector<std::size_t> cuts;
    for (std::size_t i = 1; i < in.size(); ++i) cuts.push_back(i);
    return trace_cut(in, cuts);
}

void check(std::string_view in, std::string_view want, const char *name) {
    // every expectation holds fed whole AND fed a byte at a time
    const std::string a = trace(in), b = bytewise(in);
    if (a != want || b != want) {
        std::printf("FAIL %s\n  input    %s\n  expected %.*s\n  whole    %s\n  bytewise %s\n", name, hex(in).c_str(),
                    static_cast<int>(want.size()), want.data(), a.c_str(), b.c_str());
        ++failures;
    } else {
        std::printf("ok   %s\n", name);
    }
}

void expect(bool ok, const char *name) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) ++failures;
}

constexpr const char *FFFD = "P(65533)";

}  // namespace

int main() {
    // ---------------------------------------------------------------- P0 ----
    // The defect: a pending multi-byte character survived a control or a whole
    // escape sequence, and the continuation after it completed it.
    check("\xc3\x1b[m\xa9", "P(65533)CSI[m]P(65533)", "P0: ESC sequence between lead and continuation: no \u00a9");
    check("\xc3\n\xa9", "P(65533)X(10)P(65533)", "P0: LF between lead and continuation: U+FFFD first, then LF");
    check("\xe2\x82\r\xac", "P(65533)X(13)P(65533)", "P0: CR inside a 3-byte character");
    check("\xf0\x9f\x98\x08\x80", "P(65533)X(8)P(65533)", "P0: BS inside a 4-byte character");
    check("\xc3\x7f\xa9", "P(65533)X(127)P(65533)", "P0: DEL inside a character");
    check("\xc3\x18\xa9", "P(65533)X(24)P(65533)", "P0: CAN inside a character");
    check("\xc3\x1b]0;t\x07\xa9", "P(65533)OSC7[0;t]P(65533)", "P0: an OSC between lead and continuation");
    check("\xe2\x82\x1b" "7" "\xac", "P(65533)ESC[7]P(65533)", "P0: ESC 7 inside a 3-byte character");
    // still: a character split by a READ (not by an action) decodes
    {
        Parser p;
        Tracer t;
        p.feed(std::span<const char>{"\xe2\x82", 2}, t);
        p.feed(std::span<const char>{"\xac", 1}, t);
        expect(t.out == "P(8364)", "P0: a character split across reads still decodes");
    }
    // maximal subparts (Unicode 3.9 / WHATWG): the byte that breaks a
    // sequence is read again, not swallowed
    check("\xe0\x80\x80", "P(65533)P(65533)P(65533)", "subpart: overlong E0 80 80 is three U+FFFD");
    check("\xed\xa0\x80", "P(65533)P(65533)P(65533)", "subpart: surrogate ED A0 80 is three U+FFFD");
    check("\xf4\x90\x80\x80", "P(65533)P(65533)P(65533)P(65533)", "subpart: F4 90 80 80 (> U+10FFFF) is four");
    check("\xe2\x82z", "P(65533)P(122)", "subpart: truncated E2 82 then 'z' is one U+FFFD and z");
    check("\xf0\x9f\x98z", "P(65533)P(122)", "subpart: truncated 4-byte then 'z'");
    check("\xc2\x85", "", "a C1 control written as UTF-8 (U+0085) is dropped, not printed or acted on");

    // ---------------------------------------------------------------- P1 ----
    {
        StringLimits lim;
        lim.osc = 64;
        lim.dcs = 64;
        lim.apc = 64;
        const std::string big(200, 'x');
        for (const auto &[open, name] : {std::pair{"\x1b]0;", "OSC"}, {"\x1bPq", "DCS"}, {"\x1b_G", "APC"}}) {
            for (const char *term : {"\x1b\\", "\x9c"}) {
                const std::string in = std::string(open) + big + term + "after\x1b[1m";
                for (int way = 0; way < 2; ++way) {   // whole, then byte by byte
                    Parser p;
                    p.set_limits(lim);
                    Tracer t;
                    if (way == 0) p.feed(std::span<const char>{in.data(), in.size()}, t);
                    else for (const char c : in) p.feed(std::span<const char>{&c, 1}, t);
                    const bool ok = t.out == "P(97)P(102)P(116)P(101)P(114)CSI[1m]" && p.oversize_strings() == 1;
                    std::printf("%s P1: an oversize %s is dropped, what follows parses (%s, %s)\n", ok ? "ok  " : "FAIL", name,
                                *term == '\x9c' ? "8-bit ST" : "ESC \\", way ? "bytewise" : "whole");
                    if (!ok) { ++failures; std::printf("     got %s\n", t.out.c_str()); }
                }
            }
        }
        // exactly at the limit: kept; one over: dropped (both paths agree)
        for (const std::size_t n : {std::size_t{63}, std::size_t{64}, std::size_t{65}}) {
            const std::string in = "\x1b]" + std::string(n, 'y') + "\x07";
            for (int way = 0; way < 2; ++way) {
                Parser p;
                p.set_limits(lim);
                Tracer t;
                if (way == 0) p.feed(std::span<const char>{in.data(), in.size()}, t);
                else for (const char c : in) p.feed(std::span<const char>{&c, 1}, t);
                const bool kept = !t.out.empty();
                if (kept != (n <= 64)) { ++failures; std::printf("FAIL P1: limit edge n=%zu way=%d\n", n, way); }
            }
        }
        std::printf("ok   P1: a string of exactly the limit is kept, one byte more is dropped\n");
    }
    {
        // An unterminated megabyte string held nothing past the limit, and the
        // next ESC sequence recovers (the string is abandoned, not dispatched).
        Parser p;
        StringLimits lim;
        lim.apc = 1 << 16;
        p.set_limits(lim);
        Tracer t;
        std::string flood = "\x1b_G";
        flood += std::string(std::size_t{4} << 20, 'A');
        p.feed(std::span<const char>{flood.data(), flood.size()}, t);
        p.feed(std::span<const char>{"\x1b[2Jok", 6}, t);
        expect(t.out == "CSI[2J]P(111)P(107)", "P1: a 4 MiB unterminated APC, then ESC [ 2 J: recovered, nothing dispatched");
    }
    {
        // a large string that IS kept frees its buffer once it ends
        Parser p;
        std::size_t seen = 0;
        std::string in = "\x1b]52;c;" + std::string(std::size_t{1} << 20, 'Q') + "\x07";
        p.feed(std::span<const char>{in.data(), in.size()}, [&](const Action &a) {
            if (const auto *o = std::get_if<OscDispatch>(&a)) seen = o->data.size();
        });
        expect(seen == (std::size_t{1} << 20) + 5, "P1: a 1 MiB OSC 52 within the limit is dispatched whole");
    }
    check(std::string("\x1b[") + std::string(10, ' ') + "q" + "x", "P(120)", "P1: a CSI with too many intermediates is read and ignored");
    check("\x1b" "$$$B" "x", "P(120)", "P1: an ESC with too many intermediates is read and ignored");
    check("\x1b$(C", "ESC[$(C]", "two intermediates still dispatch (ESC $ ( C)");
    check(std::string("\x1bP") + std::string(100, '1') + "q" + "data\x1b\\z", "P(122)", "P1: an oversize DCS prefix is ignored to its ST");
    check("\x1b[99999999999999999999H", "CSI[65535H]", "params saturate at 65535 (not at their first five digits)");

    // ---------------------------------------------------------------- P2 ----
    check("\x1b]0;title\x9c" "x", "OSC[0;title]P(120)", "P2: 8-bit ST ends an OSC");
    check("\x1bPq#0\x9c" "x", "DCS[q,#0]P(120)", "P2: 8-bit ST ends a DCS");
    check("\x1b_Gi=1\x9c" "x", "APC[Gi=1]P(120)", "P2: 8-bit ST ends an APC");
    check("\x1b^private\x9c" "x", "P(120)", "P2: 8-bit ST ends a PM");
    check("\x1bXsos\x9c" "x", "P(120)", "P2: 8-bit ST ends a SOS");
    check("\x1b]2;\xc3\x9c" "ber\x07", "OSC7[2;\\c3\\9cber]", "P2: \u00dc (C3 9C) in an OSC title is text, not ST");
    check("\x1bP1$r\xc3\x9c\x1b\\", "DCS[1$r,\\c3\\9c]", "P2: \u00dc in a DCS payload is payload");
    check("\x1b]2;\xe2\x9c\x93ok\x07", "OSC7[2;\\e2\\9c\\93ok]", "P2: \u2713 (E2 9C 93) in an OSC is text");
    check("\x1b]2;\xf0\x9f\x9c\x81\x07", "OSC7[2;\\f0\\9f\\9c\\81]", "P2: a 4-byte character with 9C inside is text");
    check("\x1b]0;t\xc2\x9c" "x", "OSC[0;t]P(120)", "P2: C2 9C (U+009C, ST as UTF-8) ends an OSC");
    check("\x1b]0;\xc3\x9c\x9c" "x", "OSC[0;\\c3\\9c]P(120)", "P2: \u00dc, then a bare 9C: the second ends it");
    check("\x1bP\x9c" "x", "P(120)", "P2: 8-bit ST right after ESC P: nothing dispatched");

    // ------------------------------------------------------- anywhere rules ----
    check("\x1b[1;2\x18" "3m", "X(24)P(51)P(109)", "CAN cancels a CSI (and is executed)");
    check("\x1b[1\x1a" "m", "X(26)P(109)", "SUB cancels a CSI");
    check("\x1b(\x18" "B", "X(24)P(66)", "CAN cancels an ESC intermediate sequence");
    check("\x1b]0;half\x18" "x", "X(24)P(120)", "CAN cancels an OSC: not dispatched");
    check("\x1bPqdata\x1a" "x", "X(26)P(120)", "SUB cancels a DCS: not dispatched");
    check("\x1b_Gdata\x18" "x", "X(24)P(120)", "CAN cancels an APC");
    check("\x1bPqab\x1b[31m", "CSI[31m]", "ESC + '[' in a DCS: abandoned, and the CSI is read (it used to eat the '[')");
    check("\x1b_Gab\x1b[31m", "CSI[31m]", "ESC + '[' in an APC: the same");
    check("\x1b]0;ab\x1b[31m", "CSI[31m]", "ESC + '[' in an OSC: the same");
    check("\x1bXab\x1b[31m", "CSI[31m]", "ESC + '[' in a SOS: the same");
    check("\x1b]0;a\x1b\x1b[1m", "CSI[1m]", "ESC ESC in an OSC: the second ESC starts the sequence");
    check("\x1b[2\x7fJ", "CSI[2J]", "DEL inside a CSI is ignored, not an abort");
    check("\x1b[\x7f" "2J", "CSI[2J]", "DEL right after CSI is ignored");
    check("\x1b[1<\n2m", "X(10)", "a C0 inside an ignored CSI still acts (Williams csi_ignore)");
    check("\x1bP\n\x7f+q\x1b\\", "DCS[+q,]", "C0 and DEL in a DCS header are ignored");
    check("\x1b]0;a\x01" "b\x07", "OSC7[0;ab]", "C0 in an OSC is dropped from the payload");
    check("\x1bPqa\x07" "b\x1b\\", "DCS[q,a\\07b]", "BEL in a DCS is payload (only an OSC ends at BEL)");

    // ------------------------------------------- relay framing matches ----
    expect(sequence_length("\x1b]0;t\x9cz") == 6, "sequence_length: 8-bit ST ends an OSC");
    expect(sequence_length("\x1b]0;\xc3\x9cz") == 0, "sequence_length: \u00dc doesn't end it");
    expect(sequence_length("\x1b]0;\xc2\x9cz") == 6, "sequence_length: C2 9C ends it");
    expect(sequence_length("\x1bPq\x18z") == 3, "sequence_length: CAN cancels a DCS where it stands");
    expect(is_query("\x1b]10;?\x9c"), "is_query: an OSC 10 query ended by 8-bit ST");

    // -------------------------------------------------------- property ----
    // Random streams over the bytes that matter -- the introducers, every
    // terminator, CAN/SUB, UTF-8 leads and continuations (9C among them),
    // C0s, digits -- fed whole, a byte at a time and at random cuts: the same
    // actions every way. This is what keeps the fast paths (ASCII run, C0,
    // one-pass CSI, UTF-8 run, string payload run) exactly the state machine.
    {
        std::mt19937_64 rng(0xC0FFEE);
        const std::string alphabet =
            std::string("\x1b\x1b\x1b[]P_X^\\;:?>$ 0123456789mHqGt", 31) + std::string("\x07\x18\x1a\x9c\x9c\n\r\x08\x7f\x01", 10) +
            "\xc2\xc3\xe2\xe0\xed\xf0\xf4\xf5\x80\x82\x9c\x9f\xa0\xa9\xac\xbf" + "abc";
        int bad = 0;
        const int N = 60000;
        for (int t = 0; t < N && bad < 5; ++t) {
            std::string in;
            const std::size_t len = 1 + rng() % 64;
            for (std::size_t i = 0; i < len; ++i) in += alphabet[rng() % alphabet.size()];
            if (rng() % 8 == 0) in.insert(rng() % in.size(), std::string(rng() % 300, static_cast<char>('A' + rng() % 26)));
            std::vector<std::size_t> cuts;
            for (std::size_t i = 1; i < in.size(); ++i) if (rng() % 5 == 0) cuts.push_back(i);
            const std::string a = trace(in), b = bytewise(in), c = trace_cut(in, cuts);
            if (a != b || a != c) {
                ++bad;
                std::printf("FAIL chunking changes the actions on %s\n  whole    %s\n  bytewise %s\n  cuts     %s\n",
                            hex(in).c_str(), a.c_str(), b.c_str(), c.c_str());
            }
            // and nothing printed is ever a C1, a surrogate, or past U+10FFFF
            for (std::size_t at = a.find("P("); at != std::string::npos; at = a.find("P(", at + 2)) {
                const unsigned long cp = std::strtoul(a.c_str() + at + 2, nullptr, 10);
                if ((cp >= 0x80 && cp < 0xA0) || (cp >= 0xD800 && cp < 0xE000) || cp > 0x10FFFF) {
                    ++bad;
                    std::printf("FAIL printed U+%04lX from %s\n", cp, hex(in).c_str());
                    break;
                }
            }
        }
        failures += bad;
        std::printf("%s chunking never changes the actions (%d random streams x 3 ways)\n", bad ? "FAIL" : "ok  ", N);
    }

    std::printf(failures ? "parser_hardening: %d FAILURES\n" : "parser_hardening: PASS\n", failures);
    return failures ? 1 : 0;
}
